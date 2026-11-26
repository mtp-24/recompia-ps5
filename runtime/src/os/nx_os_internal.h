// SPDX-License-Identifier: GPL-3.0-or-later
// nx_os_internal.h: the object model shared by the files of the POSIX shim (os_posix*.cpp). Internal to src/os -- the
// rest of the runtime only sees src/os/nx_os.h.
//
// One definition of Obj and one Kind enum, so that a HANDLE made by one file (a file handle from CreateFileW) can be
// passed to a function in another (CloseHandle). A per-file copy of these structs would compile and then be undefined
// behaviour, which is exactly the kind of bug that only shows up as a crash on a player's machine.
#pragma once

#include "nx_os.h"

#if !defined(_WIN32)

#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// SuspendThread / GetThreadContext on a running thread by a stop signal (os_posix_suspend.cpp): the hosts with no mach
// thread_suspend, Linux and the PS5.
#if defined(__linux__) || defined(NXRT_PS5)
#define NXOS_SIGNAL_STOP 1
#endif

namespace nxos {

constexpr uint32_t kObjMagic = 0x4E78506Fu;   // "NxPo"

enum class Kind : uint32_t {
    File = 1,
    Thread,
    Process,
    Event,
    Mutex,
    Semaphore,
    Timer,
    Section,
    Find,
    Snapshot,
    Module,
};

struct Obj {
    uint32_t magic = kObjMagic;
    Kind kind;
    std::atomic<int> refs{1};
    explicit Obj(Kind k) : kind(k) {}
    virtual ~Obj() = default;
};

// Anything WaitForSingleObject can wait on: an atomic predicate plus an epoch that every state change bumps.
struct Waitable : Obj {
    std::atomic<bool> signaled{false};
    std::atomic<uint64_t> epoch{0};
    explicit Waitable(Kind k) : Obj(k) {}
};

struct FileObj : Obj {
    int fd = -1;
    bool is_dir = false;
    explicit FileObj(int f, bool dir = false) : Obj(Kind::File), fd(f), is_dir(dir) {}
    ~FileObj() override {
        if (fd >= 0) ::close(fd);
    }
};

struct ThreadObj : Obj {
    pthread_t th{};
    DWORD tid = 0;
    std::atomic<bool> exited{false};
    std::atomic<bool> started{false};
    std::atomic<int> suspend{0};
    std::atomic<int> priority{0};
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    uint64_t cpu_ns = 0;            // the CPU time it used, once it has exited (under the known-threads lock, os_posix_thread.cpp)
    uint64_t created_ft = 0;        // FILETIME when it started (or first had a thread id)
    pthread_t self_th{};            // pthread_self() of the thread itself, and `running` once it is known (under the known-threads lock)
    bool running = false;
    std::atomic<uint64_t> published_ns{0};   // its own CPU time as it last recorded it (nxos_publish_thread_cpu), where no other thread can read it
#if defined(NXOS_SIGNAL_STOP)
    // SuspendThread on a running thread (os_posix_suspend.cpp): the stop signal's handler saves the registers here and
    // waits on `sig_state` until ResumeThread lets it go. `sig_depth` counts the SuspendThread calls while it is stopped.
    // The signal goes to `sig_tid`, the kernel thread id (Linux, tgkill), or to `sig_th` once `sig_ready` (the PS5,
    // pthread_kill). The thread sets them itself: sig_tid and sig_th when it starts (note_stop_target), sig_ready when it says
    // it may be stopped (nxos_thread_allow_stop, nx_os_thread.h). As it ends it clears sig_tid / sig_ready under sig_mu
    // (withdraw_stop_target), which a suspender holds from its check to the end of the stop.
    std::atomic<int> sig_state{0};
#if defined(__linux__)
    std::atomic<pid_t> sig_tid{0};
#else
    pthread_t sig_th{};
    std::atomic<bool> sig_ready{false};
#endif
    int sig_depth = 0;
    pthread_mutex_t sig_mu = PTHREAD_MUTEX_INITIALIZER;
    uint64_t sig_pc = 0, sig_sp = 0, sig_fp = 0, sig_lr = 0;
    uint64_t sig_x[29] = {};
#endif
    explicit ThreadObj() : Obj(Kind::Thread) {}
    ~ThreadObj() override {
        pthread_mutex_destroy(&mu);
        pthread_cond_destroy(&cv);
#if defined(NXOS_SIGNAL_STOP)
        pthread_mutex_destroy(&sig_mu);
#endif
    }
};

struct ProcessObj : Obj {
    DWORD pid = 0;
    explicit ProcessObj(DWORD p) : Obj(Kind::Process), pid(p) {}
};

struct EventObj : Waitable {
    bool manual = false;
    explicit EventObj(bool m) : Waitable(Kind::Event), manual(m) {}
};

struct MutexObj : Waitable {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    DWORD owner = 0;
    int depth = 0;
    std::string name;
    int claim_fd = -1;   // a named mutex's lock file, held shared while this process has the name open (os_posix_named.cpp)
    MutexObj() : Waitable(Kind::Mutex) {}
    ~MutexObj() override {
        if (claim_fd >= 0) ::close(claim_fd);
        pthread_mutex_destroy(&mu);
    }
};

struct SemaphoreObj : Waitable {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    long count = 0, max = 0;
    SemaphoreObj() : Waitable(Kind::Semaphore) {}
    ~SemaphoreObj() override { pthread_mutex_destroy(&mu); }
};

struct TimerObj : Waitable {
    bool manual = false;
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    pthread_t worker{};
    bool worker_started = false;
    bool stop = false;
    uint64_t due_ns = 0;
    uint64_t period_ns = 0;
    uint64_t generation = 0;
    TimerObj() : Waitable(Kind::Timer) {}
    // The worker owns the mutex and the condition variable while it waits on them, so it has to be joined before they
    // are destroyed: CloseHandle on a timer stops the worker first (os_posix.cpp).
    ~TimerObj() override {
        if (worker_started) {
            pthread_mutex_lock(&mu);
            stop = true;
            due_ns = 0;
            pthread_cond_broadcast(&cv);
            pthread_mutex_unlock(&mu);
            pthread_join(worker, nullptr);
        }
        pthread_mutex_destroy(&mu);
        pthread_cond_destroy(&cv);
    }
};

struct FindObj : Obj {
    std::string dir;
    std::vector<std::string> names;
    size_t at = 0;
    explicit FindObj() : Obj(Kind::Find) {}
};

struct SnapshotObj : Obj {
    std::vector<DWORD> tids;
    size_t at = 0;
    explicit SnapshotObj() : Obj(Kind::Snapshot) {}
};

struct ModuleObj : Obj {
    void* dl = nullptr;
    std::string path;
    explicit ModuleObj() : Obj(Kind::Module) {}
};

// ---- handle plumbing (os_posix.cpp) -------------------------------------------------------------------------------
// The two Win32 pseudo-handles, GetCurrentProcess() = (HANDLE)-1 and GetCurrentThread() = (HANDLE)-2: never objects.
constexpr DWORD kPseudoProcess = static_cast<DWORD>(-1);
constexpr DWORD kPseudoThread = static_cast<DWORD>(-2);

Obj* as_obj(HANDLE h);

template <typename T>
T* as(HANDLE h, Kind k) {
    Obj* o = as_obj(h);
    return o && o->kind == k ? static_cast<T*>(o) : nullptr;
}

void retain(Obj* o);
void release(Obj* o);
void release_named_mutex(MutexObj* m);   // release() of a named mutex: drops the name with the last handle (os_posix_sync.cpp)

// ---- names other processes see (os_posix_named.cpp) ---------------------------------------------------------------
// Holds `name` for this process until the returned fd is closed; *others = another process holds it too. -1 when no
// lock file can be made: the name then stays known to this process only.
int named_claim(const std::string& name, bool* others);

// ---- shared wait plumbing ----------------------------------------------------------------------------------------
// One process-wide condition variable and one mutex: see the comment at the top of os_posix.cpp.
extern pthread_mutex_t g_wait_mu;
extern pthread_cond_t g_wait_cv;
void wait_note();
void make_deadline(struct timespec* ts, DWORD ms);
bool past(const struct timespec& ts);
bool signaled_of(Obj* o);
void consume(Obj* o);

// ---- the calling thread (os_posix_thread.cpp) --------------------------------------------------------------------
DWORD self_tid();
ThreadObj* self_thread();   // the calling thread's object, created on first use
ThreadObj* thread_if_known();   // the calling thread's object, or nullptr; never allocates (callable from a signal handler)
// Every thread that has a thread id and has not ended (the snapshot, OpenThread), under known_mu(); each entry holds a reference.
std::mutex& known_mu();
std::vector<ThreadObj*>& known();
uint64_t thread_cpu_of(ThreadObj* t);   // its CPU time so far, ns (GetThreadTimes, QueryThreadCycleTime); takes known_mu()
#if defined(NXRT_PS5)
void touch_thread_locals();   // t_tid / t_self allocated now (emulated TLS), before the thread can fault (nxos_install_altstack)
#endif

#if defined(NXOS_SIGNAL_STOP)
// ---- stopping a running thread (os_posix_suspend.cpp) --------------------------------------------------------------
// SuspendThread / ResumeThread / GetThreadContext for a thread that is running: a signal stops it in its handler. *prev
// is the Win32 previous suspend count. signal_suspend: false when the thread is not running or did not stop in time;
// signal_resume: false when signal_suspend did not stop it (the caller's CREATE_SUSPENDED path applies);
// signal_context: false when it is not stopped.
bool signal_suspend(ThreadObj* t, DWORD* prev);
bool signal_resume(ThreadObj* t, DWORD* prev);
bool signal_context(ThreadObj* t, CONTEXT* ctx);
void note_stop_target(ThreadObj* t);   // on the thread itself, when it starts: where the stop signal is sent
void withdraw_stop_target(ThreadObj* t);   // on the thread itself, as it ends (mark_ended): no longer a target, the signal blocked
ThreadObj* thread_for_signal();        // the calling thread's object for the handler, without emulated TLS (os_posix_thread.cpp)
#endif

// ---- shared conversion helpers (os_posix.cpp) --------------------------------------------------------------------
uint64_t filetime_of(const struct timespec& ts);
void set_filetime(FILETIME* ft, uint64_t v);
std::string native_path(const char* p);   // backslashes to slashes

}  // namespace nxos

#endif  // !_WIN32
