// SPDX-License-Identifier: GPL-3.0-only
// Input-delivery test for the PS4 "controller via process injection" plan (docs/re/pad-input.md). pad_call_probe proved a
// virtual pad can be created inside SceRemotePlay and fed frames (rc=0); this asks the next question: does that pad's input
// actually reach the foreground? It creates the pad in SceRemotePlay and then sweeps the LEFT STICK fully left <-> right for
// a few seconds. Watch the PS4 HOME SCREEN (no game needed): if the cursor/selection sweeps side to side, input delivery AND
// user-assignment both work and the approach is fully de-risked. If nothing moves, the pad is created but not routed to the
// foreground (we then need explicit user assignment — the libSceMbus bind in profile_seat.c — before host integration).
//
// Drives the left stick only (packet offset 4, unambiguous) so a dead result can't be a wrong button bit. Presses no face
// buttons (won't launch anything). Creates and then removes one virtual pad; cleans up and resumes SceRemotePlay on a crash.
// Run with NO active stream (capture holds the same PT_ATTACH) on build 79. Tunables in /data/prosperosunshine/:
//   pad_drive_probe.hold   seconds to sweep, default 10.
// Writes /data/prosperosunshine/pad_drive_probe.log.
#include "common/process/inject.h"
#include "platform/ps4/system/layout.h"
#include <ps4/kernel.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static FILE *log_file;

static void say(const char *format, ...) {
    va_list args;
    va_start(args, format);
    if (log_file) {
        vfprintf(log_file, format, args);
        fputc('\n', log_file);
        fflush(log_file);
    }
    va_end(args);
}

static void on_fatal(int sig) {
    pbs_inject_emergency_detach();
    _exit(128 + sig);
}

static int read_target(void *opaque, uint64_t at, void *out, size_t size) {
    return pbs_inject_read_at((pbs_inject_t *)opaque, (intptr_t)at, out, size);
}

