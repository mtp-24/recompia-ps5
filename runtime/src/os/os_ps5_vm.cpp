// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_vm.cpp: the PS5 memory backend (os_vm.h), on the console's direct memory through the platform layer (ps5platform/shm.h).
//
// What the console gives a title (docs/ps5/GATES.md, the M1.5 probe, and the platform layer's docs/PROBE.md):
//   - Anonymous mappings and libc are charged to flexible memory, 640 MiB for this title in all. Everything large is direct memory, a
//     pool of about 12 GiB that is allocated in 64 KiB units and mapped at any number of addresses.
//   - The kernel page is 16 KiB. Direct memory is not charged on first touch: a unit is charged when it is allocated, so a unit is
//     backed by allocating it, ahead or in the fault path. A reservation (sceKernelReserveVirtualRange) costs nothing; a read of a
//     reserved, unmapped page raises SIGSEGV.
//   - From 64 GiB up a range of 16 GiB is reserved exactly at its hint. The guest layout's base, 0x1000000000 (cmake/guest_layout.cmake),
//     is 64 GiB.
// So: the guest layout is reserved up front, in 16 GiB pieces, at the first question (as Android does with mmap). A committed range is
// backed by ps5_vrange_commit, unit by unit, when it is committed. A section is backed lazily by default ([memory] backing = lazy,
// os_ps5_lazy.cpp): a 64 KiB unit is allocated and mapped into every view that covers it when one of them is first touched (the fault
// path), or ahead of a system call that reads or writes it and of a GPU import (lazy::back), which is how a heap page and its alias
// views share memory without the whole section being allocated up front. With backing = eager a section is one direct allocation of
// its whole size, made at creation, and each view maps it (ps5_shm_map).
//
// Every address the backend maps at inside the guest reservation is a multiple of 64 KiB, as Windows' allocation granularity requires of a
// reservation or a view: a unit then never holds two allocations, so committing one can never map over its neighbour.
#include "nx_os_internal.h"
#include "os_vm.h"
#include "os_ps5_lazy.h"

#if defined(NXRT_PS5)

#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

#include <errno.h>
#include <sys/mman.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "ps5platform/heap.h"
#include "ps5platform/kernel.h"
#include "ps5platform/shm.h"

extern "C" int sceKernelGetPageTableStats(int* cpu_total, int* cpu_free, int* gpu_total, int* gpu_free);

