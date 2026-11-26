// SPDX-License-Identifier: GPL-3.0-or-later
// The PS5's platform layer (declarations in include/nxrt/platform.h): the TV through VK_KHR_display on the console's Vulkan driver
// (RADV, linked into the title), and the user's DualSense through scePad. The desktop and phone hosts use SDL3's video and gamepad
// layers instead (platform.cpp, platform_place.cpp); the PS5 links SDL only for what the rest of the graphics shell uses besides them.
//
// The window is the display: one full-screen surface in the output mode [gfx] output_mode names (auto: the largest the display offers,
// 3840x2160; VideoOut scales a picture of any of its sizes to what the TV takes), at 60 or 120 Hz (InitOptions::refresh_hz), chosen
// when the surface is made. Its plane, mode and alpha follow tools/ps5/title/vk_base.c, which presented on this console at M0
// (docs/ps5/GATES.md), after Pit Stop's runtime/gfx/nvn/host/ps5_window.c (exploitizm/mkw-pit-stop, MIT; tools/ps5/licenses/).
//
// The pad is read once per pump (scePadReadState) and reported as SDL's gamepad layout, since the rest of the shell speaks it: the
// face buttons by position (cross = SOUTH), and the touch pad's click as BACK (the Create button belongs to the system).
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <SDL3/SDL_timer.h>
#include <volk.h>

#include "nxrt/config.h"
#include "nxrt/host_device.h"
#include "nxrt/input.h"
#include "nxrt/log.h"
#include "nxrt/platform.h"

extern "C" {
// The console's system libraries (link stubs in the payload SDK: libSceUserService, libScePad, libSceSystemService). The SDK ships no
// headers for them; the signatures are the public PS4 SDK's, which the console keeps.
int sceUserServiceInitialize(const void* params);
int sceUserServiceGetInitialUser(int32_t* user_id);
int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t type, int32_t index, const void* param);
int scePadClose(int32_t handle);
int scePadReadState(int32_t handle, void* data);
int scePadSetVibration(int32_t handle, const void* param);
// The pad's vibration mode (libScePad sends it to the pad driver; modes 1..5). A PS5 process starts in a mode where the two-motor
// rumble of scePadSetVibration is not felt; mode 2 makes the DualSense play it as a DUALSHOCK 4 rumble (as the PS VR2 ports here do).
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int sceSystemServiceHideSplashScreen(void);
// The system's HDR adjustment, in nits: three floats, the full-frame peak, the peak and the black level in the PS4 SDK's
// SceSystemServiceHdrToneMapLuminance (window_hdr takes the larger of the first two, so their order does not matter). Asked for only
// while the display takes HDR.
int sceSystemServiceGetHdrToneMapLuminance(void* luminance);
}

