// SPDX-License-Identifier: GPL-3.0-or-later
// os_posix_mem.cpp: the POSIX side of src/os/nx_os.h -- VirtualAlloc/Free/Protect/Query and section objects.
//
// This is the one part of the shim that is not a rename. The guest address space is an identity map, so the runtime
// reserves exact addresses, commits and decommits inside a reservation at guest granularity (4 KiB, mem::kPage), and
// maps several views of one pagefile section so that the heap, the NVN memory pools and MapMemory aliases share pages
// (include/nxrt/memory.h). Three facts shape the implementation:
//
//   1. The host page is 16 KiB on Apple Silicon, the guest page is 4 KiB. mprotect() only takes 16 KiB-aligned ranges,
//      so a protection change is applied to the union of every guest page in the touched host pages: if one 4 KiB
//      sub-page needs to be writable, the whole 16 KiB host page is. The guest-level state stays 4 KiB accurate in the
//      table below, which is what VirtualQuery reports and what write_watch.cpp reasons about; only the host-level
//      guard is coarser. A write watch therefore arms 16 KiB at a time on macOS and takes more spurious faults, but it
//      still catches every write.
//   2. Guest code is never executed (docs/macos-port.md D7: the loader's only caller of Prot::RX is the ELF segment
//      mapper). PAGE_EXECUTE* therefore maps to plain read/write, which keeps the whole port clear of MAP_JIT and the
//      allow-jit entitlement on arm64.
//   3. The host's mappings come from a memory backend (os_vm.h): mmap and POSIX shared memory on the desktop and phone hosts
//      (os_posix_vm.cpp), direct memory on the PS5 (os_ps5_vm.cpp). This file keeps the table and decides what to ask; the
//      backend only maps, so the Win32 semantics below are the same on every host.
#include "nx_os_internal.h"
#include "os_vm.h"

#if !defined(_WIN32)

#include "nxrt/gauge.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

using namespace nxos;

namespace nxos {

struct SectionObj : Obj {
    vm::Section* host = nullptr;
    uint64_t size = 0;
    explicit SectionObj() : Obj(Kind::Section) {}
    ~SectionObj() override { vm::section_destroy(host); }   // the last view holds a reference, so none is left
};

}  // namespace nxos

namespace {

// ---- host page geometry ------------------------------------------------------------------------------------------
size_t host_page() { return vm::page(); }

uintptr_t round_down(uintptr_t a) { return a & ~(static_cast<uintptr_t>(host_page()) - 1); }
uintptr_t round_up(uintptr_t a) { return round_down(a + host_page() - 1); }

// ---- region table ------------------------------------------------------------------------------------------------
// Guest-granular bookkeeping for everything VirtualAlloc made or a section view mapped. Sorted by base, non-overlapping.
struct Region {
    uintptr_t base = 0;
    uintptr_t size = 0;
    uintptr_t alloc_base = 0;   // base of the allocation this entry came from (VirtualAlloc / MapViewOfFile); 0 = its own
    DWORD state = MEM_FREE;   // MEM_RESERVE or MEM_COMMIT
    DWORD protect = PAGE_NOACCESS;
    bool own_mapping = false;   // mmap'd by us: MEM_RELEASE munmaps it
    bool section_view = false;
    uint64_t section_off = 0;
    SectionObj* section = nullptr;   // retained while the view exists
};

std::mutex g_reg_mu;
std::vector<Region> g_regions;   // sorted by base

int region_find(uintptr_t a) {
    // Binary search for the region containing `a`.
    size_t lo = 0, hi = g_regions.size();
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (g_regions[mid].base + g_regions[mid].size <= a) lo = mid + 1;
        else hi = mid;
    }
    if (lo < g_regions.size() && g_regions[lo].base <= a) return static_cast<int>(lo);
    return -1;
}

void region_insert(const Region& r) {
    size_t i = 0;
    while (i < g_regions.size() && g_regions[i].base < r.base) ++i;
    g_regions.insert(g_regions.begin() + static_cast<std::ptrdiff_t>(i), r);
}

