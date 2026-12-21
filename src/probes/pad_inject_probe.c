// SPDX-License-Identifier: GPL-3.0-only
// Read-only reconnaissance for the PS4 "controller via process injection" plan (docs/re/pad-input.md). It answers two
// questions WITHOUT attaching to or executing any code in another process — it only reads each process's loaded-module
// list through the kernel (kernel_dynlib_handle/dlsym, the same lookups pbs_resolve_in does for capture), so it is safe
// to run at any time and cannot strand a system daemon:
//
//   1. Which system process exposes libScePad's virtual-device exports, i.e. which one could host the injected virtual
//      pad (scePadVirtualDeviceAddDevice / InsertData / DeleteDevice, plus scePadInit / scePadSetProcessPrivilege).
//   2. Which process has libSceAvcap loaded, i.e. where the existing PBS fast-call trampoline
//      (pbs_ps4_firmware_trap, derived from libSceAvcap import padding) already works.
//
// Together these decide the real injection target before any call path is attempted: a process needs libScePad to own the
// pad, and either libSceAvcap (reuse the proven fast-call trampoline) or we accept the slow single-step call path there.
//
// Writes /data/prosperosunshine/pad_inject_probe.log. Presses nothing, creates no device, changes nothing.
#include "common/process/inject.h"  // pbs_find_pid, pbs_resolve_in
#include <ps4/kernel.h>             // kernel_get_fw_version
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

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

// Processes that plausibly own pad handling or host the capture target. Names are matched against kinfo_proc ki_comm.
static const char *const kProcesses[] = {
    "SceShellCore", "SceRemotePlay", "SceShellUI", "SceSysCore", "SceSystemService",
};

// libScePad virtual-device surface. If AddDevice/InsertData/DeleteDevice resolve in a process, that process's libScePad can
// host a virtual pad; scePadInit/SetProcessPrivilege say whether the full in-process sequence (ps5/controller.c) is present.
static const char *const kPadSymbols[] = {
    "scePadInit", "scePadSetProcessPrivilege",
    "scePadVirtualDeviceAddDevice", "scePadVirtualDeviceInsertData", "scePadVirtualDeviceDeleteDevice",
};

int main(void) {
    log_file = fopen("/data/prosperosunshine/pad_inject_probe.log", "w");
    say("pad_inject_probe: fw=0x%08x (read-only module reconnaissance, no ptrace)", kernel_get_fw_version());

    for (unsigned i = 0; i < sizeof kProcesses / sizeof kProcesses[0]; i++) {
        const char *name = kProcesses[i];
        const pid_t pid = pbs_find_pid(name);
        if (pid <= 0) {
            say("%-18s not found", name);
            continue;
        }
        // libSceAvcap presence == the proven fast-call trampoline is available in this process.
        const intptr_t avcap = pbs_resolve_in(pid, "libSceAvcap.sprx", "sceVshAvcapInit");
        say("%-18s pid=%d  libSceAvcap.sceVshAvcapInit=%#lx (%s)", name, (int)pid, (unsigned long)avcap,
            avcap > 0 ? "trampoline available" : "no Avcap trampoline here");
        int pad_exports = 0;
        for (unsigned s = 0; s < sizeof kPadSymbols / sizeof kPadSymbols[0]; s++) {
            const intptr_t addr = pbs_resolve_in(pid, "libScePad.sprx", kPadSymbols[s]);
            say("    libScePad.%-32s = %#lx", kPadSymbols[s], (unsigned long)addr);
            if (addr > 0) pad_exports++;
        }
        say("%-18s libScePad exports present: %d/%u%s", name, pad_exports,
            (unsigned)(sizeof kPadSymbols / sizeof kPadSymbols[0]),
            pad_exports == (int)(sizeof kPadSymbols / sizeof kPadSymbols[0]) ? "  <-- can host the virtual pad" : "");
    }

    say("done");
    if (log_file) fclose(log_file);
    return 0;
}