namespace nxrt::platform {
namespace {
constexpr const char* kTag = "platform";
constexpr uint32_t kPadId = 1;            // the one pad: the user who started the title
constexpr int32_t kPadPortStandard = 0;   // SCE_PAD_PORT_TYPE_STANDARD

// ScePadData's leading fields, which have kept their place since the PS4: the button bits, both sticks (0..255, 128 centred, y down),
// the analog triggers, and `connected` at 0x4C. The rest (motion, touch) is not read; the buffer is larger than any version of it.
constexpr size_t kPadDataBytes = 256;
constexpr size_t kPadConnectedAt = 0x4C;
enum PadBit : uint32_t {
    kL3 = 0x2, kR3 = 0x4, kOptions = 0x8, kUp = 0x10, kRight = 0x20, kDown = 0x40, kLeft = 0x80, kL2 = 0x100, kR2 = 0x200, kL1 = 0x400,
    kR1 = 0x800, kTriangle = 0x1000, kCircle = 0x2000, kCross = 0x4000, kSquare = 0x8000, kTouchPad = 0x100000, kIntercepted = 0x80000000u,
};
// SDL_GamepadButton numbers (platform.h GamepadRaw::buttons).
enum SdlButton : uint8_t {
    kSouth = 0, kEast = 1, kWest = 2, kNorth = 3, kBack = 4, kStart = 6, kLeftStick = 7, kRightStick = 8, kLeftShoulder = 9, kRightShoulder = 10,
    kDpadUp = 11, kDpadDown = 12, kDpadLeft = 13, kDpadRight = 14,
};
constexpr struct { uint32_t pad; uint8_t sdl; } kButtonMap[] = {
    {kCross, kSouth}, {kCircle, kEast}, {kSquare, kWest}, {kTriangle, kNorth}, {kTouchPad, kBack}, {kOptions, kStart}, {kL3, kLeftStick},
    {kR3, kRightStick}, {kL1, kLeftShoulder}, {kR1, kRightShoulder}, {kUp, kDpadUp}, {kDown, kDpadDown}, {kLeft, kDpadLeft},
    {kRight, kDpadRight},
};

// The window's thread changes these; any thread may read them.
std::atomic<bool> g_inited{false};
std::atomic<bool> g_window{false};
std::atomic<bool> g_quit{false};
std::atomic<int> g_width{1920}, g_height{1080};   // the display mode's size once the surface exists; the 1080p the choice aims for before
std::atomic<float> g_refresh_hz{0.f};
std::atomic<int> g_wanted_refresh{60};   // InitOptions::refresh_hz as init took it: 60 or 120
// The display surface and its device (create_vulkan_surface), for window_hdr: the surface's formats are the HDR answer.
std::atomic<VkPhysicalDevice> g_surface_device{VK_NULL_HANDLE};
std::atomic<uint64_t> g_surface{0};

std::mutex g_pad_mu;               // the pad state: pumped on the window's thread, polled from any
int32_t g_pad = -1;                // scePadOpen's handle
bool g_pad_connected = false;
bool g_pad_logged = false;
GamepadRaw g_pad_state;
uint64_t g_rumble_until_ns = 0;    // gamepad_rumble's duration: the pump stops the motors after it

input::Event make_event(input::EventType type) {
    input::Event e;
    e.type = type;
    e.timestamp_ns = SDL_GetTicksNS();
    return e;
}

int16_t stick(uint8_t raw) {   // 0..255 with 128 centred, to SDL's -32768..32767 with both ends reached
    const int v = static_cast<int>(raw) - 128;
    return static_cast<int16_t>(v < 0 ? v * 256 : v * 32767 / 127);
}

int16_t trigger(uint8_t raw) { return static_cast<int16_t>(static_cast<int>(raw) * 32767 / 255); }

// One read of the pad; the changes against the last state become input events. The caller holds g_pad_mu.
void read_pad() {
    if (g_pad < 0) return;
    alignas(16) uint8_t data[kPadDataBytes] = {};
    const int rc = scePadReadState(g_pad, data);
    uint32_t bits = 0;
    std::memcpy(&bits, data, sizeof bits);
    const bool connected = rc == 0 && data[kPadConnectedAt] != 0;
    if (!g_pad_logged) {
        g_pad_logged = true;
        NXLOG_I(kTag, "pad: first read rc=0x%08x connected=%d buttons=0x%08x sticks %u,%u %u,%u triggers %u,%u", static_cast<unsigned>(rc),
                connected ? 1 : 0, bits, data[4], data[5], data[6], data[7], data[8], data[9]);
    }
    GamepadRaw now;   // all released and centred when the pad is gone or the system has it
    if (connected && !(bits & kIntercepted)) {   // intercepted: the system's own overlay has the pad
        for (const auto& m : kButtonMap)
            if (bits & m.pad) now.buttons |= uint32_t{1} << m.sdl;
        now.axes[0] = stick(data[4]);
        now.axes[1] = stick(data[5]);
        now.axes[2] = stick(data[6]);
        now.axes[3] = stick(data[7]);
        now.axes[4] = trigger(data[8]);
        now.axes[5] = trigger(data[9]);
    }
    if (connected && !g_pad_connected) {
        input::GamepadInfo info;
        info.id = kPadId;
        std::strncpy(info.name, "DualSense", sizeof info.name - 1);
        info.rumble = true;
        info.kind = input::PadKind::PlayStation;
        info.player = 0;
        input::gamepad_set_info(info);
        input::Event e = make_event(input::EventType::GamepadAdded);
        e.u.gamepad.id = kPadId;
        input::queue_push(e);
        NXLOG_I(kTag, "pad connected");
    }
    // The changes against the last state, as SDL reports them. On a disconnect they release every button and centre every axis
    // before the pad is removed, so a consumer that tracks events is left with nothing held.
    const uint32_t changed = now.buttons ^ g_pad_state.buttons;
    for (uint8_t b = 0; b < 32; ++b) {
        if (!(changed & (uint32_t{1} << b))) continue;
        input::Event e = make_event((now.buttons >> b) & 1 ? input::EventType::GamepadButtonDown : input::EventType::GamepadButtonUp);
        e.u.gpbutton.id = kPadId;
        e.u.gpbutton.button = b;
        input::queue_push(e);
    }
    for (uint8_t a = 0; a < 6; ++a) {
        if (now.axes[a] == g_pad_state.axes[a]) continue;
        input::Event e = make_event(input::EventType::GamepadAxis);
        e.u.gpaxis.id = kPadId;
        e.u.gpaxis.axis = a;
        e.u.gpaxis.value = now.axes[a];
        input::queue_push(e);
    }
    g_pad_state = now;
    if (!connected && g_pad_connected) {
        input::gamepad_remove_info(kPadId);
        input::Event e = make_event(input::EventType::GamepadRemoved);
        e.u.gamepad.id = kPadId;
        input::queue_push(e);
        NXLOG_I(kTag, "pad disconnected");
    }
    g_pad_connected = connected;
}

void set_vibration(uint8_t large, uint8_t small) {
    const uint8_t param[2] = {large, small};   // ScePadVibrationParam: largeMotor, smallMotor
    scePadSetVibration(g_pad, param);
}

// ---- display surface ------------------------------------------------------------------------------------------------

bool plane_supports(VkPhysicalDevice pd, uint32_t plane, VkDisplayKHR display) {
    uint32_t n = 0;
    if (vkGetDisplayPlaneSupportedDisplaysKHR(pd, plane, &n, nullptr) != VK_SUCCESS || !n) return false;
    std::vector<VkDisplayKHR> list(n);
    if (vkGetDisplayPlaneSupportedDisplaysKHR(pd, plane, &n, list.data()) != VK_SUCCESS) return false;
    return std::find(list.begin(), list.begin() + n, display) != list.begin() + n;
}

// [gfx] output_mode: WxH, or auto (0 x 0). Read once, when the surface is made.
struct OutputMode {
    uint32_t w = 0, h = 0;
};
OutputMode wanted_mode() {
    OutputMode m;
    const std::string v = config_get_str("gfx", "output_mode", "auto");
    unsigned w = 0, h = 0;
    char rest = 0;
    if (v != "auto" && v[0] >= '1' && v[0] <= '9' && std::sscanf(v.c_str(), "%ux%u%c", &w, &h, &rest) == 2 && w && h) {
        m.w = w;
        m.h = h;
    } else if (v != "auto") {
        NXLOG_W(kTag, "display: [gfx] output_mode '%s' is not WxH or auto: auto", v.c_str());
    }
    return m;
}

// Lower is better. A named size: the mode nearest it. Auto: the largest mode (the console's WSI reports its own largest size as the display's
// physical resolution, not the TV's, so there is nothing to fit). Then the refresh nearest the one init was asked for.
uint64_t mode_score(const VkDisplayModeParametersKHR& m, const OutputMode& want) {
    const uint64_t w = m.visibleRegion.width, h = m.visibleRegion.height, hz = m.refreshRate;
    const uint64_t target = static_cast<uint64_t>(g_wanted_refresh.load()) * 1000;
    const uint64_t dr = hz < target ? target - hz : hz - target;
    if (want.w) {
        const uint64_t dw = w < want.w ? want.w - w : w - want.w, dh = h < want.h ? want.h - h : h - want.h;
        return (dw + dh) * 1000000 + dr;
    }
    const uint64_t area = w * h, kMax = uint64_t{1} << 26;   // more than 7680 x 4320
    return (kMax - std::min(area, kMax)) * 1000000 + dr;
}

}  // namespace

bool init(const InitOptions& opt) {
    if (g_inited) return true;
    g_inited = true;
    g_quit = false;
    // The refresh the output opens at: 60 (InitOptions 0, the default) or 120 (controls.ini [display] refresh_rate, the Settings screen's
    // Refresh Rate row). The title declares that it may ask for 119.88 Hz (sce_sys/param.json attribute3 0x40, tools/ps5/build_titles.py),
    // and the WSI asks VideoOut for it when it opens the output: it keeps it when the TV takes it at the present output and otherwise stays
    // at 59.94 Hz (wsi_common_videoout.c videoout_open_locked). At 60 the WSI is pointed at no declaration (its PS5_VIDEOOUT_PARAM_JSON
    // names a file with no attribute3), so the output stays at 59.94 Hz whatever the TV can do. Taken here, before the WSI opens the output.
    if (opt.refresh_hz != 0 && opt.refresh_hz != 60 && opt.refresh_hz != 120)
        NXLOG_W(kTag, "display: refresh %d Hz is not 60 or 120: 60", opt.refresh_hz);
    g_wanted_refresh = opt.refresh_hz == 120 ? 120 : 60;
    // No 119.88 Hz declaration for the WSI (an environment variable set after nxrt::init: the config does not read this one).
    if (g_wanted_refresh != 120 && setenv("PS5_VIDEOOUT_PARAM_JSON", "/dev/null", 1) != 0)
        NXLOG_E(kTag, "display: PS5_VIDEOOUT_PARAM_JSON could not be set: the output may go to 119.88 Hz on a TV that takes it");
    NXLOG_I(kTag, "display: refresh %d Hz asked for: %s", g_wanted_refresh.load(),
            g_wanted_refresh == 120 ? "119.88 Hz where the TV takes it at the present output, else 59.94" : "59.94 Hz");
    // RADV's disk shader cache (Mesa's database form, /app0/radv-shader-cache) in 8 parts of 64 MiB. A title on the console may hold 265
    // descriptors in all (measured: the reported RLIMIT_NOFILE of 13952 is not what it gets), and Mesa keeps every part it has opened
    // open, its .db and .idx each opened twice: 4 descriptors a part (measured). Its default of 50 parts took the process from 92 to 264
    // descriptors at the first compile of new pipelines (the PC's first event), and the next save failed with EMFILE: the game ends on a
    // failed save. How Mesa uses the parts (src/util/mesa_cache_db_multipart.c): a write goes to the first part with room, from the last
    // one written, so parts are made only as the ones before fill; a read looks through every part that exists, opening it; each part
    // gets MESA_SHADER_CACHE_MAX_SIZE / parts, and a write into a full part compacts that part on Mesa's cache thread (disk$), rewriting
    // up to half of it, and a lookup that reaches that part waits for it. So: at most 8 parts (32 descriptors) for the pipelines, and the built-in shaders' own 32 MiB cache, a part or two in
    // practice; 64 MiB parts keep a compaction to at most 32 MiB of rewrite (one part of the default 1 GiB could rewrite half a
    // GiB). MAX_SIZE is read with strtoul and a unit letter (a bare number is GiB: "512M" is 512 MiB, src/util/disk_cache.c). A cache
    // written with more parts keeps parts 0 to 7 and leaves the rest on disk unused (Mesa removes none); entries in those are compiled
    // once more on their first use, and a part larger than 64 MiB is compacted down at its next write. That is RADV's own
    // cache only: the runtime's pipeline/pipeline_cache.bin and the translated shader archive are untouched. Before the WSI and the
    // device open: RADV reads both once, at its first device.
    if (setenv("MESA_DISK_CACHE_DATABASE_NUM_PARTS", "8", 1) != 0 || setenv("MESA_SHADER_CACHE_MAX_SIZE", "512M", 1) != 0)
        NXLOG_E(kTag, "gpu: the shader cache's parts and size could not be set: RADV may keep up to 50 parts open, 4 descriptors each");
    // Experiment, removed once decided: [gfx] ps5_kick = always (the default: RADV passes a suspend point after every submission) | idle
    // (only after one made while the GPU had run everything before it; deferred work gets a suspend point after 0.2 ms without progress, or
    // at once when the CPU waits for it). RADV reads RADV_PS5_KICK at its first submission (tools/ps5/radv/recompia-submit-kick.patch).
    const std::string kick = config_get_str("gfx", "ps5_kick", "always");
    if (kick == "idle") {
        if (setenv("RADV_PS5_KICK", "idle", 1) == 0)
            NXLOG_I(kTag, "gpu: [gfx] ps5_kick idle: RADV kicks a submission only when the GPU had nothing outstanding");
        else
            NXLOG_E(kTag, "gpu: RADV_PS5_KICK could not be set: RADV kicks every submission");
    } else if (kick != "always") {
        NXLOG_W(kTag, "gpu: [gfx] ps5_kick '%s' is not always or idle: always", kick.c_str());
    }
    if (!opt.gamepads) return true;
    const int us = sceUserServiceInitialize(nullptr);   // fails harmlessly when the process already did it
    int32_t user = -1;
    const int ur = sceUserServiceGetInitialUser(&user);
    const int pi = scePadInit();
    std::lock_guard<std::mutex> lk(g_pad_mu);
    g_pad = ur == 0 && user >= 0 ? scePadOpen(user, kPadPortStandard, 0, nullptr) : -1;
    NXLOG_I(kTag, "pad: user service 0x%08x, initial user %d (0x%08x), scePadInit 0x%08x, scePadOpen %d", static_cast<unsigned>(us),
            user, static_cast<unsigned>(ur), static_cast<unsigned>(pi), g_pad);
    if (g_pad < 0) {
        g_pad = -1;
    } else {
        constexpr int32_t kVibrationRumble = 2;
        const int vm = scePadSetVibrationMode(g_pad, kVibrationRumble);
        if (vm != 0) NXLOG_W(kTag, "pad: vibration mode 2 refused (0x%08x): the game's rumble may not be felt", static_cast<unsigned>(vm));
    }
    return true;
}

void shutdown() {
    destroy_window();
    std::lock_guard<std::mutex> lk(g_pad_mu);
    if (g_pad >= 0) {
        set_vibration(0, 0);
        scePadClose(g_pad);
        if (g_pad_connected) input::gamepad_remove_info(kPadId);
    }
    g_pad = -1;
    g_pad_connected = false;
    g_pad_state = {};
    g_inited = false;
}

bool initialised() { return g_inited; }

bool create_window(const WindowDesc&) {
    if (!g_inited) init();
    if (g_window) return true;
    // The shell's splash covers the title's frames until the title dismisses it.
    NXLOG_I(kTag, "display: splash dismissed (0x%08x)", static_cast<unsigned>(sceSystemServiceHideSplashScreen()));
    g_window = true;
    return true;
}

void destroy_window() { g_window = false; }
bool has_window() { return g_window; }
void* native_window() { return nullptr; }
void* native_hwnd() { return nullptr; }
void set_window_title(const char*) {}

void pixel_size(int* w, int* h) {
    if (w) *w = g_window ? g_width.load() : 0;
    if (h) *h = g_window ? g_height.load() : 0;
}

uint64_t surface_generation() { return 0; }
bool surface_replaceable() { return false; }
bool set_window_size(int, int) { return false; }   // the display mode decides
bool minimized() { return false; }
int window_modes() { return kModeExclusive; }      // the TV, in the mode the title chose
bool landscape_only() { return false; }
bool focused() { return g_window; }
bool visible() { return g_window; }
bool set_fullscreen(FullscreenMode mode, int, int, float) { return mode == FullscreenMode::Exclusive; }
FullscreenMode fullscreen_mode() { return FullscreenMode::Exclusive; }
float display_refresh_hz() { return g_refresh_hz; }
// The display takes HDR while the display surface offers an HDR10 format: the console's WSI offers one exactly while VideoOut sends HDR (the
// TV takes it, the system's HDR setting allows it and the title declares HDR in its param.json; wsi_common_videoout.c). The headroom is
// the peak of the system's HDR adjustment over the 203-nit reference white of ST 2084 content (extras/win_display_posix.cpp), 1000 nits
// when the system gives no plausible one. Notes the answer for the HDR settings rows (host_hdr_output).
bool window_hdr(WindowHdr* out) {
    if (out) *out = WindowHdr{};
    const VkPhysicalDevice pd = g_surface_device.load();
    const uint64_t surface = g_surface.load();
    if (!g_window || !pd || !surface) return false;
    const VkSurfaceKHR vs = reinterpret_cast<VkSurfaceKHR>(static_cast<uintptr_t>(surface));
    uint32_t n = 0;
    std::vector<VkSurfaceFormatKHR> formats;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(pd, vs, &n, nullptr) == VK_SUCCESS && n) {
        formats.resize(n);
        if (vkGetPhysicalDeviceSurfaceFormatsKHR(pd, vs, &n, formats.data()) != VK_SUCCESS) n = 0;
    }
    const bool hdr = std::any_of(formats.begin(), formats.begin() + n,
                                 [](const VkSurfaceFormatKHR& f) { return f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT; });
    host_note_display_hdr(hdr);
    if (out) {
        out->enabled = hdr;
        if (hdr) {
            constexpr float kReferenceWhiteNits = 203.0f, kDefaultPeakNits = 1000.0f;
            alignas(16) float lum[16] = {};   // three floats are read; the rest is room for a larger record
            const int rc = sceSystemServiceGetHdrToneMapLuminance(lum);
            const float peak = std::max(lum[0], lum[1]);
            const bool known = rc == 0 && peak >= 200.0f && peak <= 10000.0f;
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true))
                NXLOG_I(kTag, "display: HDR10 output; the system's HDR adjustment 0x%08x: %.0f / %.0f / %.2f nits, peak %.0f%s",
                        static_cast<unsigned>(rc), static_cast<double>(lum[0]), static_cast<double>(lum[1]), static_cast<double>(lum[2]),
                        static_cast<double>(known ? peak : kDefaultPeakNits), known ? "" : " (none given: the default)");
            out->headroom = (known ? peak : kDefaultPeakNits) / kReferenceWhiteNits;
        }
    }
    return true;
}

