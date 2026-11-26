// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_lazy.cpp: sections backed on first touch on the PS5 (os_ps5_lazy.h).
//
// The console delivers a fault on a reserved, unbacked page to the title (8.4 us a fault, docs/ps5/GATES.md M1.5b), and a backed unit costs
// CPU page-table units only for what is touched (one per touched 2 MiB). So a large section, the guest heap above all, is backed unit by
// unit as the guest touches it: the game's 8 GiB heap holds a few GiB of pages it never touches, which eager backing pays for in direct
// memory up front.
//
// The shim's signal handler asks vm::fault (os_vm.h) before any vectored handler: the write tracker reads every fault as a write to a page
// of its own and would otherwise take this one. A unit is allocated at its first fault, zeroed through a mapping of its own (direct memory
// comes back with what it held before), then mapped into every view of its section that covers it, each page with the protection the
// emulation last asked for there (kept per page of each view, since a page of a view with no backing has nothing to protect). So no other
// thread ever sees the unit dirty or with more access than it should have.
//
// One lock for all of it, which the fault path takes too. The emulation calls in with its own table lock held, then takes this one; the
// fault path takes only this one; nothing under it touches guest memory, logs or makes a system call through the runtime's wraps (os_ps5_io.cpp
// backs buffers through back(), which takes this lock), so neither order can wait on the other. Log lines are written after it is released.
#include "nx_os_internal.h"
#include "os_ps5_lazy.h"
#include "os_ps5_signals.h"

#if defined(NXRT_PS5)

#include "nxrt/config.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/text.h"

#include <pthread.h>
#include <sys/mman.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "ps5platform/kernel.h"
#include "ps5platform/klog.h"
#include "ps5platform/shm.h"

