// SPDX-License-Identifier: GPL-3.0-or-later
// os_posix_thread.cpp: threads for src/os/nx_os.h -- the calling thread's identity (self_tid, self_thread), every thread with a
// thread id and its CPU time (OpenThread, the thread snapshot, GetThreadTimes), the process and thread pseudo-handles, the
// process end, CreateThread and its trampoline, priority and affinity, SuspendThread / ResumeThread and the
// register file of a stopped thread (GetThreadContext). Linux stops a running thread with a signal (os_posix_suspend.cpp).
#include "nx_os_internal.h"
#if defined(NXRT_PS5)
#include "os_ps5_signals.h"
#endif

#if !defined(_WIN32)

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <pthread/qos.h>
#endif
#if defined(NXRT_PS5)
#include <pthread_np.h>   // pthread_attr_get_np
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

using namespace nxos;

namespace {

std::atomic<DWORD> g_next_tid{1};
thread_local DWORD t_tid = 0;
thread_local ThreadObj* t_self = nullptr;

}  // namespace

namespace nxos {

// ---- every thread with a thread id -------------------------------------------------------------------------------------------------
// The thread snapshot, OpenThread and GetThreadTimes of another thread (the thread CPU table, the watchdog's dump, svcGetInfo's thread
// tick count) need every thread, not only the caller. A thread is known from its trampoline (a thread the shim starts) or its first thread
// id (main, std::thread) until it is gone: a pthread key's destructor takes it off the list, after a return, ExitThread or pthread_exit.
// Its end is marked first, on the thread, with its CPU time: under the same lock another thread's CPU clock is read with, so a reader never
// asks the kernel about a thread past that point.
std::mutex& known_mu() {
    static std::mutex* m = new std::mutex;   // never destroyed: detached threads may still leave after exit() ran the static destructors
    return *m;
}
std::vector<ThreadObj*>& known() {
    static std::vector<ThreadObj*>* v = new std::vector<ThreadObj*>;
    return *v;
}

}  // namespace nxos

namespace {

uint64_t own_cpu_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// Whether this kernel reads another thread's CPU clock. The PS5's pthread_getcpuclockid answers the caller's own clock for any thread (every
// thread then showed the asking thread's time): found at the first such read, after which each thread records its own time instead
// (nxos_publish_thread_cpu) and readers take that.
std::atomic<bool> g_foreign_clock{true};

// Another running thread's CPU time (user + system), ns. With known_mu held.
bool other_cpu_ns(pthread_t th, uint64_t* ns) {
#if defined(__APPLE__)
    const mach_port_t port = pthread_mach_thread_np(th);
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (port == MACH_PORT_NULL || thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS)
        return false;
    *ns = (static_cast<uint64_t>(info.user_time.seconds) + static_cast<uint64_t>(info.system_time.seconds)) * 1000000000ull +
          (static_cast<uint64_t>(info.user_time.microseconds) + static_cast<uint64_t>(info.system_time.microseconds)) * 1000ull;
    return true;
#else
    clockid_t cid, mine;
    struct timespec ts;
    if (!g_foreign_clock.load(std::memory_order_relaxed)) return false;
    if (pthread_getcpuclockid(th, &cid) != 0 || (pthread_getcpuclockid(pthread_self(), &mine) == 0 && mine == cid)) {
        g_foreign_clock.store(false, std::memory_order_relaxed);   // no clock id, or another thread's is the caller's
        return false;
    }
    if (clock_gettime(cid, &ts) != 0) return false;
    *ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    return true;
#endif
}

void know(ThreadObj* t) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    retain(t);   // the list's reference, dropped by forget()
#if !defined(__APPLE__)
    // The second thread to be known already tells whether this kernel names each thread's clock apart (the first read of another thread
    // would, but its threads would then have recorded nothing yet): the clock id each gives for itself.
    static std::atomic<clockid_t> first{0};
    static std::atomic<bool> have_first{false};
    if (clockid_t mine; pthread_getcpuclockid(pthread_self(), &mine) == 0) {
        if (!have_first.exchange(true)) first.store(mine);
        else if (first.load() == mine) g_foreign_clock.store(false, std::memory_order_relaxed);
    } else {
        g_foreign_clock.store(false, std::memory_order_relaxed);
    }
#endif
    std::lock_guard<std::mutex> lk(known_mu());
    t->created_ft = filetime_of(ts);
    t->self_th = pthread_self();
    t->running = true;
    known().push_back(t);
}

