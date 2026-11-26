// SPDX-License-Identifier: GPL-3.0-or-later
// Benchmark: see nxrt/perf_report.h (bench_on) and bench.h (the hitch monitor's hooks).
//
// [bench] seconds > 0 measures that long, from [bench] skip_s after the start-up stage [bench] start_stage (the load before it is left out),
// in windows of the hitch monitor's summary period ([diag] hitch_summary_s, 10 s by default), so every run of the same settings, save and
// input measures the same stretch. Per window, into the log (tag "bench") and at the end into [bench] out (JSON):
//   - frames and their interval: p50 / p95 / p99 / max (ms between presented frames);
//   - their work: the interval less the frame limiter's wait (on the present path or the game's main thread), the same percentiles;
//   - the stages' own time per frame, which run beside each other: the presenting game thread's (its interval less its limiter, present
//     back pressure and system-call waits), the render thread's (its replay less GPU slot and lock waits) and the GPU's busy time; the
//     headroom is the interval's p50 less the largest of them: how far below the cap (or the display's refresh) the frames finish;
//   - per frame, from the hitch phases (nxrt/gauge.h): the render thread's replay (GPU slot waits, submit, uploads, pipelines, lock waits),
//     present (limiter, acquire, end), idle; the presenting game thread's back pressure, GPU sync waits and system-call waits, and its own
//     time (the interval less those); GPU busy time (timestamps on every submission while the benchmark is on);
//   - what bounds the frame: the pacing (frame cap or vsync) when the headroom is over 15 % of the interval, else the largest stage;
//   - the CPU time of every thread (src/diag/thread_cpu.cpp, the same tick), and guest threads ("guest-*") against the others;
//   - the growth of the gauges in [bench] gauges (pipelines created, cache hits and misses, shaders, textures, uploads, reads...).
// Then one summary over the whole measurement. Frame percentiles come from cumulative histograms (0.1 ms bins to 500 ms) the presenting
// thread adds to; the monitor reads them at each tick and keeps the difference, so nothing is reset under a writer.
#include "bench.h"
#include "thread_cpu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/perf_report.h"
#include "nxrt/qpc.h"
#include "nxrt/text.h"

