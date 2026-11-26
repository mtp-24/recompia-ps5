// SPDX-License-Identifier: GPL-3.0-or-later
// The save journal's markers (fs_journal.h): applying a decided commit and recovering a save's folder from what a run left. fs_commit.cpp
// decides commits; this file finishes them.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "fs_journal.h"
#include "fs_internal.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "nxrt/log.h"

namespace stdfs = std::filesystem;

namespace nxrt::services::fs {

constexpr const char* kDeletedTag = ".deleted.";   // <root>.deleted.<pid>.<n> (aside_of); recover() removes it

stdfs::path aside_of(const stdfs::path& root) {
    static std::atomic<uint32_t> seq{1};
    stdfs::path aside;
    for (int tries = 0; tries < 1000 && (aside.empty() || present(aside)); ++tries)
        aside = root.string() + kDeletedTag + std::to_string(GetCurrentProcessId()) + "." + std::to_string(seq.fetch_add(1));
    return aside;
}

namespace {

bool pid_alive(DWORD pid) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return alive;
}

// Removes `p` for a step of a commit under `root`, with the commit's retries. What stays is moved out of the committed folder instead,
// beside it as <root>.deleted.<pid>.<n> (no transaction name: nothing applies or keeps it, and the next open removes it). False, logged,
// when it is still in place.
bool remove_path(const stdfs::path& root, const stdfs::path& p) {
    std::error_code ec;
    if (with_retries([&] {
            ec.clear();
            stdfs::remove_all(p, ec);
            return !ec;
        }))
        return true;
    const stdfs::path aside = aside_of(root);
    std::error_code re;
    if (with_retries([&] {
            re.clear();
            stdfs::rename(p, aside, re);
            return !re;
        })) {
        NXLOG_W("fs", "commit: %s could not be deleted (%s): moved out of the save as %s", to_u8(p).c_str(), ec.message().c_str(),
                to_u8(aside.filename()).c_str());
        return true;
    }
    NXLOG_E("fs", "commit: %s could not be deleted (%s) nor moved out of the save (%s)", to_u8(p).c_str(), ec.message().c_str(),
            re.message().c_str());
    return false;
}

// A path of `set` under `rel` (rel/...).
bool leads_to(const std::set<std::string>& set, const std::string& rel) {
    const auto under = set.lower_bound(rel + "/");
    return under != set.end() && under->compare(0, rel.size() + 1, rel + "/") == 0;
}

// Under `root`, removes `rel` as a D step must: all of it, except the files the marker's F steps place (`placed`), the folders its M steps
// make (`made`), and the folders that lead to either. A file kept there is the commit's new file when its F step already ran, or the old
// one its F step will replace. What cannot be removed (remove_path) is left where it is, an old file in the save, unless the commit needs
// its place (an old file where a new file or folder needs a folder, a folder at an F path, or a file at an M path): only then false, and
// the commit cannot be finished. A folder that cannot be listed is false too: what it holds may be in the way of the new files.
bool delete_step(const stdfs::path& root, const std::string& rel, const std::set<std::string>& placed, const std::set<std::string>& made) {
    const stdfs::path p = root / u8(rel);
    const bool leads = leads_to(placed, rel) || leads_to(made, rel);
    std::error_code se, ec;
    const stdfs::file_status st = stdfs::symlink_status(p, se);
    if ((leads || made.count(rel)) && stdfs::is_directory(st)) {
        std::vector<std::string> children;
        stdfs::directory_iterator it(p, ec);
        const bool went = gone(ec);   // it went meanwhile, with what it held
        if (!went)
            for (const stdfs::directory_iterator end; !ec && it != end; it.increment(ec)) children.push_back(rel + "/" + to_u8(it->path().filename()));
        if (ec && !went) {   // a listing cut short is not whole
            NXLOG_E("fs", "commit: %s could not be listed (%s)", to_u8(p).c_str(), ec.message().c_str());
            return false;
        }
        bool ok = true;
        for (const std::string& c : children) ok = delete_step(root, c, placed, made) && ok;
        return ok;
    }
    if (!leads && placed.count(rel) && stdfs::is_regular_file(st)) return true;
    if (remove_path(root, p)) return true;
    return !(leads || placed.count(rel) || made.count(rel));
}

// A held file (set_commit_hold) in the committed folder `rel` of `root`: 1 there is one, 0 there is none, -1 the folder could not be
// read whole (it may hold one).
int holds_held(const stdfs::path& root, const std::string& root_u8, const std::string& rel) {
    const Volume::HoldFn hold = commit_hold();
    if (!hold) return 0;
    std::error_code ec;
    stdfs::recursive_directory_iterator it(root / u8(rel), ec);
    if (ec) return gone(ec) ? 0 : -1;   // not there: it holds nothing
    for (const stdfs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        const bool file = it->is_regular_file(e2);
        if (e2 && !gone(e2)) return -1;   // gone: the entry went while it was listed
        if (!file) continue;
        std::string g = to_u8(it->path().lexically_relative(root));
        std::replace(g.begin(), g.end(), '\\', '/');
        if (hold(root_u8, g)) return 1;
    }
    return ec ? -1 : 0;   // a listing cut short is not whole
}

// The committed folders whose entries a marker's steps change: flushed before the marker goes.
std::set<stdfs::path> touched_by(const Marker& m) {
    std::set<stdfs::path> touched;
    for (const std::vector<std::string>* lines : {&m.deletes, &m.dirs, &m.files})
        for (const std::string& rel : *lines) touched.insert((m.root / u8(rel)).parent_path());
    return touched;
}

// Flushes those folders (flush_dir). False, logged, when one could not be: the marker stays for the next try.
bool flush_touched(const Marker& m) {
    bool flushed = true;
    for (const stdfs::path& d : touched_by(m)) flushed = flush_dir(d) && flushed;
    if (!flushed)
        NXLOG_E("fs", "commit: the changed folders of %s could not be flushed: the marker stays for the next try", to_u8(m.root).c_str());
    return flushed;
}

// Removes a marker that is spent (applied, or naming no work folder of its save), with the commit's retries. False, logged, when it is
// still there: it stays for the next try.
bool remove_marker(const stdfs::path& marker) {
    std::error_code ec;
    if (with_retries([&] {
            ec.clear();
            stdfs::remove(marker, ec);
            return !ec && !present(marker);
        }))
        return true;
    NXLOG_E("fs", "commit: the marker %s could not be removed (%s): it stays for the next try", to_u8(marker).c_str(), ec.message().c_str());
    return false;
}

}  // namespace

