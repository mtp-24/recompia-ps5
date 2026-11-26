// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_libkernel.h: the libkernel calls the shim makes that no header it includes declares (the payload SDK has link stubs only).
// Internal to src/os, PS5 only.
#pragma once

#include <cstdint>
#include <ctime>

extern "C" {
int sceKernelUsleep(uint32_t microseconds);   // the calling thread sleeps; 0, or a SCE error code
// The console's local time for `utc`, from its own time zone setting with the zone's history (Queensland's 1991-92 summer time
// comes back as UTC+11): *local, the zone record at `utc` and the zone's summer-time amount. 0, or a SCE error code. libc's
// localtime_r has no zone data on the console and answers UTC. The layout was measured on the console (no SDK header declares
// it): the record is 16 bytes, and an 8-byte struct here let the call overwrite the caller's stack.
struct SceKernelTimesec {
    int64_t last_change;   // the zone's last change at or before `utc` (UTC seconds)
    uint32_t std_east;     // standard offset, seconds east of UTC (36000 for UTC+10)
    uint32_t dst_now;      // summer-time seconds in effect at `utc` (0 outside summer time)
};
static_assert(sizeof(SceKernelTimesec) == 16, "the console writes 16 bytes");
// dst_amount: the zone's summer-time step (3600 in Queensland, whether or not it is in effect); the call writes 4 bytes.
int sceKernelConvertUtcToLocaltime(time_t utc, time_t* local, SceKernelTimesec* zone, int32_t* dst_amount);
}