namespace nxrt {
namespace {

constexpr const char* kTag = "bench";
constexpr double kBinMs = 0.1;
constexpr size_t kBins = 5000;   // 0 .. 500 ms; a longer frame lands in the last bin, and its length in the window's max
constexpr const char* kDefaultGauges =
    "nvn.pipelines_created,nvn.pipe.cache_hits,nvn.pipe.cache_misses,nvn.pipe.create_us,nvn.shaders.loaded,nvn.textures_created,"
    "nvn.texture_uploads,nvn.texprep.staged_bytes_total,fs.romfs.host_read_bytes,fs.romfs.host_reads,nvn.cnt.draws,nvn.cnt.submits,nvn.cnt.descriptor_sets,"
    "nvn.cnt.pipeline_binds,mem.ww.faults,os.vm.lazy_faults";
constexpr const char* kDefaultLevels = "census.img.target_bytes,os.pool.direct_free_bytes";

struct Config {
    double seconds = 0, skip_s = 30;
    std::string start_stage, out, label;
    std::vector<std::string> gauges, levels;
};
const Config& cfg() {
    static const Config c = [] {
        Config k;
        k.seconds = std::max(0.0, config_get_double("bench", "seconds", 0.0));
        k.skip_s = std::max(0.0, config_get_double("bench", "skip_s", 30.0));
        k.start_stage = config_get_str("bench", "start_stage", "title screen");
        k.out = config_get_str("bench", "out", "bench.json");
        k.label = config_get_str("bench", "label", "");
        for (const std::string& g : text::split(config_get_str("bench", "gauges", kDefaultGauges), ',')) {
            const std::string t = text::trim(g);
            if (!t.empty()) k.gauges.push_back(t);
        }
        for (const std::string& g : text::split(config_get_str("bench", "levels", kDefaultLevels), ',')) {
            const std::string t = text::trim(g);
            if (!t.empty()) k.levels.push_back(t);
        }
        return k;
    }();
    return c;
}

struct Hist {
    std::atomic<uint32_t> bin[kBins] = {};
    std::atomic<uint64_t> max_ticks{0};   // the longest since the monitor last took it
};
constexpr size_t kScenePcts = 101;   // the 3D scene's percent of the output per side, 0..100
struct Live {
    Hist interval, work;
    std::atomic<uint32_t> scene[kScenePcts] = {};   // frames presented at each scene percent
    uint64_t prev_t = 0, prev_limiter = 0;   // presenting thread only
};
Live& live() {
    static Live* l = new Live;   // never destroyed: the presenting thread may still tick while statics go
    return *l;
}

double ms_of(uint64_t ticks) { return static_cast<double>(ticks) * 1000.0 / static_cast<double>(qpc::freq()); }

void add(Hist& h, uint64_t ticks) {
    const size_t b = std::min(kBins - 1, static_cast<size_t>(ms_of(ticks) / kBinMs));
    h.bin[b].fetch_add(1, std::memory_order_relaxed);
    uint64_t m = h.max_ticks.load(std::memory_order_relaxed);
    while (ticks > m && !h.max_ticks.compare_exchange_weak(m, ticks, std::memory_order_relaxed)) {}
}

struct Pct {
    double p50 = 0, p95 = 0, p99 = 0, max = 0;
};
Pct pct_of(const std::vector<uint64_t>& h, double max_ms) {
    uint64_t n = 0;
    for (uint64_t c : h) n += c;
    Pct p;
    p.max = max_ms;
    if (!n) return p;
    auto at = [&](double q) {
        const uint64_t want = static_cast<uint64_t>(q * static_cast<double>(n - 1)) + 1;
        uint64_t seen = 0;
        for (size_t i = 0; i < h.size(); i++) {
            seen += h[i];
            if (seen >= want) return std::min(max_ms, (static_cast<double>(i) + 0.5) * kBinMs);
        }
        return max_ms;
    };
    p.p50 = at(0.50);
    p.p95 = at(0.95);
    p.p99 = at(0.99);
    return p;
}

// The figures of one window (or of the whole measurement), per frame where it says so.
struct Figures {
    double seconds = 0;
    uint64_t frames = 0;
    Pct frame, work;
    std::array<double, kHpCount> phase_ms{};   // per frame
    double gpu_ms = -1;                        // per frame; -1: no GPU times
    double process_ms_s = 0, guest_ms_s = 0, host_ms_s = 0;
    std::vector<diag::ThreadCpuRow> threads;
    std::vector<std::pair<std::string, int64_t>> gauges;   // growth (a gauge that could not be read is left out)
    std::vector<std::pair<std::string, int64_t>> levels;   // value at the end
    std::array<uint64_t, kScenePcts> scene{};              // frames at each scene percent
    double refresh_hz = 0;                                 // the display's, at the end
};

// Frame slots missed where the display paces the frames: the interval's median within half a millisecond of a whole number k (1 to 4) of
// refresh periods (vsync, k = 1 uncapped at the refresh, 2 at half of it). A FIFO flip shows each frame from one refresh on and never two in
// one, so over a stretch of time the slots of k refreshes that brought no new frame are the slots in that time less the frames: the
// CPU-side present times spread around the period and say nothing about it. The rate is the display mode's nominal one (59.94 Hz on the
// PS5): over ten minutes a TV's clock off by 50 ppm is about two refreshes, which is why a negative figure is kept, not clamped (more frames
// than the nominal slots: the rate is off by that much). A window's figure is right to a few refreshes (the frames still queued at its
// edges). False: not display-paced, or the refresh rate is unknown.
bool refreshes_missed(const Figures& f, long long* missed) {
    if (!(f.refresh_hz > 0) || !f.frames) return false;
    const double period_ms = 1000.0 / f.refresh_hz;
    const long long k = std::llround(f.frame.p50 / period_ms);
    if (k < 1 || k > 4 || std::abs(f.frame.p50 - static_cast<double>(k) * period_ms) > 0.5) return false;
    *missed = std::llround(f.seconds * f.refresh_hz / static_cast<double>(k)) - static_cast<long long>(f.frames);
    return true;
}

// The cumulative readings a window is the difference of.
struct Snap {
    uint64_t ticks = 0;
    std::vector<uint64_t> interval, work;
    std::array<uint64_t, kHpCount> phase{};
    uint64_t gpu_ns = 0;
    std::map<std::string, int64_t> gauges, levels;
    std::array<uint64_t, kScenePcts> scene{};
};
Snap snap_now() {
    Snap s;
    Live& l = live();
    s.ticks = qpc::ticks();
    s.interval.resize(kBins);
    s.work.resize(kBins);
    for (size_t i = 0; i < kBins; i++) {
        s.interval[i] = l.interval.bin[i].load(std::memory_order_relaxed);
        s.work[i] = l.work.bin[i].load(std::memory_order_relaxed);
    }
    for (int p = 0; p < kHpCount; p++) s.phase[p] = hitch_phase_total(p);
    s.gpu_ns = perf::gpu_busy_total_ns();
    for (size_t i = 0; i < kScenePcts; i++) s.scene[i] = l.scene[i].load(std::memory_order_relaxed);
    for (const std::string& g : cfg().levels) {
        int64_t v = 0;
        if (gauge_read(g, &v)) s.levels[g] = v;
    }
    for (const std::string& g : cfg().gauges) {
        int64_t v = 0;
        if (gauge_read(g, &v)) s.gauges[g] = v;
    }
    return s;
}

// The presenting game thread's own time per frame. GPU sync waits are left in: that phase sums every game thread's, not this one's.
double game_busy(const Figures& f) {
    const double interval = f.frames ? f.seconds * 1000.0 / static_cast<double>(f.frames) : 0;
    return std::max(0.0, interval - f.phase_ms[kHpGameLimiter] - f.phase_ms[kHpGameBackpressure] - f.phase_ms[kHpGameWait]);
}
double render_busy(const Figures& f) { return std::max(0.0, f.phase_ms[kHpRenderReplay] - f.phase_ms[kHpRenderGpuWait] - f.phase_ms[kHpRenderLockWait]); }
double stage_max(const Figures& f) { return std::max({game_busy(f), render_busy(f), std::max(0.0, f.gpu_ms)}); }
double headroom(const Figures& f) { return f.frame.p50 - stage_max(f); }
const char* bound_of(const Figures& f) {
    if (f.frame.p50 <= 0) return "none";
    if (headroom(f) > 0.15 * f.frame.p50) return "pacing (frame cap or vsync)";
    const double top = stage_max(f);
    return top == std::max(0.0, f.gpu_ms) ? "GPU" : top == game_busy(f) ? "game thread" : "render thread";
}

// Fills the frame and phase figures of [a, b): the histograms, the phases, GPU time and the gauges.
void diff(const Snap& a, const Snap& b, Figures* f, double interval_max_ms, double work_max_ms) {
    f->seconds = ms_of(b.ticks - a.ticks) / 1000.0;
    std::vector<uint64_t> hi(kBins), hw(kBins);
    for (size_t i = 0; i < kBins; i++) {
        hi[i] = b.interval[i] - a.interval[i];
        hw[i] = b.work[i] - a.work[i];
        f->frames += hi[i];
    }
    f->frame = pct_of(hi, interval_max_ms);
    f->work = pct_of(hw, work_max_ms);
    const double n = static_cast<double>(std::max<uint64_t>(1, f->frames));
    for (int p = 0; p < kHpCount; p++) f->phase_ms[p] = ms_of(b.phase[p] - a.phase[p]) / n;
    if (perf::bench_on() && b.gpu_ns > a.gpu_ns) f->gpu_ms = static_cast<double>(b.gpu_ns - a.gpu_ns) / 1e6 / n;
    for (const auto& [name, v] : b.gauges) {
        const auto it = a.gauges.find(name);
        if (it != a.gauges.end()) f->gauges.emplace_back(name, v - it->second);
    }
    for (const auto& [name, v] : b.levels) f->levels.emplace_back(name, v);
    for (size_t i = 0; i < kScenePcts; i++) f->scene[i] = b.scene[i] - a.scene[i];
    f->refresh_hz = perf::refresh_hz_now();
}

// The scene percent the frames ran at: the lowest, the median and the mean (100 when nothing lowered it).
struct ScenePct {
    int lo = 100, p50 = 100;
    double mean = 100;
};
ScenePct scene_of(const Figures& f) {
    ScenePct r;
    uint64_t n = 0, sum = 0;
    for (size_t i = 0; i < kScenePcts; i++) {
        n += f.scene[i];
        sum += f.scene[i] * i;
    }
    if (!n) return r;
    r.mean = static_cast<double>(sum) / static_cast<double>(n);
    uint64_t seen = 0;
    bool lo_set = false, p50_set = false;
    for (size_t i = 0; i < kScenePcts; i++) {
        if (!f.scene[i]) continue;
        if (!lo_set) r.lo = static_cast<int>(i), lo_set = true;
        seen += f.scene[i];
        if (!p50_set && seen * 2 >= n) r.p50 = static_cast<int>(i), p50_set = true;
    }
    return r;
}

void add_threads(Figures* f, const diag::ThreadCpuSample& t) {
    f->process_ms_s = t.process_ms_per_s;
    f->threads = t.rows;
    for (const diag::ThreadCpuRow& r : t.rows) (r.label.rfind("guest", 0) == 0 ? f->guest_ms_s : f->host_ms_s) += r.ms_per_s;
}

std::string line_of(const Figures& f) {
    char b[1600];
    char gpu[32] = "n/a", missed[32] = "n/a";
    if (f.gpu_ms >= 0) std::snprintf(gpu, sizeof gpu, "%.2f", f.gpu_ms);
    if (long long m = 0; refreshes_missed(f, &m)) std::snprintf(missed, sizeof missed, "%lld", m);
    const auto& ph = f.phase_ms;
    int k = std::snprintf(
        b, sizeof b,
        "%llu frames, %.1f fps; frame ms p50 %.1f p95 %.1f p99 %.1f max %.1f; work ms p50 %.1f p95 %.1f p99 %.1f max %.1f, headroom %.1f; "
        "per frame ms: render replay %.2f (gpu slot wait %.2f, submit %.2f, uploads %.2f, pipelines %.2f, lock waits %.2f), present %.2f (limiter "
        "%.2f, acquire %.2f, end %.2f), idle %.2f; game thread %.2f (limiter %.2f, back pressure %.2f, system-call waits %.2f; gpu sync waits of all game "
        "threads %.2f); gpu busy %s; "
        "bound by %s; refreshes missed %s; cpu ms/s: process %.0f, guest threads %.0f, other threads %.0f",
        static_cast<unsigned long long>(f.frames), f.seconds > 0 ? static_cast<double>(f.frames) / f.seconds : 0.0, f.frame.p50, f.frame.p95,
        f.frame.p99, f.frame.max, f.work.p50, f.work.p95, f.work.p99, f.work.max, headroom(f), ph[kHpRenderReplay],
        ph[kHpRenderGpuWait], ph[kHpRenderSubmit], ph[kHpRenderUpload], ph[kHpRenderPipeline], ph[kHpRenderLockWait], ph[kHpRenderPresent],
        ph[kHpRenderLimiter], ph[kHpRenderAcquire], ph[kHpRenderPresentEnd], ph[kHpRenderIdle], game_busy(f), ph[kHpGameLimiter], ph[kHpGameBackpressure],
        ph[kHpGameWait], ph[kHpGameSyncWait], gpu, bound_of(f), missed, f.process_ms_s, f.guest_ms_s, f.host_ms_s);
    std::string s(b, static_cast<size_t>(std::clamp(k, 0, static_cast<int>(sizeof b) - 1)));
    size_t shown = 0;
    for (const diag::ThreadCpuRow& r : f.threads) {
        if (shown++ == 6) break;
        std::snprintf(b, sizeof b, "%s%s%s %.0f", shown == 1 ? " (" : ", ", r.label.c_str(), r.count > 1 ? (" x" + std::to_string(r.count)).c_str() : "",
                      r.ms_per_s);
        s += b;
    }
    if (shown) s += ")";
    for (const auto& [name, v] : f.gauges) {
        if (!v) continue;
        std::snprintf(b, sizeof b, "; %s +%lld", name.c_str(), static_cast<long long>(v));
        s += b;
    }
    for (const auto& [name, v] : f.levels) {
        std::snprintf(b, sizeof b, "; %s %lld", name.c_str(), static_cast<long long>(v));
        s += b;
    }
    const ScenePct sc = scene_of(f);
    if (sc.lo < 100) {
        std::snprintf(b, sizeof b, "; scene %% of the output: lowest %d, median %d, mean %.1f", sc.lo, sc.p50, sc.mean);
        s += b;
    }
    return s;
}

std::string json_str(const std::string& v) {
    std::string o = "\"";
    for (unsigned char c : v) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += static_cast<char>(c);
        } else if (c < 0x20 || c >= 0x80) {   // a byte above ASCII as its Latin-1 code point: the file stays valid UTF-8 JSON
            char e[8];
            std::snprintf(e, sizeof e, "\\u%04x", c);
            o += e;
        } else {
            o += static_cast<char>(c);
        }
    }
    return o + "\"";
}

