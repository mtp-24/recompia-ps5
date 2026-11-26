// SPDX-License-Identifier: GPL-3.0-or-later
// Diagnostics: crash report ("HOST EXCEPTION"), thread registry, recent-file ring, freeze watchdog.
// Ideas from smo-recomp (runtime/core/hostrt.c crash_filter, docs/debugging.md), SuperMarioWonderRecomp
// (kernel_watch.cpp hang report, hle_fs.cpp recent files) and ssbu-recomp (tests/DEBUG_MODE.md).
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "nxrt/abi.h"

namespace nxrt {

// ---- thread registry ------------------------------------------------------------------------------------------------
// Every host thread that runs guest code (and the main thread) registers itself so that the crash handler can print its
// Ctx and the watchdog can dump its stack. The registry is independent of the kernel's thread objects.
struct ThreadRecord {
    std::string name;
    uint32_t host_tid = 0;        // GetCurrentThreadId
    void* host_handle = nullptr;  // a real HANDLE opened with THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION
    ::Ctx* ctx = nullptr;         // guest registers of the thread (may be null for a host-only thread)
    uint64_t guest_tid = 0;       // kernel thread id (0 = none)
    uint64_t stack_lo = 0, stack_hi = 0;   // its host stack [lo, hi) (GetCurrentThreadStackLimits at registration; 0, 0 = unknown):
                                           // the frame-pointer walk of a stopped or faulted thread reads nothing outside it
};
// Registers the calling thread (duplicates the pseudo handle into a real one). Sets the thread-local "current Ctx" used by
// the crash handler. A thread with a ctx runs guest code; on the PS5 only such threads can be stopped for their host stack, and
// only while a [prof] tool that stops threads is configured (prof_allow_stop); every other thread is reported as not suspendable
// there, so the freeze watchdog reads its guest Ctx instead. Returns the record index (handle for diag_unregister_thread).
size_t diag_register_thread(const char* name, ::Ctx* ctx, uint64_t guest_tid = 0);
void diag_unregister_thread();                 // the calling thread; closes its handle
::Ctx* diag_thread_ctx();                      // thread-local current Ctx or nullptr
std::vector<ThreadRecord> diag_threads();      // snapshot of the registry (names, tids, Ctx only: host_handle is always null; use diag_threads_dup for a usable handle)
// Like diag_threads, but every host_handle is a private duplicate made under the registry lock, so a thread that unregisters meanwhile cannot
// close it under the caller. The caller must pass the vector to diag_threads_release when done.
std::vector<ThreadRecord> diag_threads_dup();
void diag_threads_release(std::vector<ThreadRecord>& recs);   // closes the duplicates and clears the vector

// ---- recent files ------------------------------------------------------------------------------------------------------
// A ring of the last 32 file/dir opens of any thread, printed by the crash handler: what the game was loading.
void diag_note_file(const char* what, const char* path);       // what: "open", "dir", "read", ...
std::vector<std::string> diag_recent_files();                  // oldest first, "[tid] what path"

// ---- crash handler -------------------------------------------------------------------------------------------------------
struct CrashOptions {
    const char* report_path = nullptr;   // nullptr: "<exe name>_crash.txt" next to the exe; "" = no file
    bool terminate = true;               // after reporting: ExitProcess(exit_code) via TerminateProcess; false in tests
    uint32_t exit_code = 4;
    // Called with the finished report text before termination (tests). May be null.
    void (*on_report)(const char* text, void* user) = nullptr;
    void* user = nullptr;
};
// Installs SetUnhandledExceptionFilter (+ a vectored handler for stack overflow and guest traps 0xE0000001/2). Idempotent.
void crash_install(const CrashOptions& opt = {});
// Builds the report text for an exception without terminating (also used by the self-test).
// Layout (every section is always present, with "(none)" when it has nothing):
//   HOST EXCEPTION 0x<code> at host address 0x<addr> on thread <name> (tid N)
//     in <module> at offset 0x..        (symbolised through symbols.h: "module+0x.. (symbol+0x..)")
//     reading|writing|executing address 0x...        (access violations only)
//   last guest function entered: f_<hex>             (guest_function_of(rip), else Ctx-based when the ABI has one)
//   guest registers: x0..x30, sp, pc-ish, tpidr, tpidrro   (from the thread's registered Ctx)
//   guest frame chain (x29): lr=<hex> <- <hex> ...
//   host call stack (innermost first): module+0xOFFSET (symbol+0x..)   up to 32 frames, via RtlVirtualUnwind
//   guest call stack (innermost first): f_<hex> ...        (lifted functions found on the host stack)
//   threads: one line per registered thread (name, guest tid, lr)
//   last files opened (oldest first): ...
//   frame times of the last 30 s, then the sections registered with diag_add_report (GPU state, graphics pools)
std::string crash_build_report(void* exception_pointers /* EXCEPTION_POINTERS* */);
// The file the crash report goes to: the path given to crash_install, else "<exe name>_crash.txt" next to the exe ("" = no file). The memory guard
// writes its report there too.
std::string crash_report_path();

// ---- sampling profiler (S34) -----------------------------------------------------------------------------------------
// `[prof] sample_hz` > 0 starts a thread that samples every registered thread's host stack, weighted by the CPU cycles the thread used; the
// folded stacks are written at shutdown to `[prof] sample_out`. The label (a scene name set by the test script) is the first field of each stack.
void prof_sampler_start();
void prof_sampler_stop();
void prof_sampler_label(const char* label);
// The calling thread (one that runs guest code, from diag_register_thread) lets the [prof] tools that stop threads for their host
// stack stop it: the sampler and the frame trace's stall dumps. Where a stop is a signal that can end a platform or driver wait with
// EINTR (the PS5: guest threads wait in vkWaitSemaphores through nvnSyncWait, and HLE services block in platform calls), the
// permission is given only while one of them is configured (`[prof] sample_hz` > 0, or `[prof] trace` with `stall_ms` > 0), an
// explicit developer opt-in, and it then serves every stop (the freeze watchdog, diag_thread_dump, the dump_threads request); in
// normal play no thread there is ever signalled. Elsewhere every thread can be stopped already and this does nothing.
void prof_allow_stop();

// ---- freeze watchdog ------------------------------------------------------------------------------------------------------
// A thread checks every poll_ms whether diag_frame_tick() advanced; after `seconds` without a tick it dumps every registered
// thread's host stack (SuspendThread, capture RIP/stack through RtlVirtualUnwind into a fixed buffer, ResumeThread: no
// allocation while a thread is suspended), symbolised, plus guest lr / x29 chain, to the log and to the report file, then calls
// on_fire. It fires once per freeze (re-arms after the next tick).
struct WatchdogOptions {
    double seconds = 0;                  // 0 = [diag] watchdog_seconds (env NXRT_DIAG_WATCHDOG_SECONDS), default 10; < 0 = disabled
    const char* report_path = nullptr;   // nullptr: "<exe name>_freeze.txt" next to the exe; "" = no file
    void (*on_fire)(const char* dump, void* user) = nullptr;
    void* user = nullptr;
    uint32_t poll_ms = 250;
};
void watchdog_start(const WatchdogOptions& opt = {});
void watchdog_stop();
void diag_progress();                  // a heartbeat that is not a frame: long work that is moving (texture transcodes on a cold cache) keeps the watchdog quiet
void diag_frame_tick();                // call once per presented frame (or any heartbeat)
void diag_frame_tick_nolisten();       // the same without calling the frame listener (the test tooling's own boundary)
void diag_set_frame_listener(void (*fn)());   // called by diag_frame_tick after counting (test tooling's frame source "tick"); null removes it
uint64_t diag_frame_count();
// The OS has stopped the app (on = true; Android: sent to the background, SDL's pump then blocks the game's main thread) or let it go on
// (false). While stopped the watchdog does not count, and the one frame interval across the stop is not a hitch. Desktop never calls it.
void diag_set_suspended(bool on);
uint64_t diag_suspend_count();         // how many times diag_set_suspended(true) was called
// ---- start-up stages (src/diag/boot_stages.cpp) ------------------------------------------------------------------------------
// A milestone of the run on its way into the game, named once by the code that reaches it (the game's boot code, the NVN front end's
// "nvn bootstrap", the present path's "first frame", the game layer): one log line with the time and the host's memory pools. A name
// already reached is ignored. [boot] stage_timeout_s > 0 ends a run that reaches no new stage in that many seconds (exit code 70);
// [boot] end_at_stage = NAME ends it [boot] end_after_s seconds after the stage NAME (exit code 0). Any thread.
void boot_stage(const char* name);
bool boot_stage_reached(const char* name);   // the stage has been named (any thread)
// Ends the process with `code` after `seconds` from a thread of its own (src/diag/end_backstop.cpp): armed by code that ends the run on
// purpose before it logs and writes its report, which take locks a stuck thread may hold. Nothing when no thread can be made.
void end_process_after(int code, unsigned seconds);

// Extra sections of the freeze dump and of the crash report: each function returns text (it must never block: the process may be frozen
// or crashing; take locks with try_lock and say "(busy)"). Registered once at start-up. in_crash_report = false keeps a section out of the
// crash report (one it already has, like the frame times).
void diag_add_report(std::string (*fn)(), bool in_crash_report = true);
// The registered sections that go into the crash report, in registration order (crash.cpp). Never blocks: "" while a section is being registered.
std::string diag_crash_extra_reports();
std::string diag_thread_dump();        // the dump text the watchdog produces, on demand (also used by the SIGUSR-style "dump_threads" file)

}  // namespace nxrt