int display_count() { return g_window ? 1 : 0; }
bool display_name(int number, char* out, int cap) {
    if (number != 1 || !out || cap <= 0) return false;
    std::snprintf(out, static_cast<size_t>(cap), "TV (%dx%d @ %.0f Hz)", g_width.load(), g_height.load(),
                  static_cast<double>(g_refresh_hz.load()));
    return true;
}
int window_display() { return g_window ? 1 : 0; }
bool move_to_display(int number) { return number == 1; }
bool display_work_area(int number, Rect* out) {
    if (number > 1 || !out) return false;
    *out = Rect{0, 0, g_width.load(), g_height.load()};
    return true;
}
bool display_bounds(int number, Rect* out) { return display_work_area(number, out); }   // the TV: no panels, the whole display
bool place_window(const Rect&) { return false; }   // the window cannot move
bool window_rect(Rect* out) {
    if (!g_window || !out) return false;
    *out = Rect{0, 0, g_width.load(), g_height.load()};
    return true;
}
void set_window_focusable(bool) {}

// No mouse or keyboard: the console title reads the pad only.
bool set_relative_mouse(bool) { return false; }
bool relative_mouse() { return false; }
void set_cursor_visible(bool) {}
void set_text_input(bool) {}
bool relative_mouse_is_raw() { return false; }