// Splits the region containing `a` so that a region boundary lands exactly on `a`. Returns the index of the region
// that starts at `a`, or -1.
int region_split_at(uintptr_t a) {
    const int i = region_find(a);
    if (i < 0) return -1;
    Region& r = g_regions[static_cast<size_t>(i)];
    if (r.base == a) return i;
    Region tail = r;
    tail.base = a;
    tail.size = r.base + r.size - a;
    if (tail.section_view) {
        tail.section_off = r.section_off + (a - r.base);
        if (tail.section) retain(tail.section);
    }
    r.size = a - r.base;
    g_regions.insert(g_regions.begin() + i + 1, tail);
    return i + 1;
}

uintptr_t region_alloc(const Region& r) { return r.alloc_base ? r.alloc_base : r.base; }

// The entries of one allocation: a contiguous, sorted range (a region only splits into neighbours). Sets [first, last).
bool region_alloc_range(uintptr_t alloc, size_t* first, size_t* last) {
    bool found = false;
    for (size_t k = 0; k < g_regions.size(); ++k) {
        if (region_alloc(g_regions[k]) != alloc) continue;
        if (!found) {
            *first = k;
            found = true;
        }
        *last = k + 1;
    }
    return found;
}

// Merges the neighbours in [first, last] that describe the same thing now: one state, one protection, one mapping, one section
// slice. Splitting a region at both ends of every protect call otherwise leaves one entry per call behind, and every later call
// walks the table: the write tracker arms and disarms the same pages thousands of times a second. The caller holds g_reg_mu.
//
// `last` is region_split_at()'s answer for the end of the range, which is -1 when the range runs past the final region; the
// merge then walks to the end of the table. The region before `first` is considered too: restoring the protection a page
// already had splits it off and leaves the entry before it describing the same thing, so a repeated arm/disarm of the same
// pages would otherwise leave one entry per page.
void region_coalesce(size_t first, int last) {
    if (g_regions.size() < 2) return;
    const size_t end = last < 0 ? g_regions.size() : static_cast<size_t>(last);
    for (size_t i = first > 0 ? first - 1 : 0; i < end && i + 1 < g_regions.size();) {
        Region& x = g_regions[i];
        const Region& y = g_regions[i + 1];
        // Two allocations that happen to sit next to each other with the same state are not one region: merging them makes
        // VirtualFree/UnmapViewOfFile of the second fail and releasing the first unmap both, which is guest memory still in
        // use (issue 581: garbage vertices, a giant triangle through the scene).
        const bool same = x.base + x.size == y.base && region_alloc(x) == region_alloc(y) && x.state == y.state && x.protect == y.protect &&
                          x.own_mapping == y.own_mapping && x.section_view == y.section_view && x.section == y.section &&
                          (!x.section_view || x.section_off + x.size == y.section_off);
        if (!same) {
            ++i;
            continue;
        }
        if (y.section_view && y.section) release(y.section);   // the merged entry keeps x's reference
        x.size += y.size;
        g_regions.erase(g_regions.begin() + static_cast<std::ptrdiff_t>(i + 1));
    }
}

// ---- protection translation -------------------------------------------------------------------------------------
// PAGE_EXECUTE* loses PROT_EXEC: guest code is never executed (D7), and an executable anonymous mapping on arm64
// macOS needs MAP_JIT plus the allow-jit entitlement.
int prot_of(DWORD protect) {
    const DWORD p = protect & 0xFF;
    switch (p) {
        case PAGE_READONLY: return PROT_READ;
        case PAGE_READWRITE: return PROT_READ | PROT_WRITE;
        case PAGE_WRITECOPY: return PROT_READ | PROT_WRITE;
        case PAGE_EXECUTE: return PROT_READ;
        case PAGE_EXECUTE_READ: return PROT_READ;
        case PAGE_EXECUTE_READWRITE: return PROT_READ | PROT_WRITE;
        case PAGE_EXECUTE_WRITECOPY: return PROT_READ | PROT_WRITE;
        case PAGE_NOACCESS:
        default: return PROT_NONE;
    }
}