MarkerRead read_marker(const stdfs::path& marker, Marker* out) {
    *out = Marker{};
    std::ifstream in;
    // One that cannot be opened (a full descriptor table, a scan holding it) is tried again; the caller keeps it: it is the decided commit.
    if (!with_retries([&] {
            in.open(marker, std::ios::binary);
            return in.is_open();
        }))
        return MarkerRead::kUnopened;
    std::string self = to_u8(marker);
    self.resize(self.size() - std::char_traits<char>::length(kCommitSuffix));
    out->root = u8(self);
    std::string line, w;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.size() < 3) continue;
        const std::string arg = line.substr(2);
        if (line[0] == 'W') w = arg;
        else if (line[0] == 'D') out->deletes.push_back(arg);
        else if (line[0] == 'M') out->dirs.push_back(arg);
        else if (line[0] == 'F') out->files.push_back(arg);
    }
    if (in.bad()) return MarkerRead::kUnread;
    // Only the W line's name counts: <root>.work.<...> (this build's <pid>.<n>, the first release's <pid>). The folder is the one of
    // that name beside the marker, so a save folder moved whole with its marker still finishes its commit.
    const stdfs::path name = w.empty() ? stdfs::path() : u8(w).filename();
    const std::string prefix = to_u8(out->root.filename()) + ".work.";
    if (!name.empty() && to_u8(name).rfind(prefix, 0) == 0 && to_u8(name).size() > prefix.size()) out->work = out->root.parent_path() / name;
    return MarkerRead::kRead;
}

