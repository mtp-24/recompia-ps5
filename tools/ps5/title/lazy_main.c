// M1.5b (docs/ps5/GATES.md, condition 3): can Recompia back guest memory lazily on the console, and what does a write
// watch cost there? Five measurements on one reserved range, then frames with a real draw:
//
//   1. lazy backing: a 2 GiB reservation at 0x1000000000 left unbacked; each first touch faults, and the fault handler
//      allocates and maps one 64 KiB direct-memory unit there and returns, so the access retries and succeeds.
//      - sequential: every unit of the first 1 GiB, one after another (16,384 faults), timed one by one: the whole
//        fault (delivery, the handler's allocate and map, return, the retried store) and the handler's own part;
//      - sparse: one unit in every 2 MiB of the second 1 GiB (512 faults, loads and stores alternately, so a read
//        first touch is seen too), for the page-table units a touched 2 MiB costs when little of it is backed (the
//        sequential part gives the cost when all of it is);
//   2. a write fault on a backed page: mprotect read-only, write, the handler makes it writable again, return. 4,096
//      pages; the whole fault, the handler's mprotect, and the arming call are timed separately;
//   3. the kernel writing into (and reading from) an unbacked page: read() from a pipe and from a file in /app0,
//      write() to a pipe, and three getter calls, each into a never-touched unit; and read() into a backed page armed
//      read-only. Whether each returns an error (EFAULT) or faults in user space (the handler then backs the page) is
//      what the runtime needs to know: an error means pages must be backed before a system call writes them;
//   4. 600 frames, each with M1's measured write-watch work: 2 protection calls and 1 write fault (arm a page
//      read-only, write it, the handler releases it), timed per frame. The frames draw a triangle with a vertex and a
//      fragment shader (vk_base.c), so a draw runs alongside; M0 is the draw's test, so here it is reported
//      (pipeline=) but not required;
//   5. last, 16 KiB mprotect calls with 0, 8 and 32 other threads busy touching their own memory, for the cost of the
//      TLB shootdowns the other cores take. Bounded in time (see threads_mprotect).
// Everything goes to the kernel log, line by line as it happens (say() writes to klog directly). "M15B SUMMARY" and
// "M15B SUMMARY2" are printed once measurements 1-3 are done, "M15B SUMMARY3" after the frames, and "M15B SUMMARY4" and
// "M15B RESULT: PASS|FAIL reason=..." at the end.
//
// Console safety (docs/ps5/DESIGN.md section 3, rules 1 and 6):
//   - the probe's direct memory stays within 80% of the free direct memory at its start (every free area added up),
//     and every step stops before the free amount would drop below 20% of that or the CPU or GPU page-table units in
//     use would pass 80% of the pool (step_fits, before each step); the fault handler itself refuses to back more units
//     than the current step allowed, and then returns to the probe (siglongjmp) instead of mapping;
//   - the handler maps only inside the probe's own reservation; a fault anywhere else gets the default action (the
//     title ends with a crash report), and a fault in the reservation it does not expect stops the step (siglongjmp);
//   - no GPU work touches the reservation; the frames' only GPU work is the triangle and the clear, under the 2 s
//     frame fence (vk_base.c);
//   - busy threads touch only their own heap buffers; they are stopped and joined before the next step;
//   - at the end: the handlers are restored, the reservation is unmapped, and only then the physical units are
//     released;
//   - writes no file: the pipe lives in memory, and /app0 is only read.
//
// The fault-driven backing follows Pit Stop's runtime/platform/ps5_guest_memory.c (fault_handler, back_unit_locked,
// install_signal_handlers: a reserved range backed in 64 KiB units from SIGSEGV/SIGBUS, SA_SIGINFO | SA_ONSTACK |
// SA_NODEFER on an alternate stack, the write bit from mc_err) at exploitizm/mkw-pit-stop 5e797ad (MIT; see
// tools/ps5/licenses/). Pit Stop's docs/ps5/ps5.md says the kernel answers EFAULT for an unbacked unit (a save write);
// measurement 3 checks that for both directions and for getters.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <ps5platform/kernel.h>
#ifdef __PROSPERO__
#include <ucontext.h>
#endif

#include "title_common.h"
#include "vk_base.h"

#define UNIT ((uint64_t)PS5_KERNEL_DIRECT_ALIGNMENT)   // 64 KiB direct-memory unit
#define PAGE ((uint64_t)PS5_KERNEL_PAGE_SIZE)          // 16 KiB protection page
#define GRANULE MIB(2)
// The host model (host_model.c, tools/ps5/test_probe_host.py) moves and scales these down; the console build uses them.
#ifndef LAZY_BASE
#define LAZY_BASE 0x1000000000ull                      // Recompia's relocated guest base, as M1.5's section
#endif
#ifndef LAZY_SIZE
#define LAZY_SIZE GIB(2)
#endif
#ifndef SEQ_SIZE
#define SEQ_SIZE GIB(1)                                // measurement 1, sequential: [0, SEQ_SIZE)
#endif                                                 // sparse: one unit per 2 MiB of [SEQ_SIZE, LAZY_SIZE)
#ifndef APP_FILE
#define APP_FILE "/app0/sce_sys/param.json"            // a file the title can read (its own package)
#endif
#define SEQ_STEP_UNITS 1024u                           // 64 MiB per step
#ifndef LAZY_TEST_SHORT_ALLOWANCE
#define LAZY_TEST_SHORT_ALLOWANCE 0                    // host test only: the first step allows this many units fewer, so
#endif                                                 // the handler's refusal and its return to the probe are exercised
#define CAP_PERCENT 80
#define WATCH_ITERS 4096u
#define THREAD_CALLS 2048u
#define CHURN_FRAMES 600u
#define COPY_TARGETS 6
#define MAGIC 0x5245434f4d504941ull                    // "RECOMPIA"

static const int cpu_rw = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;

// ---- the fault handler's state (main thread only: no other thread touches the reservation)

enum { F_NONE, F_LIMIT, F_ALLOC, F_MAP, F_UNPROTECT, F_UNEXPECTED };
static const char *const fail_names[] = {"none", "the step's unit limit", "sceKernelAllocateDirectMemory",
                                         "sceKernelMapDirectMemory", "sceKernelMprotect (release)",
                                         "an unexpected fault in the reservation"};

typedef struct {
    int sig, code;
    uint64_t addr;
    long err;   // the page-fault error code (bit 1: write), -1 where the platform does not give it
} FaultInfo;

static struct {
    int64_t *phys;                 // physical offset of reservation unit i, -1 when not backed
    volatile uint64_t backed;      // units backed by the handler and still mapped
    volatile uint64_t max_units;   // the handler backs no unit past this count (the current step's allowance)
    volatile uint64_t armed;       // the one page the write-watch test armed read-only, 0 when none
    volatile uint64_t h_ticks;     // TSC ticks of the last fault's own work (allocate and map, or the mprotect)
    volatile uint64_t lazy_faults, watch_faults, write_faults, read_faults;
    volatile int fail, fail_rc;
    volatile int jump_ok;          // a sigsetjmp point is live
    sigjmp_buf jb;
    FaultInfo first_lazy, first_watch;
    volatile int seen_lazy, seen_watch;
} L;

static struct sigaction old_segv, old_bus;
static bool handler_installed;   // remove_handler restores only what install_handler replaced
static bool handler_was_installed;   // it was, at some point (the early summary lines were then printed)
static pthread_t main_thread;    // the only thread that touches the reservation

static void handler_fail(int why, int rc) {
    L.fail = why, L.fail_rc = rc;
    if (L.jump_ok) {
        L.jump_ok = 0;
        siglongjmp(L.jb, 1);
    }
}

