// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_signals.h: what the shim's signal handler and process end need from the PS5 (os_ps5_signals.cpp). Internal to src/os.
#pragma once

#include "os_vm.h"

// What the processor said of a fault, from the signal context: on the PS5 (x86-64 FreeBSD) the trap number and the page-fault error code
// (bit 0: a protection violation, else a page that was not present; bit 1: a write). Unknown when the start-up self-test (below) found
// the kernel does not fill them in. Async-signal-safe: loads only.
nxos::vm::FaultInfo nxos_ps5_fault_info(void* uctx, uintptr_t addr);

// Checks, once and before guest code runs, that the kernel fills the trap number and the error code in for the two kinds of fault the
// lazy backing tells apart (a read of a page with no mapping, a write to a read-only page): a deliberate fault of each, caught with a
// guarded call. Until it has run, or if it fails, nxos_ps5_fault_info answers Unknown. One klog line says how it went.
void nxos_ps5_fault_self_test();

// TerminateProcess and ExitProcess on the PS5: stdio flushed, then the title closed through the shell (nxos_ps5_end_title), with a lock-free
// end 10 s later armed first in case the flush waits on a stuck thread's stream lock.
[[noreturn]] void nxos_ps5_end_process(int code);
