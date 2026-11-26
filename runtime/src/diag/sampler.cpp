// SPDX-License-Identifier: GPL-3.0-or-later
// In-process sampling profiler (S34), for machines where no profiler can run without administrator rights.
// `[prof] sample_hz` (env NXRT_PROF_SAMPLE_HZ, default 0 = off): a thread suspends every registered thread (or those named in `[prof]
// sample_threads`, comma-separated) in turn, reads its context, walks
// its host stack (the same allocation-free walk as the freeze watchdog) and resumes it. A thread whose instruction pointer sits on or right
// after a `syscall` instruction (on it: the kernel rewound it to restart the call after the stop signal, os_posix_suspend.cpp) is in the
// kernel (a wait, a sleep, a yield, or a call such as clock_gettime); its sample gets the leaf frame `[wait]`, when the code bytes can be
// read. Every other sample is the thread running user code. Samples are written as folded stacks, equal stacks added up, to
// `[prof] sample_out` (default "prof_samples.folded" in the working folder), now and then and at shutdown:
//   <label>;<thread>;<outermost frame>;...;<leaf frame> <count>
// The label is the scene a script marked with `@log SCENE start NAME` (empty when none). With a linker map (Windows) frames in the game exe
// are named from it (lifted game functions are f_<guest address>) and frames in other modules show as module!+0x<offset, 4 KiB buckets>.
// Without one (POSIX, the PS5) every frame keeps its exact place for an offline symbolizer: module!+0x<offset> in a module the image
// table knows (on the PS5 only the eboot's code, `eboot.bin`), 0x<address> elsewhere (libkernel, libc). The file's header has the image
// ranges and the entry addresses of the C library calls the runtime makes most (nxos_libc_entries), so a leaf in one of them is named:
//   # image <name> 0x<lo> 0x<hi>
//   # entry <name> 0x<address>
// `prof_report.py` (local test script) turns the file into tables; `tools/ps5/sample_report.py` does it for the PS5 with the link's
// unstripped pie.elf. Cost: a few percent of one core per 100 Hz and 10 threads; each sampled thread is stopped for a few microseconds per
// sample. Off (the default), nothing runs.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/ftrace.h"
#include "nxrt/log.h"
#include "nxrt/symbols.h"
#include "stackwalk.h"

namespace nxrt {
namespace {

constexpr size_t kDepth = 32;

struct Sample {
    uint32_t thread = 0;    // index into names
    uint32_t label = 0;     // index into labels
    uint8_t waiting = 0;
    uint8_t n = 0;
    uint64_t frames[kDepth];
};

struct State {
    std::mutex ctl;
    std::thread th;
    std::atomic<bool> stop{false};
    std::mutex lm;                       // labels
    std::vector<std::string> labels{std::string()};
    std::atomic<uint32_t> label{0};
    std::vector<std::string> names;
    std::unordered_map<std::string, uint32_t> agg;     // key = raw sample bytes (thread, label, waiting, n, frames) -> count
    std::string out;
    std::vector<std::string> only;       // [prof] sample_threads: names to sample (empty = every registered thread)
    double hz = 0;
    bool exact = false;                  // no linker map: frames keep exact offsets (frame_name)
    std::string header;                  // the "# image" and "# entry" lines, written when the file opens
    uint64_t total = 0, waiting = 0;
    FILE* f = nullptr;
    std::unordered_map<uint64_t, std::string> cache;
};
State& st() {
    static State* s = new State;
    return *s;
}

uint32_t name_index(State& s, const std::string& n) {
    for (size_t i = 0; i < s.names.size(); i++)
        if (s.names[i] == n) return static_cast<uint32_t>(i);
    s.names.push_back(n);
    return static_cast<uint32_t>(s.names.size() - 1);
}

// True when a `syscall` instruction (0F 05) ends at `ip` (the thread is inside the call) or starts there (the kernel moved the pc back to
// restart the call the stop signal interrupted). No C++ objects here (SEH).
bool in_syscall(uint64_t ip) {
    uint8_t b[4] = {0, 0, 0, 0};
    SIZE_T got = 0;
    // no fault if the page is not mapped or not readable (execute-only code)
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(ip - 2), b, 4, &got) || got != 4) return false;
    return (b[0] == 0x0F && b[1] == 0x05) || (b[2] == 0x0F && b[3] == 0x05);
}

void flush_samples(State& s);

