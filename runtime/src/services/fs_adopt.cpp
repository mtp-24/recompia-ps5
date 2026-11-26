// SPDX-License-Identifier: GPL-3.0-or-later
// The saves from before per-user save folders. On a console with several users (the PS5) save_dir() is a folder per user in save_base_dir()
// (services.h). What a build without them kept in save_base_dir() itself -- every entry there that is not a user's folder (user_save_folder),
// such a folder's archive (<name>-archive) or the claim below -- and the save archive beside it (archive_root_of(save_base_dir())) go to
// one user: the first who starts without a game of their own (own_game: an account save with a committed file; whatever else their folder
// holds, and the empty account save the game makes at every start, clashes and is put aside).
// Which entries those are follows from that layout alone, not from the names the game or the runtime use there.
//
// The move is claimed and resumable. Before its first step the claim (kClaim in save_base_dir()) is written, flushed and made durable
// with its folder: the user's id and, once the folder could be read, every entry it moves. From then on only that user takes them; another
// user who starts gets a folder of their own and never touches the claimed ones. Each start of the claiming user finishes the claim in
// register_fs, before the game can open a save: an entry gone from its old place and present in the new one is done, any other is moved.
// An entry of the same name already in the user's folder is newer (the game ran there after a start that could not finish): it is put
// aside first, never deleted -- the user's files into a new archive of their save archive, an archived save as an archive of its own, both
// where Restore a save lists a save -- and the claim records that until the move is done and the player is told. The claim is removed
// when every entry is done. A start that cannot finish posts a notice and keeps the claim: the game runs on what moved so far, and what it
// saves meanwhile is put aside when the rest arrives. Stopping the title instead would lock the user out for as long as the cause stays
// (a commit that cannot be finished), with nothing gained: nothing is lost either way.
//
// A save's interrupted commit is finished where it is before its folder moves (fs_journal.cpp), and while it cannot be nothing moves: what
// moves is a whole save, never a half-applied one. The user's own account saves are settled the same way before the claim asks whether
// they hold a game. Every other transaction file in what moves is a killed run's undecided work (one title runs
// at a time on a console; Volume::recover's pid test may call a reused pid alive): it is removed, not moved (in the user's folder it would
// hold the save archive as busy).
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <windows.h>

#include "fs_internal.h"
#include "fs_volume.h"
#include "nxrt/log.h"
#include "nxrt/notices.h"
#include "nxrt/services.h"

namespace stdfs = std::filesystem;