namespace nxos::vm::lazy {

struct Object {
    uint64_t bytes = 0;
    std::vector<int64_t> unit;      // the direct-memory start of each 64 KiB unit, -1 while it has none
    std::vector<uintptr_t> views;   // the addresses of its views
};

namespace {

constexpr const char* kTag = "mem";
constexpr uintptr_t kPage = PS5_KERNEL_PAGE_SIZE;           // 16 KiB
constexpr uintptr_t kUnit = PS5_KERNEL_DIRECT_ALIGNMENT;    // 64 KiB

struct View {
    Object* o = nullptr;
    uint64_t off = 0;               // where in the section it starts
    size_t len = 0;
    bool in_guest = false;          // inside the guest reservation: its range is reserved again when it goes
    std::vector<uint8_t> prot;      // PROT_* the emulation wants, per page
};

std::mutex& mu() {
    static std::mutex m;
    return m;
}
std::map<uintptr_t, View>& view_map() {
    static std::map<uintptr_t, View> m;
    return m;
}
// The span of every lazy view so far: a fault or a buffer outside it costs two loads, no lock.
std::atomic<uintptr_t> g_lo{UINTPTR_MAX}, g_hi{0};
std::atomic<nxrt::GaugeCounter*> g_faults{nullptr};         // made in create(): nothing is made on the fault path
std::atomic<nxrt::GaugeCounter*> g_map_failures{nullptr};   // units that direct memory or a view refused

uintptr_t up(uintptr_t a, uintptr_t to) { return (a + to - 1) & ~(to - 1); }
int kernel_prot(int prot) {
    return ((prot & PROT_READ) ? PS5_KERNEL_PROT_CPU_READ : 0) | ((prot & PROT_WRITE) ? PS5_KERNEL_PROT_CPU_WRITE : 0);
}
bool outside(uintptr_t a, size_t n) { return a + n <= g_lo.load(std::memory_order_acquire) || a >= g_hi.load(std::memory_order_acquire); }

// The view that holds a; end() when none does.
std::map<uintptr_t, View>::iterator find(uintptr_t a) {
    auto it = view_map().upper_bound(a);
    if (it == view_map().begin()) return view_map().end();
    --it;
    return a < it->first + it->second.len ? it : view_map().end();
}

// Which kernel call refused a unit, for the fault's klog line and the crash report.
struct Refusal {
    const char* step = nullptr;
    int32_t rc = 0;
    uintptr_t at = 0;
};

// Maps unit u of the view's section into the view where they overlap (or the view's page `page` alone, which that unit backs), each run
// of pages with its own protection from the start (a run with no access is mapped readable, then closed: what it shows is zero). False
// when the kernel refused a map (*why says which); what was mapped stays.
constexpr uint64_t kWholeUnit = UINT64_MAX;
bool map_piece(uintptr_t base, const View& v, size_t u, Refusal* why = nullptr, uint64_t page = kWholeUnit) {
    uint64_t lo = std::max<uint64_t>(u * kUnit, v.off), hi = std::min<uint64_t>((u + 1) * kUnit, v.off + v.len);
    if (page != kWholeUnit) {
        lo = v.off + page * kPage;
        hi = lo + kPage;
    }
    // A view that does not cover the unit has nothing of it to map. back_unit maps a unit into every view of its section, and a view
    // starting past the unit (a GPU import's private view, an alias) made the page arithmetic below wrap: a map of the view's start
    // from direct memory outside the unit, which the kernel refused, so the unit went unbacked and the write that wanted it was passed
    // on (the m4 lazy test's crash right after the first pool import).
    if (lo >= hi) return true;
    for (uint64_t p = (lo - v.off) / kPage; p < (hi - v.off) / kPage;) {
        uint64_t q = p + 1;
        while (q < (hi - v.off) / kPage && v.prot[q] == v.prot[p]) ++q;
        const int prot = kernel_prot(v.prot[p]);
        void* const want = reinterpret_cast<void*>(base + p * kPage);
        void* at = want;
        const int64_t direct = v.o->unit[u] + static_cast<int64_t>(v.off + p * kPage - u * kUnit);
        const int32_t rc = sceKernelMapDirectMemory(&at, (q - p) * kPage, prot ? prot : PS5_KERNEL_PROT_CPU_READ, PS5_KERNEL_MAP_FIXED, direct, kPage);
        if (rc != 0 || at != want) {
            if (rc == 0) sceKernelMunmap(at, (q - p) * kPage);
            if (why) *why = Refusal{rc ? "mapping the unit into a view" : "mapping the unit into a view (placed elsewhere)", rc,
                                    reinterpret_cast<uintptr_t>(want)};
            return false;
        }
        if (!prot) {
            if (const int32_t mrc = sceKernelMprotect(want, (q - p) * kPage, 0); mrc != 0) {
                if (why) *why = Refusal{"closing a page with no access", mrc, reinterpret_cast<uintptr_t>(want)};
                return false;
            }
        }
        p = q;
    }
    return true;
}

// Backs unit u of o: allocated, zeroed through a mapping of its own, then mapped into each of its views. With mu held. On a refusal the
// unit is given back and every view of it reserved again as it was, so a later touch tries again; *why says which call refused.
bool back_unit(Object* o, size_t u, Refusal* why) {
    int64_t start = -1;
    if (const int32_t rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), kUnit, kUnit, PS5_KERNEL_DIRECT_TYPE_CPU, &start);
        rc != 0) {
        *why = Refusal{"allocating direct memory", rc, 0};
        return false;
    }
    void* tmp = nullptr;
    if (const int32_t rc = sceKernelMapDirectMemory(&tmp, kUnit, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE, 0, start, kUnit);
        rc != 0) {
        *why = Refusal{"mapping the unit to clear it", rc, 0};
        sceKernelReleaseDirectMemory(start, kUnit);
        return false;
    }
    std::memset(tmp, 0, kUnit);
    sceKernelMunmap(tmp, kUnit);
    o->unit[u] = start;
    for (uintptr_t b : o->views) {
        const View& v = view_map().find(b)->second;
        if (map_piece(b, v, u, why)) continue;
        // Undone: the unit leaves every view (the reservation the views had is put back) and goes back to the pool.
        for (uintptr_t c : o->views) {
            const View& w = view_map().find(c)->second;
            const uint64_t lo = std::max<uint64_t>(u * kUnit, w.off), hi = std::min<uint64_t>((u + 1) * kUnit, w.off + w.len);
            if (lo >= hi) continue;
            void* at = reinterpret_cast<void*>(c + (lo - w.off));
            sceKernelMunmap(at, hi - lo);
            sceKernelReserveVirtualRange(&at, hi - lo, PS5_KERNEL_MAP_FIXED, kPage);
        }
        o->unit[u] = -1;
        sceKernelReleaseDirectMemory(start, kUnit);
        return false;
    }
    count_backed(static_cast<int64_t>(kUnit));
    return true;
}