DWORD protect_of_posix(int prot, bool writable_copy) {
    const bool r = (prot & PROT_READ) != 0, w = (prot & PROT_WRITE) != 0;
    if (w) return writable_copy ? PAGE_WRITECOPY : PAGE_READWRITE;
    if (r) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

// The host protection of one host page: the union (most permissive) of the committed guest pages inside it. A 4 KiB guest
// page cannot get a protection of its own on a 16 KiB host page, and applying guest runs one by one lets a later
// read-only run take write access away from a page that is read-write in the guest: on macOS that write dies with SIGBUS
// (a protection fault, not a segfault), which is how the first sdk bring-up failed. The caller holds g_reg_mu.
//
// *i is where the walk left off: the first region that can still overlap a later page. Both lists are sorted, so a range is
// read in one forward pass over the table rather than once per page (the old form scanned every region for every page, and
// write tracking applies a range thousands of times a second).
int host_page_protect(uintptr_t h, size_t* i) {
    const uintptr_t end = h + host_page();
    int p = PROT_NONE;
    for (size_t k = *i; k < g_regions.size(); ++k) {
        const Region& r = g_regions[k];
        if (r.base >= end) break;
        if (r.base + r.size <= h) continue;
        if (r.state == MEM_COMMIT) p |= prot_of(r.protect);
    }
    while (*i < g_regions.size() && g_regions[*i].base + g_regions[*i].size <= h) ++*i;
    return p;
}

// Applies the guest-granular table to the host pages covering [base, base+size). Call after the table was updated; the
// pages outside [base, base+size) that share a host page with it are recomputed too. The caller holds g_reg_mu.
//
// One mprotect per run of pages that end up with the same protection, not one per page. This is the hot path of the write
// tracker: arming a 10 MiB pool-copy range used to be 2,560 syscalls, each splitting a VMA and flushing the TLB of every
// thread, and it cost 32 ms of a frame on a Steam Deck (a report against the native Linux build). A run is now one call.
// Host mprotect calls made for the guest-granular protection table (gauge os.mprotect_calls): VirtualProtect (the write tracker, the loader,
// svcSetMemoryPermission) and VirtualAlloc/VirtualFree commits and decommits.
std::atomic<uint64_t> g_mprotect_calls{0};
nxrt::GaugeHook g_gauge_mprotect("os.mprotect_calls", [] { return static_cast<int64_t>(g_mprotect_calls.load(std::memory_order_relaxed)); });

bool apply_host_protect(uintptr_t base, uintptr_t size) {
    if (size == 0) return true;
    const uintptr_t page = host_page();
    const uintptr_t a = round_down(base), b = round_up(base + size);
    size_t i = 0;
    while (i < g_regions.size() && g_regions[i].base + g_regions[i].size <= a) ++i;
    uintptr_t run = a;
    int run_prot = host_page_protect(a, &i);
    for (uintptr_t h = a + page; h < b; h += page) {
        const int p = host_page_protect(h, &i);
        if (p == run_prot) continue;
        g_mprotect_calls.fetch_add(1, std::memory_order_relaxed);
        if (!vm::protect(run, h - run, run_prot)) return false;
        run = h;
        run_prot = p;
    }
    g_mprotect_calls.fetch_add(1, std::memory_order_relaxed);
    return vm::protect(run, b - run, run_prot);
}

// Any region the shim already owns that intersects [base, base+size)? (The caller holds g_reg_mu.)
bool region_overlaps(uintptr_t base, uintptr_t size) {
    for (const Region& r : g_regions) {
        if (r.base >= base + size) break;
        if (r.base + r.size > base) return true;
    }
    return false;
}

// Commits the reserved, non-view regions from index `first` up to address `end` with `protect`: the backend backs each one
// (os_vm.h: the PS5 maps direct memory here, an mmap host does nothing), then the table calls it committed. A region whose backing
// fails stays reserved, and so do the ones after it; false then (give_back_idle() returns what the failed one backed). The caller holds
// g_reg_mu and applies the host protection after, failure or not.
bool commit_reserved(size_t first, uintptr_t end, DWORD protect) {
    for (size_t k = first; k < g_regions.size(); ++k) {
        Region& r = g_regions[k];
        if (r.base >= end) break;
        if (r.state != MEM_RESERVE) continue;
        if (!r.section_view && !vm::commit(r.base, r.size)) return false;
        r.state = MEM_COMMIT;
        r.protect = protect;
    }
    return true;
}

// True when a committed page that is not part of a section view lies in [a, b). The caller holds g_reg_mu.
bool committed_in(uintptr_t a, uintptr_t b) {
    size_t lo = 0, hi = g_regions.size();   // the first region that ends after a
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (g_regions[mid].base + g_regions[mid].size <= a) lo = mid + 1;
        else hi = mid;
    }
    for (size_t k = lo; k < g_regions.size() && g_regions[k].base < b; ++k)
        if (g_regions[k].state == MEM_COMMIT && !g_regions[k].section_view) return true;
    return false;
}

