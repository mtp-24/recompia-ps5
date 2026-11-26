// SPDX-License-Identifier: GPL-3.0-or-later
// nx_os_sync.h: part of src/os/nx_os.h for the POSIX build -- SRWLOCK, CONDITION_VARIABLE, CRITICAL_SECTION, events, mutexes, semaphores, waits and waitable timers (os_posix_sync.cpp, os_posix_time.cpp).
#pragma once

#if !defined(NX_OS_H_PARTS)
#error "nx_os_sync.h is a part of nx_os.h: include nx_os.h"
#endif

// ---- synchronisation primitives ----------------------------------------------------------------------------------
// SRWLOCK and CONDITION_VARIABLE are the size of a pointer, as on Win32, and all-zero storage is an unlocked lock and a
// condition variable nobody waits on: static storage zeroed by the loader, SRWLOCK_INIT, KThread::cv_storage (one void*).
// Each is two 32-bit words that threads sleep on with nxos_word_wait (os_posix_sync.cpp); nothing is allocated, so freeing
// one costs nothing either.
typedef struct {
    uint32_t state;    // the holders (readers, or the one writer) and whether readers or writers wait
    uint32_t notify;   // waiting writers sleep on it: one more per writer woken
} SRWLOCK, *PSRWLOCK, *LPSRWLOCK;
typedef struct {
    uint32_t seq;       // one more per wake: sleepers wait while it holds the value they read under the lock
    uint32_t waiters;   // threads in SleepConditionVariableSRW, counted before reading seq: a wake with none makes no call
} CONDITION_VARIABLE, *PCONDITION_VARIABLE, *LPCONDITION_VARIABLE;
typedef struct {
    void* impl;   // a recursive pthread mutex, made on first use (a Darwin pthread_mutex_t zeroed is not initialised)
} CRITICAL_SECTION, *PCRITICAL_SECTION, *LPCRITICAL_SECTION;

#define SRWLOCK_INIT {0, 0}
#define CONDITION_VARIABLE_INIT {0, 0}

void InitializeSRWLock(PSRWLOCK lock);
void AcquireSRWLockExclusive(PSRWLOCK lock);
void ReleaseSRWLockExclusive(PSRWLOCK lock);
void AcquireSRWLockShared(PSRWLOCK lock);
void ReleaseSRWLockShared(PSRWLOCK lock);
BOOLEAN TryAcquireSRWLockExclusive(PSRWLOCK lock);
BOOLEAN TryAcquireSRWLockShared(PSRWLOCK lock);
void InitializeConditionVariable(PCONDITION_VARIABLE cv);
BOOL SleepConditionVariableSRW(PCONDITION_VARIABLE cv, PSRWLOCK lock, DWORD ms, ULONG flags);
BOOL SleepConditionVariableCS(PCONDITION_VARIABLE cv, PCRITICAL_SECTION cs, DWORD ms);
void WakeConditionVariable(PCONDITION_VARIABLE cv);
void WakeAllConditionVariable(PCONDITION_VARIABLE cv);

#define CONDITION_VARIABLE_LOCKMODE_SHARED 0x1

// ---- the host's wait on a 4-byte word (os_posix_word_wait.cpp) ----------------------------------------------------
// Linux's futex, the PS5's _umtx_op, macOS's __ulock: the one place the shim and the runtime sleep on a word (the SRWLOCK
// and CONDITION_VARIABLE above, os_posix_suspend.cpp, kernel/early_wake.cpp). `word` is 4 aligned bytes of this process's
// memory; the wait is process-private. nxos_word_wait blocks while *word == expected, for ns at most (ns < 0: no limit);
// the host compares the word and queues the waiter in one step, so a wake that follows a change of the word is never lost.
// It returns nonzero when the timeout ended the wait, 0 when it was woken, the word already differed, or it returned early
// (a signal): every caller re-checks its word. The wakes return 1 when a waiter is known to have been woken, 0 when none
// was or the host does not say (the PS5), -1 when the host refused the call (errno says why). All three keep errno
// otherwise and are async-signal-safe.
int nxos_word_wait(const void* word, uint32_t expected, int64_t ns);
int nxos_word_wake_one(const void* word);
int nxos_word_wake_all(const void* word);

void InitializeCriticalSection(PCRITICAL_SECTION cs);
void EnterCriticalSection(PCRITICAL_SECTION cs);
void LeaveCriticalSection(PCRITICAL_SECTION cs);
BOOL TryEnterCriticalSection(PCRITICAL_SECTION cs);
void DeleteCriticalSection(PCRITICAL_SECTION cs);

HANDLE CreateEventA(void* sa, BOOL manual_reset, BOOL initial, LPCSTR name);
BOOL SetEvent(HANDLE ev);
BOOL ResetEvent(HANDLE ev);
HANDLE CreateMutexA(void* sa, BOOL initial_owner, LPCSTR name);
BOOL ReleaseMutex(HANDLE mutex);
HANDLE CreateSemaphoreW(void* sa, LONG initial, LONG max, LPCWSTR name);
BOOL ReleaseSemaphore(HANDLE sem, LONG release, PLONG previous);
BOOL SetWaitableTimer(HANDLE timer, const LARGE_INTEGER* due, LONG period, void* routine, void* arg, BOOL resume);
// The _Ex form adds a wake context and flags (tolerable delay, resume). The shim has neither: it forwards and ignores them.
BOOL SetWaitableTimerEx(HANDLE timer, const LARGE_INTEGER* due, LONG period, void* routine, void* arg,
                        void* wake_context, ULONG flags);
#define TOLERABLE_DELAY_NONE 0
#define TOLERABLE_DELAY_SHORT 1
#define TOLERABLE_DELAY_LONG 2
#define TIMER_RESUME 0x00000001
#define TIMER_NO_WAKE 0x00000002
BOOL CancelWaitableTimer(HANDLE timer);

#define CREATE_WAITABLE_TIMER_MANUAL_RESET 0x00000001
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#define TIMER_ALL_ACCESS 0x1F0003
#define TIMER_MODIFY_STATE 0x0002
#define TIMER_QUERY_STATE 0x0001