// The faults a thread has had run again at one page, so a fault the kernel keeps giving there is passed on after a few: a small table
// under mu keyed by thread (no thread-local storage on the fault path: the PS5's is emulated and allocates on a thread's first use).
struct Retry {
    pthread_t thread{};
    uintptr_t page = 0;
    unsigned count = 0;     // 0: a free slot
    uint64_t at_ns = 0;     // its last retry, monotonic
};
constexpr unsigned kMaxRetries = 4;
// A fault the kernel keeps giving comes back within microseconds; a thread back at the same page later than this starts a new run.
// Time, not a count of other faults: other threads' faults must not keep resetting a run that never ends.
constexpr uint64_t kRunGapNs = 100'000'000;
Retry g_retry[64];

uint64_t now_ns() {   // clock_gettime is async-signal-safe
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000u + static_cast<uint64_t>(ts.tv_nsec);
}

// True when the thread may run its access at `page` again (counted); false once it has done so kMaxRetries times in a row there. A
// thread keeps its own slot; a new thread takes a free slot, else the stalest. *count: the retries of this run so far.
bool may_retry(uintptr_t page, unsigned* count) {
    const pthread_t self = pthread_self();
    const uint64_t now = now_ns();
    Retry* mine = nullptr;
    Retry* spare = &g_retry[0];
    for (Retry& r : g_retry) {
        if (r.count && pthread_equal(r.thread, self)) {
            mine = &r;
            break;
        }
        if (spare->count && (!r.count || r.at_ns < spare->at_ns)) spare = &r;
    }
    if (!mine || mine->page != page || now - mine->at_ns > kRunGapNs) {
        *(mine ? mine : spare) = Retry{self, page, 1, now};
        *count = 1;
        return true;
    }
    mine->at_ns = now;
    *count = mine->count;
    if (mine->count >= kMaxRetries) {
        mine->count = 0;
        return false;
    }
    ++mine->count;
    return true;
}

// What fault() decided, kept for the klog line and the crash report (describe()).
enum Verdict : uint8_t { kBacked, kRetried, kRemapped, kNotAllowed, kKeptFaulting, kBackFailed, kRemapFailed, kVerdicts };
constexpr const char* kVerdictText[kVerdicts] = {
    "backed",
    "the unit is backed and the page mapped as wanted (a fault that raced the backing): run again",
    "the unit is backed but the kernel's mapping of the page lacked the access the emulation wants: mapped again, run again",
    "not allowed here (no access, or a write to a read-only page): passed on",
    "it keeps faulting: passed on",
    "the unit could not be backed: passed on",
    "the kernel's mapping of the page lacked the access, and mapping it again was refused: passed on",
};
bool passed_on(Verdict v) { return v == kNotAllowed || v == kKeptFaulting || v == kBackFailed || v == kRemapFailed; }

struct Decision {
    uintptr_t addr = 0;
    uintptr_t thread = 0;
    int8_t cause = 0, write = -1;
    bool backed = false;
    uint8_t want = 0;          // the emulation's protection of the page (PROT_*)
    int32_t kernel = -2;       // the kernel's protection of the page (PS5_KERNEL_PROT_*), -1 not mapped, -2 not asked
    uint8_t retries = 0;
    Verdict verdict = kBacked;
    Refusal why;
};
// Two rings under mu: the latest decisions that were not a plain "backed" (the write tracker's "not allowed" faults among them, which
// come often), and the latest that a write tracker never explains (kept faulting, a refusal, a page mapped again), so those survive.
bool rare(Verdict v) { return v == kKeptFaulting || v == kBackFailed || v == kRemapFailed || v == kRemapped; }
struct Ring {
    static constexpr size_t kSize = 12;
    Decision d[kSize];
    size_t next = 0;
    void add(const Decision& x) { d[next++ % kSize] = x; }
};
Ring g_ring, g_rare;
std::atomic<uint64_t> g_count[kVerdicts];     // decisions so far, by verdict
std::atomic<nxrt::GaugeCounter*> g_passed{nullptr};    // os.vm.lazy_passed_on
std::atomic<nxrt::GaugeCounter*> g_remaps{nullptr};    // os.vm.lazy_remaps

