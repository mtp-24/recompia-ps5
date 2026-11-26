// SPDX-License-Identifier: GPL-3.0-or-later
// In-game Options: what a tab is to the screen (pkp_options.cpp). A tab is a TabModel: its rows (label, description, widget, value texts),
// their values while the screen is open (cur / orig, one per slot) and what happens when a row moves, the screen commits or it discards.
// pkp_options.cpp keeps only the slot state machine and the game's hooks and asks the model. StaticTab serves the constexpr Row tables
// (pkp_options_internal.h); the Time, Events, Mods and Items tabs and our rows on the Game tab are their own models.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "ui/pkp_options_internal.h"

namespace nxrt::games::pkp::options_detail {

// What happens when a row's value moves (the game's store, 0x100b920).
enum class Use : uint8_t {
    Value,      // the game stores it; it takes effect when the screen commits
    Live,       // the same, and preview() shows it at once
    Capture,    // moving it starts a key capture for capture() (pkp_options_capture.h); the client saves the key at once
    Press,      // a button: press() acts at once and sets the tab's values; the game's store is skipped
    ReadOnly,   // shows a value; the game's store is skipped, nothing changes
    Rows,       // moving it changes the tab's own rows (pick()): the screen rebuilds the list
};

// The game's widget for a row: a choice of 2..4 named values, or a slider over lo..hi (0..255; the record holds bytes).
struct Shape {
    uint8_t choices = 0;   // 2..4: a choice; 0: a slider
    int lo = 0, hi = 0;    // a choice: 0..choices-1
    Use use = Use::Value;
};

// Built by the screen when it commits: the play-mode Settings with every tab's changes, applied once at the end.
struct Apply {
    S s;
    bool changed = false;   // a row of play-mode Settings changed: play::apply_settings(s)
};

class TabModel {
public:
    int cur[kSlots] = {}, orig[kSlots] = {};   // the positions: cur as the screen shows them, orig as in force (a slot per row)

    virtual ~TabModel() = default;
    virtual int count() const = 0;   // rows shown, at most kDirtySlot
    virtual Shape shape(int i) const = 0;
    virtual const char* label(int i) const = 0;
    virtual const char* desc(int i) const = 0;
    virtual bool restart(int i) const = 0;   // " Applies after a restart." after the description
    // A slider's text at a position, or a choice's value name (pos 0..choices-1). May write to out, or return a string the tab owns
    // (valid until its rows change).
    virtual const char* value_text(int i, int pos, char* out, size_t n) const = 0;
    virtual int def(int i) const = 0;   // the record's default position
    virtual CaptureClient* capture(int) const { return nullptr; }   // Use::Capture: who takes the key

    virtual void open() = 0;                                      // the screen opened: cur = orig = the values in force
    virtual void commit(Apply& a) = 0;                            // the screen commits: the changed rows take effect
    virtual void accept() { for (int i = 0; i < kSlots; ++i) orig[i] = cur[i]; }   // after every tab's commit
    virtual void revert() { for (int i = 0; i < kSlots; ++i) cur[i] = orig[i]; }   // the screen discards
    virtual void preview(int, int) {}                             // Use::Live: row i moved to pos (cur holds it already)
    virtual void press(int, int) {}                               // Use::Press: row i was pressed (sets cur and orig itself)
    virtual void pick(int, int) {}                                // Use::Rows: row i moved to pos; the rows may change
    // Changes the vector does not show while this tab is the one on screen (rows of the tab that are not on screen now).
    virtual bool hidden_changes() const { return false; }
    // The tab has no cell in the bar on this machine: every one of its rows is left out here (StaticTab::filter). Asked whenever the bar
    // is built or the tab changes, so it must not change while the screen is open.
    virtual bool hidden() const { return false; }

    bool changed() const {
        for (int i = 0; i < count(); ++i)
            if (cur[i] != orig[i]) return true;
        return hidden_changes();
    }
};

// The constexpr Row tables (pkp_options_rows.cpp): a row of play-mode Settings (Row::get / Row::set) or of a [pkp] key (Row::key).
class StaticTab : public TabModel {
public:
    explicit StaticTab(RowList r, void (*on_open)() = nullptr) : all_(r), rows_(r.rows), count_(r.count), on_open_(on_open) { filter(); }

    int count() const override { return count_; }
    Shape shape(int i) const override;
    const char* label(int i) const override { return rows_[i].label; }
    const char* desc(int i) const override { return rows_[i].desc; }
    bool restart(int i) const override { return rows_[i].restart; }
    const char* value_text(int i, int pos, char* out, size_t n) const override;
    int def(int i) const override;
    CaptureClient* capture(int i) const override { return rows_[i].capture; }
    void open() override;
    void commit(Apply& a) override;
    void revert() override;
    void preview(int i, int pos) override;
    bool hidden() const override { return none_shown_; }

protected:
    // Rows with a shown() predicate that says no are left out (a copy of the others); a table without such rows is used in place. Run
    // again at each open(): a predicate may change after start-up (the display's HDR is known only once the output is up, and the tabs
    // are static objects built before it). A table with no predicate is left alone: its tab may size count_ itself (the bag, the events).
    void filter() {
        if (std::none_of(all_.rows, all_.rows + all_.count, [](const Row& x) { return x.shown != nullptr; })) return;
        rows_ = all_.rows;
        count_ = all_.count;
        shown_.clear();
        none_shown_ = false;
        if (std::none_of(all_.rows, all_.rows + all_.count, [](const Row& x) { return x.shown && !x.shown(); })) return;
        for (int i = 0; i < all_.count; ++i)
            if (!all_.rows[i].shown || all_.rows[i].shown()) shown_.push_back(all_.rows[i]);
        rows_ = shown_.data();
        count_ = static_cast<int>(shown_.size());
        none_shown_ = count_ == 0;
    }

    RowList all_;
    const Row* rows_;
    int count_;
    void (*on_open_)();
    std::vector<Row> shown_;   // the rows on this machine, when some are left out
    bool none_shown_ = false;  // the table has rows and this machine shows none of them: hidden()
};

// ---- the tabs that are their own models ----
TabModel& time_tab();     // pkp_options_time.cpp: the game clock, applied when the screen commits
TabModel& events_tab();   // pkp_options_time.cpp: one button per event; pressing one moves the clock and the Time tab's rows at once
TabModel& mods_tab();     // pkp_options_mods.cpp: the Modtopia mods, one at a time: switch, state and settings
TabModel& online_tab();   // pkp_options_online.cpp: the launcher's online sharing switch (a [pkp] key the runtime does not read)
TabModel& items_tab();    // pkp_options_items.cpp: a stack of the bag and its new count, written to the bag when the screen commits
TabModel& saves_tab();    // pkp_options_saves.cpp: on the game's Game tab, a new game or an archived save back (the game closes to do it)

}  // namespace nxrt::games::pkp::options_detail