std::string json_of(const Figures& f, double t0) {
    static const char* const kPhase[kHpCount] = {"render_idle", "render_replay", "render_gpu_slot_wait", "render_submit", "render_uploads",
                                                 "render_pipelines", "render_lock_waits", "write_watch_arming", "render_present",
                                                 "render_limiter", "render_acquire", "render_present_end", "write_faults", "game_back_pressure",
                                                 "game_gpu_sync", "pool_imports", "game_system_calls", "game_ipc", "game_waits",
                                                 "game_limiter"};
    static_assert(kHpCount == 20, "a hitch phase was added: name it in the benchmark's JSON");
    char b[768];
    char gpu[32] = "null", missed_json[32] = "null";
    if (f.gpu_ms >= 0) std::snprintf(gpu, sizeof gpu, "%.3f", f.gpu_ms);
    if (long long m = 0; refreshes_missed(f, &m)) std::snprintf(missed_json, sizeof missed_json, "%lld", m);
    std::snprintf(b, sizeof b,
                  "{\"t\": %.1f, \"seconds\": %.2f, \"frames\": %llu, \"fps\": %.2f, \"frame_ms\": {\"p50\": %.2f, \"p95\": %.2f, \"p99\": %.2f, \"max\": %.2f}, "
                  "\"work_ms\": {\"p50\": %.2f, \"p95\": %.2f, \"p99\": %.2f, \"max\": %.2f}, \"headroom_ms\": %.2f, \"gpu_busy_ms\": %s, "
                  "\"game_thread_ms\": %.3f, \"render_thread_ms\": %.3f, \"bound\": %s, \"refresh_hz\": %.3f, \"refreshes_missed\": %s, ",
                  t0, f.seconds, static_cast<unsigned long long>(f.frames), f.seconds > 0 ? static_cast<double>(f.frames) / f.seconds : 0.0,
                  f.frame.p50, f.frame.p95, f.frame.p99, f.frame.max, f.work.p50, f.work.p95, f.work.p99, f.work.max, headroom(f),
                  gpu, game_busy(f), render_busy(f), json_str(bound_of(f)).c_str(), f.refresh_hz, missed_json);
    std::string s = b;
    s += "\"per_frame_ms\": {";
    for (int p = 0; p < kHpCount; p++) {
        std::snprintf(b, sizeof b, "%s\"%s\": %.3f", p ? ", " : "", kPhase[p], f.phase_ms[p]);
        s += b;
    }
    std::snprintf(b, sizeof b, "}, \"cpu_ms_per_s\": {\"process\": %.1f, \"guest_threads\": %.1f, \"other_threads\": %.1f, \"threads\": [", f.process_ms_s,
                  f.guest_ms_s, f.host_ms_s);
    s += b;
    for (size_t i = 0; i < f.threads.size(); i++) {
        std::snprintf(b, sizeof b, "%s{\"name\": %s, \"count\": %u, \"ms_per_s\": %.1f}", i ? ", " : "", json_str(f.threads[i].label).c_str(),
                      f.threads[i].count, f.threads[i].ms_per_s);
        s += b;
    }
    s += "]}, \"gauges\": {";
    for (size_t i = 0; i < f.gauges.size(); i++) {
        std::snprintf(b, sizeof b, "%s%s: %lld", i ? ", " : "", json_str(f.gauges[i].first).c_str(), static_cast<long long>(f.gauges[i].second));
        s += b;
    }
    s += "}, \"levels\": {";
    for (size_t i = 0; i < f.levels.size(); i++) {
        std::snprintf(b, sizeof b, "%s%s: %lld", i ? ", " : "", json_str(f.levels[i].first).c_str(), static_cast<long long>(f.levels[i].second));
        s += b;
    }
    // the internal resolution: frames at each scene percent of the output per side (only the percents that occur)
    const ScenePct sc = scene_of(f);
    std::snprintf(b, sizeof b, "}, \"scene_pct\": {\"lowest\": %d, \"median\": %d, \"mean\": %.2f, \"frames\": {", sc.lo, sc.p50, sc.mean);
    s += b;
    bool any = false;
    for (size_t i = 0; i < kScenePcts; i++) {
        if (!f.scene[i]) continue;
        std::snprintf(b, sizeof b, "%s\"%zu\": %llu", any ? ", " : "", i, static_cast<unsigned long long>(f.scene[i]));
        s += b;
        any = true;
    }
    return s + "}}}";
}

