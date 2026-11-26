// SPDX-License-Identifier: GPL-3.0-or-later
// Game layer: whether the title screen is up (pkp_title_screen.cpp), for the title's own features (pkp_title.cpp) and for the runtime's
// start-up stages: the first frame the game shows a key guide is the stage "first prompt" (on a fresh save, the language prompt), the first
// frame the title screen is up the stage "title screen" (nxrt/diag.h boot_stage). A feature of the registry (pkp_game.cpp).
#pragma once
#include <cstdint>

#include "core/pkp_feature.h"

namespace nxrt::games::pkp::title_screen {

// The title's key guide set: {233}, action 0x80 (the (-) button) and "Settings" (the key guide table, pkp_key_guide.h). The title's
// widget takes it while the title screen is up.
constexpr uint32_t kKeyGuideSet = 152;

bool up();   // the title's key guide set is on screen (any thread)

extern const Feature kTitleScreenFeature;

}  // namespace nxrt::games::pkp::title_screen