namespace nxrt::services::fs {

namespace {

constexpr const char* kTag = "fs";
constexpr const char* kNotice = "saves from before";
// In save_base_dir(): "user <id>"; "listed" once the entries below are every one there was; "save <name>" and "archive <name>" lines
// (save_base_dir()'s and its archive's); "aside <name>" for the archive the user's newer entries go into (one, over every start) and
// "apart <name>" for each newer archived save set apart under a name of its own.
constexpr const char* kClaim = "adopting";
constexpr const char* kClaimTmp = "adopting.tmp";   // written whole and flushed, then renamed to kClaim

void fail(const std::string& what) {
    NXLOG_E(kTag, "saves from before: %s", what.c_str());
    notices::post(kNotice, "Saves: " + what, 15.0);
}

struct Claim {
    enum State { kNone, kOk, kBad, kUnopened } state = kNone;
    uint32_t user = 0;
    bool listed = false;
    std::vector<std::string> saves, archives;   // entries of save_base_dir() and of its archive beside it
    std::vector<std::string> asides;            // the archive in the user's save archive that holds their newer entries (the last one)
    std::vector<std::string> aparts;            // the user's newer archived saves, renamed
};

// A name a claim may hold: one in a folder, as the previous build also wrote them (no path, no line break), so its claims still read.
// New claims hold plain_name()s only.
bool claim_name(const std::string& n) { return !n.empty() && n != "." && n != ".." && n.find_first_of("/\\\r\n") == std::string::npos; }

Claim read_claim(const stdfs::path& p) {
    Claim c;
    if (!present(p)) return c;
    std::ifstream in;
    if (!with_retries([&] {
            in.open(p, std::ios::binary);
            return in.is_open();
        })) {
        c.state = Claim::kUnopened;
        return c;
    }
    c.state = Claim::kBad;
    std::string line;
    bool user = false;
    while (in && std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t sp = line.find(' ');
        const std::string key = line.substr(0, sp), arg = sp == std::string::npos ? std::string() : line.substr(sp + 1);
        if (key == "user" && !arg.empty() && arg.find_first_not_of("0123456789") == std::string::npos && arg.size() <= 10 &&
            std::strtoull(arg.c_str(), nullptr, 10) <= UINT32_MAX) {
            c.user = static_cast<uint32_t>(std::strtoull(arg.c_str(), nullptr, 10));
            user = true;
        } else if (key == "listed" && arg.empty()) {
            c.listed = true;
        } else if ((key == "save" || key == "archive" || key == "aside" || key == "apart") && claim_name(arg)) {
            (key == "save" ? c.saves : key == "archive" ? c.archives : key == "aside" ? c.asides : c.aparts).push_back(arg);
            if (key == "save" || key == "archive") c.listed = true;   // a claim written before the "listed" line was always written listed
        } else if (!line.empty()) {
            return c;
        }
    }
    if (user && in.eof()) c.state = Claim::kOk;
    return c;
}

// Written whole, flushed and renamed over the claim, so a power loss leaves the old claim or the new one, never a part; then the folder is
// flushed, so the rename itself is on the disk before anything moves (the POSIX shim's MoveFileExW does not write through). Empty when
// it is, else why not.
std::string write_claim(const stdfs::path& base, const Claim& c) {
    std::string body = "user " + std::to_string(c.user) + "\n";
    if (c.listed) body += "listed\n";
    for (const std::string& n : c.saves) body += "save " + n + "\n";
    for (const std::string& n : c.archives) body += "archive " + n + "\n";
    for (const std::string& n : c.asides) body += "aside " + n + "\n";
    for (const std::string& n : c.aparts) body += "apart " + n + "\n";
    const stdfs::path tmp = base / kClaimTmp, to = base / kClaim;
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "error " + std::to_string(GetLastError());
    DWORD put = 0;
    const bool written = WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &put, nullptr) && put == body.size();
    DWORD e = written ? 0 : GetLastError();
    // A flush that failed may have lost the data: the claim is not written. One the file system does not do (Wine maps an fsync EINVAL
    // to one of these) is no failure.
    if (written && !FlushFileBuffers(h)) {
        const DWORD fe = GetLastError();
        if (fe != ERROR_INVALID_FUNCTION && fe != ERROR_NOT_SUPPORTED && fe != ERROR_INVALID_PARAMETER) e = fe ? fe : ERROR_GEN_FAILURE;
    }
    CloseHandle(h);
    if (written && !e && !MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) e = GetLastError();
    if (!written || e) {
        std::error_code ec;
        stdfs::remove(tmp, ec);
        return "error " + std::to_string(e ? e : ERROR_DISK_FULL);
    }
    if (!flush_dir(base)) return "flushing " + to_u8(base) + " failed";
    return {};
}

// The entries of the layout before per-user folders in `base`: everything but a user's folder, its archive and the claim. False when the
// folder could not be read whole (a missing one has none).
bool old_entries(const stdfs::path& base, std::vector<std::string>* out) {
    out->clear();
    std::error_code ec;
    for (stdfs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = to_u8(it->path().filename());
        const size_t suffix = std::char_traits<char>::length(kArchiveSuffix);
        const bool archive = n.size() > suffix && n.compare(n.size() - suffix, suffix, kArchiveSuffix) == 0 &&
                             user_save_folder(n.substr(0, n.size() - suffix));
        if (user_save_folder(n) || archive || n == kClaim || n == kClaimTmp) continue;
        if (!plain_name(n)) {
            NXLOG_W(kTag, "saves from before: '%s' in %s cannot be named in the claim: it stays", n.c_str(), to_u8(base).c_str());
            continue;
        }
        out->push_back(n);
    }
    std::sort(out->begin(), out->end());
    return !ec || ec == std::errc::no_such_file_or_directory;
}

// A commit marker (fs_journal.cpp apply_marker): a file whose first line is its work folder ("W "). One that cannot be read, or is shorter
// than that, counts as one (recover removes an empty marker).
bool commit_marker(const stdfs::path& p) {
    std::error_code ec;
    if (stdfs::is_directory(p, ec)) return false;
    std::ifstream in(p, std::ios::binary);
    char w[2] = {};
    if (!in.read(w, 2)) return true;
    return w[0] == 'W' && w[1] == ' ';
}

// Finishes or removes the transaction files in and under `tops` (see the top of the file). Empty when none is left, else why not.
std::string settle(const std::vector<stdfs::path>& tops) {
    std::vector<stdfs::path> found;
    auto take = [&](const stdfs::path& p) {
        const std::string n = to_u8(p.filename());
        if (!transaction_file(n)) return false;
        if (commit_marker_name(n) && !commit_marker(p)) return false;
        found.push_back(p);
        return true;
    };
    for (const stdfs::path& top : tops) {
        if (take(top)) continue;
        std::error_code ec;
        if (!stdfs::is_directory(top, ec)) continue;
        for (stdfs::recursive_directory_iterator it(top, ec), end; !ec && it != end; it.increment(ec))
            if (take(it->path())) it.disable_recursion_pending();   // a work folder holds a save's files, not transactions
        if (ec) return "the folder " + to_u8(top) + " could not be read (" + ec.message() + ")";
    }
    std::set<std::string> roots;   // <root>.<kind>: the save's folder is the name up to its first dot, beside it
    for (const stdfs::path& f : found) {
        const std::string n = to_u8(f.filename());
        roots.insert(to_u8(f.parent_path() / stdfs::u8path(n.substr(0, n.find('.')))));
    }
    for (const std::string& r : roots) Volume::recover(r);
    for (const stdfs::path& f : found) {
        const std::string n = to_u8(f.filename());
        if (present(f) && commit_marker_name(n))
            return "a commit of " + to_u8(f.parent_path() / stdfs::u8path(n.substr(0, n.find('.')))) + " could not be finished";
    }
    for (const stdfs::path& f : found) {
        if (!present(f)) continue;
        std::error_code ec;
        stdfs::remove_all(f, ec);
        if (ec) return "a killed run's leftover " + to_u8(f) + " could not be removed (" + ec.message() + ")";
        NXLOG_I(kTag, "saves from before: a killed run's leftover %s removed", to_u8(f).c_str());
    }
    return {};
}

// The entries of the layout before per-user folders, in `base` and in its archive beside it, after the killed runs' transactions there
// were settled where that can be done (finish() settles again and reports what could not be), so the claim does not name them. False
// when a folder could not be read whole.
bool list_old(const stdfs::path& base, std::vector<std::string>* saves, std::vector<std::string>* archives) {
    if (!old_entries(base, saves)) return false;
    if (!saves->empty()) {
        std::vector<stdfs::path> tops;
        for (const std::string& n : *saves) tops.push_back(base / stdfs::u8path(n));
        settle(tops);
        if (!old_entries(base, saves)) return false;
    }
    archives->clear();
    std::error_code ec;
    for (stdfs::directory_iterator it(archive_root_of(to_u8(base)), ec), end; !ec && it != end; it.increment(ec))
        if (const std::string n = to_u8(it->path().filename()); plain_name(n)) archives->push_back(n);
    std::sort(archives->begin(), archives->end());
    return !ec || ec == std::errc::no_such_file_or_directory;
}

// The user has a game of their own: an account save with a committed file in it. The game makes the account save, empty, at every start
// (am EnsureSaveData, fsp-srv's create on open), so that alone is no game. A folder that cannot be read counts as a game (only one that is
// not there has none): nothing of it moves, and nothing is claimed over it.
bool own_game(const stdfs::path& account) {
    std::error_code le;
    const std::vector<std::string> ids = user_saves(account, &le);
    if (le) {
        NXLOG_W(kTag, "saves from before: %s could not be read (%s): it counts as a game of its own", to_u8(account).c_str(), le.message().c_str());
        return true;
    }
    for (const std::string& id : ids) {
        std::error_code ec;
        stdfs::recursive_directory_iterator it(account / stdfs::u8path(id), ec);
        if (gone(ec)) continue;   // it went since it was listed
        for (const stdfs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (it->is_regular_file(e2) || (e2 && !gone(e2))) return true;
        }
        if (ec) return true;   // a listing cut short is not whole
    }
    return false;
}

// A new claim for `user` when the old layout has entries, or its folder cannot be read (the claim then names the user alone, and
// finish() lists the entries), and the user has no game of their own. Their account saves' interrupted commits are finished first, so a
// decided save counts: one that cannot be finished may be a game, and nothing is claimed this start. False when nothing is claimed.
bool claim(const stdfs::path& base, uint32_t user, Claim* c) {
    const stdfs::path account = stdfs::u8path(account_saves_dir());
    if (const std::string why = settle({account}); !why.empty()) {
        NXLOG_W(kTag, "saves from before: nothing is claimed this start: %s", why.c_str());
        return false;
    }
    if (own_game(account)) return false;
    c->user = user;
    c->listed = list_old(base, &c->saves, &c->archives);
    if (c->listed && c->saves.empty() && c->archives.empty()) return false;
    c->state = Claim::kOk;
    if (const std::string why = write_claim(base, *c); !why.empty()) {
        fail("your saves from before could not be claimed for you (" + why + " in " + to_u8(base) +
             "; the console's storage may be full). They wait for you until you save a game of your own: free some space and start the "
             "game again before you save.");
        return false;
    }
    NXLOG_I(kTag, "saves from before: claimed for console user %u (%s)", user,
            c->listed ? (std::to_string(c->saves.size()) + " entries, " + std::to_string(c->archives.size()) + " archived saves").c_str()
                      : "the entries are listed when the folder can be read");
    return true;
}

// Carries out `c` (see the top of the file).
void finish(const stdfs::path& base, const stdfs::path& mine, Claim c) {
    const stdfs::path shared_archive = archive_root_of(to_u8(base)), my_archive = archive_root_of(to_u8(mine));
    auto stop = [](const std::string& why) {
        fail("your saves from before could not all be moved to your own folder yet (" + why +
             "). They stay yours: the next start tries again, and what you save meanwhile is kept in the save archive.");
    };
    if (!c.listed) {
        if (!list_old(base, &c.saves, &c.archives)) return stop("the save folder " + to_u8(base) + " could not be read");
        c.listed = true;
        if (const std::string why = write_claim(base, c); !why.empty()) return stop("the claim could not be written: " + why);
    }
    struct Entry {
        stdfs::path from, to;
        std::string name;
        bool save;
    };
    std::vector<Entry> entries;
    for (const std::string& n : c.saves) entries.push_back({base / stdfs::u8path(n), mine / stdfs::u8path(n), n, true});
    for (const std::string& n : c.archives) entries.push_back({shared_archive / stdfs::u8path(n), my_archive / stdfs::u8path(n), n, false});
    std::vector<stdfs::path> moving;
    for (const Entry& e : entries)
        if (e.save && present(e.from)) moving.push_back(e.from);
    if (const std::string why = settle(moving); !why.empty()) return stop(why);
    bool mine_settled = false;
    // A new archive name in the user's save archive, recorded in the claim (`into`) before anything goes there.
    auto new_aside = [&](std::vector<std::string>* into, std::string* why) -> std::string {
        const std::string name = new_archive_name({my_archive, shared_archive});
        if (name.empty()) {
            *why = "the save archive " + to_u8(my_archive) + " could not be read";
            return {};
        }
        into->push_back(name);
        if (const std::string w = write_claim(base, c); !w.empty()) NXLOG_W(kTag, "saves from before: the claim could not record %s (%s)", name.c_str(), w.c_str());
        return name;
    };
    size_t moved = 0, put = 0;
    std::set<stdfs::path> touched;   // the folders entries moved out of and into
    for (const Entry& e : entries) {
        if (!present(e.from)) {
            if (!present(e.to) && !transaction_file(e.name))   // a transaction file is gone once settled
                NXLOG_W(kTag, "saves from before: %s is neither in %s nor in %s", e.name.c_str(), to_u8(e.from.parent_path()).c_str(),
                        to_u8(e.to.parent_path()).c_str());
            continue;
        }
        if (e.save && present(e.to) && !mine_settled) {   // its interrupted commit is finished first, as the shared ones' were
            if (const std::string why = settle({mine}); !why.empty()) return stop(why);
            mine_settled = true;
        }
        // The account folder the game made at a start with no game in it (own_game) holds nothing to keep: it gives way, and is no save
        // for Restore a save to list.
        if (e.save && present(e.to) && e.to.lexically_normal() == stdfs::u8path(account_saves_dir()).lexically_normal() && !own_game(e.to)) {
            std::error_code rec;
            stdfs::remove_all(e.to, rec);
            if (rec) return stop("your empty " + e.name + " could not be removed: " + rec.message());
            NXLOG_I(kTag, "saves from before: the account folder of %s held no game: removed", to_u8(mine).c_str());
            touched.insert(e.to.parent_path());
        }
        if (present(e.to)) {
            std::string why;
            stdfs::path to;
            if (e.save) {
                // the newer entries of every start go together, so the account save and its world's files stay one archive
                if (c.asides.empty() || present(my_archive / stdfs::u8path(c.asides.back()) / stdfs::u8path(e.name)))
                    if (new_aside(&c.asides, &why).empty()) return stop(why);
                to = my_archive / stdfs::u8path(c.asides.back()) / stdfs::u8path(e.name);
            } else {   // an archived save of the same name: an archive of its own
                const std::string name = new_aside(&c.aparts, &why);
                if (name.empty()) return stop(why);
                to = my_archive / stdfs::u8path(name);
            }
            if (why = move_path(e.to, to); !why.empty()) return stop("your newer " + e.name + " could not be put aside: " + why);
            touched.insert(e.to.parent_path());
            touched.insert(to.parent_path());
            NXLOG_W(kTag, "saves from before: the newer %s of %s is put aside as %s", e.name.c_str(), to_u8(mine).c_str(), to_u8(to).c_str());
            ++put;
        }
        if (const std::string why = move_path(e.from, e.to); !why.empty()) return stop(e.name + ": " + why);
        touched.insert(e.from.parent_path());
        touched.insert(e.to.parent_path());
        ++moved;
    }
    // Every move is on the disk before the claim goes: a power loss after it must not undo a move nothing would redo.
    for (const stdfs::path& d : touched)
        if (!flush_dir(d)) return stop("flushing " + to_u8(d) + " failed");
    std::error_code ec;
    stdfs::remove(base / kClaim, ec);
    if (ec) NXLOG_E(kTag, "saves from before: every entry is moved, but the claim could not be removed (%s): the next start removes it", ec.message().c_str());
    stdfs::remove(shared_archive, ec);   // when it is empty now; one that is not stays
    NXLOG_I(kTag, "saves from before: they are console user %u's now, in %s (%zu moved this start, %zu newer put aside)", c.user,
            to_u8(mine).c_str(), moved, put);
    if (!c.asides.empty() || !c.aparts.empty())
        notices::post(kNotice, "Saves: your saves from before are back. What you saved since is kept in the save archive (Settings > Game > Restore a save).", 15.0);
}

}  // namespace

void adopt_shared_saves() {
    const ConsoleUser& me = console_user();
    if (!me.known) return;   // no console users, or the started one could not be read: that run's folder takes nobody's saves
    const stdfs::path base = stdfs::u8path(save_base_dir()), mine = stdfs::u8path(save_dir());
    std::error_code tec;
    stdfs::remove(base / kClaimTmp, tec);   // a claim written by a run that stopped before its rename: never the claim itself
    Claim c = read_claim(base / kClaim);
    if (c.state == Claim::kUnopened) {
        fail("the claim on the saves from before (" + to_u8(base / kClaim) + ") could not be opened: nothing was moved; the next start tries again.");
        return;
    }
    if (c.state == Claim::kBad) {
        fail("the claim on the saves from before (" + to_u8(base / kClaim) + ") cannot be read: they stay where they are, for a move by hand.");
        return;
    }
    if (c.state == Claim::kNone) {
        if (!claim(base, me.id, &c)) return;
    } else if (c.user != me.id) {
        NXLOG_I(kTag, "saves from before: claimed by console user %u; user %u keeps a folder of their own", c.user, me.id);
        return;
    }
    finish(base, mine, c);
}

}  // namespace nxrt::services::fs