bool gamepad_poll(uint32_t id, GamepadRaw* out) {
    std::lock_guard<std::mutex> lk(g_pad_mu);
    if (id != kPadId || !g_pad_connected || !out) return false;
    *out = g_pad_state;
    return true;
}

bool gamepad_sensors(uint32_t, float*, float*) { return false; }   // motion is not read yet

bool gamepad_rumble(uint32_t id, uint16_t low, uint16_t high, uint32_t duration_ms) {
    std::lock_guard<std::mutex> lk(g_pad_mu);
    if (id != kPadId || g_pad < 0 || !g_pad_connected) return false;
    set_vibration(static_cast<uint8_t>(low >> 8), static_cast<uint8_t>(high >> 8));
    g_rumble_until_ns = (low | high) ? SDL_GetTicksNS() + uint64_t{duration_ms} * 1000000u : 0;
    return true;
}

int pump_events(bool, int) {
    std::lock_guard<std::mutex> lk(g_pad_mu);
    const size_t before = input::queue_pushed();
    read_pad();
    if (g_rumble_until_ns && SDL_GetTicksNS() >= g_rumble_until_ns) {
        g_rumble_until_ns = 0;
        if (g_pad >= 0) set_vibration(0, 0);
    }
    return static_cast<int>(input::queue_pushed() - before);
}