stdfs::path marker_work(const stdfs::path& marker) {
    Marker m;
    return read_marker(marker, &m) == MarkerRead::kRead ? m.work : stdfs::path();
}

// Applies a decided commit. Marker lines: "W <work folder>", "R <committed folder>", then "D rel" (delete), "M rel" (make folder),
// "F rel" (move file work -> committed): the D lines first, then the M lines, then the F lines (commit() writes them so). The folders
// are taken from where the marker is (read_marker); the R line is what the commit named then.
// Every step can be repeated in any state a run interrupted anywhere leaves, so running the marker again finishes it:
//   D  deletes the path whole except the marker's F files and M folders at it or under it (delete_step). A commit may delete a folder
//      and make it again with new files in it (D d, then F d/x): run again after F d/x moved, a D of the whole path would delete the new
//      file. What cannot be deleted is moved out of the save, or else left as an old file in it: a deletion never keeps the commit from
//      finishing unless an F or M step needs its place, which would end every later commit of the save in the same refusal.
//   M  makes the folder; one that is there is left as it is.
//   F  moves the file while the work folder still has it (once moved, the step is done), replacing what is at its path in the committed
//      folder, a folder too: only a file belongs at an F path, and a folder there is an old one whose D line went when the game made a
//      file of the same name (create_file erases the tombstone). A folder that holds a held file (set_commit_hold) stays whole, and the
//      step is passed over: the held file keeps its committed state and the new file goes with the work folder, as a held file's does.
//      A file in the way that the rename cannot replace is removed first (remove_path).
// The folders the steps changed are flushed before the marker is removed. A marker read whole that names no work folder of its save can
// never be applied and is removed; one whose work folder is not there is kept, unapplied, unless it was placed whole (then it was applied:
// it is removed, its steps not run again). Returns the number of steps, -1 when a step fails, the marker cannot be read whole, the flush
// fails or the marker cannot be removed (the marker stays, and a later run repeats it). *placing (when given) is set once every D and M
// step ran, before the first file moves: what a failure leaves is then the decided state, with the files not moved yet still in the work
// folder. `stop_after` (> 0) stops after that many steps (crash simulation).
int apply_marker(const stdfs::path& marker, int stop_after, bool* placing) {
    if (placing) *placing = false;
    Marker m;
    if (const MarkerRead r = read_marker(marker, &m); r != MarkerRead::kRead) {
        NXLOG_E("fs", "commit: the marker %s could not be %s: it stays for the next try", to_u8(marker).c_str(),
                r == MarkerRead::kUnopened ? "opened" : "read");
        return -1;
    }
    // Read whole and naming no work folder of this save: no run can ever apply it, and every commit of the save would be refused over it.
    if (m.work.empty()) {
        NXLOG_E("fs", "commit: the marker %s names no work folder of its save: removed", to_u8(marker).c_str());
        return remove_marker(marker) ? 0 : -1;
    }
    // A work folder is removed only once no marker names it, and only after that marker's change is on the disk (commit, recover,
    // Volume::Impl::remove_folder). A marker standing without its folder is then one whose removal a power loss undid after its commit
    // was applied (or an older build removed the folder first). When every folder and file it places is in the committed folder, it was
    // placed whole: its D steps ran and were flushed before its removal, and its folder went only after that. No step runs again (a D
    // step would delete what was put at its path since): its folders are flushed and it goes. Otherwise it is no commit to finish:
    // applied, every F step would count as moved and only its deletions be made. It stays, unapplied.
    if (!present(m.work)) {
        bool whole = true;
        std::error_code pe;
        for (const std::string& d : m.dirs) whole = whole && stdfs::is_directory(m.root / u8(d), pe);
        for (const std::string& f : m.files) whole = whole && stdfs::exists(m.root / u8(f), pe) && !pe;
        if (!whole) {
            NXLOG_E("fs", "commit: the work folder %s of the marker %s is not there: the marker stays, unapplied", to_u8(m.work).c_str(),
                    to_u8(marker).c_str());
            return -1;
        }
        NXLOG_W("fs", "commit: the work folder of the marker %s is not there, but what it places is: it was applied, and goes", to_u8(marker).c_str());
        return flush_touched(m) && remove_marker(marker) ? 0 : -1;
    }
    const stdfs::path& root = m.root;
    const stdfs::path& work = m.work;
    const std::string root_u8 = to_u8(root);   // as commit() names it to the hold
    const std::set<std::string> placed(m.files.begin(), m.files.end()), made(m.dirs.begin(), m.dirs.end());
    int n = 0;
    auto stop = [&] { return stop_after > 0 && n >= stop_after; };
    for (const std::string& arg : m.deletes) {
        if (!delete_step(root, arg, placed, made)) {
            NXLOG_E("fs", "commit: deleting %s failed where the commit's new files go", arg.c_str());
            return -1;
        }
        n++;
        if (stop()) return n;
    }
    for (const std::string& arg : m.dirs) {
        std::error_code ec;
        stdfs::create_directories(root / u8(arg), ec);
        if (ec) {
            NXLOG_E("fs", "commit: making the folder %s failed: %s", arg.c_str(), ec.message().c_str());
            return -1;
        }
        n++;
        if (stop()) return n;
    }
    if (placing) *placing = true;
    for (const std::string& arg : m.files) {
        const stdfs::path a = work / u8(arg), b = root / u8(arg);
        std::error_code ec;
        const bool there = stdfs::exists(a, ec);
        if (ec) {   // not known to be moved: the step is not done
            NXLOG_E("fs", "commit: %s could not be looked up in the work folder: %s", arg.c_str(), ec.message().c_str());
            return -1;
        }
        if (there) {
            stdfs::create_directories(b.parent_path(), ec);
            if (stdfs::is_directory(stdfs::symlink_status(b, ec))) {
                const int held = holds_held(root, root_u8, arg);
                if (held < 0) {
                    NXLOG_E("fs", "commit: the folder %s in the way of a new file could not be read", arg.c_str());
                    return -1;
                }
                if (held) {
                    NXLOG_W("fs", "commit: %s is a folder that holds a held file: the new file of that name is not committed", arg.c_str());
                    n++;
                    if (stop()) return n;
                    continue;
                }
                if (!remove_path(root, b)) return -1;
            }
            auto move = [&] {
                return with_retries([&] {
                    ec.clear();
                    stdfs::rename(a, b, ec);
                    return !ec;
                });
            };
            // A file in the way that a rename cannot replace (read-only on Windows, held without FILE_SHARE_DELETE) is removed first.
            if (!move() && !(present(b) && remove_path(root, b) && move())) {
                NXLOG_E("fs", "commit: moving %s failed: %s", arg.c_str(), ec.message().c_str());
                return -1;
            }
        }
        n++;
        if (stop()) return n;
    }
    // The moves and deletions are on the disk before the marker goes: removed first, a power loss could leave them undone and nothing
    // to redo them.
    return flush_touched(m) && remove_marker(marker) ? n : -1;
}

