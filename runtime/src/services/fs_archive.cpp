// SPDX-License-Identifier: GPL-3.0-or-later
// The save archive (nxrt/services_api.h fsapi::request_save_archive): a new game or an earlier save without deleting anything. The title's
// account folder (fs::account_saves_dir: a folder per user with its .meta beside it, and whatever the game layer keeps there) moves whole,
// with one rename, to <save_dir>-archive/<YYYYMMDD-HHMMSS>/account, and an archived one moves back the same way. The files and folders
// beside it that the game names as the world's (game::Info::save_world_files) go with it, each with one rename, to the same place in the
// archive folder: the world's files first and the account folder last, as one set (a failed move puts back the ones made). Moving needs the
// saves closed: the running game holds its save open (fs_volume.h: a commit writes into the save's folder by path), so a request is a file in
// the archive folder that the next start carries out in register_fs, before the game can open a save. A save that was being committed when
// the process ended is finished first (fs::Volume::recover); a save another running process holds, or a commit that could not be finished,
// leaves everything where it is. Each request is tried once and then removed: one that fails is reported in a notice, and the player asks
// again (an archived save stays in the list until it is back).
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include "fs_internal.h"
#include "fs_volume.h"
#include "nxrt/game.h"
#include "nxrt/log.h"
#include "nxrt/notices.h"
#include "nxrt/services.h"
#include "nxrt/services_api.h"

namespace stdfs = std::filesystem;

