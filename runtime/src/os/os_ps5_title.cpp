// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_title.cpp: what the runtime needs from the PS5's title process around main(): standard error into the kernel log, and the exit.
//
// A title cannot see /data and nothing reads its standard error, so the runtime's log goes to klog (docs/ps5/GATES.md condition 8): the
// platform layer's ps5_klog_capture_stderr moves the stream stderr to a pipe whose lines a thread writes to klog with a prefix. It is
// started by a constructor, before any other runtime code logs. The log itself is configured by the app (LogOptions: no file, every
// level to stderr).
//
// The exit: the title's startup code (the bundle's app_crt.o) calls catchReturnFromMain after main returns. exit() and returning from
// _start both kill the title, and the system then reports a crash over a run that worked, so the title asks the shell to close it,
// as tools/ps5/title/title_common.c does (after PS5_VulkanTemplate ps5/src/platform.c, MIT; tools/ps5/licenses/).
//
// main's stack: the console gives a title's main thread 2 MiB and it cannot grow, while a game's boot code may turn the thread main() runs
// on into the guest's main thread (kernel::main_thread_adopt), and lifted code nests deeply: the desktop builds give that thread 128 MiB
// (/STACK, -stack_size, RLIMIT_STACK). So the title runs main() on a thread of its own: tools/ps5 links every runtime title with
// --wrap=main, and the startup code's call to main() reaches __wrap_main below, which starts that thread on kMainStack bytes of direct
// memory and waits for it. kMainStack is provisional: M1 measured 2 MiB touched over every host stack of a 77-minute session on the Mac
// (docs/ps5/DESIGN.md section 2.3), a whole-process figure from another host; 32 MiB is sixteen times that,
// backed up front (eager). kGuard of reserved address space with no backing sits below it, so a frame larger than a page still lands on it.
// The stack is one direct-memory object mapped once (ps5_shm), not 512 committed units.
#include <algorithm>
#include <cstdint>
#include <cstdio>

#if defined(NXRT_PS5)

#include <pthread.h>
#include <pthread_np.h>   // pthread_set_name_np

#include "nx_os.h"   // nxos_ps5_direct_free, nxos_ps5_end_title, nxos_set_thread_name
#include "nxrt/log.h"   // log_stderr_pending
#include "os_ps5_libkernel.h"   // sceKernelUsleep
#include "ps5platform/kernel.h"
#include "ps5platform/klog.h"
#include "ps5platform/shm.h"

extern "C" {
int sceSystemServiceLoadExec(const char* path, const char* const* argv);
int __real_main(int argc, char** argv, char** envp);   // the title's main(), through --wrap=main
}

namespace {

constexpr size_t kMainStack = 32u << 20;
constexpr size_t kGuard = 1u << 20;   // address space only: costs no memory

[[gnu::constructor(101)]] void capture_stderr() { ps5_klog_capture_stderr("[nxrt] "); }

struct MainCall {
    int argc;
    char** argv;
    char** envp;
    int status;
};

void* main_thread(void* p) {
    // Named as the runtime names its threads (nvn_thread.h, the shim's CreateThread): the system's and the fault note's name.
    pthread_set_name_np(pthread_self(), "main");
    nxos_set_thread_name("main");
    auto* c = static_cast<MainCall*>(p);
    c->status = __real_main(c->argc, c->argv, c->envp);
    return nullptr;
}

// One line on entry to main, after the static constructors (which allocate a little: the klog pipe, the runtime's tables) and before
// main's own work: what the loaded title (the eboot's image, libc, the system libraries) has taken from the two budgets. Compared with
// a small title's line, it says which budget the eboot's image draws on (docs/ps5/GATES.md condition 4). Free direct memory is every
// free area added up, as the gate titles' census counts it.
void log_budgets() {
    size_t flex_configured = 0, flex_free = 0;
    sceKernelConfiguredFlexibleMemorySize(&flex_configured);
    sceKernelAvailableFlexibleMemorySize(&flex_free);
    bool cut = false;
    const uint64_t direct_free = nxos_ps5_direct_free(&cut);
    char line[192];
    std::snprintf(line, sizeof line, "[nxrt] start: flexible %zu of %zu MiB free; direct %llu of %lld MiB free%s\n", flex_free >> 20,
                  flex_configured >> 20, static_cast<unsigned long long>(direct_free >> 20),
                  static_cast<long long>(sceKernelGetDirectMemorySize() >> 20), cut ? " (at least: the scan was cut short)" : "");
    sceKernelDebugOutText(0, line);
}

}  // namespace

