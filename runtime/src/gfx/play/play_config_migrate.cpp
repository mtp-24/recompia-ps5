// SPDX-License-Identifier: GPL-3.0-or-later
// Play mode: the game's factory settings and their migration into a settings file written by an older build.
#include <string>

#include "nxrt/game.h"
#include "nxrt/host_device.h"
#include "play_config_internal.h"

namespace nxrt::play {
namespace cfg {

// The factory-defaults revision this build writes ([meta] defaults_rev) and the factory bindings an older controls.ini does not have: the
// game's (play_types.h GameDefaults).
int defaults_rev() {
    const GameDefaults* d = game_defaults();
    return d ? d->defaults_rev : 0;
}

// Factory values a later revision changed (GameDefaults::changes): where the file still has the old factory value, it takes the new one.
// "Still has" = setting the old value changes nothing in the written file, so any value the player picked stays.
void apply_default_changes(Settings* s, int file_rev, std::string* added) {
    const GameDefaults* gd = game_defaults();
    for (unsigned i = 0; gd && i < gd->change_count; ++i) {
        const GameDefaultChange& c = gd->changes[i];
        const SettingSection* sec = find_section(lower(c.section));
        if (c.rev <= file_rev || !sec) continue;
        Settings old = *s, now = *s;
        bool known = false;
        std::string msg;
        int row = -1;
        if (!apply_fixed(*sec, lower(c.key), c.from, &old, &known, &msg, &row) || !known) continue;
        if (format_settings(old) != format_settings(*s)) continue;
        if (!apply_fixed(*sec, lower(c.key), c.to, &now, &known, &msg, &row) || !known) continue;
        *s = now;
        if (!added->empty()) *added += ", ";
        *added += std::string(c.key) + " = " + c.to + " in [" + c.section + "]";
    }
}

void apply_default_additions(Settings* s, int file_rev, std::string* added) {
    const GameDefaults* gd = game_defaults();
    for (unsigned i = 0; gd && i < gd->addition_count; ++i) {
        const GameDefaultAddition& d = gd->additions[i];
        if (d.rev <= file_rev) continue;
        InputId id;
        if (!parse_input(d.input, &id)) continue;
        bool taken = false;
        for (const Binding& b : s->bindings) {
            if (b.ctx == d.ctx && b.in == id) {
                taken = true;
                break;
            }
        }
        if (taken) continue;
        Binding b;
        b.in = id;
        b.ctx = d.ctx;
        b.act = d.act;
        b.trig = Trig::Press;
        b.ms = 0;
        s->bindings.push_back(b);
        if (!added->empty()) *added += ", ";
        *added += input_name(id) + " = " + act_info(d.act).name + " in [bindings." + ctx_name(d.ctx) + "]";
    }
}

// A machine with fixed tuning (nxrt/host_device.h HostProfile::fixed_tuning: the PS5) offers no row for a machine_tuned key
// (play_config_table.h), but its file may still hold one an earlier build let the player set: Scene Resolution 70 % caps
// scene_auto's ceiling, VSync off breaks the locked frame rate, Uncompressed textures break the memory budget, and none could be
// set back. A file below tuning_rev 1 takes the factory value of each, once, and is at 1 from then on: the start saves it at once
// when a value was reset (play_startup.cpp, with a .bak unless one is there), else the next save writes it. A value set after that
// (a test run's controls.ini, which says tuning_rev = 1) stays. Every other key is the file's. A counter of its own, not display_rev
// (macOS's): a file carried from one machine to another has had only its own machine's revisions, and each counter says which.
// A machine without fixed tuning writes 0: it lets the player set these keys, so a file carried back to the console is reset again.
void apply_fixed_tuning_revision(Settings* s) {
    if (!host_profile().fixed_tuning) {
        s->tuning_rev = 0;
        return;
    }
    if (s->tuning_rev >= kTuningRev) return;
    const Settings factory = default_settings();
    std::string reset;
    for (const SettingDef& d : settings_table()) {
        if (!d.machine_tuned || !setting_written(d)) continue;
        const std::string want = setting_write(d, factory);
        if (setting_write(d, *s) == want) continue;
        std::string msg;
        if (!setting_read(d, setting_key(d), want, s, &msg)) continue;   // the factory's own value: it reads back
        if (!reset.empty()) reset += ", ";
        reset += std::string(setting_key(d)) + " = " + want + " in [" + d.section + "]";
    }
    s->tuning_rev = kTuningRev;
    if (reset.empty()) return;
    s->migrated = true;
    if (!s->migration_added.empty()) s->migration_added += ", ";
    s->migration_added += reset;
}

}  // namespace cfg

using namespace cfg;

const GameDefaults* game_defaults() { return game::info().play_defaults; }

const char* default_settings_text() {
    const GameDefaults* d = game_defaults();
    return d && d->settings_text ? d->settings_text : "";
}

Settings default_settings() {
    Settings s = builtin_settings();
    std::string err;
    // The factory text has a [bindings.*] section, so parse_onto does not look at the factory bindings again.
    if (!parse_onto(default_settings_text(), &s, &err, nullptr, true)) {
        s = builtin_settings();
        s.defaults_rev = defaults_rev();
    }
    // The machine's own factory values over the game's (nxrt/host_device.h host_profile): a phone's 30 fps and one window mode, a console's
    // pad and picture. Our own text: it parses, and it has no bindings, so the game's stay.
    Settings machine = s;
    if (parse_onto(host_profile().factory_settings, &machine, &err, nullptr, false)) s = machine;
    if (host_profile().fixed_tuning) s.tuning_rev = kTuningRev;   // the factory values are where the revision leads
    return s;
}

}  // namespace nxrt::play