enum class Phase { Waiting, Measuring, Done };
struct State {
    Phase phase = Phase::Waiting;
    uint64_t stage_seen = 0;                   // qpc when the start stage was first seen reached
    Snap start, last;
    double interval_max = 0, work_max = 0;     // the whole measurement's longest frame and work
    std::vector<std::pair<double, Figures>> windows;   // seconds since the start, figures
    std::map<std::string, std::pair<unsigned, double>> thread_sum;   // label: count, ms/s summed over windows (weighted by seconds)
    double process_sum = 0, thread_seconds = 0;
};
State& st() {
    static State s;   // the hitch monitor's thread only
    return s;
}

void finish(State& s) {
    const Config& c = cfg();
    Figures all;
    diff(s.start, s.last, &all, s.interval_max, s.work_max);
    if (s.thread_seconds > 0) {
        all.process_ms_s = s.process_sum / s.thread_seconds;
        for (const auto& [label, v] : s.thread_sum) {
            const double ms = v.second / s.thread_seconds;
            all.threads.push_back(diag::ThreadCpuRow{label, v.first, ms});
            (label.rfind("guest", 0) == 0 ? all.guest_ms_s : all.host_ms_s) += ms;
        }
        std::sort(all.threads.begin(), all.threads.end(), [](const auto& a, const auto& b) { return a.ms_per_s > b.ms_per_s; });
    }
    NXLOG_I(kTag, "summary over %.0f s%s%s: %s", all.seconds, c.label.empty() ? "" : ", ", c.label.c_str(), line_of(all).c_str());

    std::string j = "{\"schema\": 1, \"label\": " + json_str(c.label) + ", \"settings\": " + json_str(perf::settings_now());
    char b[160];
    std::snprintf(b, sizeof b, ", \"skip_s\": %.1f, \"seconds\": %.1f, \"window_s\": %.1f, \"summary\": ", c.skip_s, c.seconds,
                  s.windows.empty() ? 0.0 : s.windows.front().second.seconds);
    j += ", \"start_stage\": " + json_str(c.start_stage);
    j += b;
    j += json_of(all, 0.0);
    j += ", \"windows\": [";
    for (size_t i = 0; i < s.windows.size(); i++) j += (i ? ",\n  " : "\n  ") + json_of(s.windows[i].second, s.windows[i].first);
    j += "\n]}\n";
    if (FILE* f = std::fopen(c.out.c_str(), "wb")) {
        const bool ok = std::fwrite(j.data(), 1, j.size(), f) == j.size();
        if (std::fclose(f) == 0 && ok) NXLOG_I(kTag, "results written to %s", c.out.c_str());
        else NXLOG_E(kTag, "%s could not be written in full", c.out.c_str());
    } else {
        NXLOG_E(kTag, "%s could not be opened for writing", c.out.c_str());
    }
}

}  // namespace

