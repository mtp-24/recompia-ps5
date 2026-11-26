// SPDX-License-Identifier: GPL-3.0-or-later
// os_posix_suspend.cpp: SuspendThread / ResumeThread / GetThreadContext for a running thread on Linux and the PS5, which the
// diagnostics that read another thread's registers rely on (diag/sampler.cpp, diag/watchdog.cpp). Neither has a documented call
// that stops a thread and hands back its registers (macOS uses mach's thread_suspend, os_posix_thread.cpp), so the suspender sends
// the thread a signal; the handler copies the registers out of its ucontext, publishes kStopped and waits on the state word until
// ResumeThread sets kRunning. The handler only touches atomics, the word wait and wake (nxos_word_wait, os_posix_word_wait.cpp: one
// system call each), errno (async-signal-safe) and the thread keys, through which it finds the thread's object without emulated
// TLS (thread_for_signal). A thread withdraws as it ends, before its exit frees its state (withdraw_stop_target, from mark_ended):
// under sig_mu, which the suspender holds from its check of the target to the end of the stop, it stops being a target and
// blocks the signal. So the signal only goes to a target that is still running its own code: never to a thread that ended, nor
// to one that was given its kernel thread id or pthread_t afterwards.
//   Linux  tgkill to the kernel thread id. tgkill rather than pthread_kill: a thread that exits between the check and the signal
//          makes tgkill fail with ESRCH, where pthread_kill on a finished detached thread is undefined.
//   PS5    pthread_kill (libkernel exports it, and no thr_kill). Only a thread that called nxos_thread_allow_stop (the guest
//          threads while a [prof] tool that stops threads is configured, diag/sampler.cpp) is signalled: FreeBSD ends a kevent wait with
//          EINTR whatever SA_RESTART says, and the platform layer's and the Vulkan driver's waits, which guest threads reach too
//          (nvnSyncWait, audio services), are not known to retry. The withdrawal above keeps the signal off a thread that reuses
//          a guest thread's pthread_t.
// SA_RESTART restarts the interrupted system calls that can be restarted; the rest see EINTR, which their callers already retry
// (Sleep, the wait plumbing). A thread that does not stop within kStopWaitNs is reported as not suspendable and left running.
#include "nx_os_internal.h"

#if defined(NXOS_SIGNAL_STOP)

#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>

#if defined(__linux__)
#include <sys/syscall.h>
#include <ucontext.h>
#else
#include "ps5platform/context.h"   // ucontext_t as the console lays it out (checked at compile time)
#endif