bool flush_dir(const stdfs::path& dir) {
    // Windows opens no folder without FILE_FLAG_BACKUP_SEMANTICS and honours MOVEFILE_WRITE_THROUGH instead: a folder that cannot be
    // opened is no failure. The POSIX shim opens a folder read-only and FlushFileBuffers fsyncs it: there only a folder that is not there
    // (ENOENT, or ENOTDIR: a parent is a file) is no failure (a full descriptor table, EMFILE, would otherwise skip every flush unseen).
    HANDLE h = CreateFileW(dir.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
#if defined(_WIN32)
        return true;
#else
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;   // ENOENT, ENOTDIR (os_posix.cpp)
        NXLOG_E("fs", "flushing the folder %s failed: it could not be opened (error %lu)", to_u8(dir).c_str(), static_cast<unsigned long>(e));
        return false;
#endif
    }
    const bool ok = FlushFileBuffers(h) || GetLastError() == ERROR_INVALID_FUNCTION || GetLastError() == ERROR_NOT_SUPPORTED ||
                    GetLastError() == ERROR_INVALID_PARAMETER;
    if (!ok) NXLOG_E("fs", "flushing the folder %s failed (error %lu)", to_u8(dir).c_str(), static_cast<unsigned long>(GetLastError()));
    CloseHandle(h);
    return ok;
}