extern "C" int __wrap_main(int argc, char** argv, char** envp) {
    log_budgets();
    MainCall call{argc, argv, envp, 0};
    void* base = nullptr;
    void* stack = nullptr;
    ps5_shm memory{};
    if (ps5_vrange_reserve(kGuard + kMainStack, nullptr, 0, &base) == 0) {
        void* at = static_cast<char*>(base) + kGuard;   // the reservation's first kGuard bytes stay unmapped: the guard
        if (ps5_shm_create(kMainStack, &memory) == 0 &&
            ps5_shm_map(&memory, 0, kMainStack, at, PS5_SHM_READ | PS5_SHM_WRITE, PS5_SHM_FIXED, &stack) != 0)
            stack = nullptr;
    }
    bool started = false;
    pthread_t th{};
    pthread_attr_t attr;
    if (stack && pthread_attr_init(&attr) == 0) {
        // The creator's scheduling, as the main thread had it (the runtime's threads set their own later, as everywhere): asked for, but a
        // refusal is no reason to fall back to the 2 MiB stack.
        pthread_attr_setinheritsched(&attr, PTHREAD_INHERIT_SCHED);
        started = pthread_attr_setstack(&attr, stack, kMainStack) == 0 && pthread_create(&th, &attr, main_thread, &call) == 0;
        pthread_attr_destroy(&attr);
    }
    if (!started) {
        // Whatever was made goes back; main() then runs on the 2 MiB main thread. A small title is fine there; lifted code is likely to
        // overflow it later, and this line is what explains that crash.
        if (stack) ps5_shm_unmap(stack, kMainStack, PS5_SHM_KEEP_RESERVED);   // the range stays whole for the release below
        ps5_shm_destroy(&memory);
        if (base) ps5_vrange_release(base, kGuard + kMainStack);
        char line[192];
        std::snprintf(line, sizeof line, "[nxrt] main: no thread with a %zu MiB stack of direct memory could be started: main() runs on the "
                                         "2 MiB main thread, which lifted code may overflow\n", kMainStack >> 20);
        sceKernelDebugOutText(0, line);
        return __real_main(argc, argv, envp);
    }
    pthread_join(th, nullptr);
    return call.status;   // the stack is never given back: the title ends after main returns
}

// The startup code's call after main returns.
extern "C" [[noreturn]] void catchReturnFromMain(int status) { nxos_ps5_end_title(status); }

// Also the runtime's own way to end the title early (TerminateProcess and ExitProcess in os_posix_thread.cpp: a watchdog, the memory guard, a
// fatal error), from any thread, whatever the other threads hold: so it takes no lock itself (no log, no stdio; one raw klog line) and
// asks the shell first. TerminateProcess flushes stdio before it, which can wait on a stuck thread's stream lock: it arms
// nxos_ps5_end_title_after first. A second call while the shell closes the title is harmless. If the shell has not closed it within kCloseWaitMs, the title
// ends itself with a trap: the system then records a crash, but the title never outlives its run. Not exit() or _Exit(): libc's exit ends
// in a SIGSYS in libkernel (tools/ps5/title/title_common.c), and a trap needs no import at all (an M0 rerun ended in a call through a
// null pointer at its end). The caller flushes its own log first when it can (main does before it returns).
[[noreturn]] void nxos_ps5_end_title(int status) {
    constexpr unsigned kCloseWaitMs = 5000, kLogWaitMs = 3000;
    // The log's last lines may still wait in its stderr queue (nxrt::log_stderr_pending, a lock-free count; ~75 KB at klog's rate in
    // kLogWaitMs) and then in the 64 KiB pipe to klog, which ps5_klog_capture_stderr's thread empties at about 25 KB/s, so up to ~2.6 s
    // (nxrt::log_stderr_drain_ms, the queue's estimate). Up to kLogWaitMs for each, and kReaderMs for the reader's last line.
    constexpr unsigned kReaderMs = 100;
    for (unsigned waited = 0; waited < kLogWaitMs && nxrt::log_stderr_pending() != 0; waited += 20) sceKernelUsleep(20000);
    sceKernelUsleep((std::min(nxrt::log_stderr_drain_ms(), kLogWaitMs) + kReaderMs) * 1000u);
    const int rc = sceSystemServiceLoadExec("exit", nullptr);
    char line[128];
    std::snprintf(line, sizeof line, "[nxrt] title end (status %d): LoadExec(\"exit\") answered 0x%08x\n", status, static_cast<unsigned>(rc));
    sceKernelDebugOutText(0, line);
    for (unsigned waited = 0; waited < kCloseWaitMs; waited += 100) sceKernelUsleep(100000);
    sceKernelDebugOutText(0, "[nxrt] the shell did not close the title in 5 s: ending it with a trap\n");
    __builtin_trap();
}

// A thread of its own (2 MiB of direct memory through the platform layer's pthread_create) that ends the title after `ms` milliseconds,
// whatever the caller is then stuck on. Nothing if the thread cannot be made. No allocation of its own (the status and the delay
// travel in the thread's argument), as the caller may be a thread that faulted inside the allocator; pthread_create may still
// allocate for the thread itself, so that case is narrowed, not closed.
namespace {
void* end_later(void* p) {
    const uint64_t v = reinterpret_cast<uintptr_t>(p);
    sceKernelUsleep(static_cast<uint32_t>(v >> 32) * 1000u);
    sceKernelDebugOutText(0, "[nxrt] the end of the title did not finish in time: ending it now\n");
    nxos_ps5_end_title(static_cast<int>(static_cast<uint32_t>(v)));
}
}  // namespace

void nxos_ps5_end_title_after(int status, unsigned ms) {
    const uint64_t v = static_cast<uint64_t>(ms) << 32 | static_cast<uint32_t>(status);
    pthread_t th{};
    if (pthread_create(&th, nullptr, end_later, reinterpret_cast<void*>(static_cast<uintptr_t>(v))) == 0) pthread_detach(th);
}

#endif  // NXRT_PS5