static int read_int(const char *path, int fallback) {
    FILE *f = fopen(path, "r");
    if (!f) return fallback;
    int v = fallback;
    if (fscanf(f, "%d", &v) != 1) v = fallback;
    fclose(f);
    return v;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

#define REQ_OFF 0x100
#define OUT_OFF 0x200
#define PAD_OFF 0x300

int main(void) {
    log_file = fopen("/data/prosperosunshine/pad_drive_probe.log", "w");
    signal(SIGSEGV, on_fatal);
    signal(SIGBUS, on_fatal);
    signal(SIGILL, on_fatal);
    signal(SIGFPE, on_fatal);
    signal(SIGABRT, on_fatal);
    signal(SIGSYS, on_fatal);

    const int hold = read_int("/data/prosperosunshine/pad_drive_probe.hold", 10);
    say("pad_drive_probe: fw=0x%08x target=SceRemotePlay hold=%ds (left-stick sweep)", kernel_get_fw_version(), hold);

    pbs_inject_t ctx;
    if (pbs_inject_begin("SceRemotePlay", &ctx)) {
        say("pbs_inject_begin failed (is a stream running? capture holds the same PT_ATTACH)");
        if (log_file) fclose(log_file);
        return 1;
    }
    say("attached pid=%d scratch=%#lx", (int)ctx.pid, (unsigned long)ctx.scratch);

    int result = 1;
    uint32_t device = 0;
    intptr_t add = 0, insert = 0, del = 0;

    const intptr_t anchor = pbs_resolve_in(ctx.pid, "libSceAvcap.sprx", "sceVshAvcapInit");
    if (anchor <= 0) { say("sceVshAvcapInit not resolved (%#lx)", (unsigned long)anchor); goto out; }
    ctx.trap = pbs_ps4_layout_trap(read_target, &ctx, anchor);
    if (ctx.trap <= 0) { say("no fast-call trampoline; aborting"); goto out; }

    add = pbs_resolve_in(ctx.pid, "libScePad.sprx", "scePadVirtualDeviceAddDevice");
    insert = pbs_resolve_in(ctx.pid, "libScePad.sprx", "scePadVirtualDeviceInsertData");
    del = pbs_resolve_in(ctx.pid, "libScePad.sprx", "scePadVirtualDeviceDeleteDevice");
    if (add <= 0 || insert <= 0 || del <= 0) { say("missing a libScePad export; aborting"); goto out; }

    {
        unsigned char request[0x40];
        unsigned char output[16];
        memset(request, 0, sizeof request);
        request[4] = 1;  // profile byte
        memset(output, 0, sizeof output);
        memset(output, 0xff, 4);
        if (pbs_inject_write_at(&ctx, ctx.scratch + REQ_OFF, request, sizeof request) ||
            pbs_inject_write_at(&ctx, ctx.scratch + OUT_OFF, output, sizeof output)) {
            say("scratch write failed");
            goto out;
        }
        const long rc = pbs_inject_call_fast(&ctx, add,
            (uint64_t[6]){(uint64_t)(ctx.scratch + REQ_OFF), (uint64_t)(ctx.scratch + OUT_OFF), 0, 0, 0, 0});
        if (pbs_inject_read_at(&ctx, ctx.scratch + OUT_OFF, &device, sizeof device)) device = 0xdeadbeef;
        say("AddDevice rc=%#lx device=0x%08x", rc, device);
        if (rc == PBS_CALL_TIMEOUT || device == 0xffffffff || device == 0 || device == 0xdeadbeef) {
            say("no usable device id; aborting before drive");
            goto out;
        }
    }

    // Full-deflection but UNHURRIED: hold left (0x00) ~600 ms, center ~400 ms, right (0xFF) ~600 ms, center ~400 ms (2 s
    // period), 30 Hz. v2's gentle 0x40<->0xC0 ramp produced NO motion -> the home-screen UI has a stick deadzone a half
    // push doesn't cross; v1 moved because it hit full extents. Keep the full extents (so it moves) but hold/settle between
    // them instead of whipping (v1's rapid 60 Hz snap + mid-deflection teardown is the likely CE-36329-3 cause), and still
    // drain to neutral before removal.
    say("driving left stick for %ds (hold-and-settle, full deflection): watch the cursor step left/right", hold);
    {
        unsigned char pad[0x80];
        memset(pad, 0, sizeof pad);
        pad[5] = pad[6] = pad[7] = 0x80;  // ly, rx, ry centered
        const float w = 1.0f;
        memcpy(pad + 0x18, &w, sizeof w);

        const uint64_t start = now_ms();
        const uint64_t end = start + (uint64_t)(hold > 0 ? hold : 10) * 1000u;
        int frames = 0, errors = 0, last = -1;
        while (now_ms() < end) {
            const uint64_t cyc = (now_ms() - start) % 2000u;
            unsigned char lx;
            if (cyc < 600u) lx = 0x00;        // full left, held
            else if (cyc < 1000u) lx = 0x80;  // center, settle
            else if (cyc < 1600u) lx = 0xff;  // full right, held
            else lx = 0x80;                   // center, settle
            pad[4] = lx;
            if ((int)lx != last) { say("  lx=0x%02x", lx); last = (int)lx; }
            if (pbs_inject_write_at(&ctx, ctx.scratch + PAD_OFF, pad, sizeof pad)) errors++;
            else {
                const long rc = pbs_inject_call_fast(&ctx, insert,
                    (uint64_t[6]){(uint64_t)(int32_t)device, (uint64_t)(ctx.scratch + PAD_OFF), 0, 0, 0, 0});
                if (rc != 0) {
                    errors++;
                    if (errors <= 3) say("  InsertData rc=%#lx (stage=%s errno=%d)", rc,
                                         ctx.call_stage ? ctx.call_stage : "?", ctx.call_errno);
                }
            }
            frames++;
            usleep(33000);  // ~30 Hz
        }
        // Release to neutral and let the shell settle before DeleteDevice removes the pad.
        pad[4] = 0x80;
        for (int i = 0; i < 15; i++) {
            if (!pbs_inject_write_at(&ctx, ctx.scratch + PAD_OFF, pad, sizeof pad))
                pbs_inject_call_fast(&ctx, insert,
                    (uint64_t[6]){(uint64_t)(int32_t)device, (uint64_t)(ctx.scratch + PAD_OFF), 0, 0, 0, 0});
            usleep(16000);
        }
        usleep(150000);
        say("drive done: frames=%d errors=%d (released to neutral before removal)", frames, errors);
        result = errors == 0 ? 0 : 1;
    }

out:
    if (device && device != 0xffffffff && device != 0xdeadbeef && del > 0) {
        const long rc = pbs_inject_call_fast(&ctx, del, (uint64_t[6]){(uint64_t)(int32_t)device, 0, 0, 0, 0});
        say("DeleteDevice(0x%08x) rc=%#lx", device, rc);
    }
    pbs_inject_end(&ctx);
    say("detached; done (result=%d) -- did the home-screen cursor move?", result);
    if (log_file) fclose(log_file);
    return result;
}
