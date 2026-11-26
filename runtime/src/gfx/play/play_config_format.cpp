// SPDX-License-Identifier: GPL-3.0-or-later
// Play mode: the settings file writer (format_settings): the sections in the table's order, each fixed key by its row
// (play_config_table.h); [padmap], [switch] and [bindings.*] are written here. The file format is described in play_types.h.
#include <algorithm>
#include <string>
#include <vector>

#include "nxrt/game.h"
#include "play_config_internal.h"

namespace nxrt::play {

using namespace cfg;

std::string format_settings(const Settings& s) {
    std::string o;
    auto kv = [&o](const char* key, const std::string& value) { o += std::string(key) + " = " + value + "\n"; };

    const char* title = game::info().title;
    o += (title && *title) ? std::string("# ") + title + ", play mode: controls and display.\n" : std::string("# Play mode: controls and display.\n");
    for (const SettingSection& sec : setting_sections()) {
        o += std::string("\n[") + sec.name + "]\n";
        switch (sec.kind) {
            case SectionKind::Rows:
                for (const SettingDef& d : settings_table()) {
                    if (setting_written(d) && std::string(d.section) == sec.name) kv(setting_key(d), setting_write(d, s));
                }
                break;
            case SectionKind::PadMap:
                for (int i = 0; i < kPadSrcCount; ++i) {
                    Output out;
                    out.buttons = s.pad.remap[i];
                    kv(pad_src_name(static_cast<PadSrc>(i)), s.pad.remap[i] == kPadDefault ? std::string("default") : output_text(out));
                }
                break;
            case SectionKind::Switch:
                for (int a = 1; a < kActCount; ++a) {   // every action except none
                    kv(act_info(static_cast<Act>(a)).name, output_text(s.out[a]));
                }
                break;
        }
    }

    // Always written, even when empty, so that a file with every binding removed does not fall back to the defaults.
    for (int c = 0; c < kCtxCount; ++c) {
        o += std::string("\n[bindings.") + ctx_name(static_cast<Ctx>(c)) + "]\n";
        for (const Binding& b : s.bindings) {
            if (static_cast<int>(b.ctx) != c) continue;
            const std::string key = input_name(b.in);
            if (key.empty()) continue;   // an input with no name cannot be written; it cannot be read back either
            o += key + " = " + act_info(b.act).name;
            if (b.trig != Trig::Press || b.ms != 0) o += std::string(" ") + trig_name(b.trig);
            if (b.ms != 0) o += " " + std::to_string(b.ms);
            o += "\n";
        }
    }
    return o;
}

std::string format_settings_sparse(const Settings& s, const Settings& factory) {
    // Both canonical texts, cut into sections: a section's line stays when the factory's same section does not have it word for word.
    struct Section {
        std::string head;
        std::vector<std::string> lines;
    };
    auto sections = [](const std::string& text, std::string* preamble) {
        std::vector<Section> out;
        size_t at = 0;
        while (at < text.size()) {
            size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            const std::string line = text.substr(at, end - at);
            at = end + 1;
            if (line.empty()) continue;
            // A header is "[name]"; a binding of the [ key ("[ = act") is not one.
            if (line[0] == '[' && line.back() == ']' && line.find('=') == std::string::npos) out.push_back(Section{line, {}});
            else if (out.empty()) *preamble += line + "\n";
            else out.back().lines.push_back(line);
        }
        return out;
    };
    std::string preamble, unused;
    const std::vector<Section> mine = sections(format_settings(s), &preamble), base = sections(format_settings(factory), &unused);
    auto base_of = [&](const std::string& head) -> const Section* {
        for (const Section& b : base)
            if (b.head == head) return &b;
        return nullptr;
    };
    bool bindings_differ = false;   // the [bindings.*] sections go together: any of them present means the file holds them all
    for (const Section& m : mine) {
        if (m.head.compare(0, 10, "[bindings.") != 0) continue;
        const Section* b = base_of(m.head);
        if (!b || b->lines != m.lines) bindings_differ = true;
    }
    std::string o = preamble;
    for (const Section& m : mine) {
        const bool bindings = m.head.compare(0, 10, "[bindings.") == 0;
        std::vector<std::string> keep;
        if (bindings) {
            if (!bindings_differ) continue;
            keep = m.lines;
        } else if (m.head == "[meta]") {
            keep = m.lines;   // the revisions the migrations go by
        } else {
            const Section* b = base_of(m.head);
            auto differs = [&](const std::string& l) { return !b || std::find(b->lines.begin(), b->lines.end(), l) == b->lines.end(); };
            auto key_of = [](const std::string& l) { return l.substr(0, l.find(" = ")); };
            const std::string section = m.head.substr(1, m.head.size() - 2);
            for (const std::string& l : m.lines) {
                // A row with a fallback (right_deadzone takes deadzone's value when the file has only deadzone) is kept whenever its source is,
                // or reading the file back would copy the source's value onto it.
                bool keep_line = differs(l);
                const int row = keep_line ? -1 : find_setting(section, key_of(l));
                if (row >= 0 && settings_table()[static_cast<size_t>(row)].fallback) {
                    const std::string from = settings_table()[static_cast<size_t>(row)].fallback;
                    for (const std::string& other : m.lines)
                        if (key_of(other) == from && differs(other)) keep_line = true;
                }
                if (keep_line) keep.push_back(l);
            }
        }
        if (keep.empty() && !bindings) continue;
        o += "\n" + m.head + "\n";
        for (const std::string& l : keep) o += l + "\n";
    }
    return o;
}

}  // namespace nxrt::play
