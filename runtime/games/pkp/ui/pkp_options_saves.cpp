// SPDX-License-Identifier: GPL-3.0-or-later
// In-game Options, our rows on the game's own Game tab (pkp_options_model.h): a new game, or an earlier save back, without deleting anything
// (the runtime's save archive, nxrt/services_api.h fsapi::request_save_archive). A console's own "delete saved data" cannot see the saves
// in [fs] save_dir, and a PC player had to move folders by hand. Both rows act when the screen commits (after the game's own "Ready to go
// with these settings?"): the request is written, and once every tab has committed the game closes; the next start moves the saves before
// the game opens one (the running game holds its save open). Refused while a save is being written, with a notice that says why; the rows
// always come back to No. With both rows set, the restore is done: it archives the current save as a new game would.
// The account folder moves whole (the game layer's per-save files there go with it), and the world's files beside it with it
// (save_files::kWorldFiles: the play time, co-op's bag records, the co-op copy's stamps and a received copy).
//   0  Start a new game   No / Yes
//   1  Restore a save     No, then the archived saves newest first (a read-only row when there are none)
#include "ui/pkp_options_model.h"

#include <algorithm>
#include <string>
#include <vector>

#include "nxrt/log.h"
#include "nxrt/notices.h"
#include "nxrt/play.h"
#include "nxrt/services_api.h"

namespace nxrt::games::pkp::options_detail {
namespace {

constexpr int kSaveRows = 2;
constexpr const char* kNotice = "save archive";
constexpr const char* kNoYes[4] = {"No", "Yes"};
constexpr const char* kNone[4] = {"None archived", "None archived"};
constexpr int kMaxShown = 255;   // a slider has at most 256 positions; the archive holds at most fsapi::kMaxSaveArchives

std::vector<std::string> g_archives;   // newest first, read when the screen opens
std::vector<std::string> g_texts;      // their row text: "2026-11-24 18:03:12"
Row g_rows[kSaveRows];                 // filled by SavesTab::open

int archive_count() { return static_cast<int>(std::min<size_t>(g_archives.size(), kMaxShown)); }

// 20261124-180312[-N] as 2026-11-24 18:03:12[ (N)]
std::string shown_time(const std::string& n) {
    std::string t = n.substr(0, 4) + "-" + n.substr(4, 2) + "-" + n.substr(6, 2) + " " + n.substr(9, 2) + ":" + n.substr(11, 2) + ":" + n.substr(13, 2);
    if (n.size() > 16) t += " (" + n.substr(16) + ")";
    return t;
}

const char* restore_text(int v, char*, size_t) { return v <= 0 ? "No" : v <= archive_count() ? g_texts[v - 1].c_str() : ""; }
int restore_max() { return archive_count(); }

void fill_rows() {
    g_archives = services::fsapi::save_archives();
    g_texts.clear();
    for (const std::string& n : g_archives) g_texts.push_back(shown_time(n));
    const auto none = [](const S&) { return 0; };
    const auto keep = [](S&, int) {};
    g_rows[0] = choice("Start a new game",
                       "Yes: when you leave Settings keeping the changes, the game closes and your save moves to the save archive, dated (nothing "
                       "is deleted). Start the game again to begin anew. Not while the game is saving.",
                       kNoYes, 2, none, keep);
    if (archive_count() == 0)
        g_rows[1] = choice("Restore a save", "Saves you archived with Start a new game come back from here. There are none yet.", kNone, 2, none, keep);
    else
        g_rows[1] = dynamic("Restore a save",
                            "An archived save, newest first: when you leave Settings keeping the changes, the game closes, your current save is "
                            "archived too, and this one is back when you start the game again. Not while the game is saving.",
                            &restore_text, &restore_max, none, keep);
}

const char* refusal_text(services::fsapi::SaveArchiveRefusal r) {
    using R = services::fsapi::SaveArchiveRefusal;
    switch (r) {
        case R::Busy: return "The game is saving. Try again in a moment.";
        case R::Full: return "The save archive is full (20 saves). Move some saves out of the save-archive folder first.";
        case R::Gone: return "That archived save is no longer there.";
        case R::Io: return "The save archive folder could not be written.";
        case R::Shared: return "Other profiles keep their saves in this save folder too, so it cannot be archived from here.";
        case R::None: break;
    }
    return "";
}

class SavesTab final : public StaticTab {
public:
    SavesTab() : StaticTab(RowList{g_rows, kSaveRows}) {}
    void open() override {
        fill_rows();   // the archive may have changed since the screen last opened
        StaticTab::open();
    }
    Shape shape(int i) const override {
        Shape s = StaticTab::shape(i);
        if (i == 1 && archive_count() == 0) s.use = Use::ReadOnly;   // "None archived"
        return s;
    }
    // Nothing of play-mode Settings changes, so the rows' own (empty) setters are not run. The game closes in accept(), after every tab
    // has committed and play-mode Settings are queued, so the rest of this commit is kept.
    void commit(Apply&) override {
        const int fresh = cur[0], restore = cur[1];
        cur[0] = cur[1] = 0;
        if (fresh != 1 && (restore <= 0 || restore > archive_count())) return;
        const std::string name = restore > 0 && restore <= archive_count() ? g_archives[restore - 1] : std::string();
        if (const auto r = services::fsapi::request_save_archive(name); r != services::fsapi::SaveArchiveRefusal::None) {
            NXLOG_W("pkp", "options: the save archive refused: %s", refusal_text(r));
            notices::post(kNotice, refusal_text(r), 8.0);
            return;
        }
        NXLOG_I("pkp", "options: %s at the next start; the game closes", name.empty() ? "a new game" : ("the save archived as " + name + " back").c_str());
        quit_ = name.empty() ? "save archive: a new game at the next start" : "save archive: an archived save back at the next start";
    }
    void accept() override {
        StaticTab::accept();
        if (quit_) play::request_quit(quit_);
        quit_ = nullptr;
    }

private:
    const char* quit_ = nullptr;   // a request was written: the game closes once the commit is done
};

SavesTab g_saves_tab;

}  // namespace

TabModel& saves_tab() { return g_saves_tab; }

}  // namespace nxrt::games::pkp::options_detail
