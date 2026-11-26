// SPDX-License-Identifier: GPL-3.0-or-later
// Pattern from smo-recomp runtime/core/hostrt.c crash_filter (RtlVirtualUnwind loop).
//
// Windows walks the stack with the unwind information RtlLookupFunctionEntry finds for each return address; there is no
// such table on macOS, and arm64 makes the frame pointer chain a first-class thing (the record is {saved fp, saved lr}
// at fp, and the ABI reserves x29 for it), so the walk follows that instead. The same sanity checks lldb applies keep
// a corrupted or absent chain from running off into unmapped memory: 16-byte aligned, at least one frame above sp,
// monotonically increasing, and inside the thread's own stack. That last test matters on x86-64, where a C library or libkernel
// routine may use rbp as a scratch register: a stopped thread's rbp can then hold any value, and a fixed window above sp (8 MiB)
// reaches past the top of a 2 MiB PS5 thread stack into unmapped memory, which would fault the sampler or watchdog thread.
#include "stackwalk.h"

#if !defined(_WIN32)
#include "nxrt/symbols.h"
#endif

namespace nxrt::detail {

#if defined(_WIN32)

size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max, StackOf, StackRange) {
    CONTEXT c = *ctx;
    size_t n = 0;
    while (n < max && c.Rip) {
        frames[n++] = c.Rip;
        DWORD64 image_base = 0;
        RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(c.Rip, &image_base, nullptr);
        if (!rf) {  // leaf function without unwind info: the return address is at [rsp]
            if (c.Rsp < 0x10000) break;
            c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
            c.Rsp += 8;
            if (n > 1) break;   // only the first frame may be a leaf; anything else means we lost the chain
            continue;
        }
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, c.Rip, rf, &c, &handler_data, &establisher, nullptr);
    }
    return n;
}

#else

namespace {

// The frame-pointer walk's test for a record at fp above sp: aligned, its two words inside the thread's stack. A thread whose
// range is unknown (its host gave none) keeps a window of 8 MiB above sp, which a scratch rbp can leave.
bool frame_above(uint64_t fp, uint64_t sp, StackRange stack) {
    if ((fp & 15) != 0 || fp < sp + 16) return false;
    if (stack.hi) return fp >= stack.lo && fp <= stack.hi - 16;   // not sp: an overflowed thread's sp is below lo, its frames are not
    return fp - sp <= (8ull << 20);
}

// x86-64: a pc outside the main image is most often in a C library or libkernel system-call stub, which keeps no frame: its
// caller's return address is the word at sp, and rbp is still the caller's frame, so the chain would skip the caller. That word is
// taken when it points into the main image's code. Only on a stopped thread: the stop signal's handler (no SA_ONSTACK) wrote its
// frame just below that sp, so the word is mapped, whatever rbp holds (rbp not being a frame is the case this exists for). 0 otherwise.
uint64_t return_at_sp(const CONTEXT* ctx, StackOf of) {
#if defined(__x86_64__)
    uint64_t lo = 0, hi = 0;
    if (of != StackOf::Stopped || !symbols_main_range(&lo, &hi) || (ctx->pc >= lo && ctx->pc < hi) || ctx->sp < 0x10000 ||
        (ctx->sp & 7) != 0)
        return 0;
    const uint64_t w = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(ctx->sp));
    return w >= lo && w < hi ? w : 0;
#else
    (void)ctx;
    (void)of;
    return 0;
#endif
}

}  // namespace

size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max, StackOf of, StackRange stack) {
    if (!ctx || !frames || max == 0) return 0;
    size_t n = 0;
    frames[n++] = ctx->pc;
    const uint64_t caller = return_at_sp(ctx, of);
    if (caller && n < max) frames[n++] = caller;
    uint64_t sp = ctx->sp;
    uint64_t fp = ctx->fp;
    bool first = true;
    while (n < max) {
        if (!frame_above(fp, sp, stack)) break;
        const auto* record = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(fp));
        const uint64_t next_fp = record[0];
        const uint64_t lr = record[1];
        if (!lr) break;
        if (!(first && lr == caller)) frames[n++] = lr;   // the stub did keep a frame: its record holds the same return
        first = false;
        if (next_fp <= fp) break;   // no progress: the chain is not one
        sp = fp + 16;
        fp = next_fp;
    }
    return n;
}

#endif

}  // namespace nxrt::detail