Recovery recover_save(const std::string& root_s, bool* placing) {
    if (placing) *placing = false;
    const stdfs::path root = u8(root_s);
    RootLock lock(root_s);
    std::error_code ec;
    const stdfs::path marker(root.string() + kCommitSuffix);
    // A marker beside no save folder is a deleted save's (Volume::remove_save moves the folder away first): applied, it would bring part
    // of that save back. It is never applied: it is removed (the work folder it names goes with the dead runs' below), or, while it
    // cannot be (or the folder's state cannot be read), it stands and nothing may be built there.
    if (present(marker)) {
        std::error_code re;
        const bool rooted = stdfs::exists(root, re);
        if (!rooted && !re && remove_marker(marker)) {
            NXLOG_W("fs", "the decided commit of %s, a deleted save, is dropped", root_s.c_str());
        } else if (!rooted) {
            NXLOG_E("fs", "the decided commit of %s stands beside no save folder and cannot be removed: no save is made there", root_s.c_str());
            return Recovery::kOrphan;
        }
    }
    if (present(marker)) {
        const int n = apply_marker(marker, 0, placing);
        if (n >= 0) NXLOG_W("fs", "a commit of %s was interrupted after it was decided: finished now (%d changes)", root_s.c_str(), n);
    }
    // A marker that could not be applied stays, and so does every work folder: one of them is the marker's source (its W line), and
    // dropping it would let the next try apply the marker's deletions without its new files.
    if (present(marker)) {
        NXLOG_E("fs", "the decided commit of %s could not be finished: its work folders are kept for the next try", root_s.c_str());
        return Recovery::kStanding;
    }
    if (placing) *placing = false;
    // Work folders and journals of processes that no longer run, and of earlier runs that had this process's pid (a console reuses
    // pids; this run's numbers never overlap theirs, this_run_instance). No marker stands here (it would have returned above), so none
    // names them. A work folder goes only once no marker naming it can come back: the marker's removal is on the disk first
    // (remove_folder says why).
    const stdfs::path dir = root.parent_path();
    const bool settled = flush_dir(dir);
    const std::string stem = root.filename().string();
    for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        // What was moved out of any save of this folder (<save>.deleted.*, aside_of): nothing applies or keeps it, but a deleted save's
        // folder stays while that save's marker stands (remove_save could not remove it; one that cannot be read counts as standing).
        // Still held, it stays for a later recover.
        const size_t dot = name.find('.');
        if (dot != std::string::npos && dot > 0 && name.compare(dot, std::char_traits<char>::length(kDeletedTag), kDeletedTag) == 0) {
            if (!settled || present(dir / u8(name.substr(0, dot) + kCommitSuffix))) continue;   // settled: the move out is on the disk
            std::error_code e2;
            stdfs::remove_all(it->path(), e2);
            if (!e2) NXLOG_I("fs", "what was moved out of a save is removed now (%s)", name.c_str());
            continue;
        }
        if (name.compare(0, stem.size(), stem) != 0) continue;
        const std::string tail = name.substr(stem.size());
        const bool is_work = tail.rfind(".work.", 0) == 0, is_journal = tail.rfind(".journal.", 0) == 0;
        if (!is_work && !is_journal) continue;
        if (is_work && !settled) continue;
        // <pid>.<n>, or the first release's <pid> alone (no run of this build names that).
        char* after = nullptr;
        const DWORD pid = static_cast<DWORD>(std::strtoul(tail.c_str() + (is_work ? 6 : 9), &after, 10));
        if (!pid) continue;
        if (pid == GetCurrentProcessId()) {
            if (*after == '.' && this_run_instance(std::strtoull(after + 1, nullptr, 10))) continue;   // a live Volume's of this run
        } else if (pid_alive(pid)) {
            continue;
        }
        std::error_code e2;
        stdfs::remove_all(it->path(), e2);
        NXLOG_I("fs", "uncommitted %s of %s %lu discarded (%s)", is_work ? "work folder" : "journal",
                pid == GetCurrentProcessId() ? "an earlier run of process" : "process", static_cast<unsigned long>(pid), name.c_str());
    }
    return Recovery::kClean;
}

