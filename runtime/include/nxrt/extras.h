// SPDX-License-Identifier: GPL-3.0-or-later
// Display extras (S14): HDR output, upscaling, frame generation and low-latency modes.
//
// Everything here is off by default except HDR "auto" (HDR is used when the display and Windows offer it). The settings are read once at
// start-up from the play-mode settings file (controls.ini, sections [hdr] [upscale] [latency]) with the game's ini / environment overrides, and
// the live part can be changed from the F1 page. The pieces:
//
//   HDR       the game's scene pipeline is switched to float targets and a tone curve whose shoulder reaches the display's peak; the
//             present step encodes the result as HDR10 (ST 2084) or scRGB. See src/gfx/extras/hdr_*.
//   Upscale   a spatial pass, AMD FSR 1 or NVIDIA Image Scaling, in the present step (any internal resolution below the window size) or on
//             the HDR scene before the game's tone map. Temporal: FSR 3.1 (FidelityFX API, Vulkan DLLs loaded at run time) and DLSS / DLAA
//             (NVIDIA Streamline, loaded at run time) on the HDR scene before the tone map, with motion vectors made from depth and the
//             camera matrices and the game's own projection jitter (src/gfx/extras/temporal.h, docs/S14.md). XeSS stays unavailable.
//   Latency   NVIDIA Reflex (VK_NV_low_latency2) and AMD Anti-Lag 2 (VK_AMD_anti_lag) markers and sleeps around input sampling.
#pragma once
#include <cstdint>
#include <string>