// Gives back the backing of every backing unit (os_vm.h) touched by [a, a + size) that no committed page uses any more: after a decommit,
// or a commit that failed part way. Nothing on an mmap host (decommit does nothing there). The caller holds g_reg_mu.
void give_back_idle(uintptr_t a, uintptr_t size) {
    const uintptr_t unit = vm::backing_unit();
    if (unit <= host_page()) return;   // the host charges pages on first touch: nothing to give back
    for (uintptr_t u = a & ~(unit - 1); u < a + size; u += unit)
        if (!committed_in(u, u + unit)) vm::decommit(u, unit);
}

}  // namespace

bool nxos_guest_reservation(uint64_t* start, uint64_t* end) {
    uintptr_t lo = 0, hi = 0;
    const bool held = vm::guest_reservation(&lo, &hi);
    if (start) *start = lo;
    if (end) *end = hi;
    return held;
}

// ==================================================================================================================
// VirtualAlloc / VirtualFree / VirtualProtect / VirtualQuery
// ==================================================================================================================
LPVOID VirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD protect) {
    if (size == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const uintptr_t want = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t bytes = static_cast<uintptr_t>(size);
    std::lock_guard<std::mutex> guard(g_reg_mu);

    // A new allocation: MEM_RESERVE, or MEM_COMMIT without an address (which reserves and commits, as Windows does).
    if ((type & MEM_RESERVE) || ((type & MEM_COMMIT) && want == 0)) {
        // MEM_RESERVE | MEM_COMMIT reserves and commits in one call, as the Windows API does. Handling only the reservation
        // left the pages PROT_NONE (state MEM_RESERVE, protect as asked), so the first store faulted: [prof] trace's event
        // array is the one caller in the tree and it crashed on its first event (nxrt::ft::event).
        const bool also_commit = (type & MEM_COMMIT) != 0;
        uintptr_t base = want;
        if (want == 0) {
            void* p = vm::reserve_any(bytes);
            if (!p) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return nullptr;
            }
            base = reinterpret_cast<uintptr_t>(p);
        } else {
            // Inside the guest reservation the backend cannot tell the shim's own ranges from free ones (they are all its
            // placeholder): the table answers that.
            if (region_overlaps(want, bytes)) {
                SetLastError(ERROR_INVALID_ADDRESS);
                return nullptr;
            }
            if (!vm::reserve_at(want, bytes)) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return nullptr;
            }
        }
        if (also_commit && !vm::commit(base, bytes)) {
            vm::release(base, bytes);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        Region r;
        r.base = base;
        r.size = bytes;
        r.state = also_commit ? MEM_COMMIT : MEM_RESERVE;
        r.protect = protect;
        r.own_mapping = true;
        r.alloc_base = r.base;
        region_insert(r);
        if (also_commit) apply_host_protect(base, bytes);
        return reinterpret_cast<LPVOID>(base);
    }

    if (type & MEM_COMMIT) {
        const int i = region_find(want);
        if (i < 0 || g_regions[static_cast<size_t>(i)].base + g_regions[static_cast<size_t>(i)].size < want + bytes) {
            SetLastError(ERROR_INVALID_ADDRESS);
            return nullptr;
        }
        // Mark [want, want+bytes) committed. A section view is already mapped (its pages read as zeros until touched),
        // so committing only applies the protection; a plain reservation is backed first (commit_reserved).
        const int lo = region_split_at(want);
        const int hi = region_split_at(want + bytes);
        const bool backed = lo < 0 || commit_reserved(static_cast<size_t>(lo), want + bytes, protect);
        if (lo >= 0) region_coalesce(static_cast<size_t>(lo), hi);
        if (!backed) give_back_idle(want, bytes);
        const bool applied = apply_host_protect(want, bytes);   // also after a failure: the regions committed before it are usable
        if (!backed || !applied) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        return reinterpret_cast<LPVOID>(want);
    }

    SetLastError(ERROR_INVALID_PARAMETER);
    return nullptr;
}

LPVOID VirtualAllocEx(HANDLE, LPVOID addr, SIZE_T size, DWORD type, DWORD protect) {
    return VirtualAlloc(addr, size, type, protect);
}

