// SPDX-License-Identifier: GPL-3.0-or-later
// Memory census gauges (include/nxrt/census.h): guest pages touched, split by the GPU back end's pools and imports and by layout region,
// and the process' threads, host stacks and footprint. One scan per sampler tick serves every census gauge.
#include "nxrt/census.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

#include "nxrt/gauge.h"
#include "nxrt/memory.h"

#if defined(__APPLE__) || defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

namespace nxrt::census {
namespace {

std::atomic<PoolSource> g_pool_source{nullptr};

uint64_t merge(Ranges& r) {      // sorts and merges in place; returns the bytes covered
    std::sort(r.begin(), r.end());
    Ranges out;
    for (const auto& x : r) {
        if (!out.empty() && x.first <= out.back().second) out.back().second = std::max(out.back().second, x.second);
        else out.push_back(x);
    }
    r.swap(out);
    uint64_t n = 0;
    for (const auto& x : r) n += x.second - x.first;
    return n;
}

// The same pages counted in 64 KiB units, the granule a host that maps memory in 64 KiB pieces backs (the PS5's direct memory): a unit
// counts when any touched host page lies in it. total: every such unit; in[i]: units with a touched page inside marks[i]; outside0:
// units with a touched page outside marks[0] (the pools).
constexpr uint64_t kUnit = 64 * 1024;
struct Units {
    uint64_t total = 0, outside0 = 0;
    std::vector<uint64_t> in;
};

// Host pages of [kGuestBase, kLayoutEnd) that are resident or compressed, alias views left out. marks[i]: sorted, merged ranges whose share
// of those pages goes to (*marked)[i]. *skipped: bytes mincore refused (a region unmapped between the walk and the scan). False: no answer.
bool guest_residency(const std::vector<Ranges>& marks, uint64_t* total_out, std::vector<uint64_t>* marked_out, uint64_t* skipped, Units* units) {
#if defined(__APPLE__) || defined(__linux__)
    const uint64_t hp = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    Ranges ranges;
#if defined(__APPLE__)
    // Every VM region in the layout (images, heap view, stacks, kernel region, other mappings). A no-access region the kernel says holds no
    // page (the reserved remainder of the layout, decommitted ranges) is skipped: scanning the ~56 GiB reservation page by page is what
    // made a scan slow.
    for (mach_vm_address_t a = mem::kGuestBase; a < mem::kLayoutEnd;) {
        mach_vm_size_t sz = 0;
        natural_t depth = 0;
        vm_region_submap_info_data_64_t info{};
        mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &a, &sz, &depth, reinterpret_cast<vm_region_recurse_info_t>(&info), &cnt) != KERN_SUCCESS) break;
        if (a >= mem::kLayoutEnd) break;
        const bool empty = info.protection == VM_PROT_NONE && info.pages_resident == 0 && info.pages_swapped_out == 0;
        if (!empty) ranges.emplace_back(std::max<uint64_t>(a, mem::kGuestBase), std::min<uint64_t>(a + sz, mem::kLayoutEnd));
        a += sz;
    }
#else
    if (mem::heap_exists()) ranges.emplace_back(mem::kHeapBase, mem::kHeapBase + mem::heap_reserved());
    {
        Ranges fx;
        mem::fixed_regions(fx);
        for (const auto& [addr, size] : fx) ranges.emplace_back(addr, addr + size);
    }
    std::sort(ranges.begin(), ranges.end());
#endif
    Ranges cut{{mem::kAliasBase, mem::kAliasBase + mem::kAliasSize}};
    {
        Ranges views;
        mem::alias_views(views);
        for (const auto& [addr, size] : views) cut.emplace_back(addr, addr + size);
    }
    std::sort(cut.begin(), cut.end());
    std::vector<uint64_t> marked(marks.size(), 0);
    std::vector<size_t> mi(marks.size(), 0);
    uint64_t total = 0;
    units->in.assign(marks.size(), 0);
    uint64_t unit_id = ~0ull;
    bool u_any = false, u_out0 = false;
    std::vector<bool> u_in(marks.size(), false);
    const auto flush = [&] {
        if (u_any) units->total += kUnit;
        if (u_out0) units->outside0 += kUnit;
        for (size_t i = 0; i < marks.size(); ++i)
            if (u_in[i]) units->in[i] += kUnit;
        u_any = u_out0 = false;
        std::fill(u_in.begin(), u_in.end(), false);
    };
    std::vector<unsigned char> vec;
    constexpr uint64_t kStep = 64ull << 20;    // mincore 64 MiB at a time (each call holds the VM map for its length)
    for (auto [lo, hi] : ranges) {
        lo &= ~(hp - 1);
        hi = (hi + hp - 1) & ~(hp - 1);
        for (uint64_t a = lo; a < hi;) {
            bool skip = false;
            for (const auto& c : cut)
                if (a >= c.first && a < c.second) { a = (c.second + hp - 1) & ~(hp - 1); skip = true; break; }
            if (skip) continue;
            uint64_t end = std::min(hi, a + kStep);
            for (const auto& c : cut)
                if (c.first > a && c.first < end) end = c.first & ~(hp - 1);
            if (end <= a) { a += hp; continue; }
            const size_t n = static_cast<size_t>((end - a) / hp);
            vec.assign(n, 0);
#if defined(__APPLE__)
            char* vp = reinterpret_cast<char*>(vec.data());
#else
            unsigned char* vp = vec.data();
#endif
            if (mincore(reinterpret_cast<void*>(a), static_cast<size_t>(end - a), vp) != 0) {
                *skipped += end - a;
                a = end;
                continue;
            }
            for (size_t k = 0; k < n; ++k) {
#if defined(__APPLE__)
                const bool in = (vec[k] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) != 0;
#else
                const bool in = (vec[k] & 1) != 0;
#endif
                if (!in) continue;
                const uint64_t pa = a + k * hp;
                total += hp;
                if (pa / kUnit != unit_id) {
                    flush();
                    unit_id = pa / kUnit;
                }
                u_any = true;
                for (size_t i = 0; i < marks.size(); ++i) {
                    const Ranges& m = marks[i];
                    while (mi[i] < m.size() && m[mi[i]].second <= pa) ++mi[i];
                    // the share of this host page inside the marked ranges (a range need not start or end on a host page, and two can share one)
                    uint64_t share = 0;
                    for (size_t j = mi[i]; j < m.size() && m[j].first < pa + hp; ++j)
                        share += std::min(pa + hp, m[j].second) - std::max(pa, m[j].first);
                    marked[i] += share;
                    if (share) u_in[i] = true;
                    if (i == 0 && share < hp) u_out0 = true;
                }
            }
            a = end;
        }
    }
    flush();
    *total_out = total;
    *marked_out = std::move(marked);
    return true;
#else
    (void)marks; (void)total_out; (void)marked_out; (void)skipped; (void)units;
    return false;
#endif
}

