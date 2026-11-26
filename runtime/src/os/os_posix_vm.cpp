// SPDX-License-Identifier: GPL-3.0-or-later
// os_posix_vm.cpp: the mmap memory backend (os_vm.h) for macOS, Linux and Android.
//
// Pages are charged on first touch: a reservation is a PROT_NONE mapping with MAP_NORESERVE, commit() leaves the pages to the
// protection the emulation applies next, and a section is a POSIX shared memory object (ftruncate gives SEC_RESERVE semantics for
// free) whose MAP_SHARED views share its pages, which is what MapViewOfFileEx must do. The emulation itself is os_posix_mem.cpp.
#include "nx_os_internal.h"
#include "os_vm.h"

#if !defined(_WIN32) && !defined(NXRT_PS5)

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/notices.h"
#include "nxrt/platform_facts.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/sysctl.h>
#else
#include <sys/sysinfo.h>
#endif

#include <atomic>
#include <string>

namespace nxos::vm {

struct Section {
    int fd = -1;
    uint64_t size = 0;
};

namespace {

uintptr_t round_down(uintptr_t a) { return a & ~(static_cast<uintptr_t>(page()) - 1); }

// ---- the free/occupied question for a fixed reservation -----------------------------------------------------------
// Reserve [base, base+size) at exactly that address, or fail. mach_vm_allocate with VM_FLAGS_FIXED refuses an occupied
// range and honours the address; mmap with a hint does neither on macOS (it ignores the hint over most of the address
// space and answers with its own preferred spot), so the hint-and-verify form could never serve the guest's map region
// below the layout -- every svcMapSharedMemory there failed with "not free" even on empty memory.
bool reserve_exact(uintptr_t base, uintptr_t size) {
#if defined(__APPLE__)
    mach_vm_address_t a = base;
    if (mach_vm_allocate(mach_task_self(), &a, size, VM_FLAGS_FIXED) != KERN_SUCCESS) return false;
    if (a != base) {   // cannot happen with VM_FLAGS_FIXED; the check keeps the contract explicit
        mach_vm_deallocate(mach_task_self(), a, size);
        return false;
    }
    mach_vm_protect(mach_task_self(), base, size, FALSE, VM_PROT_NONE);
    return true;
#else
    void* p = ::mmap(reinterpret_cast<void*>(base), size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (reinterpret_cast<uintptr_t>(p) != base) {
        ::munmap(p, size);
        return false;
    }
    return true;
#endif
}

// ---- the executable's __GUEST segment (cmake/guest_segment.py) ------------------------------------------------------
// The kernel maps the main executable's segments at exec, before dyld and libSystem run, so a zero-fill __GUEST segment is
// the only way to own the guest address space before libmalloc's xzone allocator reserves ~24 GiB at random addresses in
// 0x7000000000-0x8000000000, the canonical guest range (mem::kCanonicalBase). The segment is PROT_NONE and the runtime
// replaces parts of it with MAP_FIXED; that is safe because nothing else lives there. dyld slides the image, so the range is
// shifted by the image's slide.
struct GuestRange {
    uintptr_t lo = 0, hi = 0;
};

GuestRange guest_range() {
#if defined(__APPLE__)
    static const GuestRange r = [] {
        GuestRange g;
        const mach_header_64* h = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0));
        if (!h || h->magic != MH_MAGIC_64) return g;
        const intptr_t slide = _dyld_get_image_vmaddr_slide(0);
        const uint8_t* p = reinterpret_cast<const uint8_t*>(h) + sizeof(mach_header_64);
        for (uint32_t i = 0; i < h->ncmds; ++i) {
            const load_command* lc = reinterpret_cast<const load_command*>(p);
            if (lc->cmd == LC_SEGMENT_64) {
                const segment_command_64* s = reinterpret_cast<const segment_command_64*>(p);
                if (std::memcmp(s->segname, "__GUEST", 7) == 0 && s->segname[7] == 0) {
                    g.lo = static_cast<uintptr_t>(s->vmaddr + slide);
                    g.hi = static_cast<uintptr_t>(s->vmaddr + s->vmsize + slide);
                    return g;
                }
            }
            p += lc->cmdsize;
        }
        return g;
    }();
    return r;
#elif defined(__ANDROID__)
    // Android: the runtime reserves the whole layout itself, once, on the first question (mem::init's first fixed reservation,
    // before SDL video, the Vulkan driver or the game library's modules map anything): [kGuestBase, kLayoutEnd) is free in an app
    // process (ART's heaps end under 4 GiB, other mappings grow down from 0x7f..), but a later allocation without an address could
    // land in it, which a region-by-region reservation would only notice when that region fails. PROT_NONE and MAP_NORESERVE: no
    // memory is charged. Inside it VirtualAlloc and MapViewOfFileEx replace the placeholder with MAP_FIXED after the shim's own
    // overlap check, as on macOS.
    static const GuestRange r = [] {
        GuestRange g;
        void* const want = reinterpret_cast<void*>(nxrt::mem::kGuestBase);
        void* p = ::mmap(want, nxrt::mem::kLayoutSize, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == want) {
            g.lo = static_cast<uintptr_t>(nxrt::mem::kGuestBase);
            g.hi = static_cast<uintptr_t>(nxrt::mem::kLayoutEnd);
        } else if (p != MAP_FAILED) {
            ::munmap(p, nxrt::mem::kLayoutSize);   // a kernel without MAP_FIXED_NOREPLACE took it as a hint
        }
        return g;
    }();
    return r;
#else
    return {};
#endif
}

#if !defined(__ANDROID__)
std::atomic<uint32_t> g_section_seq{1};
#endif

// [memory] section_dir: a section file grows with the pages the game touches; with less free space than that use plus a reserve the
// device would fill up during play and the game would die on a write fault. Then the section stays anonymous memory (memfd / zram), with
// one log line and a notice. kSectionFileNeed: expected heap use (about 4.5 GiB) plus a 1 GiB reserve.
constexpr uint64_t kSectionFileNeed = (45ull << 30) / 10 + (1ull << 30);
[[maybe_unused]] bool section_dir_has_room(const std::string& dir) {
    struct statvfs v {};
    if (::statvfs(dir.c_str(), &v) != 0) return true;   // unknown: as before (the open below fails on a missing folder)
    const uint64_t free_b = static_cast<uint64_t>(v.f_bavail) * v.f_frsize;
    if (free_b >= kSectionFileNeed) return true;
    static bool told = false;
    if (!told) {
        told = true;
        const unsigned short_gb = static_cast<unsigned>((kSectionFileNeed - free_b + (1ull << 30) - 1) >> 30);
        NXLOG_W("mem", "section file in %s skipped: %llu MiB free, %llu MiB needed: anonymous shared memory instead", dir.c_str(),
                static_cast<unsigned long long>(free_b >> 20), static_cast<unsigned long long>(kSectionFileNeed >> 20));
        nxrt::notices::post("memory", "Low storage: free about " + std::to_string(short_gb) + " GB for smoother play", 10.0);
    }
    return false;
}

Section* section_of_fd(int fd, uint64_t size) {
    auto* s = new Section();
    s->fd = fd;
    s->size = size;
    return s;
}

}  // namespace

