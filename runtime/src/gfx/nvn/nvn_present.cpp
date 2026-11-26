// SPDX-License-Identifier: GPL-3.0-or-later
// nvnQueuePresentTexture: the window texture is drawn into the Renderer's frame (swapchain or headless image) and presented.
// The shell's FrameLimiter, when given, paces the frame (begin_frame before the image is acquired).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "nxrt/color_matrix.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/extras.h"
#include "nxrt/lowlat.h"
#include "nxrt/present_timing.h"
#include "extras/output_pass.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/gauge.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/ftrace.h"
#include "nxrt/log.h"
#include "nvn_gpu_internal.h"

namespace nxrt::nvn::be::gpu {

namespace {
struct CaptureEnd {
    ~CaptureEnd() {
        trace_dump_targets();
    }
};

// [nvn] shot_frames = "300,1000:2000:50" (NXRT_NVN_SHOT_FRAMES): the presented frames (counted from 1 like the trace) whose picture is written as
// <shot_dir>/<number, 6 digits>.png (default shot_dir "shots"). A range is from:to:step. Lets a run be compared frame by frame against a reference capture.
struct ShotSpec { int64_t from, to, step; };
std::vector<ShotSpec> g_shots;
bool g_shots_read = false;
std::string g_shot_dir;

void read_shots() {
    g_shots_read = true;
    g_shot_dir = nxrt::config_get_str("nvn", "shot_dir", "shots");
    const std::string spec = nxrt::config_get_str("nvn", "shot_frames", "");
    size_t i = 0;
    while (i < spec.size()) {
        size_t j = spec.find(',', i);
        if (j == std::string::npos) j = spec.size();
        const std::string item = spec.substr(i, j - i);
        long long a = 0, b = 0, c = 1;
        const int n = std::sscanf(item.c_str(), "%lld:%lld:%lld", &a, &b, &c);
        if (n == 1) g_shots.push_back({a, a, 1});
        else if (n >= 2 && c > 0) g_shots.push_back({a, b, c});
        i = j + 1;
    }
}

bool shot_wanted(int64_t n) {
    if (!g_shots_read) read_shots();
    for (const ShotSpec& s : g_shots)
        if (n >= s.from && n <= s.to && (n - s.from) % s.step == 0) return true;
    return false;
}
}  // namespace

void present_on_render_thread(Window* w, int index, bool again) {
    NXFT("present");
    nxrt::HitchTimer ht_present(nxrt::kHpRenderPresent);
    ft::SplitScope sp_present(ft::kSplPresent);
    CaptureEnd capture_end;
    gfx::Renderer* rend = renderer();
    PresentPass* pp = present_pass();
    if (!w || index < 0 || static_cast<size_t>(index) >= w->textures.size()) return;
    Texture* t = w->textures[index].get();
    if (!t) return;
    if (!again && counters().presents.fetch_add(1, std::memory_order_relaxed) == 0) boot_stage("first frame");
    ft::split_frame(counters().presents.load(std::memory_order_relaxed));
    // the freeze watchdog counts presented frames (and the test runner its frames); a frame shown again while the game waits on the player counts too
    { NXFT("present.frame_tick"); diag_frame_tick(); }
    if (!rend || !pp) return;
    { NXFT("present.tex"); if (!tex_gpu(t)) return; }
    replay_note_presented(t);   // the draws into it after the picture are the game's 2D (nxrt/ui_layer.h)
    extras::pace_note_present();
    if (!again) extras::scene_auto_tick(extras::upscale_scene_scale_player());   // [upscale] scene_auto
    // [nvn] one_submit: batch flushes the worker has not started yet ride in this present's submission instead of a kernel submission of
    // their own; whatever is still taken when this function ends without submitting goes back to the worker
    present_take_parked();
    struct GiveBack { ~GiveBack() { present_give_back(); } } give_back;
    submit_drain();     // [nvn] submit_thread: the previous present has run (swapchain, frame slot fence, `dirty`) before the hook and begin_frame
    if (FrameLimiter* lim = limiter()) {
        // the pre-frame hook (present mode changes) always runs here; the wait runs here only when no frame boundary has paced this present (S18)
        { NXFT("present.hook"); lim->run_pre_frame_hook(); }
        if (!(extras::pace_in_main() && extras::pace_boundary_consume())) {
            present_give_back();    // [nvn] one_submit: not held back by the limiter's wait
            NXFT("limiter");
            nxrt::HitchTimer ht(nxrt::kHpRenderLimiter);
            const uint64_t released = lim->begin_frame_nohook();
            if (!again) extras::present_timing_present_release(released);
        }
    }
    if (!again) {
        const int64_t n = static_cast<int64_t>(counters().presents.load());
        if (shot_wanted(n)) {
            char name[64];
            std::snprintf(name, sizeof name, "/%06lld.png", static_cast<long long>(n));
            gfx::wait_hdr_screenshot_conversion();   // every listed frame: an HDR frame before it may still be converting
            rend->request_screenshot(g_shot_dir + name);
        }
    }
    gfx::FrameInfo fi;
    { NXFT("present.acquire"); nxrt::HitchTimer ht(nxrt::kHpRenderAcquire); if (!rend->begin_frame(&fi)) return; }
    ft::frame();
    Frame f;
    f.cb = fi.cmd;
    f.serial = current_serial();
    VkImageView src = VK_NULL_HANDLE;
    {
        NXFT("present.transition");
        tex_transition(t, f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        src = tex_present_view(t);
    }
    NXFT("present.record");
    const VkExtent3D e = tex_image_extent(t, 0);     // a scaled target is presented whole (its crop in image texels)
    int32_t crop[4] = {w->crop[0], w->crop[1], w->crop[2], w->crop[3]};
    if (const float sc = tex_scale(t); sc != 1.0f)
        for (int32_t& c : crop) c = static_cast<int32_t>(std::lround(static_cast<float>(c) * sc));
    {   // for the F1 page: the rendered size that reaches the output stage, and the size it is shown at (crop {x, y, w, h}; 0 = the whole texture)
        nxrt::gfx::Tuning& tu = nxrt::gfx::tuning();
        tu.present_src_w.store(crop[2] > 0 ? crop[2] : static_cast<int>(e.width), std::memory_order_relaxed);
        tu.present_src_h.store(crop[3] > 0 ? crop[3] : static_cast<int>(e.height), std::memory_order_relaxed);
        tu.present_out_w.store(static_cast<int>(fi.extent.width), std::memory_order_relaxed);
        tu.present_out_h.store(static_cast<int>(fi.extent.height), std::memory_order_relaxed);
    }
    pp->set_flip_y(window_origin_mode() == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT);   // the game runs with the lower-left origin (mode 0)
    // HDR scene / HDR swapchain / FSR 1 or NIS / picture controls / a colour matrix go through the output pass (S14); everything else is the
    // plain present pass of the SDR path
    const extras::HdrState hs = extras::hdr_state();
    const extras::PictureLive pic = extras::picture_live();
    float cm[12];
    const bool cm_on = color_matrix::get(cm);
    extras::OutputPass* op = output_pass();
    // FSR 1 enlarges the picture to the window in FSR 1 mode, and in a temporal mode (FSR 3, DLSS) when the window is larger than the render
    // size: the temporal pass has rebuilt the scene at the render size, and the rest of the way should not be a plain bilinear stretch.
    const bool fsr1_out = extras::upscale_mode() == extras::UpscaleMode::Fsr1 ||
                          (extras::upscale_temporal() && (fi.extent.width > e.width || fi.extent.height > e.height));
    if (op && (hs.scene_hdr || hs.output != extras::OutputKind::Sdr8 || fsr1_out ||
               extras::upscale_mode() == extras::UpscaleMode::Nis || pic.active || cm_on)) {
        extras::OutputParams prm;
        prm.src = src;
        prm.src_extent = VkExtent2D{e.width, e.height};
        for (int i = 0; i < 4; ++i) prm.crop[i] = crop[i];
        prm.keep_aspect = keep_aspect();
        prm.flip_y = window_origin_mode() == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT;
        prm.src_linear = hs.scene_hdr;
        prm.out = hs.output;
        prm.paper_white_nits = hs.paper_white_nits;
        prm.peak_nits = hs.peak_nits;
        prm.fsr1 = fsr1_out;
        prm.nis = extras::upscale_mode() == extras::UpscaleMode::Nis;
        prm.sharpness = extras::upscale_sharpness();
        prm.picture = pic.active;
        prm.pic[0] = pic.contrast;
        prm.pic[1] = pic.saturation;
        prm.pic[2] = pic.black;
        prm.pic[3] = pic.gamma;
        prm.pic[4] = pic.brightness;
        prm.color_matrix = cm_on;
        if (cm_on) std::copy(std::begin(cm), std::end(cm), prm.cm);
        op->record(fi.cmd, fi.view, rend->format(), fi.extent, prm);
    } else {
        pp->record(fi.cmd, fi.view, fi.extent, src, VkExtent2D{e.width, e.height}, crop, keep_aspect());
    }
    // the frame's own submissions go first: in the present's submission ([nvn] submit_batch = frame), or on their own before it
    static thread_local std::vector<VkCommandBuffer> cmds;
    gfx::Renderer::SubmitPrefix pre;
    const bool merged = take_batch_for_present(&cmds, &pre);
    { NXFT("present.end"); ft::SplitScope sp_end(ft::kSplPresentEnd); nxrt::HitchTimer ht(nxrt::kHpRenderPresentEnd); rend->end_frame(merged ? &pre : nullptr); }
    if (merged) present_batch_done(pre);
}

}  // namespace nxrt::nvn::be::gpu
