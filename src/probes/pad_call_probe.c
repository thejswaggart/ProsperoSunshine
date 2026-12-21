// SPDX-License-Identifier: GPL-3.0-only
// Proof-of-concept for the PS4 "controller via process injection" plan (docs/re/pad-input.md): drive libScePad's
// virtual-device sequence INSIDE SceRemotePlay — the process that already has libScePad initialized and libSceAvcap (so the
// PBS fast-call trampoline works there), and that capture already injects into. It answers the one question the in-payload
// attempts could not: does scePadVirtualDeviceAddDevice hand back a real device id when the output buffer lives in the
// target's own address space and we read it back through the kernel (pbs_inject_read_at), instead of a copyout to the
// payload (which returned 0xFFFFFFFF / "uncertain" on PS4)?
//
// Sequence, all inside SceRemotePlay via the fast-call path:
//   begin -> resolve sceVshAvcapInit (trampoline anchor) -> pbs_ps4_layout_trap -> resolve libScePad exports ->
//   scePadVirtualDeviceAddDevice(request, output) -> read device id from target scratch -> a few neutral InsertData ->
//   scePadVirtualDeviceDeleteDevice (cleanup) -> detach.
//
// SAFETY: installs a fatal-signal handler that calls pbs_inject_emergency_detach() so a crash never leaves SceRemotePlay
// ptrace-stopped (which would hang SceShellCore and lock the console, per main_ps4.cpp), and it always DeleteDevices the pad
// it created. Run it with NO active stream: capture also attaches SceRemotePlay, and two PT_ATTACHes collide.
//
// Writes /data/prosperosunshine/pad_call_probe.log. Creates and then removes one virtual pad in SceRemotePlay.
#include "common/process/inject.h"               // pbs_inject_*, pbs_find_pid, pbs_resolve_in
#include "platform/ps4/system/layout.h"          // pbs_ps4_layout_trap
#include <ps4/kernel.h>                           // kernel_get_fw_version
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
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

// A crash while SceRemotePlay is ptrace-stopped freezes the console. Resume it from the signal handler, then die.
static void on_fatal(int sig) {
    pbs_inject_emergency_detach();
    _exit(128 + sig);
}

// The reader pbs_ps4_layout_trap uses to walk libSceAvcap's import padding in the target (control.c's own callback).
static int read_target(void *opaque, uint64_t at, void *out, size_t size) {
    return pbs_inject_read_at((pbs_inject_t *)opaque, (intptr_t)at, out, size);
}

// Scratch offsets, all below the fast-call trampoline's own state area (PBS_PS4_CALL_STATE_OFF = 0x800).
#define REQ_OFF 0x100
#define OUT_OFF 0x200
#define PAD_OFF 0x300

