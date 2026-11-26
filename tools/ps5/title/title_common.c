// See title_common.h.
#include "title_common.h"

#include <limits.h>
#include <ps5platform/kernel.h>
#include <ps5platform/klog.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

int sceSystemServiceHideSplashScreen(void);
int sceSystemServiceLoadExec(const char *path, const char *const *argv);
int sceKernelUsleep(uint32_t microseconds);
static uint64_t t_start;
static char line_prefix[64];

uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void sleep_ms(uint32_t ms) { sceKernelUsleep(ms * 1000u); }

void say(const char *format, ...) {
    char line[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    double t = (double)(now_ns() - t_start) / 1e9;
    // Straight to the kernel log, not through stderr: the platform's capture (ps5_klog_capture_stderr) hands stderr to
    // a reader thread through a pipe, so a line still in the pipe is lost when the title crashes (the M0 run of
    // ps5-probe2 lost its RESULT line that way), and a reader thread that busy threads starve shows nothing at all.
    // In pieces of at most 800 characters, as the platform's reader keeps under 900 (klog.c KLOG_LINE).
    size_t len = strlen(line);
    for (size_t at = 0; at == 0 || at < len; at += 800) {
        char record[1024];
        snprintf(record, sizeof record, "%s%8.3f %s%.800s\n", line_prefix, t, at ? "... " : "", line + at);
        sceKernelDebugOutText(0, record);
    }
}

void title_init(const char *name) {
    t_start = now_ns();
    snprintf(line_prefix, sizeof line_prefix, "[%s] ", name);
    int captured = ps5_klog_capture_stderr(line_prefix);   // other code's stderr (RADV's messages)
    say("%s starts (other stderr to klog: %s; no log file: the sandbox has no /data)", TITLE_ID[0] ? TITLE_ID : "title",
        captured == 0 ? "yes" : "no");
    // The shell's splash covers the title's frames until it is dismissed.
    say("splash dismissed: %#x", (unsigned)sceSystemServiceHideSplashScreen());
}

// sceKernelAvailableDirectMemorySize answers with one free area of the range, apparently the largest (Pit Stop,
// runtime/platform/ps5_guest_memory.c dmem_free_scan, from its run fp-base7-20261119). This adds up the areas by asking
// again on each side of every one found, the widest range first; at most DMEM_SCAN_CALLS calls, so the total is a lower
// bound when *cut is set. Adapted from that function (exploitizm/mkw-pit-stop at 5e797ad, MIT).
#define DMEM_SCAN_CALLS 1024
static int64_t dmem_free_scan(int64_t dmem_total, int *areas, int *cut) {
    static struct { int64_t lo, hi; } todo[DMEM_SCAN_CALLS + 2];
    int n = 1, calls = 0;
    int64_t total = 0;
    *areas = 0, *cut = 0;
    todo[0].lo = 0, todo[0].hi = dmem_total;
    while (n) {
        if (calls++ == DMEM_SCAN_CALLS) { *cut = 1; break; }
        int w = 0;
        for (int i = 1; i < n; i++)
            if (todo[i].hi - todo[i].lo > todo[w].hi - todo[w].lo) w = i;
        int64_t lo = todo[w].lo, hi = todo[w].hi, phys = 0;
        todo[w] = todo[--n];
        size_t size = 0;
        if (sceKernelAvailableDirectMemorySize(lo, hi, PS5_KERNEL_DIRECT_ALIGNMENT, &phys, &size) != 0 || !size) continue;
        if (phys < lo || phys + (int64_t)size > hi) continue;   // (not an answer about this range)
        total += (int64_t)size, ++*areas;
        if (n + 2 > DMEM_SCAN_CALLS + 2) { *cut = 1; break; }
        if (phys - lo >= (int64_t)PS5_KERNEL_DIRECT_ALIGNMENT) todo[n].lo = lo, todo[n++].hi = phys;
        if (hi - phys - (int64_t)size >= (int64_t)PS5_KERNEL_DIRECT_ALIGNMENT)
            todo[n].lo = phys + (int64_t)size, todo[n++].hi = hi;
    }
    return total;
}

void mem_census(MemCensus *c) {
    memset(c, 0, sizeof *c);
    c->dmem_total = sceKernelGetDirectMemorySize();
    int64_t start = 0;
    size_t avail = 0;
    c->dmem_rc = sceKernelAvailableDirectMemorySize(0, c->dmem_total > 0 ? c->dmem_total : INT64_MAX,
                                                    PS5_KERNEL_DIRECT_ALIGNMENT, &start, &avail);
    c->dmem_avail = c->dmem_rc ? -1 : (int64_t)avail;
    c->dmem_free = c->dmem_total > 0 ? dmem_free_scan(c->dmem_total, &c->dmem_areas, &c->dmem_scan_cut) : -1;
    sceKernelConfiguredFlexibleMemorySize(&c->flex_configured);
    sceKernelAvailableFlexibleMemorySize(&c->flex_avail);
    c->pt_rc = sceKernelGetPageTableStats(&c->pt_cpu_total, &c->pt_cpu_free, &c->pt_gpu_total, &c->pt_gpu_free);
}

void mem_census_log(const char *step, const MemCensus *c) {
    say("census %s: dmem total=%lld MiB free=%lld MiB in %d areas%s (largest %lld MiB, rc=%#x) flex configured=%zu "
        "MiB avail=%zu MiB pt cpu used=%d/%d gpu used=%d/%d (rc=%#x)",
        step, (long long)(c->dmem_total >> 20), (long long)(c->dmem_free >> 20), c->dmem_areas,
        c->dmem_scan_cut ? " (scan cut short: at least)" : "", (long long)(c->dmem_avail >> 20), (unsigned)c->dmem_rc,
        c->flex_configured >> 20, c->flex_avail >> 20, c->pt_cpu_total - c->pt_cpu_free, c->pt_cpu_total,
        c->pt_gpu_total - c->pt_gpu_free, c->pt_gpu_total, (unsigned)c->pt_rc);
}

void log_system(void) {
    struct ps5_kernel_sw_version v;
    memset(&v, 0, sizeof v);
    v.size = sizeof v;
    int rc = sceKernelGetSystemSwVersion(&v);
    v.text[sizeof v.text - 1] = 0;
    say("system software: %s (%#x, rc=%#x)", v.text, (unsigned)v.version, (unsigned)rc);
    MemCensus c;
    mem_census(&c);
    mem_census_log("start", &c);
}

// How a title ends. The CRT (app_crt.cpp) calls catchReturnFromMain after main returns, then exit(). exit() ends in a
// SIGSYS inside libkernel (PS5_Vulkan docs/HARDWARE_FINDINGS.md, its smoke title), so the template, Pit Stop and these
// titles never get there: they ask the shell to replace the process with the program at a path, "exit"
// (sceSystemServiceLoadExec; Pit Stop's catchReturnFromMain in its bundle's loader-inventory.o does exactly this). The
// kernel log of the M0/M1.5 runs shows what follows: the shell kills the title ("Kill for LoadExec ... => 0", the
// process ends normally), then tries to start "exit" as the next program in its place, which fails (processSpawn
// error 0x80aa001a, errno 22: no such program), and records the application's end as "Exit spawn failed" and
// "CRASH KILL_END". The title's own work is complete by then; the failure is the shell's attempt to start "exit".
//
// The launcher's calls (sceLncUtil*, which a launcher payload uses to close a title) do not bind in a title built this
// way: ps5-native-tool tags every symbol of the libSceSystemService stub with library libSceSystemService, the console
// most likely exports these under another library of that module, and the loader leaves the import at 0 (unconfirmed:
// nothing on disk names it). The ps5-probe2 M0 run tried to close itself that way and crashed on the first of them,
// sceLncUtilGetAppIdOfRunningBigApp (SIGSEGV at rip 0, called from catchReturnFromMain). So LoadExec("exit") stays; the
// game must flush its saves before calling it.
void catchReturnFromMain(int status) {
    say("exit status %d", status);
    say("exit: asking the shell to close the title (sceSystemServiceLoadExec \"exit\")");
    fflush(NULL);
    (void)sceSystemServiceLoadExec("exit", NULL);
    for (;;) sceKernelUsleep(100000);
}
