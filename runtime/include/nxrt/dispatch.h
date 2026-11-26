// SPDX-License-Identifier: GPL-3.0-or-later
// Indirect-call dispatch: guest address -> lifted function (hash table), and HLE thunks (placeholder guest addresses for
// host functions: imports, run-time handed-out function pointers). The generated code's call_indirect() lands here.
// Pattern from smo-recomp runtime/core/hostrt.c (fn hash, hostfn_address) and SuperMarioWonderRecomp loader.cpp (thunks).
#pragma once
#include <cstddef>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "nxrt/abi.h"
#include "nxrt/platform_facts.h"

namespace nxrt {

// ---- lifted functions ----------------------------------------------------------------------------------------------
// Registration may happen at any time (module load); lookups are lock free and safe against concurrent registration.
void fn_register(uint64_t guest_addr, GuestFn fn);
GuestFn fn_lookup(uint64_t guest_addr);
size_t fn_count();
void fn_clear();                                  // tests only: no thread may be inside a lookup
// The guest function whose host code contains `host_rip` (nearest registered function at or below it, within 4 MiB), or 0.
// Used by the crash handler and the watchdog to turn a host address into the lifted function it belongs to.
uint64_t guest_function_of(uint64_t host_rip);

// ---- HLE thunks ----------------------------------------------------------------------------------------------------
// Each thunk is a 16-byte slot in [mem::kHleBase, +mem::kHleSize). Calling the address through call_indirect runs the host
// handler with the guest registers; the handler returns by writing x0.. and returning (the caller continues after the call).
uint64_t hle_register(const char* name, HleFn fn);        // makes/updates the thunk for `name`; returns its address
void install_libc_hle();                                  // the SDK's strlen / strcmp / memcpy / ... as host code (libc_hle.cpp, [hle] libc)
uint64_t hle_address(const char* name);                   // thunk for `name`; an unknown name gets a logging stub (x0 = 0)
HleFn hle_lookup(const char* name);                       // the registered handler or nullptr (stubs are not "registered")
// A leaf handler (no guest calls, no faults it must report as the import's, called often: strlen, memcpy) that an import call runs
// directly, skipping the per-thunk call count, [hle] trace and the in_import bookkeeping. The name must be registered first.
void hle_mark_leaf(const char* name);
HleFn hle_leaf_fn(uint64_t addr);                         // the handler of a leaf thunk at addr, else nullptr
bool hle_is_thunk(uint64_t addr);
const char* hle_name_at(uint64_t addr);                   // name behind a thunk address or nullptr
size_t hle_count();
struct HleInfo { std::string name; uint64_t calls = 0; bool stub = false; };   // calls: counted while the thunk is a logging stub only
std::vector<HleInfo> hle_list();                          // every thunk, in creation order (end-of-run report)
void hle_trace_init();                                    // reads [hle] trace / trace_limit; nxrt::init() calls it once after the config is loaded
void hle_clear();                                         // tests only
// Name of the HLE function the calling thread is currently inside, or nullptr.
const char* hle_current_name();
void hle_restore_current(const char* name);               // after a longjmp out of an HLE handler (eh/catch_call.cpp): sets what hle_current_name() answers
// Host state of this thread tied to a guest callback the host is running (bit flags, kHostCb*). The host sets a bit around the guest
// call; a guest exception that unwinds out of the callback longjmps past that reset, so eh/catch_call.cpp saves the flags when a catch
// frame is entered and puts them back when it lands there.
enum : uint32_t { kHostCbCmdMem = 1u << 0 };              // NVN command-memory callback (gfx/nvn/api_cmdbuf.cpp)
uint32_t host_callback_flags();
void host_callback_restore(uint32_t flags);

// Where a thread_local access is a call (facts::kThreadLocalsSlow): bumped whenever what an import call resolves to can change
// (import_cache_invalidate, hle_register, hle_mark_leaf, hle_clear, nxmodule_register, nxmodules_clear): host_import's per-context cache (abi_glue.cpp) drops what it
// holds. A template, so a build without the fact has none.
template <bool kOn = facts::kThreadLocalsSlow>
std::atomic<uint32_t>& import_epoch() {
    static std::atomic<uint32_t> e{1};
    return e;
}
// Bumps import_epoch when it goes out of scope: declared after the lock that guards the change, so the bump comes after the change and
// before the unlock (a thread that read the new epoch can only see the new table).
template <bool kOn = facts::kThreadLocalsSlow>
struct ImportEpochBump {
    ~ImportEpochBump() { if constexpr (kOn) import_epoch().fetch_add(1, std::memory_order_release); }
};

// ---- the dispatch entry used by the ABI (abi_glue.cpp defines call_indirect / guest_trap on top of it) ----------------------
// Runs the lifted function or HLE thunk at `addr` on `c`; an unknown target is a guest trap (GUEST TRAP report, exception
// 0xE0000001, handled by the crash handler).
void dispatch_call(::Ctx* c, uint64_t addr);
[[noreturn]] void trap(const char* what, uint64_t addr);   // logs "GUEST TRAP: what (0xaddr)" and raises 0xE0000001

// A context no thread runs again (a guest thread's, when it exits) gives back the slot it holds in a per-context cache
// (facts::kThreadLocalsSlow; nothing elsewhere), so the slot serves another context. Called on the thread that ran the context.
void dispatch_ctx_release(const ::Ctx* c);   // the indirect-call cache (dispatch.cpp)
void import_ctx_release(const ::Ctx* c);     // host_import's cache (abi_glue.cpp)

}  // namespace nxrt