static void on_fault(int sig, siginfo_t *si, void *ucv) {
    uint64_t t0 = sceKernelReadTsc();
    uint64_t addr = (uint64_t)(uintptr_t)si->si_addr;
    long err = -1;
#ifdef __PROSPERO__
    err = (long)((ucontext_t *)ucv)->uc_mcontext.mc_err;
#else
    (void)ucv;
#endif
    FaultInfo fi = {sig, si->si_code, addr, err};
    if (addr < LAZY_BASE || addr >= LAZY_BASE + LAZY_SIZE || !pthread_equal(pthread_self(), main_thread)) {
        // Not ours (another address, or another thread: its fault must not jump to the main thread's sigsetjmp): the
        // handlers there were before us (install_handler logs them) take the retried access.
        sigaction(SIGSEGV, &old_segv, NULL);
        sigaction(SIGBUS, &old_bus, NULL);
        return;
    }
    uint64_t u = (addr - LAZY_BASE) / UNIT;
    if (L.phys[u] < 0) {   // a first touch: back the unit
        if (!L.seen_lazy) L.first_lazy = fi, L.seen_lazy = 1;
        if (L.backed >= L.max_units) {
            handler_fail(F_LIMIT, 0);
            goto unexpected;
        }
        int64_t phys = -1;
        int rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), UNIT, UNIT,
                                               PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
        if (rc) {
            handler_fail(F_ALLOC, rc);
            goto unexpected;
        }
        void *at = (void *)(uintptr_t)(LAZY_BASE + u * UNIT), *want = at;
        rc = sceKernelMapDirectMemory(&at, UNIT, cpu_rw, PS5_KERNEL_MAP_FIXED, phys, UNIT);
        if (rc || at != want) {
            if (!rc) sceKernelMunmap(at, UNIT);
            sceKernelReleaseDirectMemory(phys, UNIT);
            handler_fail(F_MAP, rc);
            goto unexpected;
        }
        L.phys[u] = phys;
        L.backed++;
        L.lazy_faults++;
        if (err >= 0) {
            if (err & 2) L.write_faults++;
            else L.read_faults++;
        }
        L.h_ticks = sceKernelReadTsc() - t0;
        return;
    }
    uint64_t page = addr & ~(PAGE - 1);
    if (L.armed && page == L.armed) {   // the write-watch test's page: writable again
        if (!L.seen_watch) L.first_watch = fi, L.seen_watch = 1;
        int rc = sceKernelMprotect((void *)(uintptr_t)page, PAGE, cpu_rw);
        if (rc) {
            handler_fail(F_UNPROTECT, rc);
            goto unexpected;
        }
        L.armed = 0;
        L.watch_faults++;
        L.h_ticks = sceKernelReadTsc() - t0;
        return;
    }
    handler_fail(F_UNEXPECTED, 0);
unexpected:
    // No step to go back to: the handlers there were before us take the retried access.
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
}

