// SPDX-License-Identifier: GPL-3.0-or-later
// os_posix_sync.cpp: synchronisation for src/os/nx_os.h -- SRWLOCK, CONDITION_VARIABLE, CRITICAL_SECTION, and the waitable
// objects: WaitForSingleObject / WaitForMultipleObjects, events, (named) mutexes and semaphores. SRWLOCK and CONDITION_VARIABLE
// sleep on their own words (nxos_word_wait, os_posix_word_wait.cpp); every wait on a waitable object follows the one rule at the
// top of os_posix.cpp: an atomic predicate per object, one process-wide condition variable. Waitable timers are in
// os_posix_time.cpp.
#include "nx_os_internal.h"

#if !defined(_WIN32)

#include <errno.h>
#include <intrin.h>   // the shim's spin hint (compat/intrin.h)
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

using namespace nxos;

// ==================================================================================================================
// SRWLOCK: a reader/writer lock in two words, the futex RwLock of Rust's standard library (library/std/src/sys/sync/rwlock/futex.rs,
// MIT: THIRD_PARTY_NOTICES.md) without its downgrade.
//
// `state`: bits 0..29 the holders (the number of readers; kWriteLocked, all of them set, for the one writer), bit 30 readers wait,
// bit 31 writers wait. A free lock is taken with one compare-exchange and released with one fetch_sub, and the release makes a
// system call only when a waiting bit is set. Readers wait on `state` itself; writers wait on `notify`, which a release adds one to
// before it wakes one writer, so a writer that read `notify` before it went to sleep cannot miss that wake. When writers wait, new
// readers wait too (no writer starves behind a stream of readers), and a release wakes one writer and leaves the readers asleep,
// or, with no writer waiting, wakes every reader. A thread that finds the lock taken spins first (kSpinRounds): the runtime's locks
// are held for well under a microsecond (the kernel lock g_k: a few queue operations), and a park and wake-up cost ten
// microseconds and two system calls. Unlike Rust's, a writer keeps spinning while other writers sleep and takes the lock the moment
// it is free, ahead of the one being woken: the waiting bit stays set after a woken writer took the lock (other writers may still
// sleep), so stopping at it would send every thread that came during that hold to sleep without spinning. Win32's SRW locks are
// neither fair nor FIFO either; a sleeping writer is woken at every release that finds it waiting, and competes again.
//
// The Win32 contract the runtime uses: exclusive and shared modes, not recursive, released by the thread that took it (not
// checked), and a condition variable sleeps with the lock held exclusively or shared (below).
// ==================================================================================================================
namespace {

constexpr uint32_t kReadLocked = 1;
constexpr uint32_t kHolders = (1u << 30) - 1;
constexpr uint32_t kWriteLocked = kHolders;
constexpr uint32_t kMaxReaders = kHolders - 1;
constexpr uint32_t kReadersWaiting = 1u << 30;
constexpr uint32_t kWritersWaiting = 1u << 31;

// Rounds of spin hint plus a load of the lock word before a contended acquire sleeps. A `pause` is some tens of cycles on Zen 2 (the
// PS5, the Steam Deck), so 128 rounds are roughly 2 to 4 us at 3.5 GHz: several holds of the kernel lock, far below a park and
// wake-up. The PS5 runs the game on about 4 of its 16 hardware threads, so the holder is running and a spinner takes no time from
// other work. An arm64 `yield` is close to free (4096 rounds take about 1.5 us on an Apple M-series core).
#if defined(__aarch64__) || defined(__arm64__)
constexpr int kSpinRounds = 4096;
#else
constexpr int kSpinRounds = 128;
#endif

bool unlocked(uint32_t s) { return (s & kHolders) == 0; }
bool write_locked(uint32_t s) { return (s & kHolders) == kWriteLocked; }
bool writers_waiting(uint32_t s) { return (s & kWritersWaiting) != 0; }
bool readers_waiting(uint32_t s) { return (s & kReadersWaiting) != 0; }
// Not while anyone waits, even when free: a release that found waiters may be waking a writer, which goes first.
bool read_lockable(uint32_t s) { return (s & kHolders) < kMaxReaders && !readers_waiting(s) && !writers_waiting(s); }

uint32_t load(const uint32_t* w) { return __atomic_load_n(w, __ATOMIC_RELAXED); }
// On failure *expected is the word's value, as compare_exchange gives it.
bool cas_weak(uint32_t* w, uint32_t* expected, uint32_t desired, int order) {
    return __atomic_compare_exchange_n(w, expected, desired, true, order, __ATOMIC_RELAXED);
}
bool cas(uint32_t* w, uint32_t* expected, uint32_t desired) {
    return __atomic_compare_exchange_n(w, expected, desired, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

template <class Done>
uint32_t spin_until(const uint32_t* state, Done done) {
    for (int i = 0;; i++) {
        const uint32_t s = load(state);
        if (done(s) || i == kSpinRounds) return s;
        nxos_spin_hint();
    }
}
uint32_t spin_write(SRWLOCK* l) {
    return spin_until(&l->state, [](uint32_t s) { return unlocked(s); });
}
// A reader stops at once when the lock is read-held: either it can join, or a writer waits and it must sleep behind it.
uint32_t spin_read(SRWLOCK* l) {
    return spin_until(&l->state, [](uint32_t s) { return !write_locked(s); });
}

// True when a writer asleep on `notify` was woken; false when none was or the host does not say (the PS5), and then the caller
// wakes the readers too.
bool wake_writer(SRWLOCK* l) {
    __atomic_fetch_add(&l->notify, 1, __ATOMIC_RELEASE);
    return nxos_word_wake_one(&l->notify) > 0;
}

// After a release left the lock free with waiters (s). A thread that takes the lock in the meantime wakes them at its own release.
__attribute__((noinline)) void wake_writer_or_readers(SRWLOCK* l, uint32_t s) {
    if (s == kWritersWaiting) {
        if (cas(&l->state, &s, 0)) {
            wake_writer(l);
            return;
        }
        // s: readers may have started waiting too
    }
    if (s == (kReadersWaiting | kWritersWaiting)) {
        if (!cas(&l->state, &s, kReadersWaiting)) return;   // taken: its release wakes them
        if (wake_writer(l)) return;
        s = kReadersWaiting;
    }
    if (s == kReadersWaiting && cas(&l->state, &s, 0)) nxos_word_wake_all(&l->state);
}

__attribute__((noinline)) void write_contended(SRWLOCK* l) {
    uint32_t s = spin_write(l);
    uint32_t keep_waiting = 0;   // once this thread slept, others may sleep too: the bit stays set when it takes the lock
    for (;;) {
        if (unlocked(s)) {
            if (cas_weak(&l->state, &s, s | kWriteLocked | keep_waiting, __ATOMIC_ACQUIRE)) return;
            continue;
        }
        if (!writers_waiting(s) && !cas(&l->state, &s, s | kWritersWaiting)) continue;
        keep_waiting = kWritersWaiting;
        // `notify` before `state`: a release after this read changes `notify`, and the wait below returns at once.
        const uint32_t seen = __atomic_load_n(&l->notify, __ATOMIC_ACQUIRE);
        s = load(&l->state);
        if (unlocked(s) || !writers_waiting(s)) continue;
        nxos_word_wait(&l->notify, seen, -1);
        s = spin_write(l);
    }
}

__attribute__((noinline)) void read_contended(SRWLOCK* l) {
    uint32_t s = spin_read(l);
    for (;;) {
        if (read_lockable(s)) {
            if (cas_weak(&l->state, &s, s + kReadLocked, __ATOMIC_ACQUIRE)) return;
            continue;
        }
        if ((s & kHolders) == kMaxReaders) {
            std::fprintf(stderr, "nxos: SRWLOCK %p: %u readers, the most it counts\n", static_cast<void*>(l), kMaxReaders);
            abort();
        }
        if (!readers_waiting(s) && !cas(&l->state, &s, s | kReadersWaiting)) continue;
        nxos_word_wait(&l->state, s | kReadersWaiting, -1);
        s = spin_read(l);
    }
}

int64_t mono_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

struct CsImpl {
    pthread_mutex_t mu;
};

pthread_mutex_t g_cs_init_mu = PTHREAD_MUTEX_INITIALIZER;

CsImpl* cs_get(CRITICAL_SECTION* cs) {
    CsImpl* impl = static_cast<CsImpl*>(__atomic_load_n(&cs->impl, __ATOMIC_ACQUIRE));
    if (impl) return impl;
    pthread_mutex_lock(&g_cs_init_mu);
    impl = static_cast<CsImpl*>(cs->impl);
    if (!impl) {
        impl = new CsImpl();
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&impl->mu, &attr);
        pthread_mutexattr_destroy(&attr);
        __atomic_store_n(&cs->impl, impl, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_cs_init_mu);
    return impl;
}

}  // namespace

void InitializeSRWLock(PSRWLOCK lock) {
    __atomic_store_n(&lock->state, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&lock->notify, 0, __ATOMIC_RELAXED);
}

void AcquireSRWLockExclusive(PSRWLOCK lock) {
    uint32_t s = 0;
    if (!cas_weak(&lock->state, &s, kWriteLocked, __ATOMIC_ACQUIRE)) write_contended(lock);
}

void ReleaseSRWLockExclusive(PSRWLOCK lock) {
    const uint32_t s = __atomic_sub_fetch(&lock->state, kWriteLocked, __ATOMIC_RELEASE);
    if (readers_waiting(s) || writers_waiting(s)) wake_writer_or_readers(lock, s);
}

void AcquireSRWLockShared(PSRWLOCK lock) {
    uint32_t s = load(&lock->state);
    if (!read_lockable(s) || !cas_weak(&lock->state, &s, s + kReadLocked, __ATOMIC_ACQUIRE)) read_contended(lock);
}

void ReleaseSRWLockShared(PSRWLOCK lock) {
    const uint32_t s = __atomic_sub_fetch(&lock->state, kReadLocked, __ATOMIC_RELEASE);
    // Readers wait on a read-held lock only behind a waiting writer: the last reader out wakes the writer.
    if (unlocked(s) && writers_waiting(s)) wake_writer_or_readers(lock, s);
}

BOOLEAN TryAcquireSRWLockExclusive(PSRWLOCK lock) {
    uint32_t s = load(&lock->state);
    while (unlocked(s))
        if (cas_weak(&lock->state, &s, s | kWriteLocked, __ATOMIC_ACQUIRE)) return 1;
    return 0;
}

BOOLEAN TryAcquireSRWLockShared(PSRWLOCK lock) {
    uint32_t s = load(&lock->state);
    while (read_lockable(s))
        if (cas_weak(&lock->state, &s, s + kReadLocked, __ATOMIC_ACQUIRE)) return 1;
    return 0;
}

// ==================================================================================================================
// CONDITION_VARIABLE: a wake count (`seq`) and the number of sleepers (`waiters`)
//
// A sleeper counts itself in `waiters`, reads `seq` while it still holds the lock, releases the lock and sleeps while `seq` holds
// what it read; a wake adds one to `seq` and wakes one or all of the sleepers when `waiters` is not zero. No wake is lost: a waker
// that changed the caller's condition under the lock did so before the sleeper took the lock (the sleeper then does not sleep) or
// after it read `seq` (so `seq` differs, and the host's compare-and-sleep returns at once). The sleeper's count-then-read and the
// waker's add-then-read are sequentially consistent, so a waker that reads `waiters` as 0 added to `seq` before the sleeper read it.
// A sleeper leaves only when `seq` changed or its time ran out: an early return of the host's wait (a signal: the sampler's stop
// signal, os_posix_suspend.cpp) sleeps again. As on Win32 a wake may end more than one sleep: every caller re-checks its condition
// under the lock (kernel_sync.cpp sleep_locked).
// ==================================================================================================================
void InitializeConditionVariable(PCONDITION_VARIABLE cv) {
    __atomic_store_n(&cv->seq, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&cv->waiters, 0, __ATOMIC_RELAXED);
}

BOOL SleepConditionVariableSRW(PCONDITION_VARIABLE cv, PSRWLOCK lock, DWORD ms, ULONG flags) {
    const bool shared = (flags & CONDITION_VARIABLE_LOCKMODE_SHARED) != 0;
    const uint32_t s = load(&lock->state);
    if (shared ? unlocked(s) || write_locked(s) : !write_locked(s)) {
        // Not held in the mode the flags name: the Win32 contract is broken at the call site. Releasing the lock would corrupt
        // it, so report failure instead of pretending.
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const int64_t end = ms == INFINITE ? 0 : mono_ns() + static_cast<int64_t>(ms) * 1000000;
    __atomic_fetch_add(&cv->waiters, 1, __ATOMIC_SEQ_CST);
    const uint32_t seen = __atomic_load_n(&cv->seq, __ATOMIC_SEQ_CST);
    if (shared) ReleaseSRWLockShared(lock);
    else ReleaseSRWLockExclusive(lock);

    bool timed_out = false;
    while (__atomic_load_n(&cv->seq, __ATOMIC_ACQUIRE) == seen) {
        int64_t left = -1;
        if (ms != INFINITE && (left = end - mono_ns()) <= 0) {
            timed_out = true;
            break;
        }
        nxos_word_wait(&cv->seq, seen, left);
    }
    __atomic_fetch_sub(&cv->waiters, 1, __ATOMIC_RELAXED);

    if (shared) AcquireSRWLockShared(lock);
    else AcquireSRWLockExclusive(lock);
    if (timed_out) {
        SetLastError(ERROR_TIMEOUT);
        return FALSE;
    }
    return TRUE;
}

BOOL SleepConditionVariableCS(PCONDITION_VARIABLE, PCRITICAL_SECTION, DWORD) {
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

void WakeConditionVariable(PCONDITION_VARIABLE cv) {
    __atomic_fetch_add(&cv->seq, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&cv->waiters, __ATOMIC_SEQ_CST) != 0) nxos_word_wake_one(&cv->seq);
}

void WakeAllConditionVariable(PCONDITION_VARIABLE cv) {
    __atomic_fetch_add(&cv->seq, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&cv->waiters, __ATOMIC_SEQ_CST) != 0) nxos_word_wake_all(&cv->seq);
}

// ==================================================================================================================
// CRITICAL_SECTION (the vendored Link Play module only)
// ==================================================================================================================
void InitializeCriticalSection(PCRITICAL_SECTION cs) { (void)cs_get(cs); }
void EnterCriticalSection(PCRITICAL_SECTION cs) { pthread_mutex_lock(&cs_get(cs)->mu); }
void LeaveCriticalSection(PCRITICAL_SECTION cs) { pthread_mutex_unlock(&cs_get(cs)->mu); }
BOOL TryEnterCriticalSection(PCRITICAL_SECTION cs) { return pthread_mutex_trylock(&cs_get(cs)->mu) == 0 ? TRUE : FALSE; }
void DeleteCriticalSection(PCRITICAL_SECTION) {}

// ==================================================================================================================
// waitable objects
// ==================================================================================================================
namespace {

DWORD wait_any(const HANDLE* handles, DWORD count, BOOL all, DWORD ms) {
    if (!handles || count == 0 || count > MAXIMUM_WAIT_OBJECTS) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }
    Obj* objs[MAXIMUM_WAIT_OBJECTS];
    for (DWORD i = 0; i < count; i++) {
        objs[i] = as_obj(handles[i]);
        if (!objs[i]) {
            SetLastError(ERROR_INVALID_HANDLE);
            return WAIT_FAILED;
        }
    }

    struct timespec dl{};
    const bool timed = ms != INFINITE;
    if (timed) make_deadline(&dl, ms);

    for (;;) {
        bool ready = all != FALSE;
        DWORD hit = 0;
        bool any = false;
        for (DWORD i = 0; i < count; i++) {
            const bool s = signaled_of(objs[i]);
            if (s) {
                any = true;
                hit = i;
            }
            if (all) ready = ready && s;
        }
        if (all ? ready : any) {
            if (all) {
                for (DWORD i = 0; i < count; i++) consume(objs[i]);
                return WAIT_OBJECT_0;
            }
            consume(objs[hit]);
            return WAIT_OBJECT_0 + hit;
        }
        if (timed && past(dl)) return WAIT_TIMEOUT;

        pthread_mutex_lock(&g_wait_mu);
        // Re-check under the mutex: a signal that landed between the check above and this lock broadcast before we
        // took it, so the predicate read here is the one that broadcast belongs to.
        ready = all != FALSE;
        any = false;
        for (DWORD i = 0; i < count; i++) {
            const bool s = signaled_of(objs[i]);
            if (all) ready = ready && s;
            else if (s) any = true;
        }
        if (!(all ? ready : any)) {
            if (timed) pthread_cond_timedwait(&g_wait_cv, &g_wait_mu, &dl);
            else pthread_cond_wait(&g_wait_cv, &g_wait_mu);
        }
        pthread_mutex_unlock(&g_wait_mu);
    }
}

}  // namespace

DWORD WaitForSingleObject(HANDLE h, DWORD ms) { return wait_any(&h, 1, FALSE, ms); }
DWORD WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL) { return wait_any(&h, 1, FALSE, ms); }
DWORD WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL all, DWORD ms) {
    return wait_any(handles, count, all, ms);
}
DWORD WaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, BOOL all, DWORD ms, BOOL) {
    return wait_any(handles, count, all, ms);
}