struct Snapshot {
    int64_t pool_bytes = 0, imported = 0, imported_sum = 0;
    int64_t resident = -1, resident_pools = -1, resident_imported = -1, resident_heap = -1, resident_stack = -1, resident_kernel = -1;
    int64_t scan_us = 0, scan_skipped = 0;
    int64_t units_total = -1, units_outside_pools = -1, units_heap = -1;
    int64_t host_threads = -1, stack_reserved = -1, stack_resident = -1, stack_regions = -1;
    int64_t footprint = -1, footprint_peak = -1, resident_peak = -1;
};

#if defined(__APPLE__)
// Host thread stacks: VM regions tagged VM_MEMORY_STACK, reserved and resident-or-compressed bytes. One walk of the whole map.
void host_stacks(Snapshot& s) {
    s.stack_reserved = s.stack_resident = s.stack_regions = 0;
    mach_vm_address_t a = 0;
    natural_t depth = 0;
    for (;;) {
        mach_vm_size_t sz = 0;
        vm_region_submap_info_data_64_t info{};
        mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &a, &sz, &depth, reinterpret_cast<vm_region_recurse_info_t>(&info), &cnt) != KERN_SUCCESS) break;
        if (info.is_submap) { ++depth; continue; }
        if (info.user_tag == VM_MEMORY_STACK) {
            s.stack_reserved += static_cast<int64_t>(sz);
            s.stack_resident += static_cast<int64_t>(info.pages_resident + info.pages_swapped_out) * static_cast<int64_t>(vm_page_size);
            s.stack_regions += 1;
        }
        a += sz;
    }
}