static bool install_handler(void) {
    stack_t ss = {.ss_sp = malloc(65536), .ss_size = 65536};
    if (!ss.ss_sp || sigaltstack(&ss, NULL)) {
        say("fault handler: no alternate stack");
        return false;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    main_thread = pthread_self();   // before the handler can run
    if (sigaction(SIGSEGV, &sa, &old_segv)) {
        say("fault handler: sigaction failed: %s", strerror(errno));
        return false;
    }
    if (sigaction(SIGBUS, &sa, &old_bus)) {
        say("fault handler: sigaction failed: %s", strerror(errno));
        sigaction(SIGSEGV, &old_segv, NULL);
        return false;
    }
    handler_installed = true;
    handler_was_installed = true;
    say("fault handler installed; the ones before it: SIGSEGV %s, SIGBUS %s",
        old_segv.sa_handler == SIG_DFL ? "default" : old_segv.sa_handler == SIG_IGN ? "ignored" : "a handler",
        old_bus.sa_handler == SIG_DFL ? "default" : old_bus.sa_handler == SIG_IGN ? "ignored" : "a handler");
    return true;
}

static void remove_handler(void) {
    if (!handler_installed) return;
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
    handler_installed = false;
}

// ---- limits and measurements

typedef struct {
    int64_t free_start, dmem_cap, dmem_floor;
    int pt_cpu_total, pt_gpu_total, pt_cpu_limit, pt_gpu_limit, pt_cpu_used_peak, pt_gpu_used_peak;
    int limit_refusals;
    bool reserved;
    // 1. lazy backing
    uint64_t seq_planned, seq_done, sparse_planned, sparse_done;
    bool seq_ok, sparse_ok;
    double seq_med_us, seq_p99_us, seq_max_us, seq_handler_med_us, seq_delivery_med_us, seq_delivery_p99_us;
    double seq_first_med_us, seq_last_med_us, sparse_med_us;
    double seq_cpu_units_per_2mib, sparse_cpu_units_per_2mib, sparse_gpu_units_per_2mib;
    // 2. write faults
    uint32_t watch_done, watch_missed;
    bool watch_ok;
    double watch_med_us, watch_p99_us, watch_handler_med_us, watch_delivery_med_us, watch_delivery_p99_us,
        watch_arm_med_us;
    // 3. kernel copies
    char copy_line[512];
    bool copy_ok;
    // 4. threads
    double thr_med_us[3], thr_p99_us[3];
    int thr_created[3];
    uint32_t thr_calls[3];
    bool thr_capped[3], thr_expired[3];
    uint64_t thr_sleeps[3];
    uint64_t thr_iters[3];
    bool thr_ok;
    int64_t thread_stacks_mib;
    // 5. frames
    uint32_t frames, churn_frames_done;
    bool churn_ok;
    double churn_mean_us, churn_p99_us, churn_max_us, fps, worst_ms;
    // cleanup
    bool cleanup_ok;
} Run;

static uint64_t tsc_freq;
static double tsc_us(uint64_t ticks) { return (double)ticks * 1e6 / (double)tsc_freq; }

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

// Sorts ticks[0..n) and logs min, median, p90, p99, max, mean in microseconds.
static void stats(const char *what, uint32_t *ticks, size_t n, double *med, double *p99, double *max) {
    if (!n) return;
    qsort(ticks, n, sizeof *ticks, cmp_u32);
    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += ticks[i];
    double m = tsc_us(ticks[n / 2]), q = tsc_us(ticks[n * 99 / 100]), x = tsc_us(ticks[n - 1]);
    say("%s: %zu, min %.1f us, median %.1f us, p90 %.1f us, p99 %.1f us, max %.1f us, mean %.1f us", what, n,
        tsc_us(ticks[0]), m, tsc_us(ticks[n * 9 / 10]), q, x, tsc_us((uint64_t)sum) / n);
    if (med) *med = m;
    if (p99) *p99 = q;
    if (max) *max = x;
}

static void census(Run *R, MemCensus *c, const char *step) {
    mem_census(c);
    if (step) mem_census_log(step, c);
    int cpu = c->pt_cpu_total - c->pt_cpu_free, gpu = c->pt_gpu_total - c->pt_gpu_free;
    if (cpu > R->pt_cpu_used_peak) R->pt_cpu_used_peak = cpu;
    if (gpu > R->pt_gpu_used_peak) R->pt_gpu_used_peak = gpu;
}

static int pt_cpu(const MemCensus *c) { return c->pt_cpu_total - c->pt_cpu_free; }
static int pt_gpu(const MemCensus *c) { return c->pt_gpu_total - c->pt_gpu_free; }

// Whether a step that allocates dmem_bytes more direct memory and may use cpu_units/gpu_units more page-table units
// keeps every limit (as M1.5's probe_main.c). Logs the reason when it does not.
static bool step_fits(Run *R, const char *what, uint64_t dmem_bytes, int cpu_units, int gpu_units) {
    MemCensus c;
    census(R, &c, NULL);
    int64_t held = (int64_t)(L.backed * UNIT);
    const char *why = NULL;
    if (c.dmem_rc || c.pt_rc || c.dmem_free < 0) why = "a census call failed";
    else if (held + (int64_t)dmem_bytes > R->dmem_cap) why = "the probe's direct memory would pass 80% of the start's";
    else if (c.dmem_free - (int64_t)dmem_bytes < R->dmem_floor) why = "free direct memory would drop below 20%";
    else if (pt_cpu(&c) + cpu_units > R->pt_cpu_limit) why = "CPU page-table units would pass 80%";
    else if (pt_gpu(&c) + gpu_units > R->pt_gpu_limit) why = "GPU page-table units would pass 80%";
    if (why)
        say("%s: stopping before the next step (%llu MiB, ~%d CPU / ~%d GPU units): %s", what,
            (unsigned long long)(dmem_bytes >> 20), cpu_units, gpu_units, why);
    return !why;
}

static bool reserve_exact(void) {
    void *at = (void *)(uintptr_t)LAZY_BASE;
    int rc = sceKernelReserveVirtualRange(&at, LAZY_SIZE, 0, UNIT);
    say("reserve: requested=%#llx size=%llu MiB returned=%p rc=%#x", (unsigned long long)LAZY_BASE,
        (unsigned long long)(LAZY_SIZE >> 20), at, (unsigned)rc);
    if (rc) return false;
    if (at != (void *)(uintptr_t)LAZY_BASE) {
        say("reserve: relocated, released (rc=%#x)", (unsigned)sceKernelMunmap(at, LAZY_SIZE));
        return false;
    }
    return true;
}

static uint64_t unit_addr(uint64_t u) { return LAZY_BASE + u * UNIT; }

// ---- 1. lazy backing

static volatile uint64_t touched;   // faults the current loop has completed (read after a siglongjmp)
static uint64_t seq_pages;          // 16 KiB pages the sequential part backed: the pages tests 2, 4 and 5 use

static void lazy_sequential(Run *R) {
    const uint64_t want = SEQ_SIZE / UNIT;
    R->seq_planned = want;
    uint32_t *tot = malloc(want * sizeof *tot), *hnd = malloc(want * sizeof *hnd);
    if (!tot || !hnd) {
        say("lazy sequential: no timing buffers");
        free(tot), free(hnd);
        return;
    }
    MemCensus c0, c1, a, b;
    census(R, &c0, "lazy: before the sequential faults");
    double cpu_per_unit = 1.0, gpu_per_unit = 1.0;   // worst case until measured: a unit per 64 KiB
    bool stopped = false;
    touched = 0;
    for (uint64_t first = 0; first < want && !stopped;) {
        uint64_t n = want - first < SEQ_STEP_UNITS ? want - first : SEQ_STEP_UNITS;
        if (!step_fits(R, "lazy sequential", n * UNIT, (int)(n * cpu_per_unit * 1.5) + 16,
                       (int)(n * gpu_per_unit * 1.5) + 16)) {
            R->limit_refusals++;
            break;
        }
        census(R, &a, NULL);
        L.max_units = L.backed + n - (first == 0 ? LAZY_TEST_SHORT_ALLOWANCE : 0);
        if (sigsetjmp(L.jb, 1)) {
            say("lazy sequential: the handler stopped at unit %llu: %s (rc=%#x)", (unsigned long long)touched,
                fail_names[L.fail], (unsigned)L.fail_rc);
            stopped = true;
            break;
        }
        L.jump_ok = 1;
        for (uint64_t i = first; i < first + n; i++) {
            volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)unit_addr(i);
            uint64_t t0 = sceKernelReadTsc();
            *q = MAGIC ^ unit_addr(i);   // faults: the handler backs the unit, the store retries
            uint64_t t1 = sceKernelReadTsc();
            tot[i] = (uint32_t)(t1 - t0);
            hnd[i] = (uint32_t)L.h_ticks;
            touched = i + 1;
        }
        L.jump_ok = 0;
        census(R, &b, NULL);
        int d = pt_cpu(&b) - pt_cpu(&a), dg = pt_gpu(&b) - pt_gpu(&a);
        cpu_per_unit = d > 0 ? (double)d / n : 0;
        gpu_per_unit = dg > 0 ? (double)dg / n : 0;
        if (cpu_per_unit < 1.0 / 32.0) cpu_per_unit = 1.0 / 32.0;
        if (gpu_per_unit < 1.0 / 32.0) gpu_per_unit = 1.0 / 32.0;
        first += n;
        if (first % (SEQ_STEP_UNITS * 4) == 0 || first == want)
            say("lazy sequential: %llu MiB backed by faults; dmem free %lld MiB; pt cpu %d gpu %d",
                (unsigned long long)(first * UNIT >> 20), (long long)(b.dmem_free >> 20), pt_cpu(&b), pt_gpu(&b));
    }
    L.jump_ok = 0;
    L.max_units = L.backed;   // no allowance left over for later phases
    R->seq_done = touched;
    census(R, &c1, "lazy: after the sequential faults");
    uint64_t bad = 0;
    for (uint64_t i = 0; i < R->seq_done; i++)
        if (*(volatile uint64_t *)(uintptr_t)unit_addr(i) != (MAGIC ^ unit_addr(i))) bad++;
    say("lazy sequential: %llu of %llu units backed by faults (%llu lazy faults: %llu write, %llu read by the error "
        "code); marks read back: %llu mismatches", (unsigned long long)R->seq_done, (unsigned long long)want,
        (unsigned long long)L.lazy_faults, (unsigned long long)L.write_faults, (unsigned long long)L.read_faults,
        (unsigned long long)bad);
    uint64_t n = R->seq_done;
    if (n >= 2048) {
        uint32_t *tmp = malloc(1024 * sizeof *tmp);
        if (tmp) {
            memcpy(tmp, tot, 1024 * sizeof *tmp);
            stats("lazy fault, first 1,024", tmp, 1024, &R->seq_first_med_us, NULL, NULL);
            memcpy(tmp, tot + n - 1024, 1024 * sizeof *tmp);
            stats("lazy fault, last 1,024", tmp, 1024, &R->seq_last_med_us, NULL, NULL);
            free(tmp);
        }
    }
    if (n) {
        uint32_t *dl = malloc(n * sizeof *dl);
        if (dl)
            for (uint64_t i = 0; i < n; i++) dl[i] = tot[i] > hnd[i] ? tot[i] - hnd[i] : 0;
        stats("lazy fault, whole (delivery + allocate + map + return + store)", tot, n, &R->seq_med_us, &R->seq_p99_us,
              &R->seq_max_us);
        stats("lazy fault, the handler's allocate + map", hnd, n, &R->seq_handler_med_us, NULL, NULL);
        if (dl) stats("lazy fault, delivery + return (whole minus handler)", dl, n, &R->seq_delivery_med_us,
                      &R->seq_delivery_p99_us, NULL);
        free(dl);
        double mib2 = (double)(n * UNIT) / (double)GRANULE;
        R->seq_cpu_units_per_2mib = (pt_cpu(&c1) - pt_cpu(&c0)) / mib2;
        say("lazy sequential: %d CPU and %d GPU page-table units for %.0f touched 2 MiB (%.3f CPU units each)",
            pt_cpu(&c1) - pt_cpu(&c0), pt_gpu(&c1) - pt_gpu(&c0), mib2, R->seq_cpu_units_per_2mib);
    }
    R->seq_ok = R->seq_done == want && !bad && L.lazy_faults == want;
    seq_pages = R->seq_done * UNIT / PAGE;
    free(tot), free(hnd);
}