// The kernel's protection of the page at a: -1 when nothing is mapped there.
int32_t kernel_prot_at(uintptr_t a) {
    void* start = nullptr;
    void* end = nullptr;
    uint32_t prot = 0;
    if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(a), &start, &end, &prot) != 0) return -1;
    return static_cast<int32_t>(prot);
}

// Raw klog lines (no log: the faulting thread may hold its lock), written after mu is released: the first 16 decisions of any kind, every
// rare one (above), and the faults passed on as not allowed, the first 64 of them and then one in 256 (the write tracker's).
std::atomic<unsigned> g_logged{0}, g_logged_denied{0};
void klog_fault(const Decision& d) {
    if (g_logged.fetch_add(1, std::memory_order_relaxed) >= 16 && !rare(d.verdict)) {
        if (d.verdict != kNotAllowed) return;
        const unsigned k = g_logged_denied.fetch_add(1, std::memory_order_relaxed);
        if (k >= 64 && k % 256) return;
    }
    char line[400];
    size_t n = 0;
    auto put = [&](int k) {
        if (k > 0) n = std::min(sizeof line - 2, n + static_cast<size_t>(k));
    };
    put(std::snprintf(line, sizeof line - 1, "[nxrt] lazy fault at %#lx (thread %#lx): cause %d, write %d, unit %s, page protection %d, "
                                             "kernel %d, retries %u: %s",
                      static_cast<unsigned long>(d.addr), static_cast<unsigned long>(d.thread), d.cause, d.write,
                      d.backed ? "backed" : "not backed", d.want, d.kernel, d.retries, kVerdictText[d.verdict]));
    if (d.why.step)
        put(std::snprintf(line + n, sizeof line - 1 - n, " (%s at %#lx refused: 0x%08x)", d.why.step, static_cast<unsigned long>(d.why.at),
                          static_cast<unsigned>(d.why.rc)));
    line[n] = '\n';
    line[n + 1] = 0;
    sceKernelDebugOutText(0, line);
}

}  // namespace

// Decided from what the emulation wants of the page (v.prot) and, where the kernel says it, the direction of the access, never from
// "not present" alone: a page with no access (a decommitted heap page, a write tracker guard) or one whose entry the kernel has not
// installed yet also reads "not present".
//   - the access is one the page does not allow (no access at all, or a write to a read-only page): the next handler's (the write
//     tracker's, or the crash report). Nothing is backed for a page with no access.
//   - the unit has no backing: backed now, and the access runs again.
//   - the unit is backed and the page allows the access: either the kernel's mapping of the page lacks that access (something changed it
//     behind this table, or a mapping was lost), and the unit is mapped into the view again; or a fault raced with the backing (another
//     thread's, or back()). Either way it runs again, at most kMaxRetries times in a row per thread and page, then it is passed on.
// Every decision but a plain "backed" is kept for the crash report (describe()).
bool fault(uintptr_t a, const FaultInfo& fi) {
    if (outside(a, 1)) return false;
    Decision d;
    d.addr = a;
    d.thread = reinterpret_cast<uintptr_t>(pthread_self());
    d.cause = static_cast<int8_t>(fi.cause);
    d.write = static_cast<int8_t>(fi.write);
    bool answer = false;
    {
        std::lock_guard<std::mutex> lk(mu());
        const auto it = find(a);
        if (it == view_map().end()) return false;
        const View& v = it->second;
        const size_t u = static_cast<size_t>((v.off + (a - it->first)) / kUnit);
        const uintptr_t page = a & ~(kPage - 1);
        Object* o = v.o;
        const int prot = v.prot[(a - it->first) / kPage];
        d.want = static_cast<uint8_t>(prot);
        d.backed = o->unit[u] >= 0;
        const bool allowed = prot != 0 && (fi.write != 1 || (prot & PROT_WRITE)) && (fi.write != 0 || (prot & PROT_READ));
        if (!allowed) {
            d.verdict = kNotAllowed;
        } else if (!d.backed) {
            answer = back_unit(o, u, &d.why);
            d.verdict = answer ? kBacked : kBackFailed;
        } else {
            unsigned tries = 0;
            const bool again = may_retry(page, &tries);
            d.retries = static_cast<uint8_t>(tries);
            d.kernel = kernel_prot_at(page);
            const int need = kernel_prot(prot);
            if (!again) {
                d.verdict = kKeptFaulting;
            } else if (d.kernel < 0 || (d.kernel & need) != need) {
                // That page alone: the unit's other pages may carry access added outside this table (a GPU import's grant).
                answer = map_piece(it->first, v, u, &d.why, (a - it->first) / kPage);
                d.verdict = answer ? kRemapped : kRemapFailed;
            } else {
                answer = true;
                d.verdict = kRetried;
            }
        }
        g_count[d.verdict].fetch_add(1, std::memory_order_relaxed);
        if (d.verdict != kBacked) g_ring.add(d);
        if (rare(d.verdict)) g_rare.add(d);
    }
    auto add = [](std::atomic<nxrt::GaugeCounter*>& g) {
        if (nxrt::GaugeCounter* c = g.load(std::memory_order_acquire)) c->add(1);
    };
    if (d.verdict == kBacked) add(g_faults);
    if (d.verdict == kBackFailed || d.verdict == kRemapFailed) add(g_map_failures);
    if (d.verdict == kRemapped) add(g_remaps);
    if (passed_on(d.verdict)) add(g_passed);
    klog_fault(d);
    return answer;
}