void loop() {
    log_set_thread_name("prof-sampler");
    State& s = st();
    const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / s.hz));
    auto next = std::chrono::steady_clock::now() + period;
    auto last_flush = std::chrono::steady_clock::now();
    std::vector<Sample> batch;
    while (!s.stop.load()) {
        std::this_thread::sleep_until(next);
        next += period;
        if (next < std::chrono::steady_clock::now()) next = std::chrono::steady_clock::now() + period;   // do not catch up after a stall
        std::vector<ThreadRecord> recs = diag_threads_dup();   // private handles: a thread unregistering mid-sample cannot close ours
        batch.assign(recs.size(), Sample{});
        std::vector<char> ok(recs.size(), 0);
        const uint32_t label = s.label.load(std::memory_order_relaxed);
        for (size_t i = 0; i < recs.size(); i++) {
            HANDLE h = static_cast<HANDLE>(recs[i].host_handle);
            if (!h || recs[i].host_tid == GetCurrentThreadId()) continue;
            if (!s.only.empty() && std::find(s.only.begin(), s.only.end(), recs[i].name) == s.only.end()) continue;
            if (SuspendThread(h) == static_cast<DWORD>(-1)) continue;
            CONTEXT tc{};
            tc.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &tc)) {
                const detail::StackRange stack{recs[i].stack_lo, recs[i].stack_hi};
                batch[i].n = static_cast<uint8_t>(detail::capture_stack(&tc, batch[i].frames, kDepth, detail::StackOf::Stopped, stack));
                ok[i] = batch[i].n > 0;
            }
            ResumeThread(h);
            // After the resume: in_syscall reads through ReadProcessMemory, which on POSIX takes the shim's region lock
            // (VirtualQuery) that the stopped thread may hold. The code bytes it reads do not change; frames[0] is the pc.
            if (ok[i]) batch[i].waiting = in_syscall(batch[i].frames[0]) ? 1 : 0;
        }
        const std::vector<std::string> names = [&] {   // the names are copied: the records go away with the handles
            std::vector<std::string> n;
            for (const ThreadRecord& r : recs) n.push_back(r.name);
            return n;
        }();
        diag_threads_release(recs);
        for (size_t i = 0; i < batch.size(); i++) {
            if (!ok[i]) continue;
            batch[i].thread = name_index(s, names[i]);
            batch[i].label = label;
            const Sample& x = batch[i];
            std::string key(reinterpret_cast<const char*>(&x), offsetof(Sample, frames) + x.n * sizeof(uint64_t));
            s.agg[key]++;
            s.total++;
            s.waiting += x.waiting;
        }
        if (std::chrono::steady_clock::now() - last_flush > std::chrono::seconds(3)) {   // the run may end without a normal shutdown: write as we go
            flush_samples(s);
            last_flush = std::chrono::steady_clock::now();
        }
    }
}

std::string frame_name(uint64_t addr, bool exact, std::unordered_map<uint64_t, std::string>& cache) {
    auto it = cache.find(addr);
    if (it != cache.end()) return it->second;
    const SymbolInfo si = symbols_lookup(addr);
    std::string n;
    char b[32];
    if (si.from_map && !si.symbol.empty()) n = si.symbol;
    else if (si.module != "?" && !si.module.empty()) {
        // 4 KiB buckets beside a map (other modules have no symbols); exact without one, for the offline symbolizer
        std::snprintf(b, sizeof b, "!+0x%llx", static_cast<unsigned long long>(exact ? si.offset : si.offset & ~0xfffull));
        n = si.module + b;
    } else if (exact) {
        std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(addr));
        n = b;
    } else n = "unknown";
    for (char& c : n)
        if (c == ';' || c == ' ' || c == '\n') c = '_';
    cache[addr] = n;
    return n;
}

void flush_samples(State& s) {
    if (s.agg.empty()) return;
    if (!s.f) {
        s.f = std::fopen(s.out.c_str(), "wb");
        if (!s.f) {
            NXLOG_W("prof", "cannot write %s", s.out.c_str());
            s.agg.clear();
            return;
        }
        std::fprintf(s.f, "# sampling profiler, %.0f Hz\n%s", s.hz, s.header.c_str());
    }
    for (const auto& kv : s.agg) {
        Sample x{};
        std::memcpy(&x, kv.first.data(), kv.first.size());
        std::string line;
        {
            std::lock_guard<std::mutex> lk(s.lm);
            line = s.labels[x.label];
        }
        line += ';';
        line += s.names[x.thread];
        for (int i = static_cast<int>(x.n) - 1; i >= 0; i--) {
            line += ';';
            line += frame_name(x.frames[i], s.exact, s.cache);
        }
        if (x.waiting) line += ";[wait]";
        std::fprintf(s.f, "%s %u\n", line.c_str(), kv.second);
    }
    s.agg.clear();
    std::fprintf(s.f, "# samples %llu, waiting %llu\n", static_cast<unsigned long long>(s.total), static_cast<unsigned long long>(s.waiting));
    std::fflush(s.f);
}