static void lazy_sparse(Run *R) {
    const uint64_t granules = (LAZY_SIZE - SEQ_SIZE) / GRANULE;   // unit 0 of each; the last also holds the copy targets
    R->sparse_planned = granules;
    uint32_t *tot = malloc(granules * sizeof *tot);
    if (!tot) return;
    if (!step_fits(R, "lazy sparse", granules * UNIT, (int)granules * 4 + 16, (int)granules * 4 + 16)) {
        R->limit_refusals++;
        free(tot);
        return;
    }
    MemCensus c0, c1;
    census(R, &c0, "lazy: before the sparse faults");
    uint64_t faults0 = L.lazy_faults;
    L.max_units = L.backed + granules;
    touched = 0;
    if (sigsetjmp(L.jb, 1)) {
        say("lazy sparse: the handler stopped at granule %llu: %s (rc=%#x)", (unsigned long long)touched,
            fail_names[L.fail], (unsigned)L.fail_rc);
    } else {
        L.jump_ok = 1;
        for (uint64_t g = 0; g < granules; g++) {
            volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)(LAZY_BASE + SEQ_SIZE + g * GRANULE);
            uint64_t t0 = sceKernelReadTsc();
            if (g & 1) (void)*q;   // a first touch by a load: the read fault Recompia's guest code also takes
            else *q = MAGIC ^ (uint64_t)(uintptr_t)q;
            tot[g] = (uint32_t)(sceKernelReadTsc() - t0);
            touched = g + 1;
        }
    }
    L.jump_ok = 0;
    L.max_units = L.backed;
    R->sparse_done = touched;
    census(R, &c1, "lazy: after the sparse faults");
    if (R->sparse_done) {
        stats("lazy fault, sparse (one unit per 2 MiB)", tot, R->sparse_done, &R->sparse_med_us, NULL, NULL);
        R->sparse_cpu_units_per_2mib = (double)(pt_cpu(&c1) - pt_cpu(&c0)) / R->sparse_done;
        R->sparse_gpu_units_per_2mib = (double)(pt_gpu(&c1) - pt_gpu(&c0)) / R->sparse_done;
        say("lazy sparse: %d CPU and %d GPU page-table units for %llu touched 2 MiB (%.3f CPU units each)",
            pt_cpu(&c1) - pt_cpu(&c0), pt_gpu(&c1) - pt_gpu(&c0), (unsigned long long)R->sparse_done,
            R->sparse_cpu_units_per_2mib);
    }
    R->sparse_ok = R->sparse_done == granules && L.lazy_faults - faults0 == granules;
    free(tot);
}

// ---- 2. write faults on backed pages

static uint64_t seq_page(uint64_t k) {   // the k-th of the sequentially backed pages, spread by a prime stride
    return LAZY_BASE + (k * 7919u % seq_pages) * PAGE;
}

static void write_faults(Run *R) {
    if (seq_pages < WATCH_ITERS) {
        say("write faults: skipped, only %llu pages backed", (unsigned long long)seq_pages);
        return;
    }
    uint32_t *tot = malloc(WATCH_ITERS * sizeof *tot), *hnd = malloc(WATCH_ITERS * sizeof *hnd),
             *arm = malloc(WATCH_ITERS * sizeof *arm), *dl = malloc(WATCH_ITERS * sizeof *dl);
    if (!tot || !hnd || !arm || !dl) {
        free(tot), free(hnd), free(arm), free(dl);
        return;
    }
    uint64_t faults0 = L.watch_faults;
    L.seen_watch = 0;   // the summary's first watch fault is this measurement's, not a copy test's
    touched = 0;
    if (sigsetjmp(L.jb, 1)) {
        say("write faults: the handler stopped at %llu: %s (rc=%#x)", (unsigned long long)touched, fail_names[L.fail],
            (unsigned)L.fail_rc);
    } else {
        L.jump_ok = 1;
        for (uint32_t i = 0; i < WATCH_ITERS; i++) {
            uint64_t pg = seq_page(i);
            uint64_t a = sceKernelReadTsc();
            int rc = sceKernelMprotect((void *)(uintptr_t)pg, PAGE, PS5_KERNEL_PROT_CPU_READ);
            uint64_t b = sceKernelReadTsc();
            if (rc) {
                say("write faults: arming %#llx failed rc=%#x", (unsigned long long)pg, (unsigned)rc);
                break;
            }
            L.armed = pg;
            uint64_t c = sceKernelReadTsc();
            ((volatile uint64_t *)(uintptr_t)pg)[1] = i;   // faults: the handler makes the page writable again
            uint64_t d = sceKernelReadTsc();
            if (L.armed) {   // the write went through without a fault
                R->watch_missed++;
                L.armed = 0;
                sceKernelMprotect((void *)(uintptr_t)pg, PAGE, cpu_rw);
            }
            arm[i] = (uint32_t)(b - a), tot[i] = (uint32_t)(d - c), hnd[i] = (uint32_t)L.h_ticks;
            dl[i] = tot[i] > hnd[i] ? tot[i] - hnd[i] : 0;
            touched = i + 1;
        }
    }
    L.jump_ok = 0;
    if (L.armed) {   // stopped with a page still armed: writable again
        sceKernelMprotect((void *)(uintptr_t)L.armed, PAGE, cpu_rw);
        L.armed = 0;
    }
    R->watch_done = (uint32_t)touched;
    uint32_t n = R->watch_done;
    say("write faults: %u of %u pages armed and written, %llu faults taken, %u writes did not fault", n, WATCH_ITERS,
        (unsigned long long)(L.watch_faults - faults0), R->watch_missed);
    if (n) {
        stats("write fault, whole (delivery + mprotect read-write + return + store)", tot, n, &R->watch_med_us,
              &R->watch_p99_us, NULL);
        stats("write fault, the handler's mprotect", hnd, n, &R->watch_handler_med_us, NULL, NULL);
        stats("write fault, delivery + return (whole minus handler)", dl, n, &R->watch_delivery_med_us,
              &R->watch_delivery_p99_us, NULL);
        stats("write watch, arming mprotect read-only", arm, n, &R->watch_arm_med_us, NULL, NULL);
    }
    R->watch_ok = n == WATCH_ITERS && !R->watch_missed && L.watch_faults - faults0 == WATCH_ITERS;
    free(tot), free(hnd), free(arm), free(dl);
}

// ---- 3. the kernel and unbacked (or read-only) pages

typedef struct {
    const char *name;
    bool ran;
    long rc;
    int err;
    uint64_t faults;   // lazy faults during the call: user-space code touched the page, and the handler backed it
    bool backed;       // the target unit is backed afterwards
} CopyResult;

static const char *copy_verdict(const CopyResult *c) {
    if (!c->ran) return "not-run";
    if (c->faults) return "faulted-in";   // user space touched it; the handler backed it (or, test e, unprotected it)
    if (c->rc < 0 && c->err == EFAULT) return "EFAULT";
    if (c->rc < 0) return "error";
    if (c->rc == 0x8002000el) return "EFAULT";   // SCE_KERNEL_ERROR_EFAULT
    if ((unsigned long)c->rc >= 0x80000000ul && (unsigned long)c->rc <= 0xfffffffful) return "sce-error";
    return c->backed ? "ok-backed" : "ok";
}

static void copy_done(CopyResult *c, uint64_t unit, uint64_t faults0, long rc, int err) {
    c->ran = true;
    c->rc = rc, c->err = err;
    c->faults = L.lazy_faults + L.watch_faults - faults0;
    c->backed = unit != UINT64_MAX && L.phys[unit] >= 0;
    say("kernel copy: %s: rc=%ld (%#lx) errno=%d (%s), faults during the call %llu, target backed after: %s -> %s",
        c->name, rc, (unsigned long)rc, err, err ? strerror(err) : "-", (unsigned long long)c->faults,
        unit == UINT64_MAX ? "n/a" : c->backed ? "yes" : "no", copy_verdict(c));
}