namespace nxos {
namespace {

enum : int { kRunning = 0, kAsked = 1, kStopped = 2 };

// How long SuspendThread waits for the handler. A thread that has the signal blocked, or is stopped in a debugger, is
// reported as not suspendable instead of stalling the sampler.
constexpr long kStopWaitNs = 100'000'000;

static_assert(sizeof(std::atomic<int>) == sizeof(int) && std::atomic<int>::is_always_lock_free,
              "the wait word is the atomic's storage");

// A real-time signal nothing else installs. On Linux SIGRTMIN already skips the ones glibc keeps for itself; on the PS5 (FreeBSD:
// SIGRTMIN is 65) libthr keeps SIGTHR (32) and SIGLIBRT (33), and SIGUSR1/SIGUSR2 are not free: SDL's FreeBSD console keyboard code,
// built into the title, can take them for VT switching.
int stop_signal() { return SIGRTMIN + 6; }

// Waits while *word == val, at most ns (< 0: no limit). Returns early on a wake, a signal or a spurious wake-up.
void word_wait(std::atomic<int>* word, int val, long ns) { nxos_word_wait(word, static_cast<uint32_t>(val), ns); }
void word_wake(std::atomic<int>* word) { nxos_word_wake_all(word); }

void save_registers(ThreadObj* t, const ucontext_t* uc) {
#if defined(NXRT_PS5)
    // FreeBSD's mcontext at the console's offset. CONTEXT is the arm64 register file on every POSIX target (nx_os.h): pc/sp/fp
    // carry rip/rsp/rbp (the stack walker follows the rbp chain, whose two-word records match arm64's), x[] the other integers.
    const auto& m = uc->uc_mcontext;
    const uint64_t general[] = {static_cast<uint64_t>(m.mc_rax), static_cast<uint64_t>(m.mc_rbx), static_cast<uint64_t>(m.mc_rcx),
                                static_cast<uint64_t>(m.mc_rdx), static_cast<uint64_t>(m.mc_rsi), static_cast<uint64_t>(m.mc_rdi),
                                static_cast<uint64_t>(m.mc_r8),  static_cast<uint64_t>(m.mc_r9),  static_cast<uint64_t>(m.mc_r10),
                                static_cast<uint64_t>(m.mc_r11), static_cast<uint64_t>(m.mc_r12), static_cast<uint64_t>(m.mc_r13),
                                static_cast<uint64_t>(m.mc_r14), static_cast<uint64_t>(m.mc_r15)};
    for (size_t i = 0; i < sizeof general / sizeof general[0]; i++) t->sig_x[i] = general[i];
    t->sig_pc = static_cast<uint64_t>(m.mc_rip);
    t->sig_sp = static_cast<uint64_t>(m.mc_rsp);
    t->sig_fp = static_cast<uint64_t>(m.mc_rbp);
    t->sig_lr = 0;
#elif defined(__x86_64__)
    // as above, from Linux's gregs
    const greg_t* g = uc->uc_mcontext.gregs;
    static constexpr int kGeneral[] = {REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RSI, REG_RDI, REG_R8,  REG_R9,
                                       REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    for (size_t i = 0; i < sizeof kGeneral / sizeof kGeneral[0]; i++) t->sig_x[i] = static_cast<uint64_t>(g[kGeneral[i]]);
    t->sig_pc = static_cast<uint64_t>(g[REG_RIP]);
    t->sig_sp = static_cast<uint64_t>(g[REG_RSP]);
    t->sig_fp = static_cast<uint64_t>(g[REG_RBP]);
    t->sig_lr = 0;
#elif defined(__aarch64__)
    const auto& m = uc->uc_mcontext;
    for (int i = 0; i < 29; i++) t->sig_x[i] = m.regs[i];
    t->sig_fp = m.regs[29];
    t->sig_lr = m.regs[30];
    t->sig_sp = m.sp;
    t->sig_pc = m.pc;
#else
    (void)t;
    (void)uc;
#endif
}

void on_stop_signal(int, siginfo_t*, void* uc) {
    const int saved_errno = errno;
    ThreadObj* t = thread_for_signal();
    if (t && t->sig_state.load(std::memory_order_acquire) == kAsked) {
        save_registers(t, static_cast<const ucontext_t*>(uc));
        int asked = kAsked;
        if (t->sig_state.compare_exchange_strong(asked, kStopped, std::memory_order_acq_rel)) {
            word_wake(&t->sig_state);
            while (t->sig_state.load(std::memory_order_acquire) == kStopped) word_wait(&t->sig_state, kStopped, -1);
        }
    }
    errno = saved_errno;
}

// False when the handler could not be installed: SuspendThread then fails at once instead of waiting out every stop.
bool install_handler() {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static bool ok = false;
    pthread_once(&once, [] {
        struct sigaction sa {};
        sa.sa_sigaction = on_stop_signal;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        // Everything else waits while the thread is parked, but the synchronous faults: a fault in the handler still reaches the
        // crash reporter (a blocked SIGSEGV raised by the thread itself would kill the process without a report).
        sigfillset(&sa.sa_mask);
        for (const int fault : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP}) sigdelset(&sa.sa_mask, fault);
        ok = sigaction(stop_signal(), &sa, nullptr) == 0;
        if (!ok)
            std::fprintf(stderr, "nxos: SuspendThread: the stop signal's handler was refused (errno %d): no thread can be stopped\n",
                         errno);
    });
    return ok;
}

long remaining_ns(const struct timespec& end) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (end.tv_sec - now.tv_sec) * 1'000'000'000L + (end.tv_nsec - now.tv_nsec);
}

// Sends t the stop signal: false when it did not go out (the thread is gone).
bool send_stop(ThreadObj* t) {
#if defined(__linux__)
    return syscall(SYS_tgkill, getpid(), t->sig_tid.load(std::memory_order_acquire), stop_signal()) == 0;
#else
    return pthread_kill(t->sig_th, stop_signal()) == 0;
#endif
}

// Signals t and waits for its handler to report kStopped. False (and t left running) when it does not stop in time.
bool stop(ThreadObj* t) {
    t->sig_state.store(kAsked, std::memory_order_release);
    if (!send_stop(t)) {
        t->sig_state.store(kRunning, std::memory_order_release);
        return false;
    }
    struct timespec end;
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_nsec += kStopWaitNs;
    end.tv_sec += end.tv_nsec / 1'000'000'000L;
    end.tv_nsec %= 1'000'000'000L;
    while (t->sig_state.load(std::memory_order_acquire) == kAsked) {
        const long left = remaining_ns(end);
        if (left <= 0) break;
        word_wait(&t->sig_state, kAsked, left);
    }
    int asked = kAsked;
    // the handler may stop the thread between the last check and this exchange: then it counts as stopped
    return !t->sig_state.compare_exchange_strong(asked, kRunning, std::memory_order_acq_rel);
}

bool can_signal(ThreadObj* t) {
#if defined(__linux__)
    return t->sig_tid.load(std::memory_order_acquire) != 0;
#else
    return t->sig_ready.load(std::memory_order_acquire);
#endif
}

}  // namespace