// The thread's end, on the thread: its CPU time is kept for later readers. Safe to call twice (ExitThread on an adopted thread).
// It stops being a stop target first: from here the thread frees what it holds, its thread-locals among them, and a stop's
// handler must not run in the middle of that, nor a stop be sent to whatever thread takes its place (os_posix_suspend.cpp).
void mark_ended(ThreadObj* t) {
#if defined(NXOS_SIGNAL_STOP)
    withdraw_stop_target(t);
#endif
    std::lock_guard<std::mutex> lk(known_mu());
    if (t->exited.load(std::memory_order_relaxed)) return;
    t->cpu_ns = own_cpu_ns();
    t->exited.store(true, std::memory_order_release);
}

// Off the list, and the list's reference dropped (keep: an adopted thread's object stays, since its t_self may still be read by the other
// destructors of its exit).
void forget(ThreadObj* t, bool keep) {
    {
        std::lock_guard<std::mutex> lk(known_mu());
        auto& v = known();
        v.erase(std::remove(v.begin(), v.end(), t), v.end());
    }
    if (!keep) release(t);
}

// The keys whose destructors take a thread off the list when it is gone: one for the shim's threads, one for adopted threads. Made
// together, so both exist once either holds a thread (thread_for_signal reads both).
struct ThreadKeys {
    pthread_key_t started;
    pthread_key_t adopted;
};
const ThreadKeys& thread_keys() {
    static const ThreadKeys keys = [] {
        ThreadKeys k{};
        pthread_key_create(&k.started, [](void* p) {
            mark_ended(static_cast<ThreadObj*>(p));
            forget(static_cast<ThreadObj*>(p), false);
        });
        pthread_key_create(&k.adopted, [](void* p) {
            mark_ended(static_cast<ThreadObj*>(p));
            forget(static_cast<ThreadObj*>(p), true);
        });
        return k;
    }();
    return keys;
}

// A thread the shim did not start, at its first thread id: an object of its own, known until it exits.
void adopt_self() {
    auto* t = new ThreadObj();
    t->th = pthread_self();
    t->tid = t_tid;
    t->started.store(true, std::memory_order_relaxed);
    t_self = t;
    know(t);
    pthread_setspecific(thread_keys().adopted, t);
#if defined(NXOS_SIGNAL_STOP)
    note_stop_target(t);   // after the key: the stop's handler finds the thread through it
#endif
}

}  // namespace

namespace nxos {

// A thread's CPU time so far, ns: the figure kept when it ended, its own clock, the kernel's for another running thread, 0 before it runs.
uint64_t thread_cpu_of(ThreadObj* t) {
    std::lock_guard<std::mutex> lk(known_mu());
    if (t->exited.load(std::memory_order_acquire)) return t->cpu_ns;
    if (!t->running) return 0;
    if (pthread_equal(t->self_th, pthread_self())) return own_cpu_ns();
    uint64_t ns = 0;
    if (!other_cpu_ns(t->self_th, &ns)) ns = t->published_ns.load(std::memory_order_relaxed);
    return ns;
}

DWORD self_tid() {
    if (t_tid == 0) {
        t_tid = g_next_tid.fetch_add(1, std::memory_order_relaxed);
        if (!t_self) adopt_self();
    }
    return t_tid;
}

ThreadObj* self_thread() {
    if (!t_self) {
        self_tid();
        if (!t_self) adopt_self();   // an id given before (a trampoline's thread whose object is gone): not expected
    }
    return t_self;
}

ThreadObj* thread_if_known() { return t_self; }

#if defined(NXOS_SIGNAL_STOP)
// From the keys, not t_self: on the PS5 t_self is emulated TLS, whose read allocates on a thread whose block its exit already freed
// or that never touched it (a foreign thread given a dead thread's pthread_t), and a malloc in a signal handler deadlocks when the
// interrupted thread holds the allocator's lock. A key's value is null once its destructor has started. Every stop target set its
// key before it became one (note_stop_target), so the keys exist and only the static's guard is read here.
ThreadObj* thread_for_signal() {
    const ThreadKeys& k = thread_keys();
    if (void* p = pthread_getspecific(k.started)) return static_cast<ThreadObj*>(p);
    return static_cast<ThreadObj*>(pthread_getspecific(k.adopted));
}
#endif

#if defined(NXRT_PS5)
// Emulated TLS allocates a thread-local's storage on the thread's first access to it: nxos_install_altstack (os_posix_seh.cpp) has this
// file's touched before the thread can fault, so the signal handler is never the one to allocate it.
void touch_thread_locals() {
    volatile DWORD tid = t_tid;
    ThreadObj* volatile self = t_self;
    (void)tid;
    (void)self;
}
#endif

}  // namespace nxos

