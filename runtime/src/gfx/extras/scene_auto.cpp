// SPDX-License-Identifier: GPL-3.0-or-later
// [upscale] scene_auto: automatic scene resolution. The scene percent (upscale_scene_scale, the game's own dynamic-resolution path: the scene
// renders into the top-left part of its targets and the stretch enlarges it, per frame, no reallocation) follows the GPU: lowered in steps of
// 5 when the frames run late while the GPU is busy, raised again when the frames are on time with the GPU clearly idle. The player's
// scene_scale stays the ceiling, [upscale] scene_auto_min the floor, [upscale] scene_auto_fps the frame rate it holds (target_fps). The
// GPU's busy share of each half-second window: the kernel's figure where it publishes one (diag::perf_gpu_load: Adreno's kgsl), else the
// back end's timestamps on every submission (perf::gpu_busy_total_ns: the PS5); without either the percent stays the player's. The render thread
// counts too ([upscale] scene_auto_render): its replay grows with the targets it draws into (the PS5's submission cost follows their
// size: at a 4K output a 50 % scene took 2.2 ms less replay a frame than 100 %, docs/ps5/DESIGN.md section 5.1), and a replay that fills the frame
// misses refreshes whatever the GPU does, so a render thread busier than that share of the time lowers the percent as a busy GPU does.
// Render thread only (scene_auto_tick at each present).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "nxrt/config.h"
#include "nxrt/extras.h"
#include "nxrt/game.h"
#include "nxrt/game_render.h"
#include "nxrt/gauge.h"
#include "nxrt/host_device.h"
#include "nxrt/log.h"
#include "nxrt/notices.h"
#include "nxrt/perf_report.h"
#include "nxrt/platform.h"
#include "nxrt/platform_facts.h"
#include "../../diag/perf_system.h"

