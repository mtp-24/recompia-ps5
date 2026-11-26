// Shared helpers for the PS5 test titles (M0 smoke, M1.5 memory probe, M1.5b lazy-backing probe): logging to the kernel
// log, time, the console's memory counters, and the title's exit.
//
// The exit and the klog setup follow PS5_VulkanTemplate ps5/src/platform.c at 91179df (MIT, Mihawk), as Pit Stop's
// title uses it (exploitizm/mkw-pit-stop, MIT); see tools/ps5/licenses/.
//
// Logs go to the kernel log only. An application's sandbox does not see /data (the M0/M1.5 console run: mkdir
// /data/recompia-ps5 gave ENOENT). The title's own /download0 is writable and docs/ps5/DESIGN.md section 3 allows it
// (the M3 path probe; /temp0 does not exist in the sandbox), but these test titles need no file: the kernel log is
// enough and leaves nothing behind.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The title ID (build_titles.py passes it), for the log.
#ifndef TITLE_ID
#define TITLE_ID ""
#endif

// Starts klog capture of stderr (for other code's messages) with a "[name] " prefix and dismisses the splash.
void title_init(const char *name);
// One line straight to the kernel log (sceKernelDebugOutText), with the same prefix: synchronous, so no line is lost to a
// crash or a starved reader thread.
void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
uint64_t now_ns(void);
void sleep_ms(uint32_t ms);

typedef struct {
    int64_t dmem_total;      // sceKernelGetDirectMemorySize
    int64_t dmem_avail;      // sceKernelAvailableDirectMemorySize over the whole range: ONE free area, the largest
    int dmem_rc;
    int64_t dmem_free;       // every free area added up (dmem_free_scan); the figure the limits and results use
    int dmem_areas, dmem_scan_cut;   // areas found; 1 when the scan hit its call limit (dmem_free is then a lower bound)
    size_t flex_configured;  // sceKernelConfiguredFlexibleMemorySize
    size_t flex_avail;       // sceKernelAvailableFlexibleMemorySize
    int pt_cpu_total, pt_cpu_free, pt_gpu_total, pt_gpu_free;   // sceKernelGetPageTableStats
    int pt_rc;
} MemCensus;

void mem_census(MemCensus *c);
void mem_census_log(const char *step, const MemCensus *c);
void log_system(void);   // firmware version and the census, once at start

int sceKernelGetPageTableStats(int *cpu_total, int *cpu_free, int *gpu_total, int *gpu_free);

#define MIB(x) ((uint64_t)(x) << 20)
#define GIB(x) ((uint64_t)(x) << 30)