bool nxos_thread_cpu_recorded(void) { return !g_foreign_clock.load(std::memory_order_relaxed); }

void nxos_publish_thread_cpu(void) {
    if (g_foreign_clock.load(std::memory_order_relaxed)) return;   // readers ask the kernel: nothing to record
    if (ThreadObj* t = thread_if_known()) t->published_ns.store(own_cpu_ns(), std::memory_order_relaxed);
}

// ==================================================================================================================
// process and thread identity
// ==================================================================================================================
HANDLE GetCurrentProcess(void) { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(kPseudoProcess)); }
DWORD GetCurrentProcessId(void) { return static_cast<DWORD>(getpid()); }
HANDLE GetCurrentThread(void) { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(kPseudoThread)); }
DWORD GetCurrentThreadId(void) { return self_tid(); }

void GetCurrentThreadStackLimits(PULONG_PTR low, PULONG_PTR high) {
    uintptr_t lo = 0, hi = 0;
#if defined(__APPLE__)
    // The address is the stack's top; the main thread's size is the one the executable asked for (LC_MAIN).
    hi = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
    const size_t size = pthread_get_stacksize_np(pthread_self());
    lo = hi > size ? hi - size : 0;
#else
    pthread_attr_t attr;
#if defined(NXRT_PS5)
    if (pthread_attr_init(&attr) == 0) {   // libthr copies into an attr that is already initialised
        const bool got = pthread_attr_get_np(pthread_self(), &attr) == 0;
#else
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        const bool got = true;
#endif
        void* addr = nullptr;
        size_t size = 0;
        if (got && pthread_attr_getstack(&attr, &addr, &size) == 0 && addr && size) {
            lo = reinterpret_cast<uintptr_t>(addr);
            hi = lo + size;
        }
        pthread_attr_destroy(&attr);
    }
#endif
    if (low) *low = lo;
    if (high) *high = hi;
}