size_t page() {
    static const size_t p = [] {
        long v = sysconf(_SC_PAGESIZE);
        return v > 0 ? static_cast<size_t>(v) : 4096u;
    }();
    return p;
}

uint64_t total_bytes() {
#if defined(__APPLE__)
    uint64_t mem = 0;
    size_t len = sizeof mem;
    if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) != 0) mem = 0;
    return mem;
#else
    struct sysinfo info{};
    return sysinfo(&info) == 0 ? static_cast<uint64_t>(info.totalram) * info.mem_unit : 0;
#endif
}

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
    void* p = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

bool reserve_at(uintptr_t base, size_t bytes) {
    // Inside the guest reservation the range is already mapped PROT_NONE (by the kernel from the __GUEST segment, or by guest_range()
    // on Android), so it is ours to replace: MAP_FIXED. Everywhere else reserve_exact() gets the exact address or fails.
    if (!in_guest_reservation(base, bytes)) return reserve_exact(base, bytes);
    void* p = ::mmap(reinterpret_cast<void*>(base), bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) return false;
    if (reinterpret_cast<uintptr_t>(p) != base) {
        ::munmap(p, bytes);
        return false;
    }
    return true;
}

bool release(uintptr_t base, size_t bytes) {
    // Reservations come from mmap (the __GUEST segment, anonymous) or mach_vm_allocate (an exact address anywhere else); a
    // VM-level deallocation releases both.
#if defined(__APPLE__)
    return mach_vm_deallocate(mach_task_self(), base, bytes) == KERN_SUCCESS;
#else
    return ::munmap(reinterpret_cast<void*>(base), bytes) == 0;
#endif
}