int main(void) {
    log_file = fopen("/data/prosperosunshine/pad_call_probe.log", "w");
    signal(SIGSEGV, on_fatal);
    signal(SIGBUS, on_fatal);
    signal(SIGILL, on_fatal);
    signal(SIGFPE, on_fatal);
    signal(SIGABRT, on_fatal);
    signal(SIGSYS, on_fatal);

    say("pad_call_probe: fw=0x%08x target=SceRemotePlay", kernel_get_fw_version());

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

    // Fast-call trampoline: anchored on libSceAvcap, discovered from live import padding (dynamic-layout build, as on 13.52).
    const intptr_t anchor = pbs_resolve_in(ctx.pid, "libSceAvcap.sprx", "sceVshAvcapInit");
    if (anchor <= 0) { say("sceVshAvcapInit not resolved (%#lx)", (unsigned long)anchor); goto out; }
    ctx.trap = pbs_ps4_layout_trap(read_target, &ctx, anchor);
    say("avcap anchor=%#lx trap=%#lx", (unsigned long)anchor, (unsigned long)ctx.trap);
    if (ctx.trap <= 0) { say("no fast-call trampoline; aborting before any call"); goto out; }

    add = pbs_resolve_in(ctx.pid, "libScePad.sprx", "scePadVirtualDeviceAddDevice");
    insert = pbs_resolve_in(ctx.pid, "libScePad.sprx", "scePadVirtualDeviceInsertData");
    del = pbs_resolve_in(ctx.pid, "libScePad.sprx", "scePadVirtualDeviceDeleteDevice");
    say("resolved add=%#lx insert=%#lx delete=%#lx", (unsigned long)add, (unsigned long)insert, (unsigned long)del);
    if (add <= 0 || insert <= 0 || del <= 0) { say("missing a libScePad export; aborting"); goto out; }

    // AddDevice(request, output): request 0x40 bytes, profile byte at +4 == 1; output primed to 0xFFFFFFFF so an untouched
    // buffer is visible (that was the PS4 in-payload failure). Both buffers live in SceRemotePlay's scratch.
    {
        unsigned char request[0x40];
        unsigned char output[16];
        memset(request, 0, sizeof request);
        request[4] = 1;
        memset(output, 0, sizeof output);
        memset(output, 0xff, 4);
        if (pbs_inject_write_at(&ctx, ctx.scratch + REQ_OFF, request, sizeof request) ||
            pbs_inject_write_at(&ctx, ctx.scratch + OUT_OFF, output, sizeof output)) {
            say("scratch write failed");
            goto out;
        }
    }
    {
        const long rc = pbs_inject_call_fast(&ctx, add,
            (uint64_t[6]){(uint64_t)(ctx.scratch + REQ_OFF), (uint64_t)(ctx.scratch + OUT_OFF), 0, 0, 0, 0});
        if (pbs_inject_read_at(&ctx, ctx.scratch + OUT_OFF, &device, sizeof device)) device = 0xdeadbeef;
        say("AddDevice rc=%#lx (stage=%s errno=%d) device=0x%08x", rc,
            ctx.call_stage ? ctx.call_stage : "?", ctx.call_errno, device);
        if (rc == PBS_CALL_TIMEOUT) { say("AddDevice call did not return (trampoline/timeout)"); goto out; }
        if (device == 0xffffffff || device == 0 || device == 0xdeadbeef) {
            say("no usable device id back from AddDevice <-- still blocked");
            goto out;
        }
    }
    say("AddDevice returned a real device id 0x%08x  <-- copyout wall cleared", device);
    result = 0;

    // Neutral InsertData a few times: buttons 0, sticks centered (0x80), orientation_w = 1.0 at +0x18, 0x80-byte packet.
    {
        unsigned char pad[0x80];
        memset(pad, 0, sizeof pad);
        pad[4] = pad[5] = pad[6] = pad[7] = 0x80;  // lx ly rx ry centered
        const float w = 1.0f;
        memcpy(pad + 0x18, &w, sizeof w);
        int ins_errors = 0;
        for (int i = 0; i < 10; i++) {
            if (pbs_inject_write_at(&ctx, ctx.scratch + PAD_OFF, pad, sizeof pad)) { ins_errors++; continue; }
            const long rc = pbs_inject_call_fast(&ctx, insert,
                (uint64_t[6]){(uint64_t)(int32_t)device, (uint64_t)(ctx.scratch + PAD_OFF), 0, 0, 0, 0});
            if (rc != 0) { say("InsertData[%d] rc=%#lx (stage=%s errno=%d)", i, rc, ctx.call_stage ? ctx.call_stage : "?", ctx.call_errno); ins_errors++; }
            usleep(16000);
        }
        say("InsertData: 10 neutral frames, errors=%d", ins_errors);
    }

out:
    if (device && device != 0xffffffff && device != 0xdeadbeef && del > 0) {
        const long rc = pbs_inject_call_fast(&ctx, del, (uint64_t[6]){(uint64_t)(int32_t)device, 0, 0, 0, 0});
        say("DeleteDevice(0x%08x) rc=%#lx", device, rc);
    }
    pbs_inject_end(&ctx);
    say("detached; done (result=%d)", result);
    if (log_file) fclose(log_file);
    return result;
}