static void kernel_copies(Run *R) {
    // Targets: units 1.. of the last 2 MiB granule, never touched (the sparse part touched its unit 0 only).
    const uint64_t first_target = (LAZY_SIZE - GRANULE) / UNIT + 1;
    static CopyResult res[COPY_TARGETS + 1];   // static: written between sigsetjmp and a possible siglongjmp
    memset(res, 0, sizeof res);
    for (int k = 0; k < COPY_TARGETS; k++)
        if (L.phys[first_target + k] >= 0) {
            say("kernel copy: target unit %llu is already backed; skipped", (unsigned long long)(first_target + k));
            return;
        }
    if (!step_fits(R, "kernel copy", COPY_TARGETS * UNIT, 16, 16)) {
        R->limit_refusals++;
        return;
    }
    L.max_units = L.backed + COPY_TARGETS;   // a call that faults in user space may back its own target, no more
    int fds[2] = {-1, -1};
    if (pipe(fds)) {
        say("kernel copy: pipe failed: %s; the pipe tests are skipped", strerror(errno));
    } else {
        fcntl(fds[0], F_SETFL, O_NONBLOCK);
        fcntl(fds[1], F_SETFL, O_NONBLOCK);
    }
    static uint8_t fill[4096], drain[8192];
    memset(fill, 0x3C, sizeof fill);
    static volatile int done;
    static volatile uint64_t ro_page;   // test e's page while it is read-only (read after a possible siglongjmp)
    done = 0, ro_page = 0;
    if (sigsetjmp(L.jb, 1)) {
        say("kernel copy: the handler stopped after %d tests: %s (rc=%#x)", done, fail_names[L.fail],
            (unsigned)L.fail_rc);
    } else {
        L.jump_ok = 1;
        uint64_t u, f0;
        void *t;
        long rc;
        // a. read() from a pipe into an unbacked page: the kernel copies out
        u = first_target + 0, t = (void *)(uintptr_t)unit_addr(u), res[0].name = "read(pipe) into an unbacked page";
        if (fds[0] >= 0 && write(fds[1], fill, sizeof fill) == (ssize_t)sizeof fill) {
            f0 = L.lazy_faults + L.watch_faults, errno = 0;
            rc = read(fds[0], t, sizeof fill);
            copy_done(&res[0], u, f0, rc, rc < 0 ? errno : 0);
            while (read(fds[0], drain, sizeof drain) > 0) {}
        }
        done++;
        // b. write() to a pipe from an unbacked page: the kernel copies in
        u = first_target + 1, t = (void *)(uintptr_t)unit_addr(u), res[1].name = "write(pipe) from an unbacked page";
        if (fds[1] >= 0) {
            f0 = L.lazy_faults + L.watch_faults, errno = 0;
            rc = write(fds[1], t, 4096);
            copy_done(&res[1], u, f0, rc, rc < 0 ? errno : 0);
            while (read(fds[0], drain, sizeof drain) > 0) {}
        }
        done++;
        // c. read() from a file into an unbacked page
        u = first_target + 2, t = (void *)(uintptr_t)unit_addr(u), res[2].name = "read(" APP_FILE ") into an unbacked page";
        int fd = open(APP_FILE, O_RDONLY);
        if (fd < 0) {
            say("kernel copy: open %s failed: %s", APP_FILE, strerror(errno));
        } else {
            f0 = L.lazy_faults + L.watch_faults, errno = 0;
            rc = read(fd, t, 256);
            copy_done(&res[2], u, f0, rc, rc < 0 ? errno : 0);
            close(fd);
        }
        done++;
        // d. getters: a POSIX one and two of libkernel's, each writing its answer into an unbacked page. A getter that
        // writes from user space faults inside libkernel; the handler backs the page and returns. Only if that backing
        // failed would the handler jump out of libkernel, which could leave one of its locks held (a hung title, ended
        // by titlectl kill), never anything outside this process.
        u = first_target + 3, t = (void *)(uintptr_t)unit_addr(u), res[3].name = "clock_gettime into an unbacked page";
        f0 = L.lazy_faults + L.watch_faults, errno = 0;
        rc = clock_gettime(CLOCK_MONOTONIC, (struct timespec *)t);
        copy_done(&res[3], u, f0, rc, rc < 0 ? errno : 0);
        done++;
        u = first_target + 4, t = (void *)(uintptr_t)unit_addr(u);
        res[4].name = "sceKernelAvailableFlexibleMemorySize into an unbacked page";
        f0 = L.lazy_faults + L.watch_faults, errno = 0;
        rc = (long)(uint32_t)sceKernelAvailableFlexibleMemorySize((size_t *)t);
        copy_done(&res[4], u, f0, rc, 0);
        done++;
        u = first_target + 5, t = (void *)(uintptr_t)unit_addr(u);
        res[5].name = "sceKernelGetPageTableStats into an unbacked page";
        int *pi = (int *)t;
        f0 = L.lazy_faults + L.watch_faults, errno = 0;
        rc = (long)(uint32_t)sceKernelGetPageTableStats(pi, pi + 1, pi + 2, pi + 3);
        copy_done(&res[5], u, f0, rc, 0);
        done++;
        // e. read() from a pipe into a backed page armed read-only (a write-watched guest page)
        res[6].name = "read(pipe) into a backed read-only page";
        if (fds[0] >= 0 && seq_pages) {
            uint64_t pg = seq_page(WATCH_ITERS + 1);
            uint64_t before = ((volatile uint64_t *)(uintptr_t)pg)[0];
            if (sceKernelMprotect((void *)(uintptr_t)pg, PAGE, PS5_KERNEL_PROT_CPU_READ) == 0) {
                ro_page = pg;
                if (write(fds[1], fill, 256) == 256) {
                    f0 = L.lazy_faults + L.watch_faults, errno = 0;
                    L.armed = pg;   // a fault in user space is the watch's: the handler makes the page writable
                    rc = read(fds[0], (void *)(uintptr_t)pg, 256);
                    int e = rc < 0 ? errno : 0;
                    L.armed = 0;
                    sceKernelMprotect((void *)(uintptr_t)pg, PAGE, cpu_rw);
                    ro_page = 0;
                    copy_done(&res[6], UINT64_MAX, f0, rc, e);
                    uint64_t after = ((volatile uint64_t *)(uintptr_t)pg)[0];
                    say("kernel copy: the read-only page's first word %s", after == before ? "is unchanged"
                        : after == 0x3C3C3C3C3C3C3C3Cull ? "holds the pipe's bytes" : "changed to something else");
                    while (read(fds[0], drain, sizeof drain) > 0) {}
                } else
                    sceKernelMprotect((void *)(uintptr_t)pg, PAGE, cpu_rw);
                ro_page = 0;
            }
        }
        done++;
    }
    L.jump_ok = 0;
    L.max_units = L.backed;   // no allowance left over for later phases
    if (ro_page) {   // stopped in test e: the page writable again
        L.armed = 0;
        sceKernelMprotect((void *)(uintptr_t)ro_page, PAGE, cpu_rw);
    }
    if (fds[0] >= 0) close(fds[0]), close(fds[1]);
    // One token per test for the summary: v=verdict.
    char *o = R->copy_line;
    size_t cap = sizeof R->copy_line;
    static const char *const keys[COPY_TARGETS + 1] = {"kread_pipe", "kwrite_pipe", "kread_file", "clock_gettime",
                                                       "flex_size", "pt_stats", "kread_ro_page"};
    o[0] = 0;
    for (int k = 0; k <= COPY_TARGETS; k++) {
        size_t at = strlen(o);
        snprintf(o + at, cap - at, "%s%s=%s", k ? " " : "", keys[k], copy_verdict(&res[k]));
    }
    // The file test may lack its file; every other test must have run.
    R->copy_ok = done == COPY_TARGETS + 1 && res[0].ran && res[1].ran && res[3].ran && res[4].ran && res[5].ran &&
                 res[6].ran;
}