// Where the frames point, for the offline symbolizer: the image table's main image and the C library entries (POSIX), logged and kept
// for the file's header.
void describe_images(State& s) {
    s.header.clear();
#if !defined(_WIN32)
    symbols_snapshot_images();   // the crash handler took it already when it is on
    char line[160];
    if (uint64_t lo = 0, hi = 0; symbols_main_range(&lo, &hi)) {
        const std::string name = symbols_lookup(lo).module;
        std::snprintf(line, sizeof line, "# image %s 0x%llx 0x%llx\n", name.c_str(), static_cast<unsigned long long>(lo),
                      static_cast<unsigned long long>(hi));
        s.header += line;
        NXLOG_I("prof", "sampling profiler: %s at 0x%llx-0x%llx", name.c_str(), static_cast<unsigned long long>(lo),
                static_cast<unsigned long long>(hi));
    }
    NxosLibcEntry entries[32];
    const size_t n = nxos_libc_entries(entries, sizeof entries / sizeof entries[0]);
    std::string logged;
    for (size_t i = 0; i < n; i++) {
        std::snprintf(line, sizeof line, "# entry %s 0x%llx\n", entries[i].name, static_cast<unsigned long long>(entries[i].addr));
        s.header += line;
        std::snprintf(line, sizeof line, "%s%s 0x%llx", i ? ", " : "", entries[i].name, static_cast<unsigned long long>(entries[i].addr));
        logged += line;
    }
    if (n) NXLOG_I("prof", "sampling profiler: entries %s", logged.c_str());
#endif
    s.exact = symbols_count() == 0;
}

}  // namespace

void prof_sampler_label(const char* label) {
    State& s = st();
    std::lock_guard<std::mutex> lk(s.lm);
    uint32_t idx = 0;
    if (label && *label) {
        for (size_t i = 0; i < s.labels.size(); i++)
            if (s.labels[i] == label) idx = static_cast<uint32_t>(i);
        if (idx == 0) {
            s.labels.push_back(label);
            idx = static_cast<uint32_t>(s.labels.size() - 1);
        }
    }
    s.label.store(idx);
}

namespace {
double sample_hz_key() { return config_get_double("prof", "sample_hz", 0.0); }   // the one reader: prof_sampler_start, prof_allow_stop
}  // namespace

void prof_sampler_start() {
    const double hz = sample_hz_key();
    if (hz <= 0) return;
    State& s = st();
    std::lock_guard<std::mutex> g(s.ctl);
    if (s.th.joinable()) return;
    s.hz = std::min(hz, 2000.0);
    s.out = config_get_str("prof", "sample_out", "prof_samples.folded");
    s.only.clear();
    const std::string only = config_get_str("prof", "sample_threads", "");     // comma-separated thread names, e.g. main,nvn-render
    for (size_t a = 0; a < only.size();) {
        size_t b = only.find(',', a);
        if (b == std::string::npos) b = only.size();
        if (b > a) s.only.push_back(only.substr(a, b - a));
        a = b + 1;
    }
    describe_images(s);
    s.stop = false;
    s.th = std::thread(loop);
    NXLOG_I("prof", "sampling profiler: %.0f Hz, output %s", s.hz, s.out.c_str());
}

void prof_allow_stop() {
#if !defined(_WIN32)
    if (sample_hz_key() > 0 || ft::stall_dumps_configured()) nxos_thread_allow_stop();   // a no-op on every POSIX host but the PS5
#endif
}

void prof_sampler_stop() {
    State& s = st();
    std::lock_guard<std::mutex> g(s.ctl);
    if (!s.th.joinable()) return;
    s.stop = true;
    s.th.join();
    flush_samples(s);
    if (s.f) {
        std::fclose(s.f);
        s.f = nullptr;
    }
    NXLOG_I("prof", "sampling profiler: samples written to %s", s.out.c_str());
}

}  // namespace nxrt