size_t describe(uintptr_t a, char* buf, size_t cap) {
    if (!cap) return 0;
    size_t n = 0;
    auto put = [&](const char* fmt, auto... args) {
        if (n + 1 >= cap) return;
        const int k = std::snprintf(buf + n, cap - n, fmt, args...);
        if (k > 0) n = std::min(cap - 1, n + static_cast<size_t>(k));
    };
    // The reporter runs after the faulting thread let go of the lock; another thread may hold it for a moment.
    std::unique_lock<std::mutex> lk(mu(), std::defer_lock);
    for (int i = 0; i < 200 && !lk.try_lock(); ++i) {
        timespec ts{0, 1'000'000};
        nanosleep(&ts, nullptr);
    }
    if (!lk.owns_lock()) {
        put("%s", "lazy backing: the table is busy (its lock is held)\n");
        return n;
    }
    const auto it = find(a);
    if (it == view_map().end()) {
        put("lazy backing: %#lx is in no lazy view\n", static_cast<unsigned long>(a));
    } else {
        const View& v = it->second;
        const size_t u = static_cast<size_t>((v.off + (a - it->first)) / kUnit);
        const int64_t direct = v.o->unit[u];
        put("lazy backing: view %#lx..%#lx (section offset %#llx, %zu views of the section), unit %zu %s", static_cast<unsigned long>(it->first),
            static_cast<unsigned long>(it->first + v.len), static_cast<unsigned long long>(v.off), v.o->views.size(), u,
            direct >= 0 ? "backed" : "not backed");
        if (direct >= 0) put(" (direct memory %#llx)", static_cast<unsigned long long>(direct));
        put(", page protection wanted %d, kernel %d (-1: not mapped)\n", v.prot[(a - it->first) / kPage],
            kernel_prot_at(a & ~(kPage - 1)));
    }
    put("lazy decisions: backed %llu, run again %llu, mapped again %llu, passed on: not allowed %llu, kept faulting %llu, backing refused %llu, "
        "mapping again refused %llu\n",
        static_cast<unsigned long long>(g_count[kBacked].load()), static_cast<unsigned long long>(g_count[kRetried].load()),
        static_cast<unsigned long long>(g_count[kRemapped].load()), static_cast<unsigned long long>(g_count[kNotAllowed].load()),
        static_cast<unsigned long long>(g_count[kKeptFaulting].load()), static_cast<unsigned long long>(g_count[kBackFailed].load()),
        static_cast<unsigned long long>(g_count[kRemapFailed].load()));
    auto list = [&](const Ring& r, const char* what) {
        const size_t have = std::min(r.next, Ring::kSize);
        put("lazy decisions %s, newest first (%zu of %zu; * = this page):\n", what, have, r.next);
        for (size_t i = 0; i < have; ++i) {
            const Decision& d = r.d[(r.next - 1 - i) % Ring::kSize];
            put("  %c %#lx thread %#lx: cause %d, write %d, unit %s, wanted %d, kernel %d, retries %u: %s", ((d.addr ^ a) < kPage) ? '*' : ' ',
                static_cast<unsigned long>(d.addr), static_cast<unsigned long>(d.thread), d.cause, d.write,
                d.backed ? "backed" : "not backed", d.want, d.kernel, d.retries, kVerdictText[d.verdict]);
            if (d.why.step)
                put(" (%s at %#lx refused: 0x%08x)", d.why.step, static_cast<unsigned long>(d.why.at), static_cast<unsigned>(d.why.rc));
            put("%s", "\n");
        }
    };
    list(g_rare, "that kept faulting, were refused or mapped a page again");
    list(g_ring, "other than \"backed\"");
    return n;
}

