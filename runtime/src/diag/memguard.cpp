// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from SuperMarioWonderRecomp runtime/src/memguard_win.cpp (MIT, Copyright (c) 2026 BelmanteGu); see THIRD_PARTY_NOTICES.md.
#include "nxrt/game.h"
#include "nxrt/memguard.h"

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/notices.h"
#include "nxrt/text.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace nxrt {
namespace {

using Clock = std::chrono::steady_clock;

struct Settings {
    uint64_t limit;
    uint32_t poll_ms;
    void (*on_exceed)(uint64_t footprint, uint64_t limit, void* user);
    void* user;
};

std::mutex g_ctl;             // serialises start / stop / running
std::mutex g_mu;              // guards g_stop and the poll wait
std::condition_variable g_cv;
bool g_stop = false;          // guarded by g_mu
std::thread g_thread;         // guarded by g_ctl
std::atomic<uint64_t> g_peak{0};
std::atomic<bool> g_tripped{false};
std::atomic<uint64_t (*)()> g_discount{nullptr};

constexpr double kBytesPerGb = 1073741824.0;

uint64_t gb_to_bytes(double gb) {
    const double b = gb * kBytesPerGb;
    if (b >= static_cast<double>(std::numeric_limits<uint64_t>::max())) return std::numeric_limits<uint64_t>::max();
    return static_cast<uint64_t>(b);
}

void raise_peak(uint64_t f) {
    uint64_t p = g_peak.load();
    while (f > p && !g_peak.compare_exchange_weak(p, f)) {
    }
}

// ---- the host's pools (nxos_host_pools, src/os/nx_os.h; none on Windows) ----
struct Pool {
    const char* id = "";
    const char* name = "";
    bool bytes = true, known = false, at_least = false;
    uint64_t free = 0, total = 0, floor = 0;
};
constexpr size_t kMaxPools = 8;

size_t read_pools(Pool* out) {
#if defined(_WIN32)
    (void)out;
    return 0;
#else
    NxosHostPool p[kMaxPools] = {};
    const size_t n = std::min(nxos_host_pools(p, kMaxPools), kMaxPools);
    for (size_t i = 0; i < n; ++i) out[i] = {p[i].id, p[i].name, p[i].bytes, p[i].known, p[i].at_least, p[i].free, p[i].total, p[i].floor};
    return n;
#endif
}

// [memory] floor_<id> over the host's floor: MiB for memory, units for page tables. A value below zero is ignored.
uint64_t floor_of(const Pool& p) {
    const std::string key = std::string("floor_") + p.id;
    if (!config_has("memory", key.c_str())) return p.floor;
    const int64_t v = config_get_int("memory", key.c_str(), -1);
    if (v < 0) return p.floor;
    return p.bytes ? static_cast<uint64_t>(v) << 20 : static_cast<uint64_t>(v);
}

std::string pools_text(const Pool* p, size_t n) {
    std::string s;
    char b[192];
    for (size_t i = 0; i < n; ++i) {
        if (!p[i].known)
            std::snprintf(b, sizeof b, "%s%s not readable", i ? ", " : "", p[i].name);
        else if (p[i].bytes)
            std::snprintf(b, sizeof b, "%s%s %s%llu of %llu MiB free", i ? ", " : "", p[i].name, p[i].at_least ? "at least " : "",
                          static_cast<unsigned long long>(p[i].free >> 20), static_cast<unsigned long long>(p[i].total >> 20));
        else
            std::snprintf(b, sizeof b, "%s%s %s%llu of %llu free", i ? ", " : "", p[i].name, p[i].at_least ? "at least " : "",
                          static_cast<unsigned long long>(p[i].free), static_cast<unsigned long long>(p[i].total));
        s += b;
    }
    return s;
}

// The gauges [memory] census_gauges names, each by its own callback (gauge_read): "name value" ("name MiB" for a *bytes gauge).
std::string census_gauges_text() {
    const std::string list = config_get_str("memory", "census_gauges",
                                            "os.vm.backed_bytes,os.vm.lazy_faults,os.vm.lazy_map_failures,os.heap.mapped_bytes,mem.heap_bytes,"
                                            "nvn.pools_live,nvn.memory_pools.bytes,nvn.shaders.loaded,fs.bytes_read,fs.romfs.host_read_bytes,"
                                            "fs.romfs.host_reads,fs.romfs.host_read_us");
    std::string s;
    char b[160];
    for (const std::string& raw : text::split(list, ',')) {
        const std::string name = text::trim(raw);
        int64_t v = 0;
        if (name.empty() || !gauge_read(name, &v)) continue;
        const bool bytes = name.size() >= 5 && name.compare(name.size() - 5, 5, "bytes") == 0;
        if (bytes) std::snprintf(b, sizeof b, "%s%s %lld MiB", s.empty() ? "" : ", ", name.c_str(), static_cast<long long>(v >> 20));
        else std::snprintf(b, sizeof b, "%s%s %lld", s.empty() ? "" : ", ", name.c_str(), static_cast<long long>(v));
        s += b;
    }
    return s;
}

void emit_report(const std::string& text);

// The memory-limit report: reason, footprint, frame times (emit_report adds the gauges).
void write_limit_report(uint64_t footprint, uint64_t limit) {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc);
    const uint64_t priv = static_cast<uint64_t>(pmc.PrivateUsage);
    char b[512];
    std::string text;
    std::snprintf(b, sizeof b, "MEMORY LIMIT EXCEEDED (reason: memory limit)\n  footprint %.2f GB is over the %.1f GB limit ([memory] limit_gb)\n",
                  static_cast<double>(footprint) / kBytesPerGb, static_cast<double>(limit) / kBytesPerGb);
    text += b;
    std::snprintf(b, sizeof b, "  private commit %.2f GB (the footprint is that minus %.2f GB of video memory), working set %.2f GB, peak working set %.2f GB, peak footprint %.2f GB\n",
                  static_cast<double>(priv) / kBytesPerGb, static_cast<double>(priv > footprint ? priv - footprint : 0) / kBytesPerGb,
                  static_cast<double>(pmc.WorkingSetSize) / kBytesPerGb, static_cast<double>(pmc.PeakWorkingSetSize) / kBytesPerGb,
                  static_cast<double>(g_peak.load()) / kBytesPerGb);
    text += b;
    std::snprintf(b, sizeof b, "  presented frames: %llu\n", static_cast<unsigned long long>(diag_frame_count()));
    text += b;
    text += frame_times_summary(30.0);
    emit_report(text);
}