HANDLE nxos_create_event(const char* name, BOOL manual_reset, BOOL initial) {
    (void)name;   // the two named uses are single-process slot mutexes; see nxos_create_mutex
    auto* e = new EventObj(manual_reset != FALSE);
    e->signaled.store(initial != FALSE, std::memory_order_relaxed);
    return e;
}

HANDLE CreateEventA(void*, BOOL manual_reset, BOOL initial, LPCSTR name) {
    return nxos_create_event(name, manual_reset, initial);
}

BOOL SetEvent(HANDLE h) {
    auto* w = as<Waitable>(h, Kind::Event);
    if (!w) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    w->signaled.store(true, std::memory_order_release);
    w->epoch.fetch_add(1);
    wait_note();
    return TRUE;
}

BOOL ResetEvent(HANDLE h) {
    auto* w = as<Waitable>(h, Kind::Event);
    if (!w) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    w->signaled.store(false, std::memory_order_release);
    w->epoch.fetch_add(1);
    return TRUE;
}

// Named mutexes: kernel/sched.cpp picks a scheduler slot through one and tests for ERROR_ALREADY_EXISTS; fs_journal.h
// RootLock opens and closes one around every save commit. A name stays in the list while a handle to it is open: the last
// CloseHandle takes it out under the list's lock, so a later create never finds a deleted object (it used to, and
// retained and returned freed memory from the second save commit on). Each name in the list also holds its claim in
// os_posix_named.cpp, which is what other processes see; it is dropped (the fd closed) under the same lock, so a create
// right after the last close claims afresh instead of meeting this process's old lock. Waiting and owning stay inside
// one process: a second process gets ERROR_ALREADY_EXISTS but its own mutex object.
namespace {
pthread_mutex_t g_named_mu = PTHREAD_MUTEX_INITIALIZER;
std::vector<std::pair<std::string, MutexObj*>> g_named_mutexes;
}  // namespace

