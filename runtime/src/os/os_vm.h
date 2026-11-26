// SPDX-License-Identifier: GPL-3.0-or-later
// os_vm.h: the host's virtual memory under the shim's VirtualAlloc / section emulation (os_posix_mem.cpp). Internal to src/os.
//
// os_posix_mem.cpp keeps the guest-granular table (what is reserved and committed, with which protection, which view of which section)
// and decides what to ask; a backend only maps. One backend per host, chosen by the build (runtime/CMakeLists.txt): os_posix_vm.cpp
// (mmap; Mach VM on macOS, memfd on Android) and os_ps5_vm.cpp (direct memory on the PS5). Protections are PROT_* values. The
// emulation calls every function below with its table lock held, so a backend needs no lock of its own for the emulation's sake.
//
// Backing. commit() is where a host that charges memory up front charges it: the PS5 backs a committed range with direct memory there,
// before it returns (eager backing, docs/ps5/GATES.md condition 1), and a section with all of its memory at section_create(). A host
// that charges pages on first touch (mmap, POSIX shared memory) does nothing in commit() or decommit(); the protection the emulation
// applies next is all it needs. A backend that backs lazily (the PS5's [memory] backing = lazy) backs in fault() and keeps the rest.
#pragma once
#include <cstddef>
#include <cstdint>

namespace nxos::vm {

size_t page();             // the host page: what protect() works in (16 KiB on Apple Silicon and the PS5, 4 KiB elsewhere)
size_t backing_unit();     // what commit() backs and decommit() gives back at a time: the page on mmap hosts, 64 KiB on the PS5
uint64_t total_bytes();    // the memory the host gives the process in all (GlobalMemoryStatusEx), 0 if unknown

// The guest layout's own reservation, when the host holds one for it (the executable's __GUEST segment on macOS; [kGuestBase,
// kLayoutEnd) reserved at the first question on Android and the PS5). Inside it nothing but the emulation maps, so the emulation's
// table alone says whether a range there is free.
bool guest_reservation(uintptr_t* lo, uintptr_t* hi);
bool in_guest_reservation(uintptr_t base, size_t bytes);

// Address space. A reservation has no access and is charged nothing.
void* reserve_any(size_t bytes);                 // anywhere; nullptr on failure
bool reserve_at(uintptr_t base, size_t bytes);   // exactly there, or false (taken, or an address the host cannot reserve at)
bool release(uintptr_t base, size_t bytes);      // a whole reserve_* range, with everything committed in it

// Backing inside a reservation. commit() backs every backing unit [base, base + bytes) touches that has none yet and leaves each such
// unit with no access; it changes nothing that was backed before (a unit shared with live guest pages keeps their protection), so the
// protection the emulation applies next is the only one. decommit() gives back the backing of the units wholly inside the range; the
// emulation calls it only for units none of whose pages is committed any more. discard() is for the decommitted pages of a unit that
// stays backed: on a host that backs up front they read zero at their next commit, as a unit given back and backed again does (mmap
// hosts keep the contents, as before this interface). protect() takes committed pages and section views, and PROT_NONE also over
// reserved pages that have no backing.
bool commit(uintptr_t base, size_t bytes);
bool decommit(uintptr_t base, size_t bytes);
void discard(uintptr_t base, size_t bytes);
bool protect(uintptr_t base, size_t bytes, int prot);

// Sections: memory several views share (CreateFileMapping). Errors set the Win32 last error.
struct Section;
Section* section_create(uint64_t bytes);
void section_destroy(Section* s);   // after its last view is unmapped
// A view of [off, off + bytes) at `at`, or anywhere for 0. The emulation has checked `at` against its own table; the backend refuses an
// address it cannot take without displacing a mapping that is not the emulation's (ERROR_INVALID_ADDRESS).
void* section_map(Section* s, uint64_t off, size_t bytes, int prot, uintptr_t at);
bool section_unmap(uintptr_t view, size_t bytes);

// The shim's signal handler, before any vectored handler: an access at a that faulted because the backend backs memory as it is touched
// and had not backed that page yet. True when it is backed now and the access should run again. Called on the faulting thread, maybe
// with any lock of the runtime held but none of this interface's: it must not take the emulation's lock.
// info: what the processor said of the fault, where the host reports it (the PS5: the page-fault error code).
enum class FaultCause { Unknown, NotPresent, Protection };
struct FaultInfo {
    FaultCause cause = FaultCause::Unknown;
    int write = -1;   // 1 a write, 0 a read, -1 not known
};
bool fault(uintptr_t a, const FaultInfo& info);

// A mapping the emulation's table does not hold (VirtualQuery's fallback, crash.cpp's "is this readable"): its range and PROT_*.
bool query(uintptr_t a, uintptr_t* base, uintptr_t* size, int* prot);

}  // namespace nxos::vm