// A memory report, in the crash report's file: the core of it (text: reason and figures) is logged and written first; the gauges follow
// once read, on a helper thread because a gauge callback takes the lock of the thing it counts and that lock may be held by a stuck
// thread. Then the core to stderr.
void emit_report(const std::string& text) {
    char b[512];
    const std::string path = crash_report_path();
    auto write = [&path](const std::string& t) {
        if (path.empty()) return;
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) return;
        std::fwrite(t.data(), 1, t.size(), f);
        std::fclose(f);
    };
    auto log_text = [](const std::string& t) {
        for (size_t pos = 0; pos < t.size();) {
            size_t eol = t.find('\n', pos);
            if (eol == std::string::npos) eol = t.size();
            NXLOG_E("memory", "%.*s", static_cast<int>(eol - pos), t.data() + pos);
            pos = eol + 1;
        }
    };
    log_text(text);
    log_flush();
    write(text);

    struct Shared {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        std::vector<std::pair<std::string, int64_t>> gauges;
    };
    auto sh = std::make_shared<Shared>();
    std::thread([sh] {
        auto g = gauge_read_all();
        std::lock_guard<std::mutex> lk(sh->m);
        sh->gauges = std::move(g);
        sh->done = true;
        sh->cv.notify_all();
    }).detach();
    std::string gtext;
    {
        std::unique_lock<std::mutex> lk(sh->m);
        if (sh->cv.wait_for(lk, std::chrono::seconds(3), [&] { return sh->done; })) {
            gtext = "gauges:\n";
            for (const auto& kv : sh->gauges) {
                std::snprintf(b, sizeof b, "  %s = %lld\n", kv.first.c_str(), static_cast<long long>(kv.second));
                gtext += b;
            }
        } else {
            gtext = "gauges: (not read: a gauge callback did not return within 3 s)\n";
        }
    }
    log_text(gtext);
    log_flush();
    write(text + gtext);
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
}

