// SPDX-License-Identifier: GPL-3.0-or-later
// The host profile (include/nxrt/host_device.h host_profile): the kind of machine, what its player can use, and its own factory settings.
#include "nxrt/host_device.h"

#include <atomic>

#include "nxrt/input.h"
#include "nxrt/platform_facts.h"

namespace nxrt {

namespace {

// From compile-time facts alone: the settings pages ask while their tables are made, during static initialisation, before the configuration is
// read. A handheld (host_is_handheld, which reads [host] handheld) is a desktop here: it has a window, a keyboard and HDR as one has.
HostProfile make() {
    HostProfile p;   // a desktop: everything, the game's factory settings as they are, a whole controls.ini
    if constexpr (facts::kOnPS5) {
        // The PS5 title: played with a DualSense on a TV, the picture the title sets up (one window mode; HDR10 while the TV and the
        // system's HDR setting take it, which the display surface's formats tell: platform_ps5.cpp window_hdr). Its factory values
        // are the console benchmarks' choice (docs/ps5/DESIGN.md section 5): a locked 60 (vsync, no frame limit), the scene at the output's size
        // (the title's game ini picks the output), the Switch 2 picture with 4x anisotropic filtering (its cost was within the runs'
        // noise; the Settings screen does not offer the preset here: fixed_tuning below),
        // cross as the game's A; [hdr] mode keeps the game's auto, which follows the TV. FSR 1 stays off (1.1 ms of GPU at 4K). Its
        // controls.ini keeps only what the player changed, so a menu's save does not fill it with a desktop's values.
        p.kind = HostKind::Console;
        p.window_system = false;
        p.keyboard_mouse = false;
        p.hdr_output = HdrOutput::WhenDisplayHdr;
        p.sparse_settings = true;
        // The output opens at 59.94 Hz, or at 119.88 Hz where the player picked 120 and the TV takes it (platform_ps5.cpp init); the
        // frame rate is locked to it. The submit worker cut the render thread's replay at a 4K output from 12.1 to 5.0 ms a frame, which
        // a 120 Hz frame (8.3 ms) needs, but paced 60 worse (342 missed refreshes against 211, docs/ps5/DESIGN.md section 5.1): on at the
        // 120 Hz output only.
        p.refresh_choice = true;
        p.submit_thread_hz = 100.f;
        // Its tuning is fixed: the frame rate is locked to the refresh (a limit, frame pacing or vsync off only break that), the scene's
        // resolution follows the GPU ([upscale] scene_auto, which render scale, scene resolution, an upscaler or the game's dynamic
        // resolution would fight), the quality preset, shadows and texture formats are the 12 GiB memory budget's measured choice, and the
        // rest are options for a PC's graphics driver (low latency, video memory, GPU waits, shader preparation: the title's shaders
        // ship translated) that do nothing or nothing measured on the console.
        p.fixed_tuning = true;
        p.audio_devices = false;   // the system's own output (audio_ps5.cpp)
        p.launcher = false;        // the title is started from the console's home screen
        p.own_pad_kind = static_cast<int>(input::PadKind::PlayStation);   // a DualSense
        p.factory_settings =
            "[display]\n"
            "render_mode = window\n"
            "fps_limit = 0\n"
            "vsync = 1\n"
            "quality_preset = switch2\n"
            "anisotropy = 4\n"
            "[pad]\n"
            "label_abxy = 1\n";
    } else if constexpr (facts::kPhone) {
        // A phone holds 30 fps at best and its window system has one mode. Its settings pages keep what they showed before the profile.
        p.kind = HostKind::Phone;
        p.factory_settings =
            "[display]\n"
            "fps_limit = 30\n"
            "window_mode = borderless\n";
    }
    return p;
}

}  // namespace

const HostProfile& host_profile() {
    static const HostProfile p = make();
    return p;
}

namespace {
std::atomic<bool> g_display_hdr{false};   // host_note_display_hdr: the platform layer's last answer
}  // namespace

bool host_hdr_output() {
    return host_profile().hdr_output == HdrOutput::Always || g_display_hdr.load(std::memory_order_relaxed);
}

void host_note_display_hdr(bool on) { g_display_hdr.store(on, std::memory_order_relaxed); }

}  // namespace nxrt
