// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_lazy.h: sections backed on first touch on the PS5 (os_ps5_lazy.cpp), for the memory backend os_ps5_vm.cpp. Internal to src/os.
//
// [memory] backing = lazy (the default): a section takes no direct memory when it is made. Each 64 KiB unit of it is allocated the first
// time any view of it is touched (a fault), zeroed, and mapped into every view of the section at once, so the views stay aliases of one
// memory. The emulation's protections are kept per page of each view and applied when a unit is mapped. [memory] backing = eager:
// os_ps5_vm.cpp backs a section in full when it is made.
//
// Two rules the callers keep: the kernel does not fault on behalf of a system call, it fails it (EFAULT), so a range a system call will
// read or write is backed first (nxos_back_range, from the wraps of os_ps5_io.cpp); and a GPU must never read a mapping that is
// reserved but not backed, so a range given to the GPU (a pool import) is backed first too.
#pragma once
#include <cstddef>
#include <cstdint>

#include "os_vm.h"

namespace nxos::vm::lazy {

struct Object;

bool on();    // [memory] backing = lazy: a section made now is lazy
bool any();   // a lazy view has been made: the cheap test for the calls every protection change and system call make

Object* create(uint64_t bytes);
void destroy(Object* o);   // after its last view is unmapped; gives its units back

// A view of [off, off + bytes) at `at` (0: anywhere), as section_map: the units already backed are mapped now, the rest at first touch.
// in_guest: `at` lies in the guest reservation (already reserved). Null with the Win32 last error set on failure.
void* map(Object* o, uint64_t off, size_t bytes, int prot, uintptr_t at, bool in_guest);
// True when `view` is a lazy view (then unmapped, *ok saying how that went; inside the guest reservation its range is reserved again);
// false: not one of these.
bool unmap(uintptr_t view, size_t bytes, bool* ok);

// The emulation's protection change (PROT_* bits) over [base, base + bytes): kept for the pages of every lazy view in the range, and
// applied to the units already backed. False when the kernel refused one.
bool protect(uintptr_t base, size_t bytes, int prot);

// The fault path (vm::fault): an access at a whose unit has no backing yet is backed now (true: run the access again). False: not a page
// of a lazy view, or a fault this file does not answer (an access the page does not allow, or one that keeps faulting).
bool fault(uintptr_t a, const FaultInfo& info);

// For the crash report: what this table holds for the page at a (its view, unit, wanted and actual protection), the decisions so far by
// kind, and the latest ones other than "backed". Text into buf (cap bytes, terminated); its length.
size_t describe(uintptr_t a, char* buf, size_t cap);

// Backs every unit of a lazy view that [base, base + bytes) touches. False when direct memory refused a unit.
bool back(uintptr_t base, size_t bytes);

// os_ps5_vm.cpp: the direct memory the backend holds changed by delta bytes (its os.vm.backed_bytes gauge counts lazy units too).
void count_backed(int64_t delta);

}  // namespace nxos::vm::lazy