// census_gauges_text on a helper thread, waited for at most `wait`: a gauge callback takes the lock of what it counts, and the guard
// thread must never wait on a stuck thread's lock (it would check no floor again). While a helper has not returned no other starts.
// One reader thread for the whole run (a thread a census would cost a stack mapped and unmapped every few seconds): asked by number,
// answers by number. Never destroyed.
struct GaugeReader {
    std::mutex m;
    std::condition_variable cv;
    uint64_t asked = 0, answered = 0;
    std::string text;
    bool started = false;
};
GaugeReader& gauge_reader() {
    static GaugeReader* r = new GaugeReader;
    return *r;
}
void gauge_reader_loop(GaugeReader* r) {
    log_set_thread_name("memguard-gauges");
    std::unique_lock<std::mutex> lk(r->m);
    for (;;) {
        r->cv.wait(lk, [r] { return r->answered < r->asked; });
        const uint64_t n = r->asked;
        lk.unlock();
        std::string t = census_gauges_text();
        lk.lock();
        r->text = std::move(t);
        r->answered = n;
        r->cv.notify_all();
    }
}
std::string census_gauges_bounded(std::chrono::milliseconds wait) {
    GaugeReader& r = gauge_reader();
    std::unique_lock<std::mutex> lk(r.m);
    if (!r.started) {
        try {
            std::thread(gauge_reader_loop, &r).detach();
        } catch (const std::system_error&) {
            return "(gauges not read: no reader thread)";
        }
        r.started = true;
    }
    if (r.answered < r.asked) return "(gauges not read: an earlier read has not returned)";
    const uint64_t want = ++r.asked;
    r.cv.notify_all();
    if (!r.cv.wait_for(lk, wait, [&] { return r.answered >= want; })) return "(gauges not read: a gauge callback did not return in time)";
    return r.text;
}

// A pool under its floor: the report (reason "memory floor": every pool, the frame times; emit_report adds every gauge), then the end.
void end_at_floor(const Pool& p, uint64_t floor, const std::string& pools) {
    char b[512];
    if (p.bytes)
        std::snprintf(b, sizeof b, "MEMORY FLOOR REACHED (reason: memory floor)\n  %s: %s%llu MiB free is below the floor of %llu MiB ([memory] floor_%s)\n",
                      p.name, p.at_least ? "at least " : "", static_cast<unsigned long long>(p.free >> 20), static_cast<unsigned long long>(floor >> 20), p.id);
    else
        std::snprintf(b, sizeof b, "MEMORY FLOOR REACHED (reason: memory floor)\n  %s: %s%llu free is below the floor of %llu ([memory] floor_%s)\n",
                      p.name, p.at_least ? "at least " : "", static_cast<unsigned long long>(p.free), static_cast<unsigned long long>(floor), p.id);
    std::string text = b;
    text += "  pools: " + pools + "\n";
    std::snprintf(b, sizeof b, "  presented frames: %llu\n", static_cast<unsigned long long>(diag_frame_count()));
    text += b;
    text += frame_times_summary(30.0);
    emit_report(text);
}