namespace nxos::vm {

struct Section {
    ps5_shm shm{};
    lazy::Object* lazy = nullptr;   // [memory] backing = lazy: backed as it is touched (os_ps5_lazy.h); shm is then empty
};

namespace {
constexpr const char* kTag = "mem";
constexpr uintptr_t kPage = PS5_KERNEL_PAGE_SIZE;           // 16 KiB
constexpr uintptr_t kUnit = PS5_KERNEL_DIRECT_ALIGNMENT;    // 64 KiB
constexpr uintptr_t kPiece = 16ull << 30;                   // what the kernel reserves exactly at a hint (PROBE.md, "Virtual space")
static_assert(nxrt::mem::kLayoutSize % kPiece == 0 && nxrt::mem::kGuestBase % kUnit == 0, "the layout is reserved in whole pieces");

uintptr_t up(uintptr_t a, uintptr_t to) { return (a + to - 1) & ~(to - 1); }

int shm_prot(int prot) { return ((prot & PROT_READ) ? PS5_SHM_READ : 0) | ((prot & PROT_WRITE) ? PS5_SHM_WRITE : 0); }
int kernel_prot(int prot) {
    return ((prot & PROT_READ) ? PS5_KERNEL_PROT_CPU_READ : 0) | ((prot & PROT_WRITE) ? PS5_KERNEL_PROT_CPU_WRITE : 0);
}

struct GuestRange {
    uintptr_t lo = 0, hi = 0;
};

// [kGuestBase, kLayoutEnd), reserved once at the first question and never given back: inside it only this backend maps. All or
// nothing: a layout with a hole in it would let a stranger's mapping land among the guest's regions.
GuestRange guest_range() {
    static const GuestRange r = [] {
        GuestRange g;
        const uintptr_t base = nxrt::mem::kGuestBase;
        uintptr_t done = 0;
        int rc = 0;
        for (; done < nxrt::mem::kLayoutSize; done += kPiece) {
            rc = ps5_vrange_reserve_at(reinterpret_cast<void*>(base + done), kPiece);
            if (rc != 0) break;
        }
        if (done == nxrt::mem::kLayoutSize) {
            g.lo = base;
            g.hi = base + done;
            NXLOG_I(kTag, "guest layout reserved: [%llx, %llx)", static_cast<unsigned long long>(g.lo), static_cast<unsigned long long>(g.hi));
            return g;
        }
        NXLOG_E(kTag, "the guest layout could not be reserved: piece at %llx refused (0x%08x); regions are reserved one by one",
                static_cast<unsigned long long>(base + done), static_cast<unsigned>(rc));
        for (uintptr_t off = 0; off < done; off += kPiece) ps5_vrange_release(reinterpret_cast<void*>(base + off), kPiece);
        return g;
    }();
    return r;
}

// What this backend has mapped, so that a protection change only ever reaches mapped pages (the kernel's answer for a reserved page
// with no backing is not known) and a decommit gives back exactly what it backed. The emulation calls with its table lock held.
// Function-local statics: the first use, not the order of static initialisers, makes them.
std::unordered_set<uintptr_t>& units() {   // backed 64 KiB units, by address
    static std::unordered_set<uintptr_t> s;
    return s;
}
std::map<uintptr_t, size_t>& views() {     // section views: address, length (16 KiB pages)
    static std::map<uintptr_t, size_t> m;
    return m;
}
// The direct memory this backend holds, units and sections (the memory guard's census reads it: an atomic, no lock).
nxrt::GaugeCounter& backed_bytes() {
    static nxrt::GaugeCounter c("os.vm.backed_bytes");
    return c;
}
void forget_unit(uintptr_t u) {
    if (units().erase(u)) backed_bytes().sub(static_cast<int64_t>(kUnit));
}

// [a, b) intersected with each mapped piece, to fn(lo, hi).
template <class Fn>
void each_mapped(uintptr_t a, uintptr_t b, Fn fn) {
    for (uintptr_t u = a & ~(kUnit - 1); u < b; u += kUnit)
        if (units().count(u)) fn(std::max(a, u), std::min(b, u + kUnit));
    auto it = views().upper_bound(a);
    if (it != views().begin()) {   // a view that starts at or below a and reaches into the range
        auto below = std::prev(it);
        if (below->first + below->second > a) fn(a, std::min(b, below->first + below->second));
    }
    for (; it != views().end() && it->first < b; ++it) fn(it->first, std::min(b, it->first + it->second));
}

}  // namespace

size_t page() { return kPage; }

uint64_t total_bytes() { return static_cast<uint64_t>(sceKernelGetDirectMemorySize()); }

bool guest_reservation(uintptr_t* lo, uintptr_t* hi) {
    const GuestRange g = guest_range();
    if (lo) *lo = g.lo;
    if (hi) *hi = g.hi;
    return g.lo != 0;
}

bool in_guest_reservation(uintptr_t base, size_t bytes) {
    const GuestRange g = guest_range();
    return g.lo != 0 && base >= g.lo && base < g.hi && bytes <= g.hi - base;
}

void* reserve_any(size_t bytes) {
    void* base = nullptr;
    return ps5_vrange_reserve(up(bytes, kUnit), nullptr, kUnit, &base) == 0 ? base : nullptr;
}

bool reserve_at(uintptr_t base, size_t bytes) {
    if (base % kUnit) {
        NXLOG_W(kTag, "reserve at %llx refused: not a multiple of 64 KiB (the console's direct-memory unit)",
                static_cast<unsigned long long>(base));
        return false;
    }
    if (in_guest_reservation(base, bytes)) return true;   // reserved up front; the emulation's table said the range is free
    return ps5_vrange_reserve_at(reinterpret_cast<void*>(base), up(bytes, kUnit)) == 0;
}

size_t backing_unit() { return kUnit; }

bool decommit(uintptr_t base, size_t bytes) {
    // Each backed unit wholly inside goes back to the pool, and its range is reserved again (ps5_vrange_decommit).
    bool ok = true;
    for (uintptr_t u = up(base, kUnit); u + kUnit <= base + bytes; u += kUnit) {
        if (!units().count(u)) continue;
        // Forgotten whatever the answer, and a failure logged: when the unmap worked but the re-reservation did not, the unit is gone
        // from the platform layer's table too (shm.c unit_release) and must never be protected or decommitted again; when the unmap
        // itself failed, the unit stays mapped and charged until the process ends, a leak the log line names.
        forget_unit(u);
        const int rc = ps5_vrange_decommit(reinterpret_cast<void*>(u), kUnit);
        if (rc != 0) {
            NXLOG_E(kTag, "decommit of the unit at %llx failed (0x%08x): its range may not be reserved any more",
                    static_cast<unsigned long long>(u), static_cast<unsigned>(rc));
            ok = false;
        }
    }
    return ok;
}

void discard(uintptr_t base, size_t bytes) {
    // The emulation has just called [base, base + bytes) decommitted; the units that stay backed hold other committed pages, and the
    // host pages shared with them are made writable for the moment of the clearing. Only plain committed memory is decommitted (views
    // refuse it, and write tracking arms only the heap's view), so no armed page can share a host page with the range.
    each_mapped(base, base + bytes, [&](uintptr_t lo, uintptr_t hi) {
        // A unit wholly inside the range holds no committed page any more: the emulation gives it back next (give_back_idle), and a
        // unit backed again reads zero (shm.c clears it).
        if (lo % kUnit == 0 && hi - lo == kUnit) return;
        const uintptr_t plo = lo & ~(kPage - 1), phi = up(hi, kPage);
        if (sceKernelMprotect(reinterpret_cast<void*>(plo), phi - plo, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE) != 0) {
            NXLOG_E(kTag, "decommit of [%llx, %llx): the pages could not be cleared", static_cast<unsigned long long>(lo),
                    static_cast<unsigned long long>(hi));
            return;
        }
        std::memset(reinterpret_cast<void*>(lo), 0, hi - lo);   // the emulation applies the protection of the range next
    });
}

bool release(uintptr_t base, size_t bytes) {
    // Every unit up to the next 64 KiB is this allocation's (see the top of the file). Inside the guest reservation the units go back
    // and the range stays reserved; outside it the range goes too.
    const size_t len = up(bytes, kUnit);
    if (in_guest_reservation(base, bytes)) return decommit(base, len);
    for (uintptr_t u = base; u < base + len; u += kUnit) forget_unit(u);
    const int rc = ps5_vrange_release(reinterpret_cast<void*>(base), len);
    if (rc != 0)
        NXLOG_E(kTag, "release [%llx, +%llx) failed (0x%08x)", static_cast<unsigned long long>(base), static_cast<unsigned long long>(len),
                static_cast<unsigned>(rc));
    return rc == 0;
}

bool commit(uintptr_t base, size_t bytes) {
    // Only units with no backing yet, each whole and left with no access: a unit already backed holds live guest pages whose
    // protection must not change, not even for a moment (the emulation applies the protection of the whole range next).
    for (uintptr_t u = base & ~(kUnit - 1); u < base + bytes; u += kUnit) {
        if (units().count(u)) continue;
        const int rc = ps5_vrange_commit(reinterpret_cast<void*>(u), kUnit, 0);
        if (rc != 0) {
            NXLOG_E(kTag, "commit of the unit at %llx failed (0x%08x): direct memory refused", static_cast<unsigned long long>(u),
                    static_cast<unsigned>(rc));
            // The platform layer may have kept the unit (its last protection change failed after the map): give it back, so its table
            // and this one agree. Nothing happens when it has no such unit.
            ps5_vrange_decommit(reinterpret_cast<void*>(u), kUnit);
            return false;   // the units backed so far stay; the emulation gives back those no committed page uses
        }
        units().insert(u);
        backed_bytes().add(static_cast<int64_t>(kUnit));
    }
    return true;
}

bool protect(uintptr_t base, size_t bytes, int prot) {
    // Only what is mapped: a reserved page with no backing has no access already.
    bool ok = true;
    each_mapped(base, base + bytes, [&](uintptr_t lo, uintptr_t hi) {
        if (sceKernelMprotect(reinterpret_cast<void*>(lo), hi - lo, kernel_prot(prot)) != 0) ok = false;
    });
    if (lazy::any() && !lazy::protect(base, bytes, prot)) ok = false;   // lazy views: kept for the pages not backed yet
    return ok;
}

Section* section_create(uint64_t bytes) {
    auto* s = new Section();
    if (lazy::on()) {
        s->lazy = lazy::create(bytes);
        NXLOG_I(kTag, "section of %llu MiB in direct memory, backed as it is touched", static_cast<unsigned long long>(bytes >> 20));
        return s;
    }
    const int rc = ps5_shm_create(static_cast<size_t>(bytes), &s->shm);
    if (rc != 0) {
        NXLOG_E(kTag, "section of %llu MiB: direct memory refused (0x%08x)", static_cast<unsigned long long>(bytes >> 20),
                static_cast<unsigned>(rc));
        delete s;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    backed_bytes().add(static_cast<int64_t>(s->shm.bytes));
    NXLOG_I(kTag, "section of %llu MiB in direct memory, backed now", static_cast<unsigned long long>(s->shm.bytes >> 20));
    return s;
}

void section_destroy(Section* s) {
    if (!s) return;
    if (s->lazy) {
        lazy::destroy(s->lazy);
        delete s;
        return;
    }
    backed_bytes().sub(static_cast<int64_t>(s->shm.bytes));
    ps5_shm_destroy(&s->shm);
    delete s;
}

void* section_map(Section* s, uint64_t off, size_t bytes, int prot, uintptr_t at) {
    const size_t len = up(bytes, kPage);
    if (s->lazy) return lazy::map(s->lazy, off, bytes, prot, at, at && in_guest_reservation(at, len));
    if (off % kPage || off + len > s->shm.bytes) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    void* view = nullptr;
    int rc = 0;
    if (at && in_guest_reservation(at, len)) {
        if (at % kUnit) {
            SetLastError(ERROR_INVALID_ADDRESS);   // a view starts on the allocation granularity, as on Windows
            return nullptr;
        }
        rc = ps5_shm_map(&s->shm, off, len, reinterpret_cast<void*>(at), shm_prot(prot), PS5_SHM_FIXED, &view);
    } else {
        // Anywhere, or at an address outside the guest reservation: there a fixed map could displace a mapping that is not ours, so
        // the address is only a hint and a view that lands elsewhere is refused.
        rc = ps5_shm_map(&s->shm, off, len, reinterpret_cast<void*>(at), shm_prot(prot), 0, &view);
        if (rc == 0 && at && reinterpret_cast<uintptr_t>(view) != at) {
            ps5_shm_unmap(view, len, 0);
            SetLastError(ERROR_INVALID_ADDRESS);
            return nullptr;
        }
    }
    if (rc != 0) {
        SetLastError(rc == PS5_SHM_NO_PLACE ? ERROR_INVALID_ADDRESS : ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    views()[reinterpret_cast<uintptr_t>(view)] = len;
    return view;
}

bool section_unmap(uintptr_t view, size_t bytes) {
    const size_t len = up(bytes, kPage);
    if (bool ok = false; lazy::any() && lazy::unmap(view, bytes, &ok)) {
        if (!ok) SetLastError(ERROR_INVALID_ADDRESS);
        return ok;
    }
    // The unmap and the re-reservation separately: ps5_shm_unmap's KEEP_RESERVED answers for both at once, and a view whose unmap worked
    // must be forgotten even when the range could not be reserved again.
    if (ps5_shm_unmap(reinterpret_cast<void*>(view), len, 0) != 0) {
        SetLastError(ERROR_INVALID_ADDRESS);
        return false;
    }
    views().erase(view);
    if (in_guest_reservation(view, len)) {   // inside the guest layout the range stays ours: reserved again at once
        void* at = reinterpret_cast<void*>(view);
        const int rc = sceKernelReserveVirtualRange(&at, len, PS5_KERNEL_MAP_FIXED, kPage);
        if (rc != 0 || at != reinterpret_cast<void*>(view)) {
            NXLOG_E(kTag, "view at %llx unmapped, but its range could not be reserved again (0x%08x): a hole in the guest layout",
                    static_cast<unsigned long long>(view), static_cast<unsigned>(rc));
            if (rc == 0) sceKernelMunmap(at, len);
        }
    }
    return true;
}

bool query(uintptr_t a, uintptr_t* base, uintptr_t* size, int* prot) {
    void* start = nullptr;
    void* end = nullptr;
    uint32_t p = 0;
    if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(a), &start, &end, &p) != 0) return false;
    *base = reinterpret_cast<uintptr_t>(start);
    *size = reinterpret_cast<uintptr_t>(end) - reinterpret_cast<uintptr_t>(start);
    *prot = ((p & PS5_KERNEL_PROT_CPU_READ) ? PROT_READ : 0) | ((p & PS5_KERNEL_PROT_CPU_WRITE) ? PROT_WRITE : 0);
    return true;
}

bool fault(uintptr_t a, const FaultInfo& info) { return lazy::any() && lazy::fault(a, info); }

namespace lazy {
void count_backed(int64_t delta) { backed_bytes().add(delta); }
}  // namespace lazy

}  // namespace nxos::vm

bool nxos_back_range(const void* p, size_t n) {
    if (!p || !n || !nxos::vm::lazy::any()) return true;
    return nxos::vm::lazy::back(reinterpret_cast<uintptr_t>(p), n);
}

size_t nxos_vm_describe(uintptr_t a, char* buf, size_t cap) {
    if (!nxos::vm::lazy::any()) return 0;
    return nxos::vm::lazy::describe(a, buf, cap);
}

// Widest range first, asking again on each side of every area found. After tools/ps5/title/title_common.c dmem_free_scan, from Pit
// Stop's runtime/platform/ps5_guest_memory.c (exploitizm/mkw-pit-stop, MIT; tools/ps5/licenses/).
uint64_t nxos_ps5_direct_free(bool* cut) {
    constexpr int kCalls = 1024;
    struct Range {
        int64_t lo, hi;
    };
    std::vector<Range> todo{{0, sceKernelGetDirectMemorySize()}};
    uint64_t total = 0;
    for (int calls = 0; !todo.empty() && calls < kCalls; ++calls) {
        size_t w = 0;
        for (size_t i = 1; i < todo.size(); ++i)
            if (todo[i].hi - todo[i].lo > todo[w].hi - todo[w].lo) w = i;
        const Range r = todo[w];
        todo[w] = todo.back();
        todo.pop_back();
        int64_t at = 0;
        size_t size = 0;
        if (sceKernelAvailableDirectMemorySize(r.lo, r.hi, PS5_KERNEL_DIRECT_ALIGNMENT, &at, &size) != 0 || !size) continue;
        if (at < r.lo || at + static_cast<int64_t>(size) > r.hi) continue;
        total += size;
        if (at - r.lo >= static_cast<int64_t>(PS5_KERNEL_DIRECT_ALIGNMENT)) todo.push_back({r.lo, at});
        if (r.hi - at - static_cast<int64_t>(size) >= static_cast<int64_t>(PS5_KERNEL_DIRECT_ALIGNMENT))
            todo.push_back({at + static_cast<int64_t>(size), r.hi});
    }
    if (cut && !todo.empty()) *cut = true;
    return total;
}

// The platform layer's title heap (malloc and its family in direct memory, ps5platform/heap.h): what it has mapped now.
nxrt::GaugeHook g_gauge_heap("os.heap.mapped_bytes", [] {
    struct ps5_heap_stats st{};
    ::ps5_heap_stats(&st);
    return static_cast<int64_t>(st.mapped_bytes);
});

// The host's pools as gauges too (nxos_host_pools below), so the soak file ([diag] soak_csv) has them beside every other gauge and the
// lowest of a long run can be read from it afterwards.
// One reading serves the four gauges of a sample (the direct-memory scan is up to 1024 kernel calls): kept for a second.
int64_t pool_free(size_t i) {
    static std::mutex mu;
    static NxosHostPool p[4] = {};
    static size_t n = 0;
    static uint64_t at_ms = 0;
    std::lock_guard<std::mutex> lk(mu);
    const uint64_t now_ms = GetTickCount64();
    if (!at_ms || now_ms - at_ms >= 1000) {
        n = nxos_host_pools(p, 4);
        at_ms = now_ms;
    }
    return n > i && p[i].known ? static_cast<int64_t>(p[i].free) : -1;
}
nxrt::GaugeHook g_gauge_direct("os.pool.direct_free_bytes", [] { return pool_free(0); });
nxrt::GaugeHook g_gauge_flexible("os.pool.flexible_free_bytes", [] { return pool_free(1); });
nxrt::GaugeHook g_gauge_pt_cpu("os.pool.pt_cpu_free", [] { return pool_free(2); });
nxrt::GaugeHook g_gauge_pt_gpu("os.pool.pt_gpu_free", [] { return pool_free(3); });

// The floors: direct and flexible memory end the run before a refusal would (docs/ps5/GATES.md, the M3 boot runs: 600 MiB and
// 64 MiB); page-table units at a fifth of the pool, the margin docs/ps5/DESIGN.md section 3 asks of every console run (never past 80%).
// Every pool is always listed; one whose query failed is not known. Free direct memory is a sum of the areas the kernel names, so a
// scan whose calls all fail reads as none free: the guard then ends the run, which is the safe side of not knowing.
size_t nxos_host_pools(NxosHostPool* out, size_t cap) {
    NxosHostPool p[4] = {};
    bool cut = false;
    const int64_t direct_total = sceKernelGetDirectMemorySize();
    const uint64_t direct_free = direct_total > 0 ? nxos_ps5_direct_free(&cut) : 0;
    p[0] = {"direct", "direct memory", true, direct_total > 0, cut, direct_free, static_cast<uint64_t>(direct_total > 0 ? direct_total : 0), 600ull << 20};
    size_t flex_free = 0, flex_total = 0;
    const bool flex = sceKernelAvailableFlexibleMemorySize(&flex_free) == 0 && sceKernelConfiguredFlexibleMemorySize(&flex_total) == 0 && flex_total;
    p[1] = {"flexible", "flexible memory", true, flex, false, flex_free, flex_total, 64ull << 20};
    int ct = 0, cf = 0, gt = 0, gf = 0;
    const bool pt = sceKernelGetPageTableStats(&ct, &cf, &gt, &gf) == 0 && ct > 0 && gt > 0;
    const auto u = [](int v) { return static_cast<uint64_t>(v > 0 ? v : 0); };
    p[2] = {"pt_cpu", "CPU page-table units", false, pt, false, u(cf), u(ct), u(ct) / 5};
    p[3] = {"pt_gpu", "GPU page-table units", false, pt, false, u(gf), u(gt), u(gt) / 5};
    for (size_t i = 0; i < 4 && i < cap; ++i) out[i] = p[i];
    return 4;
}

#endif  // NXRT_PS5