void host_process(Snapshot& s) {
    thread_act_array_t list = nullptr;
    mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &list, &n) == KERN_SUCCESS) {
        for (mach_msg_type_number_t i = 0; i < n; ++i) mach_port_deallocate(mach_task_self(), list[i]);
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list), n * sizeof(thread_act_t));
        s.host_threads = static_cast<int64_t>(n);
    }
    task_vm_info_data_t vi{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vi), &count) == KERN_SUCCESS) {
        s.footprint = static_cast<int64_t>(vi.phys_footprint);
        s.resident_peak = static_cast<int64_t>(vi.resident_size_peak);
        if (count >= TASK_VM_INFO_REV3_COUNT) s.footprint_peak = static_cast<int64_t>(vi.ledger_phys_footprint_peak);
    }
    host_stacks(s);
}
#endif

// The snapshot of this sampler tick: the gauges are read one after the other, so the first one scans and the rest reuse it. Leaked, so a
// read during static destruction (the memory guard's report) finds it alive.
Snapshot now() {
    static std::mutex* mu = new std::mutex;
    static Snapshot* last = new Snapshot;
    static std::chrono::steady_clock::time_point at{};
    std::lock_guard<std::mutex> lk(*mu);
    const auto t0 = std::chrono::steady_clock::now();
    if (at != std::chrono::steady_clock::time_point{} && t0 - at < std::chrono::seconds(2)) return *last;
    Snapshot s;
    PoolRanges p;
    if (PoolSource fn = g_pool_source.load()) fn(&p);
    s.pool_bytes = static_cast<int64_t>(merge(p.pools));
    s.imported = static_cast<int64_t>(merge(p.imports));
    s.imported_sum = static_cast<int64_t>(p.import_sum);
    const std::vector<Ranges> marks = {p.pools, p.imports, {{mem::kHeapBase, mem::kHeapBase + mem::heap_reserved()}},
                                       {{mem::kStackBase, mem::kStackBase + mem::kStackSize}}, {{mem::kKernelBase, mem::kKernelBase + mem::kKernelSize}}};
    uint64_t total = 0, skipped = 0;
    std::vector<uint64_t> in;
    Units un;
    if (guest_residency(marks, &total, &in, &skipped, &un) && in.size() == marks.size()) {
        s.units_total = static_cast<int64_t>(un.total);
        s.units_outside_pools = static_cast<int64_t>(un.outside0);
        s.units_heap = static_cast<int64_t>(un.in[2]);
        s.resident = static_cast<int64_t>(total);
        s.resident_pools = static_cast<int64_t>(in[0]);
        s.resident_imported = static_cast<int64_t>(in[1]);
        s.resident_heap = static_cast<int64_t>(in[2]);
        s.resident_stack = static_cast<int64_t>(in[3]);
        s.resident_kernel = static_cast<int64_t>(in[4]);
    }
    s.scan_skipped = static_cast<int64_t>(skipped);
#if defined(__APPLE__)
    host_process(s);
#endif
    at = std::chrono::steady_clock::now();
    s.scan_us = std::chrono::duration_cast<std::chrono::microseconds>(at - t0).count();
    *last = s;
    return s;
}

GaugeHook g_gauges[] = {
    {"census.pool_bytes", [] { return now().pool_bytes; }},
    {"census.pool_imported", [] { return now().imported; }},
    {"census.pool_imported_sum", [] { return now().imported_sum; }},
    {"census.guest_resident", [] { return now().resident; }},
    {"census.guest_resident_pools", [] { return now().resident_pools; }},
    {"census.guest_resident_imported", [] { return now().resident_imported; }},
    {"census.guest_resident_heap", [] { return now().resident_heap; }},
    {"census.guest_resident_stack", [] { return now().resident_stack; }},
    {"census.guest_resident_kernel", [] { return now().resident_kernel; }},
    {"census.scan_us", [] { return now().scan_us; }},
    {"census.scan_skipped", [] { return now().scan_skipped; }},
    {"census.guest_resident_64k", [] { return now().units_total; }},
    {"census.guest_outside_pools_64k", [] { return now().units_outside_pools; }},
    {"census.guest_resident_heap_64k", [] { return now().units_heap; }},
#if defined(__APPLE__)
    {"census.host_threads", [] { return now().host_threads; }},
    {"census.host_stack_reserved", [] { return now().stack_reserved; }},
    {"census.host_stack_resident", [] { return now().stack_resident; }},
    {"census.host_stack_regions", [] { return now().stack_regions; }},
    {"census.footprint", [] { return now().footprint; }},
    {"census.footprint_peak", [] { return now().footprint_peak; }},
    {"census.resident_peak", [] { return now().resident_peak; }},
#endif
};

}  // namespace

void set_pool_source(PoolSource fn) { g_pool_source.store(fn); }

}  // namespace nxrt::census