namespace perf {
bool bench_on() {
    static const bool on = cfg().seconds > 0;
    return on;
}
}  // namespace perf

namespace diag {

void bench_frame(uint64_t t) {
    if (!perf::bench_on()) return;
    Live& l = live();
    const uint64_t limiter = hitch_phase_total(kHpRenderLimiter) + hitch_phase_total(kHpGameLimiter);   // wherever the limiter waits
    if (l.prev_t && t > l.prev_t) {
        const uint64_t d = t - l.prev_t;
        add(l.interval, d);
        add(l.work, d - std::min(d, limiter - l.prev_limiter));
        l.scene[static_cast<size_t>(std::clamp(perf::scene_scale_now(), 0, 100))].fetch_add(1, std::memory_order_relaxed);
    }
    l.prev_t = t;
    l.prev_limiter = limiter;
}

void bench_tick(double) {
    if (!perf::bench_on()) return;
    State& s = st();
    const Config& c = cfg();
    Live& l = live();
    if (s.phase == Phase::Done) return;
    const uint64_t now = qpc::ticks();
    if (s.phase == Phase::Waiting) {
        if (!boot_stage_reached(c.start_stage.c_str())) return;
        if (!s.stage_seen) s.stage_seen = now;
        if (ms_of(now - s.stage_seen) / 1000.0 < c.skip_s) return;
        l.interval.max_ticks.store(0, std::memory_order_relaxed);
        l.work.max_ticks.store(0, std::memory_order_relaxed);
        s.start = s.last = snap_now();
        s.phase = Phase::Measuring;
        NXLOG_I(kTag, "measuring %.0f s from here (%.0f s after the stage '%s')%s%s", c.seconds, ms_of(now - s.stage_seen) / 1000.0, c.start_stage.c_str(),
                c.label.empty() ? "" : ": ", c.label.c_str());
        return;
    }
    // the longest frames first, then the histograms: a frame in between counts in the next window, its length in this one's max at most
    const double imax = ms_of(l.interval.max_ticks.exchange(0, std::memory_order_relaxed));
    const double wmax = ms_of(l.work.max_ticks.exchange(0, std::memory_order_relaxed));
    const Snap cur = snap_now();
    s.interval_max = std::max(s.interval_max, imax);
    s.work_max = std::max(s.work_max, wmax);
    Figures w;
    diff(s.last, cur, &w, imax, wmax);
    const diag::ThreadCpuSample& t = diag::thread_cpu_last();
    if (t.seconds > 0) {
        add_threads(&w, t);
        s.process_sum += t.process_ms_per_s * t.seconds;
        s.thread_seconds += t.seconds;
        for (const diag::ThreadCpuRow& r : t.rows) {
            auto& e = s.thread_sum[r.label];
            e.first = std::max(e.first, r.count);
            e.second += r.ms_per_s * t.seconds;
        }
    }
    const double at = ms_of(s.last.ticks - s.start.ticks) / 1000.0;
    NXLOG_I(kTag, "window %zu (%.0f-%.0f s): %s", s.windows.size() + 1, at, at + w.seconds, line_of(w).c_str());
    s.windows.emplace_back(at, std::move(w));
    s.last = cur;
    if (ms_of(cur.ticks - s.start.ticks) / 1000.0 >= c.seconds - 0.5) {
        finish(s);
        s.phase = Phase::Done;
    }
}

}  // namespace diag
}  // namespace nxrt