// A thread blocked in sig_mu here by a stop in progress takes the signal in that wait (an interruptible lock wait). Where its key
// still holds it (a thread the shim started, ending in its trampoline; ExitThread) the handler finds it and parks it: the suspender
// then releases sig_mu, and ResumeThread takes it again, which the parked thread does not hold. Where the key's destructor is
// the caller (an adopted thread's exit: thread_for_signal already reads null) the handler does nothing: the stop waits out
// kStopWaitNs, reports the thread as not suspendable and releases sig_mu, and the thread withdraws then.
void withdraw_stop_target(ThreadObj* t) {
    pthread_mutex_lock(&t->sig_mu);
#if defined(__linux__)
    t->sig_tid.store(0, std::memory_order_release);
#else
    t->sig_ready.store(false, std::memory_order_release);
#endif
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, stop_signal());
    pthread_sigmask(SIG_BLOCK, &set, nullptr);   // a stop that timed out before may still be pending: it stays pending
    pthread_mutex_unlock(&t->sig_mu);
}

void note_stop_target(ThreadObj* t) {
#if defined(__linux__)
    t->sig_tid.store(static_cast<pid_t>(syscall(SYS_gettid)), std::memory_order_release);
#else
    t->sig_th = pthread_self();   // sig_ready waits for nxos_thread_allow_stop
#endif
}

bool signal_suspend(ThreadObj* t, DWORD* prev) {
    if (!can_signal(t) || t->exited.load(std::memory_order_acquire) || t == thread_if_known()) return false;
    if (!install_handler()) return false;
    pthread_mutex_lock(&t->sig_mu);
    // again under the lock: a target that withdrew since the check above may already be gone
    const bool ok = t->sig_depth > 0 || (can_signal(t) && !t->exited.load(std::memory_order_acquire) && stop(t));
    if (ok) *prev = static_cast<DWORD>(t->sig_depth++);
    pthread_mutex_unlock(&t->sig_mu);
    return ok;
}

bool signal_resume(ThreadObj* t, DWORD* prev) {
    pthread_mutex_lock(&t->sig_mu);
    const bool mine = t->sig_depth > 0;
    if (mine) {
        *prev = static_cast<DWORD>(t->sig_depth--);
        if (t->sig_depth == 0) {
            t->sig_state.store(kRunning, std::memory_order_release);
            word_wake(&t->sig_state);
        }
    }
    pthread_mutex_unlock(&t->sig_mu);
    return mine;
}

bool signal_context(ThreadObj* t, CONTEXT* ctx) {
    if (t->sig_state.load(std::memory_order_acquire) != kStopped) return false;
    for (int i = 0; i < 29; i++) ctx->x[i] = t->sig_x[i];
    ctx->fp = t->sig_fp;
    ctx->lr = t->sig_lr;
    ctx->sp = t->sig_sp;
    ctx->pc = t->sig_pc;
    ctx->ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    return true;
}

}  // namespace nxos

#endif  // NXOS_SIGNAL_STOP
