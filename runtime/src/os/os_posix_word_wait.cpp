// SPDX-License-Identifier: GPL-3.0-or-later
// os_posix_word_wait.cpp: the host's wait on a 4-byte word and its wakes (nx_os_sync.h: nxos_word_wait, nxos_word_wake_one/all), the
// futex every sleeping primitive of the shim and the runtime's own address waits are made of.
//   Linux  the futex system call, private: what RtlWaitOnAddress is under Wine, without the ntdll thunk. The timeout is relative, on
//          CLOCK_MONOTONIC. A wake returns how many it woke.
//   PS5    the console's kernel is FreeBSD's, and its libkernel exports _umtx_op, the futex its own pthreads are made of:
//          UMTX_OP_WAIT_UINT_PRIVATE compares the word and queues the waiter in one step, UMTX_OP_WAKE_PRIVATE wakes up to `val` of
//          them and does not say how many it did. A timeout passed with uaddr = the size of a _umtx_time is read as one (flags 0:
//          relative, on its clock): CLOCK_MONOTONIC, as RADV's futex wait in this title, because a bare timespec is measured on
//          CLOCK_REALTIME and a wall clock stepped back (the date set in Settings, a time sync) would stretch the wait by the step.
//   macOS  libSystem's ulock: __ulock_wait compares the word and queues the waiter in one step, __ulock_wake wakes one, or every
//          one with ULF_WAKE_ALL, and fails with ENOENT when nobody waited. Private API, exported by libSystem since 10.12 and used by
//          pthreads, libdispatch and Swift; there is no header for it. Its timeout is in microseconds and 0 means none.
#include "nx_os_internal.h"

#if !defined(_WIN32)

#include <errno.h>
#include <limits.h>
#include <time.h>

#if defined(NXRT_PS5)
#include <sys/types.h>
#include <sys/umtx.h>
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
extern "C" int __ulock_wait(uint32_t op, void* addr, uint64_t value, uint32_t timeout_us);
extern "C" int __ulock_wake(uint32_t op, void* addr, uint64_t wake_value);
#else
#error "nxos_word_wait: no wait on an address for this host"
#endif

namespace {

#if defined(NXRT_PS5)
bool timed_wait(const void* word, uint32_t expected, int64_t ns) {
    _umtx_time tmo{};
    void* size = nullptr;
    void* timeout = nullptr;
    if (ns >= 0) {
        tmo._timeout.tv_sec = static_cast<time_t>(ns / 1000000000);
        tmo._timeout.tv_nsec = static_cast<long>(ns % 1000000000);
        tmo._flags = 0;   // relative
        tmo._clockid = CLOCK_MONOTONIC;
        size = reinterpret_cast<void*>(sizeof tmo);
        timeout = &tmo;
    }
    return _umtx_op(const_cast<void*>(word), UMTX_OP_WAIT_UINT_PRIVATE, expected, size, timeout) == -1 && errno == ETIMEDOUT;
}
int wake(const void* word, int n) { return _umtx_op(const_cast<void*>(word), UMTX_OP_WAKE_PRIVATE, n, nullptr, nullptr) == 0 ? 0 : -1; }
#elif defined(__linux__)
bool timed_wait(const void* word, uint32_t expected, int64_t ns) {
    struct timespec ts;
    struct timespec* timeout = nullptr;
    if (ns >= 0) {
        ts.tv_sec = static_cast<time_t>(ns / 1000000000);
        ts.tv_nsec = static_cast<long>(ns % 1000000000);
        timeout = &ts;
    }
    return ::syscall(SYS_futex, const_cast<void*>(word), FUTEX_WAIT_PRIVATE, expected, timeout, nullptr, 0) == -1 && errno == ETIMEDOUT;
}
int wake(const void* word, int n) {
    const long r = ::syscall(SYS_futex, const_cast<void*>(word), FUTEX_WAKE_PRIVATE, n, nullptr, nullptr, 0);
    return r < 0 ? -1 : r > 0 ? 1 : 0;
}
#else   // __APPLE__
constexpr uint32_t kUlCompareAndWait = 1;     // UL_COMPARE_AND_WAIT
constexpr uint32_t kUlWakeAll = 0x00000100;   // ULF_WAKE_ALL
bool timed_wait(const void* word, uint32_t expected, int64_t ns) {
    // 0 would be "no timeout": a zero span is over before it starts
    if (ns == 0) return __atomic_load_n(static_cast<const uint32_t*>(word), __ATOMIC_RELAXED) == expected;
    const uint32_t us = ns < 0 ? 0 : static_cast<uint32_t>(ns >= 0xFFFFFFFFll * 1000 ? 0xFFFFFFFFll : (ns + 999) / 1000);
    return __ulock_wait(kUlCompareAndWait, const_cast<void*>(word), expected, us) == -1 && errno == ETIMEDOUT;
}
int wake(const void* word, int n) {
    // EINTR: a signal reached this thread inside the call before it woke anyone; libpthread's own callers loop on it, since a
    // wake lost there leaves the waiter asleep.
    for (;;) {
        if (__ulock_wake(kUlCompareAndWait | (n > 1 ? kUlWakeAll : 0), const_cast<void*>(word), 0) == 0) return 1;
        if (errno != EINTR) return errno == ENOENT ? 0 : -1;
    }
}
#endif

}  // namespace

int nxos_word_wait(const void* word, uint32_t expected, int64_t ns) {
    const int saved = errno;
    const bool timed_out = timed_wait(word, expected, ns);
    errno = saved;
    return timed_out ? 1 : 0;
}

int nxos_word_wake_one(const void* word) {
    const int saved = errno;
    const int r = wake(word, 1);
    if (r >= 0) errno = saved;
    return r;
}

int nxos_word_wake_all(const void* word) {
    const int saved = errno;
    const int r = wake(word, INT_MAX);
    if (r >= 0) errno = saved;
    return r;
}

#endif  // !_WIN32