// ---- 5. mprotect with busy threads (last)
//
// The ps5-probe2 console run hung here with 32 threads: nothing more reached the kernel log for 3 minutes, the main
// thread (and the klog reader thread) starved by threads that spin without yielding. Now:
//   - the busy threads inherit the main thread's scheduling (so a yield lets it in) and yield after every pass;
//   - while the main thread is measuring, a busy thread that sees its heartbeat stand still for 20 ms sleeps 1 ms (a
//     sleep gives up the CPU whatever the priorities); such sleeps are counted, and a round with any is DEGRADED
//     (thread_sleeps= in SUMMARY4): its calls partly ran with the busy threads asleep;
//   - the busy threads stop by themselves BUSY_LIFE_NS after they start, whatever the main thread does, and a round
//     that ends after that is NOT VALID (thread_expired=, the step fails): its calls ran with no busy thread;
//   - the main thread's calls stop after THREAD_WALL_NS, and what was measured by then is reported.

#ifndef THREAD_WALL_NS
#define THREAD_WALL_NS 3000000000ull   // the main thread's calls stop after this, done or not
#endif
#ifndef BUSY_LIFE_NS
#define BUSY_LIFE_NS 6000000000ull     // each busy thread stops by itself after this
#endif

// Weak: an import the system leaves unbound reads as NULL here and is skipped, instead of a call to 0 (the M0 run of
// ps5-probe2 crashed on an unbound sceLncUtil import; the link only proves the stub library exports a name). This only
// helps where the code can do without the call, as here.
extern int sched_yield(void) __attribute__((weak));
extern int pthread_attr_setinheritsched(pthread_attr_t *, int) __attribute__((weak));

int sceKernelUsleep(uint32_t microseconds);

static volatile int busy_stop;
static volatile uint64_t busy_deadline;   // now_ns() at which the busy threads stop on their own
static volatile uint64_t main_beat;       // the main thread's heartbeat: it moves with every call it makes
static volatile int main_measuring;       // set while the main thread makes its timed calls

typedef struct {
    pthread_t t;
    volatile uint64_t iters, sleeps;
    bool started;
} Busy;

static void *busy_main(void *arg) {
    Busy *b = arg;
    enum { BUF = 256 * 1024 };
    volatile uint8_t *buf = malloc(BUF);
    if (!buf) return NULL;
    uint64_t deadline = busy_deadline, beat = main_beat, beat_ns = now_ns();
    while (!__atomic_load_n(&busy_stop, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < BUF; i += 4096) buf[i]++;
        b->iters++;
        if (!(b->iters & 15)) {
            uint64_t now = now_ns();
            if (now >= deadline) break;
            if (main_beat != beat || !main_measuring) {
                beat = main_beat, beat_ns = now;
            } else if (now - beat_ns > 20000000ull) {
                // The main thread has not moved for 20 ms: sleep, which gives up the CPU whatever the priorities (a
                // yield need not let a lower-priority thread in).
                b->sleeps++;
                sceKernelUsleep(1000);
            }
        }
        if (sched_yield) sched_yield();
    }
    free((void *)buf);
    return NULL;
}

static void threads_mprotect(Run *R) {
    static const int counts[3] = {0, 8, 32};
    if (seq_pages < THREAD_CALLS + CHURN_FRAMES + WATCH_ITERS + 8) {
        say("threads: skipped, only %llu pages backed", (unsigned long long)seq_pages);
        return;
    }
    // Each thread's stack: 2 MiB of direct memory (the platform's pthread_create, threads.c), plus its heap buffer.
    if (!step_fits(R, "threads", MIB(2) * 32 + MIB(16), 64, 64)) {
        R->limit_refusals++;
        return;
    }
    uint32_t *t = malloc(2 * THREAD_CALLS * sizeof *t);
    Busy *busy = calloc(32, sizeof *busy);
    if (!t || !busy) {
        free(t), free(busy);
        return;
    }
    pthread_attr_t attr;
    bool have_attr = pthread_attr_init(&attr) == 0;
    int inherit_rc = have_attr && pthread_attr_setinheritsched ? pthread_attr_setinheritsched(&attr, PTHREAD_INHERIT_SCHED)
                                                               : -1;
    say("threads: busy threads inherit the main thread's scheduling: %s; they yield: %s",
        inherit_rc == 0 ? "yes" : "no (import unbound or refused)", sched_yield ? "yes" : "no (import unbound)");
    MemCensus before, after;
    census(R, &before, "threads: before");
    bool ok = true;
    for (int k = 0; k < 3 && ok; k++) {
        __atomic_store_n(&busy_stop, 0, __ATOMIC_RELEASE);
        busy_deadline = now_ns() + BUSY_LIFE_NS;
        int made = 0;
        for (int i = 0; i < counts[k]; i++) {
            busy[i].iters = busy[i].sleeps = 0;
            busy[i].started = pthread_create(&busy[i].t, have_attr ? &attr : NULL, busy_main, &busy[i]) == 0;
            made += busy[i].started;
        }
        R->thr_created[k] = made;
        say("threads: %d of %d busy threads started", made, counts[k]);
        uint64_t ts = now_ns();
        sleep_ms(50);   // let them run
        uint32_t n = 0;
        uint64_t t0 = now_ns();
        double slept_ms = (t0 - ts) / 1e6;
        bool capped = false;
        main_measuring = 1;
        for (uint32_t i = 0; i < THREAD_CALLS && ok; i++) {
            if (!(i & 63) && now_ns() - t0 > THREAD_WALL_NS) {
                capped = true;
                break;
            }
            // Pages the write-fault test and the frames did not use, and that no other thread touches.
            uint64_t pg = seq_page(WATCH_ITERS + 8 + CHURN_FRAMES + i);
            main_beat++;
            uint64_t a = sceKernelReadTsc();
            int r1 = sceKernelMprotect((void *)(uintptr_t)pg, PAGE, PS5_KERNEL_PROT_CPU_READ);
            uint64_t b = sceKernelReadTsc();
            int r2 = sceKernelMprotect((void *)(uintptr_t)pg, PAGE, cpu_rw);
            uint64_t c = sceKernelReadTsc();
            if (r1 || r2) {
                say("threads: mprotect %#llx failed rc=%#x/%#x", (unsigned long long)pg, (unsigned)r1, (unsigned)r2);
                if (!r1) sceKernelMprotect((void *)(uintptr_t)pg, PAGE, cpu_rw);
                ok = false;
                break;
            }
            t[n++] = (uint32_t)(b - a), t[n++] = (uint32_t)(c - b);
        }
        main_measuring = 0;
        uint64_t t1 = now_ns();
        double wall_ms = (t1 - t0) / 1e6;
        // Measured with the threads alive? They stop on their own at busy_deadline; calls made after it ran alone.
        bool expired = counts[k] > 0 && t1 >= busy_deadline;
        __atomic_store_n(&busy_stop, 1, __ATOMIC_RELEASE);
        uint64_t iters = 0, sleeps = 0;
        for (int i = 0; i < counts[k]; i++)
            if (busy[i].started) {
                pthread_join(busy[i].t, NULL);
                iters += busy[i].iters;
                sleeps += busy[i].sleeps;
                busy[i].started = false;
            }
        R->thr_iters[k] = iters;
        R->thr_calls[k] = n;
        R->thr_capped[k] = capped;
        R->thr_expired[k] = expired;
        R->thr_sleeps[k] = sleeps;
        say("threads: %d busy: %u of %u calls in %.0f ms%s%s (the 50 ms sleep before took %.1f ms), %llu passes over "
            "their buffers, %llu sleeps because the main thread had not moved for 20 ms while measuring", counts[k], n,
            2 * THREAD_CALLS, wall_ms, capped ? " (stopped at the time cap)" : "",
            expired ? " (NOT VALID: the busy threads had already stopped by themselves)"
                    : sleeps ? " (DEGRADED: the busy threads slept while the main thread was held up)" : "", slept_ms,
            (unsigned long long)iters, (unsigned long long)sleeps);
        char what[96];
        snprintf(what, sizeof what, "mprotect 16 KiB with %d busy threads", counts[k]);
        if (n) stats(what, t, n, &R->thr_med_us[k], &R->thr_p99_us[k], NULL);
        if (made != counts[k] || n < 256 || expired) ok = false;   // at least 128 pairs measured, threads alive
    }
    if (have_attr) pthread_attr_destroy(&attr);
    census(R, &after, "threads: after (joined)");
    R->thread_stacks_mib = (before.dmem_free - after.dmem_free) >> 20;
    say("threads: direct memory the platform still holds after the joins (its thread-stack pool): %lld MiB",
        (long long)R->thread_stacks_mib);
    R->thr_ok = ok;
    free(t), free(busy);
}