bool quit_requested() { return g_quit; }
void clear_quit() { g_quit = false; }
void request_quit() { g_quit = true; }
uint64_t ticks_ns() { return SDL_GetTicksNS(); }

// ---- Vulkan -------------------------------------------------------------------------------------------------------

const char* const* vulkan_instance_extensions(uint32_t* count) {
    static const char* const kExts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    if (count) *count = 2;
    return kExts;
}

bool create_vulkan_surface(void* vk_instance, uint64_t* surface_out) {
    if (!g_window || !vk_instance || !surface_out) return false;
    VkInstance instance = static_cast<VkInstance>(vk_instance);
    uint32_t ndev = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    const VkResult er = vkEnumeratePhysicalDevices(instance, &ndev, &pd);
    if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || !ndev || !pd) {
        NXLOG_E(kTag, "display: no physical device (%d)", static_cast<int>(er));
        return false;
    }
    uint32_t nd = 0, np = 0;
    vkGetPhysicalDeviceDisplayPropertiesKHR(pd, &nd, nullptr);
    vkGetPhysicalDeviceDisplayPlanePropertiesKHR(pd, &np, nullptr);
    if (!nd || !np) {
        NXLOG_E(kTag, "display: %u displays, %u planes", nd, np);
        return false;
    }
    std::vector<VkDisplayPropertiesKHR> displays(nd);
    std::vector<VkDisplayPlanePropertiesKHR> planes(np);
    vkGetPhysicalDeviceDisplayPropertiesKHR(pd, &nd, displays.data());
    vkGetPhysicalDeviceDisplayPlanePropertiesKHR(pd, &np, planes.data());
    VkDisplaySurfaceCreateInfoKHR best = {VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
    uint64_t best_score = UINT64_MAX;
    uint32_t best_refresh = 0;
    const OutputMode want = wanted_mode();
    for (uint32_t d = 0; d < nd; ++d) {
        const VkDisplayPropertiesKHR& dp = displays[d];
        NXLOG_I(kTag, "display %u: %s %ux%u", d, dp.displayName ? dp.displayName : "(unnamed)", dp.physicalResolution.width,
                dp.physicalResolution.height);
        if (!(dp.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)) continue;
        uint32_t nm = 0;
        if (vkGetDisplayModePropertiesKHR(pd, dp.display, &nm, nullptr) != VK_SUCCESS || !nm) continue;
        std::vector<VkDisplayModePropertiesKHR> modes(nm);
        if (vkGetDisplayModePropertiesKHR(pd, dp.display, &nm, modes.data()) != VK_SUCCESS) continue;
        for (uint32_t p = 0; p < np; ++p) {
            if (planes[p].currentDisplay && planes[p].currentDisplay != dp.display) continue;
            if (!plane_supports(pd, p, dp.display)) continue;
            for (uint32_t m = 0; m < nm; ++m) {
                const VkDisplayModeParametersKHR& mp = modes[m].parameters;
                if (!mp.visibleRegion.width || !mp.visibleRegion.height || !mp.refreshRate) continue;
                if (p == 0) NXLOG_I(kTag, "display %u: mode %ux%u at %.3f Hz", d, mp.visibleRegion.width, mp.visibleRegion.height,
                                    static_cast<double>(mp.refreshRate) / 1000.0);
                const uint64_t score = mode_score(mp, want);
                if (score >= best_score) continue;
                VkDisplayPlaneCapabilitiesKHR caps{};
                if (vkGetDisplayPlaneCapabilitiesKHR(pd, modes[m].displayMode, p, &caps) != VK_SUCCESS || !caps.supportedAlpha) continue;
                best.displayMode = modes[m].displayMode;
                best.planeIndex = p;
                best.planeStackIndex = planes[p].currentStackIndex;
                best.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
                best.globalAlpha = 1.0f;
                best.alphaMode = static_cast<VkDisplayPlaneAlphaFlagBitsKHR>(caps.supportedAlpha & (0u - caps.supportedAlpha));
                best.imageExtent = mp.visibleRegion;
                best_score = score;
                best_refresh = mp.refreshRate;
            }
        }
    }
    if (!best.displayMode) {
        NXLOG_E(kTag, "display: no usable mode");
        return false;
    }
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    const VkResult r = vkCreateDisplayPlaneSurfaceKHR(instance, &best, nullptr, &surface);
    if (r != VK_SUCCESS) {
        NXLOG_E(kTag, "display: vkCreateDisplayPlaneSurfaceKHR failed (%d)", static_cast<int>(r));
        return false;
    }
    g_width = static_cast<int>(best.imageExtent.width);
    g_height = static_cast<int>(best.imageExtent.height);
    g_refresh_hz = static_cast<float>(best_refresh) / 1000.f;
    *surface_out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surface));
    g_surface_device = pd;
    g_surface = *surface_out;
    const bool hdr = window_hdr(nullptr) && host_hdr_output();
    NXLOG_I(kTag, "display: %dx%d at %.3f Hz, plane %u ([gfx] output_mode %s), %s", g_width.load(), g_height.load(),
            static_cast<double>(g_refresh_hz.load()), best.planeIndex, want.w ? "named" : "auto",
            hdr ? "the display takes HDR10" : "SDR");
    return true;
}

void destroy_vulkan_surface(void* vk_instance, uint64_t surface) {
    if (!vk_instance || !surface) return;
    if (uint64_t mine = surface; g_surface.compare_exchange_strong(mine, 0)) g_surface_device = VK_NULL_HANDLE;   // no HDR answer from it
    vkDestroySurfaceKHR(static_cast<VkInstance>(vk_instance), reinterpret_cast<VkSurfaceKHR>(static_cast<uintptr_t>(surface)), nullptr);
}

}  // namespace nxrt::platform
