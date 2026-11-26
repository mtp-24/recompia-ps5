// SPDX-License-Identifier: GPL-3.0-or-later
// Internal: host stack capture without allocation (safe to call while another thread is suspended).
#pragma once
#include <windows.h>

#include <cstddef>
#include <cstdint>

// The instruction pointer of a CONTEXT: Rip on x64, pc on arm64. The field name is the only difference, and every
// diag path that reads it (sampler.cpp, watchdog.cpp) needs the same one.
#if defined(_M_X64)
#define NX_CONTEXT_PC(c) ((c).Rip)   // the Win32 x64 CONTEXT
#else
#define NX_CONTEXT_PC(c) ((c).pc)    // the arm64 CONTEXT, on Windows and on the POSIX shim alike
#endif

namespace nxrt::detail {

// Whose registers *ctx holds. A thread stopped by SuspendThread was running on that sp, so the word at sp is mapped; a faulting
// thread's sp may have left its stack (a stack overflow faults on the guard page), so its walk reads no word at sp.
enum class StackOf { Stopped, Faulted };

// The thread's own stack, [lo, hi), as it registered it (ThreadRecord::stack_lo / stack_hi); {0, 0} when not known, and the
// frame-pointer walk then keeps to 8 MiB above sp. The Windows walk unwinds by the image's tables and does not use it.
struct StackRange {
    uint64_t lo = 0, hi = 0;
};

// Walks the host stack described by *ctx. Windows uses RtlLookupFunctionEntry/RtlVirtualUnwind; macOS, Linux and the PS5
// the frame-pointer chain (arm64's x29 records, x86-64's rbp ones), with the word at sp on x86-64 (stackwalk.cpp), reading
// no record outside `stack` when it is known. Writes up to `max` return addresses (the first is the current pc). Does not
// modify *ctx. Never allocates.
size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max, StackOf of, StackRange stack);

}  // namespace nxrt::detail