// Pages are charged on first touch: committing is the protection the emulation applies next, and decommitting the PROT_NONE after it
// (the pages stay until the range is released, as before this backend existed).
size_t backing_unit() { return page(); }
bool commit(uintptr_t, size_t) { return true; }
bool decommit(uintptr_t, size_t) { return true; }
void discard(uintptr_t, size_t) {}

bool protect(uintptr_t base, size_t bytes, int prot) { return ::mprotect(reinterpret_cast<void*>(base), bytes, prot) == 0; }

Section* section_create(uint64_t size) {
    // [memory] section_dir: a folder on flash. A section is then an unlinked sparse file there instead of anonymous shared memory, so
    // the kernel writes its cold pages back to the file and drops them under memory pressure instead of swapping them (a phone's zram is
    // small and shared with every app). Only touched pages take space; the file is gone with its last fd, also after a crash.
    // Phones only (facts::kPhone): desktop sections are what they were.
    if constexpr (nxrt::facts::kPhone) {
    if (static const std::string dir = nxrt::config_get_str("memory", "section_dir", ""); !dir.empty() && section_dir_has_room(dir)) {
        int fd = -1;
#if defined(O_TMPFILE)
        fd = ::open(dir.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
#endif
        if (fd < 0) {
            std::string tmpl = dir + "/nxrt-section-XXXXXX";
            fd = ::mkstemp(tmpl.data());
            if (fd >= 0) ::unlink(tmpl.c_str());
        }
        if (fd >= 0 && ::ftruncate(fd, static_cast<off_t>(size)) == 0) {
            NXLOG_I("mem", "section of %llu MiB backed by an unlinked file in %s", static_cast<unsigned long long>(size >> 20), dir.c_str());
            return section_of_fd(fd, size);
        }
        NXLOG_W("mem", "section file in %s failed (errno %d): anonymous shared memory instead", dir.c_str(), errno);
        if (fd >= 0) ::close(fd);
    }
    }
#if defined(__ANDROID__)
    // bionic has no shm_open. A memfd is the same object without a name: sparse after ftruncate (SEC_RESERVE), shared by every
    // MAP_SHARED view, gone with its last fd.
    const int fd = ::memfd_create("nxrt-section", MFD_CLOEXEC);
    if (fd < 0) {
        nxos_set_error_from_errno(errno);
        return nullptr;
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
        const int e = errno;
        ::close(fd);
        nxos_set_error_from_errno(e);
        return nullptr;
    }
    return section_of_fd(fd, size);
#else
    char name[64];
    for (int attempt = 0; attempt < 8; attempt++) {
        const uint32_t id = g_section_seq.fetch_add(1, std::memory_order_relaxed);
        std::snprintf(name, sizeof name, "/nxrt.%u.%u", static_cast<unsigned>(getpid()), id);
        const int fd = ::shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            nxos_set_error_from_errno(errno);
            return nullptr;
        }
        // ftruncate on a POSIX shm object is sparse: pages are charged on first touch, which is exactly SEC_RESERVE.
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            const int e = errno;
            ::close(fd);
            ::shm_unlink(name);
            nxos_set_error_from_errno(e);
            return nullptr;
        }
        // Unlinked at once: the fd keeps the object alive, and a crash (which never runs a destructor) leaves nothing
        // behind. A named object leaked its whole 12 GB per crashed run, tmpfs then filled, and every later mapping
        // faulted with SIGBUS (0xC0000006) on first touch.
        ::shm_unlink(name);
        return section_of_fd(fd, size);
    }
    SetLastError(ERROR_ALREADY_EXISTS);
    return nullptr;
#endif
}

void section_destroy(Section* s) {
    if (!s) return;
    if (s->fd >= 0) ::close(s->fd);
    delete s;
}

