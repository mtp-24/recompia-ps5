// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_signals.cpp: the PS5's part of the shim's signal handler and process end (os_ps5_signals.h).
//
// The lazy backing (os_ps5_lazy.cpp) must tell a page with no mapping from a protection fault, and a read from a write. x86-64 says both in
// the page-fault error code, which FreeBSD's mcontext carries with the trap number; whether the console's kernel fills them in for a title
// is checked once, at start, by faulting on purpose: a read of a reserved page with no mapping and a write to a read-only page. Until that
// check has passed every fault is reported as Unknown, which the lazy backing handles without the cause (a bounded retry).
#include "nx_os.h"
#include "os_ps5_signals.h"

#if defined(NXRT_PS5)

#include <signal.h>
#include <stdio.h>

#include "ps5platform/context.h"   // ucontext_t as the console lays it out (checked at compile time)

#include <atomic>
#include <cstdio>

#include "ps5platform/klog.h"
#include "ps5platform/shm.h"

namespace {

constexpr long kTrapPageFault = 12;   // T_PAGEFLT
constexpr long kErrProtection = 1, kErrWrite = 2;

std::atomic<bool> g_trusted{false};             // the self-test passed: the error code is read
std::atomic<uintptr_t> g_probe{0};              // the self-test's page: its faults are recorded below
std::atomic<long> g_probe_trapno{-1}, g_probe_err{-1};

volatile int g_sink = 0;   // the self-test's read goes somewhere

void probe_read(void* p) { g_sink = *static_cast<volatile int*>(p); }
void probe_write(void* p) { *static_cast<volatile int*>(p) = 1; }

}  // namespace

nxos::vm::FaultInfo nxos_ps5_fault_info(void* uctx, uintptr_t addr) {
    nxos::vm::FaultInfo fi;
    const auto* uc = static_cast<const ucontext_t*>(uctx);
    if (!uc) return fi;
    if (const uintptr_t probe = g_probe.load(std::memory_order_acquire); probe && addr - probe < 0x10000) {   // the self-test's own fault
        g_probe_trapno.store(static_cast<long>(uc->uc_mcontext.mc_trapno), std::memory_order_relaxed);
        g_probe_err.store(static_cast<long>(uc->uc_mcontext.mc_err), std::memory_order_relaxed);
        return fi;
    }
    if (!g_trusted.load(std::memory_order_relaxed) || uc->uc_mcontext.mc_trapno != kTrapPageFault) return fi;
    fi.cause = (uc->uc_mcontext.mc_err & kErrProtection) ? nxos::vm::FaultCause::Protection : nxos::vm::FaultCause::NotPresent;
    fi.write = (uc->uc_mcontext.mc_err & kErrWrite) ? 1 : 0;
    return fi;
}

void nxos_ps5_fault_self_test() {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;
    void* page = nullptr;
    if (ps5_vrange_reserve(0x10000, nullptr, 0x10000, &page) != 0) {
        sceKernelDebugOutText(0, "[nxrt] fault self-test: no range to test in: the fault cause is not read\n");
        return;
    }
    long read_trap = -1, read_err = -1, write_trap = -1, write_err = -1;
    g_probe.store(reinterpret_cast<uintptr_t>(page), std::memory_order_release);
    // 1. a read of a reserved page with no mapping: a page fault, not present, a read
    const bool read_faulted = nxos_guarded_call(probe_read, page) == 0;   // 0: the call faulted (nx_os.h)
    read_trap = g_probe_trapno.load();
    read_err = g_probe_err.load();
    // 2. a write to a read-only page: a page fault, a protection violation, a write
    g_probe_trapno.store(-1);
    g_probe_err.store(-1);
    bool write_faulted = false;
    if (ps5_vrange_commit(page, 0x10000, PS5_SHM_READ) == 0) {
        write_faulted = nxos_guarded_call(probe_write, page) == 0;
        write_trap = g_probe_trapno.load();
        write_err = g_probe_err.load();
        ps5_vrange_decommit(page, 0x10000);
    }
    g_probe.store(0, std::memory_order_release);
    ps5_vrange_release(page, 0x10000);
    const bool ok = read_faulted && write_faulted && read_trap == kTrapPageFault && write_trap == kTrapPageFault &&
                    (read_err & (kErrProtection | kErrWrite)) == 0 && (write_err & (kErrProtection | kErrWrite)) == (kErrProtection | kErrWrite);
    g_trusted.store(ok, std::memory_order_release);
    char line[256];
    std::snprintf(line, sizeof line,
                  "[nxrt] fault self-test: read of an unmapped page trap %ld err 0x%lx, write to a read-only page trap %ld err 0x%lx: %s\n",
                  read_trap, read_err, write_trap, write_err, ok ? "the fault cause is read" : "the fault cause is NOT read (Unknown)");
    sceKernelDebugOutText(0, line);
}

[[noreturn]] void nxos_ps5_end_process(int code) {
    nxos_ps5_end_title_after(code, 10000);   // armed first: the flush may wait on a stream lock a stuck thread holds
    std::fflush(nullptr);
    nxos_ps5_end_title(code);
}

#endif  // NXRT_PS5