// ---- 4. frames with M1's write-watch work (before the busy threads)

static void churn_frames(Run *R, VkBase *vk) {
    if (seq_pages < CHURN_FRAMES + WATCH_ITERS + 8) {
        say("frames: skipped, only %llu pages backed", (unsigned long long)seq_pages);
        return;
    }
    uint32_t *cost = malloc(CHURN_FRAMES * sizeof *cost);
    if (!cost) return;
    uint64_t faults0 = L.watch_faults;
    volatile uint64_t first = 0, last = 0, prev = 0, worst = 0;   // read after a possible siglongjmp
    volatile uint32_t present_failures = 0;
    touched = 0;
    if (sigsetjmp(L.jb, 1)) {
        say("frames: the handler stopped at frame %llu: %s (rc=%#x)", (unsigned long long)touched, fail_names[L.fail],
            (unsigned)L.fail_rc);
    } else {
        L.jump_ok = 1;
        for (uint32_t f = 0; f < CHURN_FRAMES; f++) {
            float t = (float)f / CHURN_FRAMES;
            vk->tri_color[0] = 0.2f, vk->tri_color[1] = 0.6f + 0.4f * t, vk->tri_color[2] = 1.0f - t;
            vk->tri_color[3] = 1.0f;
            if (vk->failed_step || present_failures > 30) {
                // no frames any more (as smoke_main.c): the write-watch work goes on
            } else if (!vkb_present_color(vk, 0.05f, 0.10f, 0.20f)) {
                present_failures++;
            } else {
                R->frames++;
                uint64_t now = now_ns();
                if (!first) first = now;
                if (prev && now - prev > worst) worst = now - prev;
                prev = last = now;
            }
            // M1's write-watch work for one frame: arm a page, the game writes it, the fault releases it.
            uint64_t pg = seq_page(WATCH_ITERS + 8 + f);
            uint64_t a = sceKernelReadTsc();
            if (sceKernelMprotect((void *)(uintptr_t)pg, PAGE, PS5_KERNEL_PROT_CPU_READ)) {
                say("frames: arming %#llx failed", (unsigned long long)pg);
                break;
            }
            L.armed = pg;
            ((volatile uint64_t *)(uintptr_t)pg)[2] = f;
            cost[f] = (uint32_t)(sceKernelReadTsc() - a);
            if (L.armed) {   // did not fault
                L.armed = 0;
                sceKernelMprotect((void *)(uintptr_t)pg, PAGE, cpu_rw);
                break;
            }
            touched = f + 1;
        }
    }
    L.jump_ok = 0;
    if (L.armed) {
        sceKernelMprotect((void *)(uintptr_t)L.armed, PAGE, cpu_rw);
        L.armed = 0;
    }
    R->churn_frames_done = (uint32_t)touched;
    uint32_t n = R->churn_frames_done;
    if (n) {
        double sum = 0;
        for (uint32_t i = 0; i < n; i++) sum += cost[i];
        R->churn_mean_us = tsc_us((uint64_t)sum) / n;
        stats("frames: write-watch work a frame (2 mprotect calls, 1 write fault)", cost, n, NULL, &R->churn_p99_us,
              &R->churn_max_us);
    }
    double secs = last > first ? (last - first) / 1e9 : 0;
    R->fps = secs > 0 && R->frames > 1 ? (R->frames - 1) / secs : 0;
    R->worst_ms = worst / 1e6;
    say("frames: %u of %u presented (%.2f fps, worst interval %.1f ms), %u with the write-watch work, %llu faults",
        R->frames, CHURN_FRAMES, R->fps, R->worst_ms, n, (unsigned long long)(L.watch_faults - faults0));
    R->churn_ok = n == CHURN_FRAMES && L.watch_faults - faults0 == CHURN_FRAMES;
    free(cost);
}

// ---- cleanup

static void cleanup(Run *R) {
    remove_handler();
    if (!R->reserved) {
        R->cleanup_ok = true;
        return;
    }
    int rc = sceKernelMunmap((void *)(uintptr_t)LAZY_BASE, LAZY_SIZE);
    say("cleanup: reservation unmapped rc=%#x", (unsigned)rc);
    if (rc) {
        say("cleanup: still mapped, so no physical unit is released; the process exit frees them");
        R->cleanup_ok = false;
        return;
    }
    uint64_t released = 0, failed = 0;
    for (uint64_t u = 0; u < LAZY_SIZE / UNIT; u++)
        if (L.phys[u] >= 0) {
            if (sceKernelReleaseDirectMemory(L.phys[u], UNIT)) failed++;
            else released++;
            L.phys[u] = -1;
        }
    L.backed = 0;
    say("cleanup: %llu physical units released, %llu failed", (unsigned long long)released,
        (unsigned long long)failed);
    R->cleanup_ok = !failed;
}

// ---- the summary lines

// SUMMARY (lazy backing) and SUMMARY2 (write faults, kernel copies): printed as soon as those steps are done.
static void summary_faults(Run *R, const MemCensus *start) {
    FaultInfo *fl = &L.first_lazy, *fw = &L.first_watch;
    say("M15B SUMMARY dmem_free_start_mib=%lld pt_cpu_total=%d pt_cpu_used_start=%d pt_cpu_used_peak=%d "
        "pt_gpu_used_peak=%d seq_faults=%llu/%llu fault_median_us=%.1f fault_p99_us=%.1f fault_max_us=%.1f "
        "fault_handler_median_us=%.1f fault_delivery_median_us=%.1f fault_delivery_p99_us=%.1f "
        "first1k_median_us=%.1f last1k_median_us=%.1f seq_cpu_units_per_2mib=%.3f sparse_faults=%llu/%llu "
        "sparse_median_us=%.1f sparse_cpu_units_per_2mib=%.3f sparse_gpu_units_per_2mib=%.3f lazy_sig=%d "
        "lazy_code=%d lazy_err=%#lx write_faults=%llu read_faults=%llu limit_refusals=%d",
        (long long)(R->free_start >> 20), R->pt_cpu_total, pt_cpu(start), R->pt_cpu_used_peak, R->pt_gpu_used_peak,
        (unsigned long long)R->seq_done, (unsigned long long)R->seq_planned, R->seq_med_us, R->seq_p99_us,
        R->seq_max_us, R->seq_handler_med_us, R->seq_delivery_med_us, R->seq_delivery_p99_us, R->seq_first_med_us,
        R->seq_last_med_us, R->seq_cpu_units_per_2mib, (unsigned long long)R->sparse_done,
        (unsigned long long)R->sparse_planned, R->sparse_med_us, R->sparse_cpu_units_per_2mib,
        R->sparse_gpu_units_per_2mib, fl->sig, fl->code, (unsigned long)fl->err, (unsigned long long)L.write_faults,
        (unsigned long long)L.read_faults, R->limit_refusals);
    say("M15B SUMMARY2 watch_faults=%u/%u watch_missed=%u watch_median_us=%.1f watch_p99_us=%.1f "
        "watch_handler_median_us=%.1f watch_delivery_median_us=%.1f watch_delivery_p99_us=%.1f arm_median_us=%.1f "
        "watch_sig=%d watch_code=%d watch_err=%#lx %s",
        R->watch_done, WATCH_ITERS, R->watch_missed, R->watch_med_us, R->watch_p99_us, R->watch_handler_med_us,
        R->watch_delivery_med_us, R->watch_delivery_p99_us, R->watch_arm_med_us, fw->sig, fw->code,
        (unsigned long)fw->err, R->copy_line);
}