namespace nxrt::services {

namespace {

using fs::to_u8;

constexpr const char* kTag = "fs";
constexpr const char* kNotice = "save archive";
constexpr const char* kRequestFile = "request";   // in the archive folder: "new" or "restore <name>"
constexpr const char* kNewGame = "new";
constexpr const char* kRestore = "restore ";
constexpr const char* kAccount = "account";       // the account folder's name inside an archive

using fs::archive_root_of;
using fs::is_archive_name;
using fs::move_path;
using fs::plain_name;
using fs::present;
using fs::transaction_file;
using fs::user_saves;

stdfs::path archive_root() { return archive_root_of(save_dir()); }
stdfs::path account_dir() { return stdfs::u8path(fs::account_saves_dir()); }

// The process a work folder or journal belongs to (<id>.work.<pid>.<n>), 0 for a commit marker
unsigned long owner_pid(const std::string& n) {
    for (const char* kind : {".work.", ".journal."}) {
        const size_t at = n.find(kind);
        if (at != std::string::npos) return std::strtoul(n.c_str() + at + std::strlen(kind), nullptr, 10);
    }
    return 0;
}


void fail(const std::string& what) {
    NXLOG_E(kTag, "save archive: %s", what.c_str());
    notices::post(kNotice, "Saves: " + what, 12.0);
}

// A name game::Info::save_world_files may hold: a plain name in save_dir, but not the account folder in any case (the set moves the
// account folder itself, last).
bool world_file_name(const std::string& n) {
    std::string low = n;
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return plain_name(n) && low != to_u8(account_dir().filename());
}

// One move of a save's set.
struct Move {
    stdfs::path from, to;
};

// The world's files (game::Info::save_world_files) that are in `from`, each to the same name in `to`. A name whose state cannot be read is
// taken as there, so its move reports it rather than leaving it behind unseen.
std::vector<Move> world_files(const stdfs::path& from, const stdfs::path& to) {
    std::vector<Move> out;
    for (const char* const* names = game::info().save_world_files; names && *names; ++names) {
        if (!world_file_name(*names)) {
            NXLOG_E(kTag, "save archive: '%s' in the game's save_world_files is not a plain file name: skipped", *names);
            continue;
        }
        if (present(from / stdfs::u8path(*names))) out.push_back({from / stdfs::u8path(*names), to / stdfs::u8path(*names)});
    }
    return out;
}

// A save's set (the world's files, then the account folder last) moved as one: nothing moves when a destination is taken, and when one
// move fails the ones made are moved back, newest first (a destination whose state cannot be read counts as taken). Empty when every one
// moved, else why not, ending with "all of it was put back" or naming what could not be moved back (it stays where it went).
std::string move_set(const std::vector<Move>& set) {
    for (const Move& m : set) {
        if (present(m.to)) return to_u8(m.to) + " is already there; none of it was moved";
    }
    for (size_t i = 0; i < set.size(); ++i) {
        std::string why = move_path(set[i].from, set[i].to);
        if (why.empty()) continue;
        why = to_u8(set[i].from.filename()) + ": " + why;
        bool stranded = false;
        for (size_t j = i; j-- > 0;)
            if (const std::string back = move_path(set[j].to, set[j].from); !back.empty()) {
                why += "; " + to_u8(set[j].from.filename()) + " could not be moved back and is in " + to_u8(set[j].to.parent_path());
                stranded = true;
            }
        return why + (stranded ? "" : "; all of it was put back");
    }
    return {};
}

// The transaction files of the account folder after recovery: what the last runs left. recover() finishes a decided commit and discards the
// work of dead processes (not while a marker it could not apply stays); this process has opened no save yet, so its own pid's are stale
// too (a pid the last run had) and go as well, except under a save whose marker stays (the marker may name them).
std::vector<std::string> left_transactions(const stdfs::path& dir) {
    std::vector<std::string> ids = user_saves(dir), left;
    std::error_code ec;
    for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {   // also a transaction whose save folder is gone
        const std::string n = to_u8(it->path().filename());
        if (transaction_file(n)) ids.push_back(n.substr(0, n.find('.')));
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (const std::string& id : ids) fs::Volume::recover(to_u8(dir / stdfs::u8path(id)));
    const unsigned long self = GetCurrentProcessId();
    for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = to_u8(it->path().filename());
        if (!transaction_file(n)) continue;
        std::error_code e3;
        const bool marked = present(dir / stdfs::u8path(n.substr(0, n.find('.')) + fs::kCommitSuffix));   // unknown counts as marked
        if (owner_pid(n) == self && !marked) stdfs::remove_all(it->path(), e3);
        if (owner_pid(n) != self || marked || e3) left.push_back(n);
    }
    return left;
}

// The current save into a new archive: the world's files and, last, the account folder, all or nothing (move_set). True when they moved,
// or when there is nothing to keep. A new game (`stray_too` false) leaves an account folder without a user's save where it is (the game
// layer's own files of no save) and archives only the world's files beside it, so none of them is applied to the new game; a restore needs
// every place free, so it archives the account folder as it is too. An archive without a user's save is one the Restore row neither lists
// nor counts: like every archive, it is kept for recovery by hand.
bool archive_current(bool stray_too) {
    const stdfs::path dir = account_dir();
    const stdfs::path saves = stdfs::u8path(save_dir());
    std::error_code ec;
    bool account = stdfs::exists(dir, ec);
    if (account) {
        if (const std::vector<std::string> left = left_transactions(dir); !left.empty()) {
            fail("a save is in use by another running game, or its last commit could not be finished (" + left.front() + "): nothing was moved.");
            return false;
        }
        const size_t users = user_saves(dir).size();
        if (users > 1) {   // checked when asked too (request_save_archive); the folder may have gained a user since
            fail("the save folder holds the saves of more than one user (profiles sharing it): nothing was moved.");
            return false;
        }
        account = stray_too || users != 0;
    }
    const std::string name = fs::new_archive_name({archive_root()});
    if (name.empty()) {
        fail("the save archive " + to_u8(archive_root()) + " could not be read: nothing was moved.");
        return false;
    }
    const stdfs::path to = archive_root() / stdfs::u8path(name);
    std::vector<Move> set = world_files(saves, to);
    if (account) set.push_back({dir, to / kAccount});
    if (set.empty()) return true;
    if (const std::string why = move_set(set); !why.empty()) {
        fail("the current save could not be moved to the save archive (" + why + ").");
        stdfs::remove(to, ec);   // the folder the set was moving into, when it is empty again
        return false;
    }
    NXLOG_I(kTag, "save archive: the %s of %s are archived as %s", account ? "saves" : "world's files", to_u8(saves).c_str(), name.c_str());
    return true;
}

}  // namespace

namespace fs {

// The folder beside [fs] save_dir with "-archive" added to its name: "save" -> "save-archive", never a folder inside the saves. A save_dir
// that is a drive's or the file system's root has nothing beside it: the archive is "save-archive" in it.
stdfs::path archive_root_of(const std::string& saves) {
    stdfs::path p = stdfs::u8path(saves).lexically_normal();
    if (p.filename().empty() && p.has_parent_path() && p.parent_path() != p) p = p.parent_path();   // "save/" -> "save"
    if (p.filename().empty() || p == p.root_path()) return p / (std::string("save") + kArchiveSuffix);
    return p.parent_path() / stdfs::u8path(to_u8(p.filename()) + kArchiveSuffix);
}

bool is_archive_name(const std::string& n) {
    if (n.size() < 15 || n.size() == 16 || n[8] != '-' || (n.size() > 16 && n[15] != '-')) return false;
    for (size_t i = 0; i < n.size(); ++i)
        if (i != 8 && i != 15 && (n[i] < '0' || n[i] > '9')) return false;
    return true;
}

std::string new_archive_name(const std::vector<stdfs::path>& roots) {
    constexpr int kMaxNameTries = 1000;   // a folder whose state cannot be read counts every name as held
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);   // the POSIX shim's follows the console's zone on the PS5
    char b[32];
    std::strftime(b, sizeof b, "%Y%m%d-%H%M%S", &tm);
    std::string name = b;
    auto taken = [&] {
        for (const stdfs::path& r : roots)
            if (present(r / stdfs::u8path(name))) return true;
        return false;
    };
    for (int n = 2; taken(); ++n) {
        if (n > kMaxNameTries) {
            NXLOG_E(kTag, "no free archive name for %s after %d tries", b, kMaxNameTries);
            return {};
        }
        name = std::string(b) + "-" + std::to_string(n);
    }
    return name;
}

std::string move_path(const stdfs::path& from, const stdfs::path& to) {
    std::error_code ec;
    const bool made = !stdfs::exists(to.parent_path(), ec);
    stdfs::create_directories(to.parent_path(), ec);
    if (with_retries([&] {
            ec.clear();
            stdfs::rename(from, to, ec);
            return !ec;
        }))
        return {};
    const std::string why = ec == std::errc::cross_device_link ? "it is on another drive" : ec.message();
    NXLOG_E(kTag, "moving %s to %s failed: %s", to_u8(from).c_str(), to_u8(to).c_str(), why.c_str());
    std::error_code e2;
    if (made) stdfs::remove(to.parent_path(), e2);
    return why;
}

std::vector<std::string> user_saves(const stdfs::path& dir, std::error_code* err) {
    std::vector<std::string> out;
    std::error_code ec;
    stdfs::directory_iterator it(dir, ec);
    if (gone(ec)) return out;   // no folder, no saves
    for (const stdfs::directory_iterator end; !ec && it != end; it.increment(ec)) {
        const std::string n = to_u8(it->path().filename());
        if (n.find('.') != std::string::npos) continue;
        std::error_code e2;
        if (it->is_directory(e2)) out.push_back(n);
        else if (e2 && !gone(e2) && err && !*err) *err = e2;   // gone: it went while it was listed
    }
    if (ec && err && !*err) *err = ec;   // a listing cut short is not whole
    return out;
}

bool transaction_file(const std::string& n) {
    const size_t dot = n.find('.');
    if (dot == 0 || dot == std::string::npos) return false;
    if (commit_marker_name(n) && n.size() == dot + std::char_traits<char>::length(kCommitSuffix)) return true;
    const std::string tail = n.substr(dot + 1);
    for (const char* kind : {"work.", "journal."}) {   // then <pid>.<n>: digits, one dot, digits
        const size_t k = std::strlen(kind);
        if (tail.compare(0, k, kind) != 0) continue;
        const std::string ids = tail.substr(k);
        const size_t d = ids.find('.');
        auto digits = [](const std::string& x) { return !x.empty() && x.find_first_not_of("0123456789") == std::string::npos; };
        return d != std::string::npos && digits(ids.substr(0, d)) && digits(ids.substr(d + 1));
    }
    return false;
}

void apply_save_archive_request() {
    const stdfs::path req = archive_root() / kRequestFile;
    std::error_code ec;
    if (!stdfs::exists(req, ec)) return;
    std::string line;
    {
        std::ifstream f(req);
        std::getline(f, line);
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();
    stdfs::remove(req, ec);   // tried once, whatever comes of it: a request that stayed would be carried out at every start
    if (ec || stdfs::exists(req)) {
        fail("the request in " + to_u8(archive_root()) + " could not be removed, so it was not carried out: remove it by hand.");
        return;
    }
    const size_t restore_len = std::char_traits<char>::length(kRestore);
    if (line == kNewGame) {
        if (archive_current(false)) NXLOG_I(kTag, "save archive: a new game starts");
    } else if (line.rfind(kRestore, 0) == 0 && is_archive_name(line.substr(restore_len))) {
        const std::string name = line.substr(restore_len);
        const stdfs::path from = archive_root() / stdfs::u8path(name);
        if (user_saves(from / kAccount).empty()) {
            fail("the archived save " + name + " holds no save: nothing was moved.");
        } else if (archive_current(true)) {
            // archive_current moved every one of the set out of save_dir, so their places are free.
            std::vector<Move> set = world_files(from, stdfs::u8path(save_dir()));
            set.push_back({from / kAccount, account_dir()});
            if (const std::string why = move_set(set); why.empty()) {
                stdfs::remove(from, ec);   // empty now; a folder that is not empty stays
                NXLOG_I(kTag, "save archive: the save archived as %s is back", name.c_str());
            } else {
                fail("the archived save " + name + " could not be moved back (" + why +
                     "); it stays in the archive, and the save you played is archived too.");
            }
        }
    } else {
        fail("the request '" + line + "' is not one: nothing was moved.");
    }
}

}  // namespace fs

namespace fsapi {

std::vector<std::string> save_archives() {
    std::vector<std::string> out;
    std::error_code ec;
    for (stdfs::directory_iterator it(archive_root(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = to_u8(it->path().filename());
        if (is_archive_name(n) && !user_saves(it->path() / kAccount).empty()) out.push_back(n);
    }
    // the names sort by the time they were made (by the clock then); a -N suffix sorts after its second
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return a > b; });
    return out;
}

bool save_busy() {
    std::error_code ec;
    for (stdfs::directory_iterator it(account_dir(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = to_u8(it->path().filename());
        if (!transaction_file(n)) continue;
        if (n.find(".work.") == std::string::npos) return true;   // a commit is being decided or applied
        std::error_code e2;                                         // the open save's changes since its last commit
        if (stdfs::directory_iterator(it->path(), e2) != stdfs::directory_iterator()) return true;
    }
    return false;
}

SaveArchiveRefusal request_save_archive(const std::string& restore) {
    if (save_busy()) return SaveArchiveRefusal::Busy;
    if (user_saves(account_dir()).size() > 1) return SaveArchiveRefusal::Shared;   // the account folder moves whole: one user's choice only
    const std::vector<std::string> list = save_archives();
    if (restore.empty() && static_cast<int>(list.size()) >= kMaxSaveArchives) return SaveArchiveRefusal::Full;
    if (!restore.empty() && std::find(list.begin(), list.end(), restore) == list.end()) return SaveArchiveRefusal::Gone;
    std::error_code ec;
    stdfs::create_directories(archive_root(), ec);
    {
        std::ofstream f(archive_root() / kRequestFile, std::ios::trunc);
        f << (restore.empty() ? std::string(kNewGame) : std::string(kRestore) + restore) << "\n";
        if (!f.flush()) {
            NXLOG_E(kTag, "save archive: the request could not be written to %s", to_u8(archive_root()).c_str());
            return SaveArchiveRefusal::Io;
        }
    }
    NXLOG_I(kTag, "save archive: %s at the next start", restore.empty() ? "a new game" : ("the save archived as " + restore + " back").c_str());
    return SaveArchiveRefusal::None;
}

}  // namespace fsapi

}  // namespace nxrt::services