bool Volume::recover(const std::string& root) { return recover_save(root, nullptr) != Recovery::kOrphan; }

bool Volume::remove_save(const std::string& root_s) {
    const stdfs::path root = u8(root_s);
    RootLock lock(root_s);
    const stdfs::path marker(root.string() + kCommitSuffix);
    // 1. The save folder leaves its place in one rename: from here on the save is gone, and a crash leaves no part of it there.
    stdfs::path aside;
    std::error_code ec;
    if (stdfs::exists(root, ec) || ec) {
        aside = aside_of(root);
        if (!with_retries([&] {
                ec.clear();
                stdfs::rename(root, aside, ec);
                return !ec;
            })) {
            NXLOG_E("fs", "deleting the save %s failed: it could not be moved away (%s); it stays as it is", root_s.c_str(), ec.message().c_str());
            return false;
        }
        // The rename on the disk before anything goes: a power loss could otherwise put the folder back in its place half removed, or
        // without the commit its marker decided. Not flushed, nothing is removed: the folder stays moved out, and recover removes it once
        // its folder is flushed. The save has left its place either way, so the delete has happened (the .meta goes, the game is told).
        if (!flush_dir(root.parent_path())) {
            NXLOG_W("fs", "save %s deleted: moving it away could not be flushed yet, so it stays moved out as %s for a later start to remove",
                    root_s.c_str(), to_u8(aside.filename()).c_str());
            return true;
        }
    }
    // 2. Its decided commit, which would otherwise rebuild part of it there: the marker first (a crash before leaves a marker beside no
    // save folder, which recover drops), then the work folder it names. A marker that cannot be removed leaves the folder moved out: put
    // back, it would race the sweep of another save's recover (which holds that save's lock, not this one). The save is gone from its
    // place, so the delete has happened; the moved-out folder is kept while the marker stands, and the recover that removes the marker
    // (the save made anew, or a later start) lets it go.
    if (present(marker)) {
        const stdfs::path work = marker_work(marker);
        if (!remove_marker(marker)) {
            NXLOG_W("fs", "save %s deleted, but its decided commit could not be removed yet: %s stays until a later recover removes both",
                    root_s.c_str(), aside.empty() ? "nothing moved out" : to_u8(aside.filename()).c_str());
            return true;
        }
        if (!work.empty() && flush_dir(marker.parent_path())) {   // the removal on the disk first (recover_save)
            std::error_code we;
            stdfs::remove_all(work, we);
        }
    }
    // 3. What was moved away. Left over, the next recover of any save in the folder removes it (<root>.deleted.*).
    if (!aside.empty()) {
        std::error_code ae;
        stdfs::remove_all(aside, ae);
        if (ae) NXLOG_W("fs", "the deleted save %s could not be removed whole (%s): a later start removes the rest", to_u8(aside).c_str(), ae.message().c_str());
    }
    NXLOG_I("fs", "save %s deleted", root_s.c_str());
    return true;
}

}  // namespace nxrt::services::fs
