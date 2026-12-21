/* SPDX-License-Identifier: GPL-3.0-or-later
 * PS4 controller input. The virtual DualShock 4 is created and driven INSIDE SceRemotePlay through the capture worker
 * (pbs-payload capture/remote.c: pbs_ps4_pad_add/insert/remove), so the daemon keeps running. The in-payload path did not
 * work on PS4 (scePadInit faults in a payload, and the raw /dev/hid INSERT is EIO). This layer only builds the ScePadData
 * packet and hands it to that worker API. The ScePadData layout and the rising timestamp/counter are from ps5-gamepad-bridge
 * (client/gc_types.h, client/gc_main.c, GPL-3.0-or-later). */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create the virtual pad in SceRemotePlay (via the capture worker) and return its device id in *device. 0 on success; -1
 * when no capture session/worker is live yet (nothing to inject into). */
int ps_scepad_add(uint32_t *device);

/* Remove the virtual pad addressed by `device`. Returns the worker call's result. */
int ps_scepad_remove(uint32_t device);

/* Inject one frame into `device`. buttons are PS_PAD_* bits; sticks and triggers are 0..255, 128 centre. `gyro` is angular
 * velocity in rad/s and `accel` acceleration in g (a level pad at rest is gyro {0,0,0}, accel {0,1,0}); orientation is left
 * level. The timestamp and counter are stamped here because the PS4 de-dups an unchanged sample. 0 on success, else the
 * worker call's negative result. */
int ps_scepad_inject(uint32_t device, uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry, uint8_t l2,
                     uint8_t r2, const float gyro[3], const float accel[3]);

#ifdef __cplusplus
}
#endif