void Sleep(DWORD ms) {
    if (ms == 0) {
        sched_yield();
        return;
    }
    struct timespec ts{static_cast<time_t>(ms / 1000), static_cast<long>(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

DWORD SleepEx(DWORD ms, BOOL) {
    Sleep(ms);
    return 0;
}

BOOL SwitchToThread(void) { return sched_yield() == 0 ? TRUE : FALSE; }

HANDLE OpenProcess(DWORD, BOOL, DWORD pid) {
    if (pid == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    // A foreign pid can only be probed, not waited on: fs_journal.cpp uses this for "is the writer still alive".
    if (pid != static_cast<DWORD>(getpid()) && ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    return new ProcessObj(pid);
}

HANDLE OpenThread(DWORD, BOOL, DWORD tid) {
    if (tid == self_tid()) {
        ThreadObj* t = self_thread();
        retain(t);
        return t;
    }
    {
        std::lock_guard<std::mutex> lk(known_mu());
        for (ThreadObj* t : known()) {
            if (t->tid != tid) continue;
            retain(t);
            return t;
        }
    }
    SetLastError(ERROR_INVALID_PARAMETER);   // not a thread this process has given an id
    return nullptr;
}

namespace {
[[noreturn]] void end_process(UINT code) {
#if defined(NXRT_PS5)
    nxos_ps5_end_process(static_cast<int>(code));   // the title asks the shell to close it (os_ps5_signals.cpp)
#else
    std::fflush(nullptr);
    _exit(static_cast<int>(code));
#endif
}
}  // namespace

BOOL TerminateProcess(HANDLE, UINT code) { end_process(code); }

void ExitProcess(UINT code) { end_process(code); }

BOOL GetExitCodeProcess(HANDLE h, PDWORD code) {
    if (!code) return FALSE;
    auto* p = as<ProcessObj>(h, Kind::Process);
    if (!p) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    *code = STILL_ACTIVE;
    return TRUE;
}

DWORD GetProcessHandleCount(HANDLE, PDWORD count) {
    if (count) *count = 0;
    return TRUE;
}

BOOL GetExitCodeThread(HANDLE h, PDWORD code) {
    if (!code) return FALSE;
    auto* t = as<ThreadObj>(h, Kind::Thread);
    if (!t) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    // The shim keeps no per-thread exit code (a pthread returns void*), so a thread that has ended reports 0 and a running one
    // STILL_ACTIVE: the caller asks whether it ended (diag/hle_census.cpp), not what it returned.
    *code = t->exited.load(std::memory_order_acquire) ? 0u : STILL_ACTIVE;
    return TRUE;
}

// ==================================================================================================================
// threads
// ==================================================================================================================
namespace {

#if defined(__linux__)
// The main thread's stack, the Linux side of pkp.exe's /STACK:134217728: the host main thread runs the guest's main thread and
// lifted code nests deeply. Linux grows the main stack up to RLIMIT_STACK (8 MiB on SteamOS and most desktops) and ignores the
// PT_GNU_STACK size the link writes; it keeps at least 128 MiB free below the stack for that growth, so raising the soft limit
// before main() is enough. glibc sized its default thread stack from the limit before this runs, so other threads keep theirs.
// A hard limit below 128 MiB caps it there. macOS takes the size from the executable's LC_MAIN (-stack_size).
// From Dittobyte/Recompia#546 (game-build/src/pkp_host_stack_linux.cpp there).
[[gnu::constructor]] void raise_main_stack() {
    constexpr rlim_t kMainStack = 134217728;
    rlimit rl{};
    if (getrlimit(RLIMIT_STACK, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur >= kMainStack) return;
    rl.rlim_cur = rl.rlim_max == RLIM_INFINITY || rl.rlim_max >= kMainStack ? kMainStack : rl.rlim_max;
    setrlimit(RLIMIT_STACK, &rl);
}
#endif

struct StartBox {
    PTHREAD_START_ROUTINE fn = nullptr;
    LPVOID arg = nullptr;
    ThreadObj* self = nullptr;
};

void apply_priority(ThreadObj* t) {
#if defined(__APPLE__)
    if (t->th != pthread_self()) return;   // QoS is set from the thread itself
    const int p = t->priority.load(std::memory_order_relaxed);
    qos_class_t q = QOS_CLASS_DEFAULT;
    if (p >= 15) q = QOS_CLASS_USER_INTERACTIVE;
    else if (p >= 2) q = QOS_CLASS_USER_INITIATED;
    else if (p >= 0) q = QOS_CLASS_DEFAULT;
    else if (p >= -2) q = QOS_CLASS_UTILITY;
    else q = QOS_CLASS_BACKGROUND;
    pthread_set_qos_class_self_np(q, 0);
#else
    (void)t;
#endif
}

void* thread_trampoline(void* p) {
    StartBox box = *static_cast<StartBox*>(p);
    delete static_cast<StartBox*>(p);
    nxos_install_altstack();   // so a fault on this thread is reportable even when its stack is exhausted
    t_tid = box.self->tid;
    t_self = box.self;
    know(box.self);
    pthread_setspecific(thread_keys().started, box.self);   // off the list when the thread is gone, whichever way it ends
#if defined(NXOS_SIGNAL_STOP)
    note_stop_target(box.self);   // after the key: the stop's handler finds the thread through it
#endif
    box.self->started.store(true, std::memory_order_release);

    // CREATE_SUSPENDED: the creator fills the guest Ctx before the thread may run (kernel/thread.cpp:146).
    if (box.self->suspend.load(std::memory_order_acquire) > 0) {
        pthread_mutex_lock(&box.self->mu);
        while (box.self->suspend.load(std::memory_order_relaxed) > 0)
            pthread_cond_wait(&box.self->cv, &box.self->mu);
        pthread_mutex_unlock(&box.self->mu);
    }
    apply_priority(box.self);

    if (box.fn) box.fn(box.arg);

    mark_ended(box.self);   // exited, with the CPU time it used
    wait_note();
    t_self = nullptr;
    release(box.self);
    return nullptr;
}

}  // namespace

size_t nxos_thread_stack_bytes(size_t want) {
#if defined(NXRT_PS5)
    // Below the main thread's 2 MiB, so the platform layer's pthread_create places it (nx_os_thread.h).
    constexpr size_t kCap = (2u << 20) - (64u << 10);
    if (want <= kCap) return want;
    static std::atomic<bool> told{false};
    if (!told.exchange(true))   // the shim sits below the runtime's log; stderr reaches klog (os_ps5_title.cpp)
        std::fprintf(stderr, "nxos: thread stacks: %zu KiB asked, 2 MiB of direct memory given (the PS5 caps every runtime thread's stack)\n",
                     want >> 10);
    return kCap;
#else
    return want;
#endif
}

HANDLE CreateThread(void*, SIZE_T stack, PTHREAD_START_ROUTINE start, LPVOID arg, DWORD flags, DWORD* tid) {
    auto* t = new ThreadObj();
    t->tid = g_next_tid.fetch_add(1, std::memory_order_relaxed);
    if (flags & CREATE_SUSPENDED) t->suspend.store(1, std::memory_order_relaxed);
    if (tid) *tid = t->tid;

    // Two references: the handle the caller gets, and the one the running thread holds until its trampoline returns.
    // Without the second, a CloseHandle right after CreateThread would free the object the thread is still writing to.
    retain(t);
    auto* box = new StartBox{start, arg, t};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (stack) pthread_attr_setstacksize(&attr, nxos_thread_stack_bytes(std::max<size_t>(stack, 64u << 10)));
    const int rc = pthread_create(&t->th, &attr, thread_trampoline, box);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        delete box;
        release(t);   // the running-thread reference
        release(t);   // the handle reference
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        if (tid) *tid = 0;
        return nullptr;
    }
    return t;
}

BOOL SetThreadPriority(HANDLE h, int priority) {
    if (h == reinterpret_cast<HANDLE>(static_cast<intptr_t>(kPseudoThread))) {
        ThreadObj* t = self_thread();
        t->priority.store(priority, std::memory_order_relaxed);
        apply_priority(t);
        return TRUE;
    }
    auto* t = as<ThreadObj>(h, Kind::Thread);
    if (!t) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    t->priority.store(priority, std::memory_order_relaxed);
    apply_priority(t);
    return TRUE;
}

int GetThreadPriority(HANDLE h) {
    if (h == reinterpret_cast<HANDLE>(static_cast<intptr_t>(kPseudoThread))) return self_thread()->priority.load();
    auto* t = as<ThreadObj>(h, Kind::Thread);
    if (!t) {
        SetLastError(ERROR_INVALID_HANDLE);
        return THREAD_PRIORITY_ERROR_RETURN_VALUE;
    }
    return t->priority.load();
}

BOOL SetThreadPriorityBoost(HANDLE, BOOL) { return TRUE; }   // no dynamic priority boost to turn off

DWORD_PTR SetThreadAffinityMask(HANDLE, DWORD_PTR) {
    // macOS has no affinity API: thread_policy_set(THREAD_AFFINITY_POLICY) is a hint at best and has been reported to
    // hurt on Apple Silicon, where the scheduler already migrates between P and E cores. Returning the mask the caller
    // "had" keeps sched_apply on its happy path; the guest's core pinning degrades to a preference the host ignores.
    return 1;
}

BOOL GetProcessAffinityMask(HANDLE, PDWORD_PTR proc_mask, PDWORD_PTR sys_mask) {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    const DWORD_PTR all = (n > 0 && n < 64) ? ((static_cast<DWORD_PTR>(1) << n) - 1) : ~static_cast<DWORD_PTR>(0);
    if (proc_mask) *proc_mask = all;
    if (sys_mask) *sys_mask = all;
    return TRUE;
}

namespace {
DWORD g_priority_class = NORMAL_PRIORITY_CLASS;
}

BOOL SetPriorityClass(HANDLE, DWORD cls) {
    g_priority_class = cls;
    return TRUE;
}

DWORD GetPriorityClass(HANDLE) { return g_priority_class; }

BOOL SetProcessInformation(HANDLE, int, LPVOID, DWORD) {
    // Windows 11's EcoQoS and its timer-resolution floor have no macOS counterpart: there is no per-process power state
    // to set, and the scheduler is not on a tick. sched.cpp logs the failure once and moves on, which is the truth.
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

#if defined(__APPLE__)
// The mach port of a thread the shim knows, for thread_suspend/thread_get_state. MACH_PORT_NULL when it is gone.
mach_port_t mach_thread_of(ThreadObj* t) {
    if (!t || !t->started.load(std::memory_order_acquire) || t->exited.load(std::memory_order_acquire)) return MACH_PORT_NULL;
    return pthread_mach_thread_np(t->th);
}
#endif

DWORD SuspendThread(HANDLE h) {
    auto* t = as<ThreadObj>(h, Kind::Thread);
    if (!t) {
        SetLastError(ERROR_INVALID_HANDLE);
        return static_cast<DWORD>(-1);
    }
#if defined(__APPLE__)
    // thread_suspend on the mach port: the diag sampler and the freeze watchdog then read a stopped register set, which is
    // what GetThreadContext needs (thread_get_state fails on a running thread).
    const mach_port_t mt = mach_thread_of(t);
    if (mt == MACH_PORT_NULL || thread_suspend(mt) != KERN_SUCCESS) {
        SetLastError(ERROR_INVALID_HANDLE);
        return static_cast<DWORD>(-1);
    }
    return static_cast<DWORD>(t->suspend.fetch_add(1, std::memory_order_relaxed));
#elif defined(NXOS_SIGNAL_STOP)
    // a running thread stops in the stop signal's handler (os_posix_suspend.cpp)
    DWORD prev = 0;
    if (!signal_suspend(t, &prev)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return static_cast<DWORD>(-1);
    }
    return prev;
#else
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return static_cast<DWORD>(-1);
#endif
}

DWORD ResumeThread(HANDLE h) {
    auto* t = as<ThreadObj>(h, Kind::Thread);
    if (!t) {
        SetLastError(ERROR_INVALID_HANDLE);
        return static_cast<DWORD>(-1);
    }
#if defined(__APPLE__)
    if (const int n = t->suspend.load(std::memory_order_relaxed); n > 0) {
        if (const mach_port_t mt = mach_thread_of(t); mt != MACH_PORT_NULL) thread_resume(mt);
        return static_cast<DWORD>(t->suspend.fetch_sub(1, std::memory_order_relaxed) - 1);
    }
    return 0;
#else
#if defined(NXOS_SIGNAL_STOP)
    if (DWORD stopped = 0; signal_resume(t, &stopped)) return stopped;   // stopped by SuspendThread (os_posix_suspend.cpp)
#endif
    const int prev = t->suspend.load(std::memory_order_relaxed);
    if (prev > 0) {
        pthread_mutex_lock(&t->mu);
        t->suspend.store(prev - 1, std::memory_order_relaxed);
        pthread_cond_broadcast(&t->cv);
        pthread_mutex_unlock(&t->mu);
    }
    return static_cast<DWORD>(prev);
#endif
}

void ExitThread(DWORD) {
    if (t_self) {
        mark_ended(t_self);   // the CPU time it used; the key's destructor takes it off the list
        wait_note();
    }
    t_self = nullptr;   // the trampoline's reference is not dropped on this path: the object outlives the thread
    pthread_exit(nullptr);
}

void nxos_thread_allow_stop(void) {
#if defined(NXRT_PS5)
    self_thread()->sig_ready.store(true, std::memory_order_release);   // after note_stop_target: sig_th is set
#endif
}

BOOL GetThreadContext(HANDLE h, LPCONTEXT ctx) {
    if (!ctx) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::memset(ctx, 0, sizeof *ctx);
    auto* t = as<ThreadObj>(h, Kind::Thread);
    if (!t) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
#if defined(__APPLE__) && defined(__aarch64__)
    // The caller suspended the thread (SuspendThread): thread_get_state fails on a running one.
    const mach_port_t mt = mach_thread_of(t);
    if (mt == MACH_PORT_NULL) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    arm_thread_state64_t st{};
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(mt, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &count) != KERN_SUCCESS) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    for (int i = 0; i < 29; i++) ctx->x[i] = st.__x[i];
    ctx->fp = st.__fp;
    ctx->lr = st.__lr;
    ctx->sp = st.__sp;
    ctx->pc = st.__pc;
    ctx->Cpsr = st.__cpsr;
    ctx->ContextFlags = 0x00100007u;   // CONTEXT_ARM64 | CONTROL | INTEGER | FLOATING_POINT: the whole file is there
    return TRUE;
#elif defined(NXOS_SIGNAL_STOP)
    // the registers its stop signal's handler saved: the caller suspended it first (os_posix_suspend.cpp)
    if (!signal_context(t, ctx)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    return TRUE;
#else
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
#endif
}

BOOL SetThreadContext(HANDLE, const CONTEXT*) {
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

#endif  // !_WIN32