namespace nxrt::extras {

// ---- settings --------------------------------------------------------------------------------------------------------------------
// Auto: HDR when the display offers it. On: the HDR scene pipeline even without an HDR display. Native: as On, and the levels follow what the game
// declares for an HDR TV on Switch 2 (nn::vi layer content luminance ranges, NVN2 window colour space and HDR metadata); see docs/S14.md.
enum class HdrMode : uint8_t { Off = 0, Auto, On, Native };
enum class HdrFormat : uint8_t { Auto = 0, Hdr10, ScRgb };     // swapchain flavour (Auto: HDR10 when offered, else scRGB)

struct HdrSettings {
    HdrMode mode = HdrMode::Auto;
    HdrFormat format = HdrFormat::Auto;
    double peak_nits = 0;            // 0 = the display's reported peak (1000 when it reports none), else 200..10000
    double paper_white_nits = 0;     // 0 = Windows' SDR content brightness when HDR is on there (203 otherwise), else 80..500
    double highlight_boost = 1.0;    // 0 = the game's SDR look up to its own white, 1 = highlights reach the peak (0 .. 2)
};

// Nis: NVIDIA Image Scaling v1.0.3 (spatial, any GPU). Fsr3, Dlss, Dlaa: temporal (Dlaa = DLSS at the input size).
// Nearest: no filter, the low-res picture is enlarged with nearest-neighbour sampling (#232).
// Sgsr2: Snapdragon Game Super Resolution 2, temporal, plain Vulkan compute (every platform).
enum class UpscaleMode : uint8_t { Off = 0, Fsr1, Fsr3, Dlss, Xess, Nis, Dlaa, Nearest, Sgsr2 };
// ponytail: NIS and XeSS are switched off until they are reworked (#232): a file that names one runs as Off. Re-enable one by returning it here
// (and listing it in the F1 page and the launcher again). FSR 3, DLSS and DLAA are back after the #232 fix; whether this machine has one is
// upscale_mode_available (a mode without its SDK runs as Off).
inline UpscaleMode upscale_mode_enabled(UpscaleMode m) {
    return m == UpscaleMode::Nis || m == UpscaleMode::Xess ? UpscaleMode::Off : m;
}
// The mode can run here: Off and the spatial ones always; FSR 3 when the FidelityFX API is found (temporal_ffx_available: built in on Linux, its DLLs on Windows);
// DLSS / DLAA when the Streamline DLLs are found (the GPU check runs when the renderer starts them). The settings rows list these.
bool upscale_mode_available(UpscaleMode m);
// A phone on the low-memory profile (the app sets [gfx] present_scale below 100 there): SGSR 2 is not offered and a stored sgsr2 runs as Off.
bool low_memory_phone();
// Temporal quality preset: the input scale per side (native 1, quality 1/1.5, balanced 1/1.7, performance 1/2, ultra performance 1/3); Custom
// keeps scene_scale. The scale only takes effect where the game renders the scene below its output (scene_scale); otherwise the temporal
// upscalers run at the input size (native anti-aliasing).
// Anti-aliasing of the 3D scene ([upscale] aa): SMAA on the HDR scene before the tone map, so the HUD and the menus drawn after it stay untouched.
// SmaaLow, SmaaMedium, SmaaHigh, SmaaUltra: the SMAA presets of those names, all with luma edges (Ultra: the finest, the most costly).
// Not hardware multisampling: the game's render targets are single-sample.
enum class AaMode : uint8_t { Off = 0, SmaaLow, SmaaMedium, SmaaHigh, SmaaUltra };
enum class UpscaleQuality : uint8_t { Native = 0, Quality, Balanced, Performance, UltraPerformance, Custom };
struct UpscaleSettings {
    UpscaleMode mode = UpscaleMode::Off;
    UpscaleQuality quality = UpscaleQuality::Quality;
    AaMode aa = AaMode::Off;         // anti-aliasing of the 3D scene (see AaMode)
    double sharpness = 0.8;          // 0 .. 1 (FSR 1 RCAS or the NIS sharpening; 1 = sharpest)
    int scene_scale = 100;           // 25 .. 100: percent of the output size the 3D scene is rendered at (the game's own dynamic-resolution path; HUD and post stay native)
    std::string fsr_dll;             // FidelityFX API DLL for FSR 3 (amd_fidelityfx_loader_vk.dll or amd_fidelityfx_vk.dll; empty: next to the exe)
    std::string dlss_dll;            // folder (or sl.interposer.dll path) of the Streamline + DLSS DLLs (empty: next to the exe)
};

enum class LatencyMode : uint8_t { Off = 0, Auto, On, Boost };   // Auto: whichever of Reflex / Anti-Lag 2 the GPU has; Boost: Reflex boost
struct LatencySettings {
    LatencyMode mode = LatencyMode::Off;
    int frames_ahead = 1;            // with the mode on: simulation of a frame waits until at most this many earlier frames are still unpresented (0 .. 3; -1 = no wait)
    bool log_timings = false;        // log one line of timings per second
};

// Picture controls applied in the present step (the output pass), on the display-encoded picture: black level, contrast, saturation, gamma, then brightness.
// All neutral (1, 1, 0, 1, 1): the present step is left exactly as it is (the pass is skipped).
struct PictureSettings {
    double contrast = 1.0;     // 0.5 .. 1.5, around mid grey (0.5 of the encoded signal)
    double saturation = 1.0;   // 0 .. 2 (0 = grey)
    double black = 0.0;        // -0.5 .. 0.25: below 0 pulls the blacks down (the signal at -black becomes black), above 0 lifts them; white stays
    double gamma = 1.0;        // 0.5 .. 2: mid-tone brightness (signal^(1/gamma)); above 1 brightens
    double brightness = 1.0;   // 0.25 .. 1: scales the signal after the gamma, so white is dimmed too (a bright picture is uncomfortable for some players)
    bool neutral() const { return contrast == 1.0 && saturation == 1.0 && black == 0.0 && gamma == 1.0 && brightness == 1.0; }
};
// The named presets ([picture] preset): "neutral" and "vivid". False for any other name (*out unchanged).
inline bool picture_preset(const std::string& name, PictureSettings* out) {   // inline: the launcher's settings code uses it without nxrt_gfx
    if (name == "neutral" || name == "off" || name.empty()) {
        *out = PictureSettings{};
        return true;
    }
    if (name == "vivid") {   // a modest push against the game's hazy look
        *out = PictureSettings{};
        out->contrast = 1.10;
        out->saturation = 1.15;
        out->black = -0.03;
        return true;
    }
    return false;
}
PictureSettings picture_clamped(PictureSettings p);

struct Settings {
    HdrSettings hdr;
    UpscaleSettings upscale;
    LatencySettings latency;
    PictureSettings picture;
};

// Reads [hdr] [upscale] [latency] from the nxrt configuration (the game's ini, environment NXRT_HDR_MODE ...). Never fails.
Settings settings_from_config();
// The settings in force (set once by play mode / the boot code from the file; the live fields change from the F1 page).
Settings settings();
void set_settings(const Settings& s);
// Lock-free reads of the live upscale fields (the render thread asks every frame).
UpscaleMode upscale_mode();
float upscale_sharpness();
AaMode aa_mode();                   // [upscale] aa as set now (live)
int upscale_scene_scale();          // percent, 100 = off (a temporal mode with a quality preset other than Custom: the preset's percent)
// [upscale] scene_auto (scene_auto.cpp): the automatic scene percent (0 = off or unknown) and its controller, ticked at each present with the
// player's own percent (the ceiling). upscale_scene_scale gives the lower of the two.
int scene_scale_auto();
int scene_scale_watch();                // [upscale] scene_scale_watch: the live percent from the watched file (0 = none)
int scene_upscale_watch();              // [gfx] scene_upscale_watch: 0 off, 1 sgsr, 2 bicubic from the watched file (-1 = none)
// A game's settings row for the scene upscaler: 0 off, 1 sgsr, 2 bicubic; -1 (the start) = none, [gfx] scene_upscale decides. The watched
// file wins over it.
void set_scene_upscale_live(int kind);
void scene_auto_tick(int player_pct);
// The frame cap the limiter paces to (0: none), from play mode at each change. Where the target follows the display's refresh (scene_auto_fps
// 0 on a host that picks it), the target is never shorter than the cap's frame: a cap below the refresh is not a frame that runs late.
void scene_auto_note_cap(double fps);
bool scene_auto_wants_gpu_timing();     // [upscale] scene_auto is on and the kernel gives no GPU load: the back end times its submissions
int upscale_scene_scale_player();
UpscaleQuality upscale_quality();
bool upscale_temporal();            // the mode is FSR 3, DLSS, DLAA or SGSR 2
int quality_percent(UpscaleQuality q);   // the preset's input scale per side in percent (Custom: -1)
// The part of the game's scene targets that its 3D scene covers, from texel 0, 0, per side (1 = all). A game whose dynamic-resolution path
// renders the scene into the top-left of full-size targets (the game, for upscale_scene_scale) sets it; its tone-map draw samples the scene
// at uv * fraction, so the scene upscalers upscale that part and hand the draw an image of output / fraction texels with the result in its
// top-left output-sized corner. Set from a game thread each frame, read by the render thread.
void scene_fraction_set(float fx, float fy);
void scene_fraction(float* fx, float* fy);
// The game's own projection jitter as its TAA code last stored it (NDC units, the previous frame's; pkp_taa.cpp), for the log only.
void temporal_note_game_jitter(float x_ndc, float y_ndc);
// The picture controls in force for the present step (lock-free; the F1 page's sliders change them live before Apply and save).
struct PictureLive {
    float contrast = 1, saturation = 1, black = 0, gamma = 1, brightness = 1;
    bool active = false;             // false: all neutral, the present step skips the adjustment
};
PictureLive picture_live();
void set_picture_live(const PictureSettings& p);   // only the live copy; set_settings() also sets it
void set_upscale_sharpness_live(float v);   // only the live [upscale] sharpness (a settings row's preview); set_settings() also sets it
void set_scene_scale_live(int pct);                // only the live [upscale] scene_scale (a settings row's preview); set_settings() also sets it

// ---- HDR runtime state ---------------------------------------------------------------------------------------------------------
enum class OutputKind : uint8_t { Sdr8 = 0, Hdr10, ScRgb };
const char* output_kind_name(OutputKind k);

struct HdrState {
    bool scene_hdr = false;          // the game runs the HDR scene pipeline: float window / post targets, patched tone-map shader and curve
    OutputKind output = OutputKind::Sdr8;   // what the swapchain carries
    float paper_white_nits = 203;
    float peak_nits = 1000;
    float peak_ratio = 1;            // asymptote of the extended shoulder, in paper-white units (1 = the game's own SDR curve)
    bool display_hdr = false;        // Windows reports HDR on for the monitor (informational)
    float display_peak_nits = 0;
    float display_sdr_white_nits = 80;
    // What the game declares about its own output (0 / -1: not declared). Used by HdrMode::Native.
    float game_standard_nits = 0;    // nn::vi::SetLayerNextHdrStandardContentLuminanceRangeMetadata: the SDR-graded (paper white) range's maximum
    float game_extended_nits = 0;    // nn::vi::SetLayerNextHdrExtendedContentLuminanceRangeMetadata: the content's highlight maximum
    int game_color_space = -1;       // nvnWindowBuilderSetColorSpace value (NVN2 enum, raw)
    float game_max_cll = 0, game_max_fall = 0;   // nvnWindow(Builder)SetHdrContentMetadata
    float game_display_max_nits = 0; // nvnWindow(Builder)SetHdrDisplayMetadata maximum luminance
    uint32_t metadata_serial = 0;    // bumped whenever the swapchain's HDR metadata should be sent again
};
// Readable from any thread (a copy of a snapshot behind a lock-free sequence).
HdrState hdr_state();
void hdr_set_state(const HdrState& s);
inline bool hdr_scene_active() { return hdr_state().scene_hdr; }

// Recomputes paper white, peak and the peak ratio from settings() and the display numbers kept in the state (after a live settings change).
// The swapchain's output kind and scene_hdr never change here (they are decided when the renderer is created).
void hdr_refresh_levels();

// The game's declarations (HdrMode::Native). Thread-safe; each call refreshes the levels and the swapchain metadata, and logs the native decision once.
void hdr_note_layer_luminance(bool extended, unsigned min_nits, unsigned max_nits);
// color_space: the NVN2 value (-1 = not set); display: 10 floats (red, green, blue, white x/y, max, min luminance) or null; content: max CLL, max FALL or null.
void hdr_note_window_hdr(int color_space, const float* display, const float* content);
bool hdr_mode_native();

// Resolves the numbers the settings leave at 0 ("auto") against what the display reports.
void hdr_resolve_levels(const HdrSettings& s, bool display_hdr, float display_peak_nits, float display_sdr_white_nits, float* paper, float* peak);

}  // namespace nxrt::extras