void* section_map(Section* s, uint64_t off, size_t bytes, int prot, uintptr_t at) {
    // Windows fails a fixed view when the range is occupied (ERROR_INVALID_ADDRESS); MAP_FIXED silently unmaps whatever
    // is there, so a candidate that overlaps a driver heap or a thread stack would destroy it and the process would jump
    // to garbage much later (a function pointer read back as 1.0f, pc = 0x3f800000). MAP_FIXED_NOREPLACE gives the
    // Windows answer, and callers (mem/memory.cpp heap_alias) then try their next candidate. macOS has no such flag and
    // keeps the old behaviour. Inside the guest reservation the range holds our own placeholder, which MAP_FIXED_NOREPLACE
    // would refuse: there the emulation's table has said the range is free, and MAP_FIXED replaces the placeholder.
#if defined(MAP_FIXED_NOREPLACE)
    const int fixed_flag = MAP_FIXED_NOREPLACE;
#else
    const int fixed_flag = MAP_FIXED;
#endif
    const bool guest = at && in_guest_reservation(at, bytes);
    const int flags = MAP_SHARED | (at ? (guest ? MAP_FIXED : fixed_flag) : 0);
    // The requested protection is applied per view: the pages are already backed by the section, and a view of pages
    // the owner has not committed yet reads as zeros, which is what MapViewOfFile guarantees on Windows too.
    void* p = ::mmap(at ? reinterpret_cast<void*>(at) : nullptr, bytes, prot, flags, s->fd, static_cast<off_t>(off));
#if defined(MAP_FIXED_NOREPLACE)
    if (p == MAP_FAILED && at && !guest && errno == EINVAL) {
        // A kernel before 4.17 answers MAP_FIXED_NOREPLACE with EINVAL instead of EEXIST; that is the only case where the
        // range is worth taking unconditionally (nothing else asked for it).
        p = ::mmap(reinterpret_cast<void*>(at), bytes, prot, MAP_SHARED | MAP_FIXED, s->fd, static_cast<off_t>(off));
    }
#endif
    if (p == MAP_FAILED) {
        if (errno == EEXIST) SetLastError(ERROR_INVALID_ADDRESS);
        else nxos_set_error_from_errno(errno);
        return nullptr;
    }
    if (at && reinterpret_cast<uintptr_t>(p) != at) {
        ::munmap(p, bytes);
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    return p;
}

bool section_unmap(uintptr_t view, size_t bytes) {
    if (::munmap(reinterpret_cast<void*>(view), bytes) == 0) return true;
    nxos_set_error_from_errno(errno);
    return false;
}

// Used by crash.cpp:88 (is this address readable?) and by diag/testtools walks over the module image, which is in the table, so
// this is the malloc'd-memory case.
bool query(uintptr_t a, uintptr_t* base, uintptr_t* size, int* prot) {
#if defined(__APPLE__)
    mach_vm_address_t addr = a;
    mach_vm_size_t len = 0;
    vm_region_basic_info_data_64_t info{};
    mach_port_t object = MACH_PORT_NULL;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    if (mach_vm_region(mach_task_self(), &addr, &len, VM_REGION_BASIC_INFO_64,
                       reinterpret_cast<vm_region_info_t>(&info), &count, &object) != KERN_SUCCESS) {
        return false;
    }
    *base = static_cast<uintptr_t>(addr);
    *size = static_cast<uintptr_t>(len);
    *prot = info.protection;
    return true;
#else
    // No portable query: probe one page with mincore, and report a single page so the caller re-queries the next one.
    unsigned char vec = 0;
    if (::mincore(reinterpret_cast<void*>(round_down(a)), page(), &vec) != 0) return false;
    *base = round_down(a);
    *size = page();
    *prot = PROT_READ | PROT_WRITE;
    return true;
#endif
}

bool fault(uintptr_t, const FaultInfo&) { return false; }   // the kernel backs a page at its first access

}  // namespace nxos::vm

// An mmap host's only limit is the process's footprint (the memory guard's [memory] limit_gb): no pools of its own.
size_t nxos_host_pools(NxosHostPool*, size_t) { return 0; }

// An mmap host's kernel backs a page on any access, a system call's included.
bool nxos_back_range(const void*, size_t) { return true; }

// An mmap host's backend keeps nothing about a page beyond what VirtualQuery says.
size_t nxos_vm_describe(uintptr_t, char*, size_t) { return 0; }

#endif  // !_WIN32 && !NXRT_PS5