namespace nxos {

void release_named_mutex(MutexObj* m) {
    pthread_mutex_lock(&g_named_mu);
    const bool last = m->refs.fetch_sub(1, std::memory_order_acq_rel) == 1;
    if (last) {
        for (auto it = g_named_mutexes.begin(); it != g_named_mutexes.end(); ++it)
            if (it->second == m) {
                g_named_mutexes.erase(it);
                break;
            }
        delete m;   // under the lock: its destructor closes the claim (see above)
    }
    pthread_mutex_unlock(&g_named_mu);
}

}  // namespace nxos

HANDLE nxos_create_mutex(const char* name, BOOL initial_owner) {
    auto* m = new MutexObj();
    if (name && *name) {
        m->name = name;
        pthread_mutex_lock(&g_named_mu);
        for (auto& kv : g_named_mutexes) {
            if (kv.first == m->name) {
                retain(kv.second);
                delete m;
                pthread_mutex_unlock(&g_named_mu);
                SetLastError(ERROR_ALREADY_EXISTS);
                return kv.second;
            }
        }
        bool others = false;
        m->claim_fd = named_claim(m->name, &others);
        g_named_mutexes.emplace_back(m->name, m);
        pthread_mutex_unlock(&g_named_mu);
        if (others) {   // as Win32: the mutex existed, so initial ownership is not given
            m->signaled.store(true, std::memory_order_release);
            SetLastError(ERROR_ALREADY_EXISTS);
            return m;
        }
        SetLastError(ERROR_SUCCESS);   // as Win32: a caller testing for ERROR_ALREADY_EXISTS must not see an older error
    }
    if (initial_owner) {
        pthread_mutex_lock(&m->mu);
        m->owner = self_tid();
        m->depth = 1;
        m->signaled.store(false, std::memory_order_release);
    } else {
        m->signaled.store(true, std::memory_order_release);   // unowned: the first wait takes it
    }
    return m;
}

BOOL ReleaseMutex(HANDLE h) {
    auto* m = as<MutexObj>(h, Kind::Mutex);
    if (!m) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (m->owner == self_tid()) {
        if (m->depth > 1) {
            --m->depth;   // one of the recursive acquisitions
            return TRUE;
        }
        m->owner = 0;
        m->depth = 0;
        pthread_mutex_unlock(&m->mu);
        m->signaled.store(true, std::memory_order_release);
        m->epoch.fetch_add(1);
        wait_note();   // wake the threads blocked on it: the cv is the only wake-up path
    }
    return TRUE;
}

HANDLE CreateSemaphoreW(void*, LONG initial, LONG max, LPCWSTR) {
    auto* s = new SemaphoreObj();
    s->count = initial;
    s->max = max;
    return s;
}

BOOL ReleaseSemaphore(HANDLE h, LONG release, PLONG previous) {
    auto* s = as<SemaphoreObj>(h, Kind::Semaphore);
    if (!s) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    pthread_mutex_lock(&s->mu);
    if (previous) *previous = s->count;
    s->count = std::min<long>(s->count + release, s->max);
    pthread_mutex_unlock(&s->mu);
    wait_note();
    return TRUE;
}

#endif  // !_WIN32