bool on() {
    // Read at each question (sections are made rarely): one made before the configuration is read would otherwise fix the answer.
    return nxrt::text::lower_trim(nxrt::config_get_str("memory", "backing", "lazy")) != "eager";
}

bool any() { return g_hi.load(std::memory_order_acquire) != 0; }

Object* create(uint64_t bytes) {
    static std::once_flag once;
    std::call_once(once, [] {
        g_faults.store(new nxrt::GaugeCounter("os.vm.lazy_faults"), std::memory_order_release);
        g_map_failures.store(new nxrt::GaugeCounter("os.vm.lazy_map_failures"), std::memory_order_release);
        g_passed.store(new nxrt::GaugeCounter("os.vm.lazy_passed_on"), std::memory_order_release);
        g_remaps.store(new nxrt::GaugeCounter("os.vm.lazy_remaps"), std::memory_order_release);
        count_backed(0);                // os.vm.backed_bytes made now, not by the first fault
        nxos_ps5_fault_self_test();     // the fault cause is read only if the kernel gives it (os_ps5_signals.h)
        NXLOG_I(kTag, "lazy backing ([memory] backing = lazy): sections are backed 64 KiB at a time, at their first touch");
    });
    auto* o = new Object();
    o->bytes = bytes;
    o->unit.assign(static_cast<size_t>(up(bytes, kUnit) / kUnit), -1);
    return o;
}

void destroy(Object* o) {
    if (!o) return;
    std::lock_guard<std::mutex> lk(mu());
    for (int64_t start : o->unit) {
        if (start < 0) continue;
        sceKernelReleaseDirectMemory(start, kUnit);
        count_backed(-static_cast<int64_t>(kUnit));
    }
    delete o;
}

