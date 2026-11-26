// SPDX-License-Identifier: GPL-3.0-or-later
// Game layer: the screens a start-up reaches (pkp_title_screen.h). A key guide client (pkp_key_guide.h) that only watches which widget took
// which set: the title screen is up while the widget that took the title's set (152) still shows it, and the game waits for the player
// for the first time when any key guide is first on screen (on a fresh save that is the language prompt, which comes before any title
// screen; with a save, the title screen). Once a frame (main thread) each names its start-up stage once (nxrt/diag.h): "first prompt" and
// "title screen", so a run with nobody at the controller can stop there ([boot] end_at_stage). Each set id the widget takes is logged
// once, which maps the game's screens to their key guide sets.
#include "ui/pkp_title_screen.h"

#include <atomic>
#include <mutex>
#include <set>

#include "nxrt/diag.h"
#include "nxrt/log.h"
#include "ui/pkp_key_guide.h"

namespace nxrt::games::pkp::title_screen {
namespace {

std::atomic<uint64_t> g_widget{0};   // the widget that took the title's set last (0: none)
std::atomic<uint64_t> g_any{0};      // the widget that took any set last (0: none)
bool g_title_reported = false;       // main thread
bool g_prompt_reported = false;      // main thread

void set_taken(::Ctx*, uint64_t widget, uint32_t set) {
    {
        static std::mutex mu;
        static std::set<uint32_t> seen;
        std::lock_guard<std::mutex> lk(mu);
        if (seen.insert(set).second) NXLOG_I("pkp", "key guide: the widget takes set %u for the first time", set);
    }
    g_any.store(widget, std::memory_order_relaxed);
    if (set == kKeyGuideSet) {
        g_widget.store(widget, std::memory_order_relaxed);
        return;
    }
    uint64_t was = widget;
    g_widget.compare_exchange_strong(was, 0, std::memory_order_relaxed);
}

void install(const FeatureInstall&) { key_guide::add({.name = "title screen", .set_taken = &set_taken}); }

void frame(bool, double, play::GameFrame*) {
    if (const uint64_t any = g_any.load(std::memory_order_relaxed); !g_prompt_reported && any && key_guide::shown(any)) {
        g_prompt_reported = true;
        boot_stage("first prompt");
    }
    if (g_title_reported || !up()) return;
    g_title_reported = true;
    boot_stage("title screen");
}

}  // namespace

bool up() { return key_guide::shows(g_widget.load(std::memory_order_relaxed), kKeyGuideSet); }

const Feature kTitleScreenFeature = {.name = "title_screen", .install = &install, .frame = &frame};

}  // namespace nxrt::games::pkp::title_screen
