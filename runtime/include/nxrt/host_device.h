// SPDX-License-Identifier: GPL-3.0-or-later
// The machine the runtime runs on, where it changes a default (src/host_device.cpp).
#pragma once

namespace nxrt {

// A gaming handheld played with its own controls: a Steam Deck (LCD or OLED) or a Lenovo Legion Go S, under SteamOS/Proton or
// Windows. Detected from Steam's SteamDeck=1 in the environment or the board (SMBIOS product name Jupiter or Galileo, family
// "Legion Go S ..."), read from the registry's BIOS key (Windows, and Wine fills it from SMBIOS) or Wine's Z:\sys\class\dmi.
// [host] handheld = auto (default) | on | off overrides it. What it changes: [display] render_scale auto renders at the window's
// size instead of at least 1920x1080 (a handheld's GPU), and [prompts] style auto keeps controller prompts when the trackpad,
// touchscreen or on-screen keyboard send mouse or keyboard input.
bool host_is_handheld();

// A Steam Deck (LCD or OLED) only: Steam's SteamDeck=1 or the board Jupiter / Galileo (same sources as above; [host] handheld does not
// change it). For defaults tied to the Deck's fixed-refresh panel, such as [display] fps_snap auto.
bool host_is_steam_deck();

// A phone or tablet (the Android build). For factory defaults that suit a phone's CPU and window system (play::default_settings:
// a 30 fps limit, borderless); a player's own choice is never changed.
bool host_is_phone();

// ---- the host profile (src/host_profile.cpp) ---------------------------------------------------------------------------------------
// What kind of machine plays, what its player can use, and this machine's own factory settings: one answer for the settings pages (the
// F1 page and the game's own Settings screen hide the rows the machine has no use for), play::default_settings (this machine's factory
// values over the game's) and the settings file's writer (a sparse file where the machine asks for one).
enum class HostKind : unsigned char { Desktop, Phone, Console };   // a handheld is a desktop here; host_is_handheld() tells it apart
// When the picture can go out in HDR, so the HDR settings apply (host_hdr_output): always (a desktop: a player may force HDR on a monitor
// that reports none), or only when the display takes HDR (a console: its title cannot send HDR to an SDR TV, so the rows would do nothing).
// HDR is decided as the picture starts; a display that changes later is followed at the next start.
enum class HdrOutput : unsigned char { Always, WhenDisplayHdr };
struct HostProfile {
    HostKind kind = HostKind::Desktop;
    bool window_system = true;      // a window the player arranges: window mode, size, monitor
    bool keyboard_mouse = true;     // a keyboard and a mouse are played with: their bindings, keys and the mouse settings
    HdrOutput hdr_output = HdrOutput::Always;
    bool sparse_settings = false;   // controls.ini holds only what differs from this machine's factory settings (and [meta])
    const char* factory_settings = "";   // settings-file text over the game's factory settings: this machine's own factory values
    // The output's refresh rate is picked once, as the title opens the output ([display] refresh_rate: platform::InitOptions::refresh_hz),
    // so the settings pages offer it, and the frame rate the machine's factory values hold is the display's refresh ([upscale]
    // scene_auto_fps 0 aims for it). A window system that decides the refresh itself (a desktop, a phone): false.
    bool refresh_choice = false;
    // [nvn] submit_thread auto is also on where the output refreshes at least this fast (platform::display_refresh_hz); 0: the refresh does
    // not turn it on.
    float submit_thread_hz = 0.f;
    // The machine's own tuning of frame pacing, resolution, upscaling and the renderer's driver options is the only one it supports: the
    // settings pages do not offer those rows (a tab left without rows has no cell in the bar). Their keys are still read from
    // controls.ini, so a test run can set them; a file below [meta] tuning_rev 1 has them put back to the factory values once
    // (play_config_migrate.cpp apply_fixed_tuning_revision).
    bool fixed_tuning = false;
    // The player picks the sound's output device ([audio] device); false where the system routes the sound itself (the PS5's audio
    // sink has one output and lists none).
    bool audio_devices = true;
    // The desktop launcher runs beside the game and reads the launcher-only settings; false where there is none.
    bool launcher = true;
    // The pad the machine is played with (an input::PadKind value: the PS5's DualSense is PlayStation), whose button icons a machine
    // without a keyboard and mouse shows before any pad has been seen; -1: none of its own (the keyboard's or the Xbox icons then).
    int own_pad_kind = -1;
};
// Known at compile time (safe during static initialisation): a PS5 title is a console (a pad on a TV: no window, keyboard or mouse, HDR
// when the TV takes it, a sparse controls.ini, a locked 60 or 120 at the refresh the player picks, the switch2 preset, its own fixed
// tuning, cross as A, the DualSense's button icons); an Android build a phone (30 fps, borderless); anything else a desktop.
const HostProfile& host_profile();
// The HDR settings apply: HdrOutput::Always, or WhenDisplayHdr when the display takes HDR, as the platform layer last noted it
// (host_note_display_hdr; false before it has). Any thread.
bool host_hdr_output();
void host_note_display_hdr(bool on);

// The host kernel is Linux: true for the native Linux build and for a Windows build running under Wine on Linux (Proton, SteamOS), false
// on Windows and macOS. This is the question a default's reason is the kernel, its scheduler or a Mesa driver, because those apply under
// Proton and natively alike: RADV revalidating every imported userptr BO of a submission, amdgpu faulting the pages of one in, mprotect
// invalidating them, a listener's TIME_WAIT, /proc, the SteamOS session. Nothing asks whether the process is Wine any more: what Wine
// does differently is asked as a capability (is winebrowser there, did SDL report the pad) where it is needed.
bool host_is_linux();
// A USB device from this vendor (USB vendor id) is plugged in, read from the Windows device manager's list of present devices: no
// device is opened or asked anything, so a USB device that never answers cannot block it. false on the POSIX hosts and when the list
// cannot be read.
bool host_usb_vendor_present(unsigned vendor_id);
// Steam's on-screen keyboard for text the game asks for (the software keyboard applet). Wanted under Wine (Proton) on a Steam Deck
// (host_is_steam_deck), on SteamOS (SteamOS=1) and in Steam's gamepad UI (SteamGamepadUI=1); [applet] steam_keyboard = auto (default)
// | on | off overrides it. Not on Windows by default: a steam:// URL there would start the Steam client if it is not running.
bool host_steam_keyboard_wanted();
// Shows Steam's keyboard (steam://open/keyboard), keeping the text field at window pixels (x, y, w, h) uncovered; Steam types into the
// window like a real keyboard. Close hides it again (steam://close/keyboard). Both return at once: a worker hands the URLs to Steam in
// order (under Proton through the prefix's steam.exe, Proton's helper that forwards steam:// to the native client).
void host_steam_keyboard_open(int x, int y, int w, int h);
void host_steam_keyboard_close();

}  // namespace nxrt