void* map(Object* o, uint64_t off, size_t bytes, int prot, uintptr_t at, bool in_guest) {
    const size_t len = up(bytes, kPage);
    if (off % kPage || off + len > up(o->bytes, kUnit)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    uintptr_t base = at;
    if (at && in_guest) {
        if (at % kUnit) {   // a view starts on the allocation granularity, as on Windows
            SetLastError(ERROR_INVALID_ADDRESS);
            return nullptr;
        }
    } else {
        void* got = nullptr;
        if (ps5_vrange_reserve(len, reinterpret_cast<void*>(at), kUnit, &got) != 0) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        if (at && reinterpret_cast<uintptr_t>(got) != at) {   // outside the guest reservation the address is only a hint
            ps5_vrange_release(got, len);
            SetLastError(ERROR_INVALID_ADDRESS);
            return nullptr;
        }
        base = reinterpret_cast<uintptr_t>(got);
        in_guest = false;
    }
    bool ok = true;
    {
        std::lock_guard<std::mutex> lk(mu());
        View& v = view_map()[base];
        v = View{o, off, len, in_guest, std::vector<uint8_t>(len / kPage, static_cast<uint8_t>(prot))};
        o->views.push_back(base);
        for (size_t u = static_cast<size_t>(off / kUnit); u * kUnit < off + len; ++u)
            if (o->unit[u] >= 0 && !map_piece(base, v, u)) ok = false;
        if (ok) {
            for (uintptr_t lo = g_lo.load(); base < lo && !g_lo.compare_exchange_weak(lo, base);) {}
            for (uintptr_t hi = g_hi.load(); base + len > hi && !g_hi.compare_exchange_weak(hi, base + len);) {}
        }
    }
    if (!ok) {   // a backed unit would not map into it: the view goes again, and the caller hears why
        NXLOG_E(kTag, "lazy view at %llx: a backed unit would not map into it", static_cast<unsigned long long>(base));
        bool unmapped = false;
        unmap(base, len, &unmapped);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return reinterpret_cast<void*>(base);
}

bool unmap(uintptr_t view, size_t bytes, bool* ok) {
    (void)bytes;   // the view's own length: the emulation unmaps whole views
    View v;
    int rc = 0;
    {
        std::lock_guard<std::mutex> lk(mu());
        auto it = view_map().find(view);
        if (it == view_map().end()) return false;
        v = std::move(it->second);
        view_map().erase(it);
        v.o->views.erase(std::remove(v.o->views.begin(), v.o->views.end(), view), v.o->views.end());
        if (!v.in_guest) {
            *ok = ps5_vrange_release(reinterpret_cast<void*>(view), v.len) == 0;
            return true;
        }
        // Inside the guest layout the range stays ours: reserved again at once.
        sceKernelMunmap(reinterpret_cast<void*>(view), v.len);
        void* at = reinterpret_cast<void*>(view);
        rc = sceKernelReserveVirtualRange(&at, v.len, PS5_KERNEL_MAP_FIXED, kPage);
        *ok = rc == 0 && at == reinterpret_cast<void*>(view);
    }
    if (!*ok)
        NXLOG_E(kTag, "lazy view at %llx unmapped, but its range could not be reserved again (0x%08x): a hole in the guest layout",
                static_cast<unsigned long long>(view), static_cast<unsigned>(rc));
    return true;
}

bool protect(uintptr_t base, size_t bytes, int prot) {
    if (outside(base, bytes)) return true;
    const uintptr_t end = base + bytes;
    bool ok = true;
    std::lock_guard<std::mutex> lk(mu());
    auto it = view_map().upper_bound(base);
    if (it != view_map().begin()) --it;
    for (; it != view_map().end() && it->first < end; ++it) {
        View& v = it->second;
        const uintptr_t lo = std::max(base, it->first), hi = std::min(end, it->first + v.len);
        if (lo >= hi) continue;
        const uint64_t plo = (lo - it->first) / kPage, phi = up(hi - it->first, kPage) / kPage;
        std::fill(v.prot.begin() + static_cast<ptrdiff_t>(plo), v.prot.begin() + static_cast<ptrdiff_t>(phi), static_cast<uint8_t>(prot));
        // the pages whose unit is backed take it now
        for (uint64_t p = plo; p < phi;) {
            const size_t u = static_cast<size_t>((v.off + p * kPage) / kUnit);
            uint64_t q = p + 1;
            while (q < phi && (v.off + q * kPage) / kUnit == u) ++q;
            if (v.o->unit[u] >= 0 &&
                sceKernelMprotect(reinterpret_cast<void*>(it->first + p * kPage), (q - p) * kPage, kernel_prot(prot)) != 0)
                ok = false;
            p = q;
        }
    }
    return ok;
}

bool back(uintptr_t base, size_t bytes) {
    if (!bytes || outside(base, bytes)) return true;
    const uintptr_t end = base + bytes;
    Refusal why;
    {
        std::lock_guard<std::mutex> lk(mu());
        auto it = view_map().upper_bound(base);
        if (it != view_map().begin()) --it;
        for (; it != view_map().end() && it->first < end && !why.step; ++it) {
            const View& v = it->second;
            const uintptr_t lo = std::max(base, it->first), hi = std::min(end, it->first + v.len);
            if (lo >= hi) continue;
            for (size_t u = static_cast<size_t>((v.off + (lo - it->first)) / kUnit); u * kUnit < v.off + (hi - it->first); ++u)
                if (v.o->unit[u] < 0 && !back_unit(v.o, u, &why)) break;
        }
    }
    if (!why.step) return true;
    if (nxrt::GaugeCounter* g = g_map_failures.load(std::memory_order_acquire)) g->add(1);
    NXLOG_E(kTag, "backing [%llx, +%llx) for a system call or the GPU: %s at %llx refused (0x%08x)", static_cast<unsigned long long>(base),
            static_cast<unsigned long long>(bytes), why.step, static_cast<unsigned long long>(why.at), static_cast<unsigned>(why.rc));
    return false;
}

}  // namespace nxos::vm::lazy

#endif  // NXRT_PS5