BOOL VirtualFree(LPVOID addr, SIZE_T size, DWORD type) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    if (a == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(g_reg_mu);
    const int i = region_find(a);
    if (i < 0) {
        SetLastError(ERROR_INVALID_ADDRESS);
        return FALSE;
    }
    Region& r = g_regions[static_cast<size_t>(i)];
    if (r.base != a) {
        // Only the first page of a region can be released.
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (type & MEM_RELEASE) {
        // The whole allocation goes, not only the entry the caller named: a VirtualProtect splits an allocation into several
        // entries, and releasing just the first one left the rest mapped (an old leak, and with the merge above, guest memory
        // that is still in use).
        const uintptr_t alloc = region_alloc(r);
        size_t first = static_cast<size_t>(i), last = first + 1;
        region_alloc_range(alloc, &first, &last);
        uintptr_t total = 0;
        for (size_t k = first; k < last; ++k) total += g_regions[k].size;
        if (r.section_view) vm::section_unmap(alloc, total);
        else vm::release(alloc, total);
        for (size_t k = first; k < last; ++k)
            if (g_regions[k].section) release(g_regions[k].section);
        g_regions.erase(g_regions.begin() + static_cast<std::ptrdiff_t>(first), g_regions.begin() + static_cast<std::ptrdiff_t>(last));
        return TRUE;
    }

    if (type & MEM_DECOMMIT) {
        if (r.section_view) {
            // Windows refuses VirtualFree(MEM_DECOMMIT) on a section view (ERROR_INVALID_PARAMETER); memory.cpp:574
            // documents that and uses VirtualProtect instead, so refusing here keeps the two platforms identical.
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const int lo = region_split_at(a);
        const int hi = region_split_at(a + size);
        for (int k = lo; k >= 0 && k < static_cast<int>(g_regions.size()); ++k) {
            Region& q = g_regions[static_cast<size_t>(k)];
            if (q.base >= a + size) break;
            if (q.state != MEM_COMMIT || q.section_view) continue;
            q.state = MEM_RESERVE;
            q.protect = PAGE_NOACCESS;
            vm::discard(q.base, q.size);   // before the protection below: a unit that stays backed reads zero there (os_vm.h)
        }
        if (lo >= 0) region_coalesce(static_cast<size_t>(lo), hi);
        apply_host_protect(a, size);
        give_back_idle(a, size);   // a host that backs up front gives back the units no committed page uses (os_vm.h)
        return TRUE;
    }

    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}

BOOL VirtualProtect(LPVOID addr, SIZE_T size, DWORD protect, PDWORD old_protect) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    if (a == 0 || size == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(g_reg_mu);
    const int i = region_find(a);
    if (i < 0) {
        SetLastError(ERROR_INVALID_ADDRESS);
        return FALSE;
    }
    if (old_protect) *old_protect = g_regions[static_cast<size_t>(i)].protect;
    const int lo = region_split_at(a);
    const int hi = region_split_at(a + size);
    // A reserved page given access becomes committed (the shim's long-standing reading of VirtualProtect on reserved pages):
    // backed first, as VirtualAlloc(MEM_COMMIT) does.
    if (lo >= 0 && (protect & 0xFF) != PAGE_NOACCESS && !commit_reserved(static_cast<size_t>(lo), a + size, protect)) {
        region_coalesce(static_cast<size_t>(lo), hi);
        give_back_idle(a, size);
        apply_host_protect(a, size);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    for (int k = lo; k >= 0 && k < static_cast<int>(g_regions.size()); ++k) {
        Region& r = g_regions[static_cast<size_t>(k)];
        if (r.base >= a + size) break;
        r.protect = protect;
    }
    if (lo >= 0) region_coalesce(static_cast<size_t>(lo), hi);
    // One pass over the host pages: a guest run that shares a 16 KiB host page with another must not undo it.
    if (!apply_host_protect(a, size)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return TRUE;
}

BOOL VirtualProtectEx(HANDLE, LPVOID addr, SIZE_T size, DWORD protect, PDWORD old_protect) {
    return VirtualProtect(addr, size, protect, old_protect);
}

SIZE_T VirtualQuery(LPCVOID addr, MEMORY_BASIC_INFORMATION* mbi, SIZE_T len) {
    if (!mbi || len < sizeof(MEMORY_BASIC_INFORMATION)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    std::memset(mbi, 0, sizeof *mbi);

    {
        std::lock_guard<std::mutex> guard(g_reg_mu);
        const int i = region_find(a);
        if (i >= 0) {
            const Region& r = g_regions[static_cast<size_t>(i)];
            mbi->BaseAddress = reinterpret_cast<PVOID>(r.base);
            mbi->AllocationBase = reinterpret_cast<PVOID>(r.base);
            mbi->AllocationProtect = r.protect;
            mbi->RegionSize = r.size;   // the whole region from BaseAddress, as Windows reports it (not the rest from `addr`)
            mbi->State = r.state;
            mbi->Protect = r.protect;
            mbi->Type = r.section_view ? MEM_MAPPED : MEM_PRIVATE;
            return sizeof *mbi;
        }
    }

    uintptr_t base = 0, size = 0;
    int prot = 0;
    if (!vm::query(a, &base, &size, &prot)) {
        // Nothing there: report free space up to the next region the kernel knows about, which is what a caller
        // walking the address space expects (nvn_gpu_pool.cpp:127 breaks on State != MEM_COMMIT).
        mbi->BaseAddress = reinterpret_cast<PVOID>(a);
        mbi->RegionSize = host_page();
        mbi->State = MEM_FREE;
        mbi->Protect = PAGE_NOACCESS;
        mbi->Type = 0;
        return sizeof *mbi;
    }
    mbi->BaseAddress = reinterpret_cast<PVOID>(base);
    mbi->AllocationBase = reinterpret_cast<PVOID>(base);
    mbi->AllocationProtect = protect_of_posix(prot, false);
    mbi->RegionSize = size;
    mbi->State = MEM_COMMIT;
    mbi->Protect = protect_of_posix(prot, false);
    mbi->Type = MEM_PRIVATE;
    return sizeof *mbi;
}

SIZE_T VirtualQueryEx(HANDLE, LPCVOID addr, MEMORY_BASIC_INFORMATION* mbi, SIZE_T len) {
    return VirtualQuery(addr, mbi, len);
}

BOOL FlushInstructionCache(HANDLE, LPCVOID, SIZE_T) { return TRUE; }   // no instruction cache to flush: D7

// ==================================================================================================================
// system information
// ==================================================================================================================
void GetSystemInfo(LPSYSTEM_INFO si) {
    if (!si) return;
    std::memset(si, 0, sizeof *si);
#if defined(__APPLE__)
    si->wProcessorArchitecture = PROCESSOR_ARCHITECTURE_ARM64;
#else
    si->wProcessorArchitecture = PROCESSOR_ARCHITECTURE_AMD64;
#endif
    si->dwPageSize = static_cast<DWORD>(host_page());
    si->lpMinimumApplicationAddress = reinterpret_cast<LPVOID>(static_cast<uintptr_t>(0x10000));
    si->lpMaximumApplicationAddress = reinterpret_cast<LPVOID>(~static_cast<uintptr_t>(0));
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    si->dwNumberOfProcessors = n > 0 ? static_cast<DWORD>(n) : 1;
    si->dwActiveProcessorMask = (si->dwNumberOfProcessors < 64) ? ((static_cast<DWORD_PTR>(1) << si->dwNumberOfProcessors) - 1)
                                                                : ~static_cast<DWORD_PTR>(0);
    si->dwAllocationGranularity = 0x10000;   // mem::kAllocGranularity: every section view starts on a 64 KiB boundary
    si->dwProcessorType = 0;
    si->wProcessorLevel = 0;
    si->wProcessorRevision = 0;
}

void GetNativeSystemInfo(LPSYSTEM_INFO si) { GetSystemInfo(si); }

BOOL GlobalMemoryStatusEx(LPMEMORYSTATUSEX ms) {
    if (!ms || ms->dwLength < sizeof(MEMORYSTATUSEX)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const uint64_t mem = vm::total_bytes();
    ms->ullTotalPhys = mem;
    ms->ullAvailPhys = mem;   // unified memory: free RAM is not a meaningful number for the guest
    ms->ullTotalPageFile = mem;
    ms->ullAvailPageFile = mem;
    ms->ullTotalVirtual = mem;
    ms->ullAvailVirtual = mem;
    ms->ullAvailExtendedVirtual = 0;
    ms->dwMemoryLoad = 0;
    return TRUE;
}

// ==================================================================================================================
// sections
// ==================================================================================================================
HANDLE CreateFileMappingW(HANDLE file, void*, DWORD protect, DWORD hi, DWORD lo, LPCWSTR) {
    if (file != INVALID_HANDLE_VALUE) {
        // A named file mapping over a real file is not used by the runtime; refuse rather than silently alias the fd.
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return nullptr;
    }
    if (!(protect & (SEC_RESERVE | SEC_COMMIT | SEC_IMAGE)) && !(protect & (PAGE_READWRITE | PAGE_READONLY))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const uint64_t size = (static_cast<uint64_t>(hi) << 32) | lo;
    if (size == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    vm::Section* host = vm::section_create(size);
    if (!host) return nullptr;   // the backend set the error
    auto* s = new SectionObj();
    s->host = host;
    s->size = size;
    return s;
}

HANDLE CreateFileMappingA(HANDLE file, void* sa, DWORD protect, DWORD hi, DWORD lo, LPCSTR) {
    return CreateFileMappingW(file, sa, protect, hi, lo, nullptr);
}

LPVOID MapViewOfFileEx(HANDLE section, DWORD access, DWORD hi, DWORD lo, SIZE_T size, LPVOID at) {
    auto* s = as<SectionObj>(section, Kind::Section);
    if (!s) {
        SetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    const uint64_t off = (static_cast<uint64_t>(hi) << 32) | lo;
    uint64_t bytes = size;
    if (bytes == 0) bytes = s->size - off;   // a zero size maps to the end of the section
    if (off >= s->size || off + bytes > s->size) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const int prot = (access & FILE_MAP_ALL_ACCESS & (FILE_MAP_READ | FILE_MAP_WRITE)) ? (PROT_READ | PROT_WRITE)
                                                                                      : PROT_READ;
    const uintptr_t want = reinterpret_cast<uintptr_t>(at);
    // Windows fails a fixed view over an occupied range (ERROR_INVALID_ADDRESS), and callers (mem/memory.cpp heap_alias) then try
    // their next candidate. The table answers for the shim's own ranges, which inside the guest reservation the host cannot tell
    // from free ones; the backend refuses the rest. The lock is held from the check to the insert.
    std::lock_guard<std::mutex> guard(g_reg_mu);
    if (want && region_overlaps(want, bytes)) {
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    void* p = vm::section_map(s->host, off, bytes, prot, want);
    if (!p) return nullptr;   // the backend set the error

    Region r;
    r.base = reinterpret_cast<uintptr_t>(p);
    r.size = bytes;
    r.state = MEM_COMMIT;
    r.protect = protect_of_posix(prot, false);
    r.own_mapping = false;
    r.section_view = true;
    r.section_off = off;
    r.section = s;
    r.alloc_base = r.base;
    retain(s);
    region_insert(r);
    return p;
}

LPVOID MapViewOfFile(HANDLE section, DWORD access, DWORD hi, DWORD lo, SIZE_T size) {
    return MapViewOfFileEx(section, access, hi, lo, size, nullptr);
}

BOOL UnmapViewOfFile(LPCVOID view) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(view);
    if (!a) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(g_reg_mu);
    const int i = region_find(a);
    if (i < 0 || g_regions[static_cast<size_t>(i)].base != a || !g_regions[static_cast<size_t>(i)].section_view) {
        SetLastError(ERROR_INVALID_ADDRESS);   // Windows' answer for an address that is not the base of a view
        return FALSE;
    }
    Region& r = g_regions[static_cast<size_t>(i)];
    // a view split by VirtualProtect is several entries: unmap the whole allocation and drop all of them
    const uintptr_t alloc = region_alloc(r);
    size_t first = static_cast<size_t>(i), last = first + 1;
    region_alloc_range(alloc, &first, &last);
    uintptr_t total = 0;
    for (size_t k = first; k < last; ++k) total += g_regions[k].size;
    if (!vm::section_unmap(alloc, total)) return FALSE;   // the backend set the error
    for (size_t k = first; k < last; ++k)
        if (g_regions[k].section) release(g_regions[k].section);
    g_regions.erase(g_regions.begin() + static_cast<std::ptrdiff_t>(first), g_regions.begin() + static_cast<std::ptrdiff_t>(last));
    return TRUE;
}

BOOL FlushViewOfFile(LPCVOID view, SIZE_T size) {
    if (!view) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    // msync on shared memory is a no-op the kernel does not need; report success so the callers do not log a failure.
    (void)size;
    return TRUE;
}

#endif  // !_WIN32