namespace nxrt::extras {
namespace {
constexpr const char* kTag = "scene_auto";
std::atomic<int> g_auto_pct{0};   // 0 = off or not known: upscale_scene_scale gives the player's value
std::atomic<int> g_watch_pct{0};  // [upscale] scene_scale_watch: the percent last read from the file (0 = none)
std::atomic<int> g_watch_up{-1};  // [gfx] scene_upscale_watch: 0 off, 1 sgsr, 2 bicubic from the file (-1 = none: the key's value)
std::atomic<double> g_cap_fps{0.0};   // the limiter's cap (scene_auto_note_cap; 0 = none)

struct Ctl {
    bool on = false, have_load = true;
    int floor = 50;
    double busy_max = 0;                                // [upscale] scene_auto_busy: lower at this GPU share even on time (0: only when late)
    double target_ms = 1000.0 / 30.0;
    bool follows_refresh = false;                       // the target is the display's refresh (target_fps): a lower frame cap lengthens it
    std::chrono::steady_clock::time_point last, window_start;
    double sum_ms = 0;
    int frames = 0, calm = 0;
    std::string watch;                                  // [upscale] scene_scale_watch: a file holding a percent, read twice a second
    std::string up_watch;                               // [gfx] scene_upscale_watch: a file holding off | sgsr | bicubic, read twice a second
    std::chrono::steady_clock::time_point watch_last;
    uint64_t gpu_ns = 0;                                // perf::gpu_busy_total_ns at the last window's end (the timestamp fallback)
    std::chrono::steady_clock::time_point gpu_at;
    double render_max = 0;                              // [upscale] scene_auto_render: lower at this render-thread share (0: not counted)
    uint64_t render_ticks = 0, wall_ticks = 0;          // render_busy_ticks() and hitch_ticks() at the last window's end
};

// [upscale] scene_auto_fps, or with 0 (the default) the display's refresh rate where the title picks it at start and holds its frame rate
// to it (host_profile().refresh_choice: the PS5 at 59.94 or 119.88 Hz, so 60 or 120), else 30. Asked after the output is open (the back
// end's start), so the refresh is the one the display took. A window system that decides the refresh (a desktop, a phone) keeps 30.
int64_t target_fps() {
    const int64_t fps = config_get_int("upscale", "scene_auto_fps", 0);
    if (fps != 0) return fps;
    const float hz = host_profile().refresh_choice ? platform::display_refresh_hz() : 0.f;
    return hz > 0.f ? std::lround(hz) : 30;
}

// The render thread's busy time so far, in hitch ticks: its replay, less the waits for a GPU slot and for other threads (nxrt/gauge.h)
uint64_t render_busy_ticks() {
    return hitch_phase_total(kHpRenderReplay) - hitch_phase_total(kHpRenderGpuWait) - hitch_phase_total(kHpRenderLockWait);
}
Ctl& ctl() {
    static Ctl c = [] {
        Ctl k;
        k.on = config_get_bool("upscale", "scene_auto", false);
        const game::Render* gr = game::info().render;
        const int lowest = gr ? std::clamp(gr->scene_scale_min, 25, 100) : 25;   // the game's lowest correct percent
        k.floor = static_cast<int>(std::clamp<int64_t>(config_get_int("upscale", "scene_auto_min", 50), lowest, 100));
        k.target_ms = 1000.0 / static_cast<double>(std::clamp<int64_t>(target_fps(), 10, 240));
        k.follows_refresh = config_get_int("upscale", "scene_auto_fps", 0) == 0 && host_profile().refresh_choice;
        k.busy_max = std::clamp(config_get_double("upscale", "scene_auto_busy", 0.0), 0.0, 1.0);
        k.render_max = std::clamp(config_get_double("upscale", "scene_auto_render", 0.0), 0.0, 1.0);
        // a developer key for test harnesses (not a player setting, no settings row): the file is read only, a number in it is the
        // live percent; the players' control is [upscale] scene_scale (the in-game Resolution row on a phone)
        k.watch = config_get_str("upscale", "scene_scale_watch", "");
        k.up_watch = config_get_str("gfx", "scene_upscale_watch", "");   // the same kind of developer key, for the scene upscaler
        if (!k.up_watch.empty()) NXLOG_I(kTag, "live scene upscaler from %s ([gfx] scene_upscale_watch; write off, sgsr or bicubic into it)", k.up_watch.c_str());
        if (!k.watch.empty()) NXLOG_I(kTag, "live scene percent from %s ([upscale] scene_scale_watch; write 25..100 into it)", k.watch.c_str());
        if (k.on) NXLOG_I(kTag, "automatic scene resolution: on, %d%% .. the player's scene_scale, target %.1f ms ([upscale] scene_auto)", k.floor, k.target_ms);
        return k;
    }();
    return c;
}

// The frame time the controller holds: the target, or where it follows the refresh, the longer frame of a lower cap (120 Hz with a 60 cap
// holds 16.7 ms; without this every frame was "late" against 8.3 ms and the scene walked down to its floor).
double target_ms(const Ctl& c) {
    const double cap = g_cap_fps.load(std::memory_order_relaxed);
    return c.follows_refresh && cap > 0 ? std::max(c.target_ms, 1000.0 / cap) : c.target_ms;
}
}  // namespace

void scene_auto_note_cap(double fps) { g_cap_fps.store(fps > 0 ? fps : 0.0, std::memory_order_relaxed); }
int scene_scale_auto() { return g_auto_pct.load(std::memory_order_relaxed); }
bool scene_auto_wants_gpu_timing() {
    if (!ctl().on) return false;
    diag::GpuLoad g;
    return !diag::perf_gpu_load(&g);   // the kernel's figure is used where it publishes one: no timestamps then
}
int scene_scale_watch() { return g_watch_pct.load(std::memory_order_relaxed); }
int scene_upscale_watch() { return g_watch_up.load(std::memory_order_relaxed); }

// Testing aid: a percent written into the watched file applies at the next half second, in the running game (a test harness on a phone
// writes it with adb; a desktop tester with echo). It replaces the player's percent as the ceiling until the file is removed.
static void watch_tick(Ctl& c, std::chrono::steady_clock::time_point now) {
    if ((c.watch.empty() && c.up_watch.empty()) || std::chrono::duration<double>(now - c.watch_last).count() < 0.5) return;
    c.watch_last = now;
    if (!c.up_watch.empty()) {
        char w[16] = {};
        int u = -1;
        if (FILE* f = std::fopen(c.up_watch.c_str(), "r")) {
            if (std::fscanf(f, "%15s", w) == 1) u = !std::strcmp(w, "sgsr") ? 1 : !std::strcmp(w, "bicubic") ? 2 : 0;
            std::fclose(f);
        }
        if (g_watch_up.exchange(u, std::memory_order_relaxed) != u) {
            NXLOG_I(kTag, "live scene upscaler: %s", u < 0 ? "file gone: the key's again" : u == 1 ? "sgsr" : u == 2 ? "bicubic" : "off");
            if (u >= 0) notices::post("scene_upscale", u == 1 ? "Scene upscaler: SGSR" : u == 2 ? "Scene upscaler: bicubic" : "Scene upscaler: off", 2.0);
        }
    }
    if (c.watch.empty()) return;
    int v = 0;
    if (FILE* f = std::fopen(c.watch.c_str(), "r")) {
        if (std::fscanf(f, "%d", &v) != 1) v = 0;
        std::fclose(f);
    }
    v = v > 0 ? std::clamp(v, facts::kPhone ? 1 : 25, 100) : 0;   // a phone: its percent of the screen, which goes lower (the game layer clamps it)
    if (g_watch_pct.exchange(v, std::memory_order_relaxed) != v) NXLOG_I(kTag, "live scene percent %d%% (%s)", v, v ? "from the watched file" : "file gone: the player's again");
}

void scene_auto_tick(int player_pct) {
    Ctl& c = ctl();
    const auto now = std::chrono::steady_clock::now();
    watch_tick(c, now);
    if (const int w = g_watch_pct.load(std::memory_order_relaxed); w > 0) player_pct = w;
    if (!c.on || !c.have_load) return;
    if (c.frames == 0 && c.sum_ms == 0) c.window_start = now;
    if (c.last.time_since_epoch().count()) {
        const double ms = std::chrono::duration<double, std::milli>(now - c.last).count();
        if (ms < 500) { c.sum_ms += ms; ++c.frames; }   // a load screen or a hidden app is not a slow frame
    }
    c.last = now;
    if (std::chrono::duration<double>(now - c.window_start).count() < 0.5 || c.frames < 5) return;
    const double mean = c.sum_ms / c.frames;
    c.sum_ms = 0;
    c.frames = 0;
    c.window_start = now;
    diag::GpuLoad g;
    bool timestamps = false;   // g.busy from the back end's timestamps (below), not the kernel's figure
    if (!diag::perf_gpu_load(&g)) {
        if (!perf::gpu_timing_on()) {
            c.have_load = false;
            NXLOG_I(kTag, "no GPU busy figure from the kernel or the back end's timestamps here: the scene percent stays the player's");
            return;
        }
        // the share of the window's wall time the GPU was busy (timestamps arrive about three frames late: the windows are 0.5 s)
        const uint64_t ns = perf::gpu_busy_total_ns();
        const double wall_ns = c.gpu_at.time_since_epoch().count() ? std::chrono::duration<double, std::nano>(now - c.gpu_at).count() : 0;
        const bool first = wall_ns <= 0;
        if (!first) g.busy = std::clamp(static_cast<double>(ns - c.gpu_ns) / wall_ns, 0.0, 1.0);
        c.gpu_ns = ns;
        c.gpu_at = now;
        if (first) return;
        timestamps = true;
    }
    // the render thread's busy share of the same window (hitch ticks over hitch ticks: no clock rate needed)
    const uint64_t rt = render_busy_ticks(), wt = hitch_ticks();
    double render = 0;
    if (c.wall_ticks && wt > c.wall_ticks && rt >= c.render_ticks)
        render = static_cast<double>(rt - c.render_ticks) / static_cast<double>(wt - c.wall_ticks);
    c.render_ticks = rt;
    c.wall_ticks = wt;
    // lowered only while frames are late too (an upload or pipeline burst in a replay that still keeps up costs nothing), and raised while
    // there is 0.1 of room: at the PS5's default (a 4K output at 60 Hz) the replay is ~72 % and the GPU rule alone decides
    const bool render_full = c.render_max > 0 && render > c.render_max && mean > target_ms(c) * 1.04;
    const bool render_room = c.render_max <= 0 || render < c.render_max - 0.1;
    // What the GPU needs of the frame budget. From the timestamps: its busy share of the window times the mean frame over the target, i.e.
    // its time per frame over the target frame time. The share alone undercounts a late frame: with vsync one that misses its refresh is
    // shown a whole refresh later and the GPU idles in the gap, so at 120 Hz (8.3 ms) a GPU needing 8.4 ms a frame ran at a 12 ms mean with
    // a share of 0.67, under every threshold below, and the scene stayed at 100 % while the game paced at 70-85 fps. On time (mean = target)
    // the two agree. The kernel's figure (Adreno's kgsl) stays the share: it is measured at the clock the governor picked, which drops with
    // the load, so scaled it would keep a CPU-bound phone's scene falling to the floor.
    const double need = timestamps ? g.busy * mean / target_ms(c) : g.busy;
    const int ceil = std::clamp(player_pct, 25, 100), floor = std::min(c.floor, ceil);
    int pct = g_auto_pct.load(std::memory_order_relaxed);
    if (pct == 0) pct = ceil;
    const int before = pct;
    // late and GPU-bound: down at once; on time with room to spare for 3 windows (1.5 s): up one step (hysteresis between the two). With
    // [upscale] scene_auto_busy, a GPU busier than that is lowered before frames run late: with vsync a frame that misses its refresh is held
    // a whole one, which a mean over half a second only shows once several do. A render thread busier than [upscale] scene_auto_render
    // is lowered the same way, and the percent rises only while it has room too. From the timestamps it also rises while frames are late
    // for another reason (the game's own threads): need is the GPU's own time per frame, so under 0.70 the GPU has room whatever the frame
    // rate. At 120 Hz on the PS5 the game thread holds about 70 fps with the GPU at 0.6 of the budget, and a scene lowered once never came
    // back up (late frames blocked the rise). A 5 % step grows the GPU's time by at most 1.21 at 50 % and above (scene_auto_min's default), inside
    // the 0.85 / 0.70 band; below 50 a step is larger and a late, CPU-bound scene can step up and back down.
    // Late frames lower the percent only where the GPU is what they wait on. From the timestamps that is its own time per frame within 5 %
    // of the budget or more (its frame-to-frame spread then crosses the refresh), or a GPU busy over 0.85 of the window's wall time (it
    // hardly idles: the frames wait on it). Short of both, the game's own threads hold the frames back and a smaller scene gains nothing:
    // at 120 Hz the PS5 runs CPU-bound near 88 fps with the GPU at 7.5 ms a frame (0.90 of the budget, a share of 0.66), where a 0.85
    // rule takes the scene down step by step for no frame. scene_auto_busy is then the on-time guard only, for the same reason. The
    // kernel's figure (a phone) keeps the 0.85 rule and scene_auto_busy on every window: it is a share, not a time per frame.
    const bool on_time = mean <= target_ms(c) * 1.01;
    const bool late = mean > target_ms(c) * 1.04;
    const bool gpu_late = late && (timestamps ? need > 0.95 || g.busy > 0.85 : need > 0.85);
    const bool gpu_busy = c.busy_max > 0 && need > c.busy_max && !(timestamps && late);
    if (gpu_late || gpu_busy || render_full) {
        pct -= 5;
        c.calm = 0;
    } else if ((on_time || timestamps) && need < 0.70 && render_room) {
        if (++c.calm >= 3) { pct += 5; c.calm = 0; }
    } else {
        c.calm = 0;
    }
    pct = std::clamp(pct, floor, ceil);
    if (pct != before)
        NXLOG_I(kTag, "scene %d%% -> %d%% (frames %.1f ms, GPU %.0f%% busy, %.0f%% of the frame budget, at %d of %d MHz, render thread %.0f%%)",
                before, pct, mean, g.busy * 100.0, need * 100.0, g.mhz, g.max_mhz, render * 100.0);
    g_auto_pct.store(pct, std::memory_order_relaxed);
}

}  // namespace nxrt::extras