// SUMMARY3 (frames with the write-watch work): printed when the frames are done.
static void summary_frames(Run *R, bool tri) {
    say("M15B SUMMARY3 frames=%u/%u fps=%.2f worst_ms=%.1f churn_frames=%u churn_mean_us=%.1f churn_p99_us=%.1f "
        "churn_max_us=%.1f pipeline=%s",
        R->frames, CHURN_FRAMES, R->fps, R->worst_ms, R->churn_frames_done, R->churn_mean_us, R->churn_p99_us,
        R->churn_max_us, tri ? "ok" : "failed");
}

int main(void) {
    title_init("recompia-ps5 M1.5b");
    log_system();
    tsc_freq = sceKernelGetTscFrequency();
    Run R;
    memset(&R, 0, sizeof R);

    VkBase vk;
    if (!vkb_init(&vk, false)) {
        say("M15B RESULT: FAIL reason=frames step=\"vulkan: %s\" vk=%d", vk.failed_step ? vk.failed_step : "?",
            (int)vk.failed_result);
        vkb_destroy(&vk);
        return 1;
    }
    bool tri = vkb_triangle_init(&vk);
    say("triangle pipeline: %s", tri ? "made" : "FAILED (frames are only cleared)");
    for (int i = 0; i < 30; i++)
        if (!vkb_present_color(&vk, 0.08f, 0.15f, 0.60f)) break;

    MemCensus c;
    census(&R, &c, "probe start (after vulkan init)");
    if (c.dmem_rc || c.pt_rc || c.dmem_free <= 0 || c.pt_cpu_total <= 0 || !tsc_freq) {
        say("M15B RESULT: FAIL reason=census: the console's counters cannot be read, nothing allocated");
        vkb_destroy(&vk);
        return 1;
    }
    R.free_start = c.dmem_free;
    R.dmem_cap = c.dmem_free / 100 * CAP_PERCENT;
    R.dmem_floor = c.dmem_free / 100 * (100 - CAP_PERCENT);
    R.pt_cpu_total = c.pt_cpu_total, R.pt_gpu_total = c.pt_gpu_total;
    R.pt_cpu_limit = c.pt_cpu_total * CAP_PERCENT / 100;
    R.pt_gpu_limit = c.pt_gpu_total * CAP_PERCENT / 100;
    say("limits: probe direct memory <= %lld MiB, free >= %lld MiB, page-table units <= %d CPU / %d GPU",
        (long long)(R.dmem_cap >> 20), (long long)(R.dmem_floor >> 20), R.pt_cpu_limit, R.pt_gpu_limit);
    MemCensus start = c;

    L.phys = malloc(sizeof(int64_t) * (LAZY_SIZE / UNIT));
    if (!L.phys || vk.failed_step) {
        say("%s: nothing more is tried", !L.phys ? "no unit table" : "the first frames failed");
    } else {
        for (uint64_t u = 0; u < LAZY_SIZE / UNIT; u++) L.phys[u] = -1;
        R.reserved = reserve_exact();
        if (R.reserved && install_handler()) {
            lazy_sequential(&R);
            lazy_sparse(&R);
            kernel_copies(&R);
            write_faults(&R);
            summary_faults(&R, &start);   // printed now: a later step that stalls cannot take them with it
            churn_frames(&R, &vk);
            summary_frames(&R, tri);
            threads_mprotect(&R);         // last: the one step that runs other threads
            census(&R, &c, "before cleanup");
        }
        cleanup(&R);
    }
    MemCensus end;
    census(&R, &end, "after cleanup");
    long long leak_mib = (long long)((start.dmem_free - end.dmem_free) >> 20) - R.thread_stacks_mib;
    say("after cleanup: %lld MiB of direct memory not back since the start, besides the %lld MiB of thread stacks the "
        "platform keeps; %d CPU page-table units", leak_mib, (long long)R.thread_stacks_mib, pt_cpu(&end) - pt_cpu(&start));
    if (!R.reserved || !handler_was_installed) {   // the early summaries were never printed
        summary_faults(&R, &start);
        summary_frames(&R, tri);
    }
    say("M15B SUMMARY4 mprotect_t0_median_us=%.1f mprotect_t0_p99_us=%.1f mprotect_t8_median_us=%.1f "
        "mprotect_t8_p99_us=%.1f mprotect_t32_median_us=%.1f mprotect_t32_p99_us=%.1f threads_made=%d/%d "
        "thread_calls=%u/%u/%u of %u thread_capped=%d/%d/%d thread_expired=%d/%d/%d thread_sleeps=%llu/%llu/%llu thread_stacks_mib=%lld pt_cpu_used_peak=%d "
        "pt_gpu_used_peak=%d cleanup_ok=%d leak_mib=%lld",
        R.thr_med_us[0], R.thr_p99_us[0], R.thr_med_us[1], R.thr_p99_us[1], R.thr_med_us[2], R.thr_p99_us[2],
        R.thr_created[2], 32, R.thr_calls[0], R.thr_calls[1], R.thr_calls[2], 2 * THREAD_CALLS, R.thr_capped[0],
        R.thr_capped[1], R.thr_capped[2], R.thr_expired[0], R.thr_expired[1], R.thr_expired[2],
        (unsigned long long)R.thr_sleeps[0], (unsigned long long)R.thr_sleeps[1], (unsigned long long)R.thr_sleeps[2],
        (long long)R.thread_stacks_mib, R.pt_cpu_used_peak, R.pt_gpu_used_peak,
        R.cleanup_ok, leak_mib);
    const char *reason = vk.failed_step && !R.reserved ? "frames"
                         : !R.reserved                ? "reserve"
                         : !R.seq_ok                  ? "lazy-sequential"
                         : !R.sparse_ok               ? "lazy-sparse"
                         : !R.copy_ok                 ? "kernel-copy"
                         : !R.watch_ok                ? "write-faults"
                         : !R.churn_ok                ? "churn-frames"
                         : R.frames < CHURN_FRAMES * 9 / 10 ? "frames"
                         : !R.thr_ok                  ? "threads"
                         : !R.cleanup_ok || leak_mib > 64 ? "cleanup"
                                                      : NULL;
    if (!reason)
        say("M15B RESULT: PASS");
    else
        say("M15B RESULT: FAIL reason=%s limit_refusals=%d", reason, R.limit_refusals);

    for (int i = 0; i < 180 && !vk.failed_step; i++)
        if (!vkb_present_color(&vk, reason ? 0.70f : 0.10f, reason ? 0.10f : 0.60f, 0.10f)) break;
    vkb_destroy(&vk);
    free(L.phys);
    return reason ? 1 : 0;
}