void guard_loop(Settings s) {
    log_set_thread_name("memguard");
    const double limit_gb = static_cast<double>(s.limit) / kBytesPerGb;
    auto next_log = Clock::now() + std::chrono::seconds(30);
    bool warned = false;
    Pool pools[kMaxPools];
    const bool has_pools = read_pools(pools) > 0;
    const int64_t census_s = config_get_int("memory", "census_s", has_pools ? 5 : 0);
    auto next_census = Clock::now();
    bool pool_warned[kMaxPools] = {};
    bool pool_low[kMaxPools] = {};       // the low-memory notice is up for this pool (shown again once it has recovered)
    int lower_under[kMaxPools] = {};   // consecutive polls whose lower bound was under the floor
    constexpr int kCutPolls = 40;
    std::unique_lock<std::mutex> lk(g_mu);
    for (;;) {
        // Returns true as soon as g_stop is set (memguard_stop notifies), so stop is prompt.
        if (g_cv.wait_for(lk, std::chrono::milliseconds(s.poll_ms), [] { return g_stop; })) return;
        lk.unlock();

        const uint64_t f = memguard_footprint_host();
        raise_peak(f);
        const double gb = static_cast<double>(f) / kBytesPerGb;

        if (has_pools) {
            // The floors first, from the pools alone; then the census, its gauges read on a bounded helper.
            const size_t n = read_pools(pools);
            for (size_t i = 0; i < n; ++i) {
                const Pool& p = pools[i];
                const uint64_t floor = floor_of(p);
                // A pool the kernel did not answer for says nothing about the floor: one warning while it lasts; the next poll asks
                // again. A lower bound under the floor (the direct-memory scan was cut short) is given kCutPolls polls to come back
                // over it, then taken as the breach: a pool that fragmented is a pool running out.
                lower_under[i] = p.known && p.at_least && p.free < floor ? lower_under[i] + 1 : 0;
                const bool blind = !p.known || (lower_under[i] > 0 && lower_under[i] < kCutPolls);
                if (blind != pool_warned[i]) {
                    pool_warned[i] = blind;
                    if (blind)
                        NXLOG_W("memory", "%s: %s; its floor is not checked until it is", p.name,
                                p.known ? "only a lower bound below the floor is known" : "not readable");
                }
                // Half the floor again above it, the player is told on screen to save: the floor ends the run without a save.
                const uint64_t low = floor + floor / 2;
                if (!blind && p.known && !p.at_least) {
                    if (!pool_low[i] && p.free < low) {
                        pool_low[i] = true;
                        NXLOG_W("memory", "%s is low: the run ends below its floor ([memory] floor_%s)", p.name, p.id);
                        notices::post("memory", "Memory is running low: save your game now. The game closes soon if it runs out.", 30.0);
                    } else if (pool_low[i] && p.free > floor * 2) {
                        pool_low[i] = false;
                    }
                }
                if (blind || p.free >= floor || g_tripped.exchange(true)) continue;
                end_process_after(3, 20);   // first: the lines and the report below take locks a stuck thread may hold
                NXLOG_E("memory", "%s is below its floor ([memory] floor_%s): ending the run before an allocation is refused", p.name, p.id);
                end_at_floor(p, floor, pools_text(pools, n));
                std::fflush(nullptr);
                TerminateProcess(GetCurrentProcess(), 3);
            }
            if (census_s > 0 && Clock::now() >= next_census) {
                next_census = Clock::now() + std::chrono::seconds(census_s);
                NXLOG_I("memory", "census: %s; %s", pools_text(pools, n).c_str(), census_gauges_bounded(std::chrono::milliseconds(500)).c_str());
            }
        }

        if (!has_pools && Clock::now() >= next_log) {
            next_log = Clock::now() + std::chrono::seconds(30);
            NXLOG_I("memory", "footprint %.2f GB (peak %.2f GB, limit %.1f GB)", gb,
                    static_cast<double>(g_peak.load()) / kBytesPerGb, limit_gb);
        }

        if (!warned && f > s.limit / 4 * 3) {
            warned = true;
            NXLOG_W("memory", "footprint %.2f GB is past 75%% of the %.1f GB limit ([memory] limit_gb): at the limit the game is stopped with a report", gb, limit_gb);
        }

        if (f > s.limit && !g_tripped.exchange(true)) {
            if (s.on_exceed) {
                s.on_exceed(f, s.limit, s.user);
            } else {
                end_process_after(3, 20);   // first: the lines and the report below take locks a stuck thread may hold
                NXLOG_E("memory", "%.2f GB is over the %.1f GB limit ([memory] limit_gb): stopping", gb, limit_gb);
                write_limit_report(f, s.limit);
                std::fflush(nullptr);
                TerminateProcess(GetCurrentProcess(), 3);
            }
        }

        lk.lock();
    }
}

}  // namespace

uint64_t memguard_footprint() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
        return 0;
    return static_cast<uint64_t>(pmc.PrivateUsage);
}

void memguard_set_discount(uint64_t (*gpu_bytes)()) { g_discount.store(gpu_bytes); }

std::string memguard_pools_text() {
    Pool pools[kMaxPools];
    return pools_text(pools, read_pools(pools));
}

uint64_t memguard_footprint_host() {
    const uint64_t f = memguard_footprint();
    auto fn = g_discount.load();
    const uint64_t d = fn ? fn() : 0;
    return d < f ? f - d : 0;
}

double memguard_limit_gb(const char* env_text) {
    const double gb = env_text ? std::atof(env_text) : 0.0;
    return (gb > 0.0 && std::isfinite(gb)) ? gb : 8.0;
}

void memguard_start(const MemGuardOptions& opt) {
    std::lock_guard<std::mutex> ctl(g_ctl);
    if (g_thread.joinable()) return;  // already running: ignored

    Settings s{};
    s.limit = opt.limit_bytes ? opt.limit_bytes : gb_to_bytes(memguard_limit_gb(config_get_str("memory", "limit_gb", game::info().platform == game::Platform::Switch2 ? "16" : "8").c_str()));
    const int64_t poll = config_get_int("memory", "poll_ms", 250);
    s.poll_ms = opt.poll_ms ? opt.poll_ms : (poll > 0 ? static_cast<uint32_t>(poll) : 250u);
    s.on_exceed = opt.on_exceed;
    s.user = opt.user;

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stop = false;
    }
    g_peak.store(0);
    g_tripped.store(false);
    g_thread = std::thread(guard_loop, s);
}

void memguard_stop() {
    std::lock_guard<std::mutex> ctl(g_ctl);
    if (!g_thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stop = true;
    }
    g_cv.notify_all();
    g_thread.join();
}

}  // namespace nxrt
