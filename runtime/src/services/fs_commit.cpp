// SPDX-License-Identifier: GPL-3.0-or-later
// Committing a journalled volume (fs_volume.h): phase 1 decides the commit by renaming its marker into place, phase 2 applies it
// (fs_journal.cpp apply_marker). Also the work folder's lifetime around a commit, the decided commit an open goes on from, and the refused
// commits the player is told about.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "fs_volume_internal.h"
#include "fs_journal.h"

#include <windows.h>

#include <chrono>
#include <fstream>

#include "nxrt/log.h"
#include "nxrt/services_api.h"

namespace nxrt::services::fs {

namespace {

std::atomic<int> g_crash_point{0};
std::atomic<Volume::HoldFn> g_hold{nullptr};   // set_commit_hold

// The instance numbers of this process's work folders and journals (name_work). They start at the wall clock in milliseconds: a run that
// has the last run's pid (a console) names folders past the ones that run named, so a marker it left, whose folder may be gone, names
// none of this run's folders (commit() checks once more), and recover tells that run's folders from this run's (this_run_instance).
struct WorkSeq {
    const uint32_t first = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() % 2000000000 + 1);
    std::atomic<uint32_t> next{first};
};
WorkSeq& work_seq() {
    static WorkSeq s;
    return s;
}

// Refused save commits, for the player notice (services_api.h fsapi::save_failures).
std::atomic<uint32_t> g_save_fail_count{0}, g_save_fail_err{0};
void report_save_failure(DWORD err) {
    g_save_fail_err.store(err);
    g_save_fail_count.fetch_add(1);
}

// Flushes one changed file before the commit is decided. 0 when it is on disk (or the file system does not flush), else the Win32 error.
// `opened` tells whether the file could be opened at all: a file held without sharing (an antivirus scan) gets a few short retries.
DWORD flush_path(const stdfs::path& p, bool* opened) {
    *opened = false;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 6 && h == INVALID_HANDLE_VALUE; ++tries) {
        if (tries) Sleep(50 * tries);
        h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    *opened = true;
    DWORD e = 0;
    if (!injected_failure(Volume::IoPoint::kCommitFlush, &e) && !FlushFileBuffers(h)) e = GetLastError();
    CloseHandle(h);
    return flush_unsupported(e) ? 0 : e;
}

}  // namespace

void Volume::set_crash_point_for_tests(int point) { g_crash_point = point; }

void Volume::set_commit_hold(HoldFn fn) { g_hold.store(fn, std::memory_order_release); }

Volume::HoldFn commit_hold() { return g_hold.load(std::memory_order_acquire); }

bool this_run_instance(unsigned long long n) {
    WorkSeq& w = work_seq();
    return n >= w.first && n < w.next.load(std::memory_order_relaxed);
}

// The standing marker names `folder` as its work folder (its files are a decided commit's), or a marker stands whose folder is not known
// (it cannot be read, or names none): then it may.
bool Volume::Impl::marker_holds(const stdfs::path& folder) const {
    if (folder.empty() || !present(marker)) return false;
    const stdfs::path named = marker_work(marker).filename();
    return named.empty() || named == folder.filename();
}

// Removes a work folder of this open, never the one the standing marker names: removed, a crash would leave the marker's deletions only,
// and a commit dropped meanwhile would delete what it decided. Nor before the marker as it stands (or its removal) is on the disk: the
// folder was named by an earlier marker, and a file system without metadata ordering could keep the folder's removal and lose the
// marker's change after a power loss, leaving a marker without its folder. False when it is still there.
bool Volume::Impl::remove_folder(const stdfs::path& folder) {
    if (folder.empty() || !present(folder)) return true;
    if (marker_holds(folder)) return false;
    if (!flush_dir(marker.parent_path())) return false;
    std::error_code ec;
    stdfs::remove_all(folder, ec);
    return !ec;
}

// Removes a folder of this open now, or later (sweep) when it cannot go yet.
void Volume::Impl::let_go(const stdfs::path& folder) {
    if (!remove_folder(folder)) leftovers.push_back(folder);
}

// Tries again the folders let_go could not remove; keeps those that still cannot go.
void Volume::Impl::sweep() {
    std::vector<stdfs::path> left;
    for (const stdfs::path& f : leftovers)
        if (!remove_folder(f)) left.push_back(f);
    leftovers.swap(left);
}

// Drops the uncommitted changes: the visible tree is the committed one again. False when files are left in the work folder (a handle
// without FILE_SHARE_DELETE, e.g. an antivirus scan, holds them).
bool Volume::Impl::discard_work() {
    tomb.clear();
    if (marker_holds(work)) return fresh_work();   // the decided commit's files stay where its marker finds them
    std::error_code ec;
    stdfs::remove_all(work, ec);
    stdfs::create_directories(work, ec);
    return stdfs::is_directory(work, ec) && stdfs::is_empty(work, ec);
}

// A fresh work folder and journal name of this process, stepping over `held` (or, `unknown`, over every name in use). Per instance,
// not per process: a second Volume over the same save (a read-only open is not cached) used to wipe the first one's work folder
// while its files were open, and every later write failed with ENOENT (2026-11-10). On a console a run often has the last run's pid,
// so a fresh name may be the folder a standing marker names: that one is stepped over.
void Volume::Impl::name_work(const stdfs::path& held, bool unknown) {
    for (int tries = 0;; ++tries) {
        const std::string inst =
            std::to_string(GetCurrentProcessId()) + "." + std::to_string(work_seq().next.fetch_add(1, std::memory_order_relaxed));
        work = stdfs::path(root.string() + ".work." + inst);
        journal_file = stdfs::path(root.string() + ".journal." + inst);
        const bool taken = unknown ? present(work) : ((!held.empty() && work.filename() == held) || (!decided.empty() && work.filename() == decided.filename()));
        if (!taken || tries >= 1000) break;
    }
}

// A blind open's work folder that the standing marker names: the marker's folder was gone when the open went blind and its marker could
// not be read, and its fresh folder got that name (a console's pid and the same number). What the game wrote there must never be applied
// with the marker: it is first moved out of the way in one rename (aside_of: nothing applies it, recover removes it), so a removal cut
// short or a killed process never leaves the marker's folder part emptied; only when it cannot move is it removed in place. True when no
// such folder is there (a marker that cannot be read names none known); false, logged, when it stays.
bool Volume::Impl::drop_colliding_work() {
    if (!blind || work.empty() || !present(work)) return true;
    const stdfs::path named = marker_work(marker).filename();
    if (named.empty() || named != work.filename()) return true;
    const stdfs::path aside = aside_of(root);
    std::error_code ae;
    if (with_retries([&] {
            ae.clear();
            stdfs::rename(work, aside, ae);
            return !ae;
        })) {
        std::error_code re;
        stdfs::remove_all(aside, re);   // left over, a later recover removes it
        return true;
    }
    std::error_code we;
    if (with_retries([&] {
            we.clear();
            stdfs::remove_all(work, we);
            return !we;
        }))
        return true;
    NXLOG_E("fs", "save of %s: a folder its decided commit names holds unsaved changes and can be neither moved (%s) nor removed (%s)",
            to_u8(root).c_str(), ae.message().c_str(), we.message().c_str());
    return false;
}

// The open goes on in a work folder of a name it never had (name_work: never the standing marker's), empty. A folder of that name left by
// a killed run of the same pid is undecided work and is removed. False when it could not be made empty.
bool Volume::Impl::fresh_work() {
    const bool marked = present(marker);
    const stdfs::path held = marked ? marker_work(marker).filename() : stdfs::path();
    name_work(held, marked && held.empty());
    std::error_code ec;
    remove_folder(work);
    stdfs::create_directories(work, ec);
    return stdfs::is_directory(work, ec) && stdfs::is_empty(work, ec);
}

// A decided commit recover could not finish, at the open (or at a commit of a blind open): the open goes on from it (seed), so it never
// sees the committed folder half applied, and never writes into the marker's folder. Its deletions not made are its D lines until its
// placing started (apply_marker), none after; `placing` false is always safe (a file a D line would hide that was placed already is
// copied from the committed folder). A marker that cannot be read, or whose work folder is not there (apply_marker keeps it unapplied),
// leaves the open blind on a fresh work folder over the half-applied view: every commit is refused, and each looks at the marker again
// (commit()). One that names no work folder of its save is no commit: the view is the committed folder.
void Volume::Impl::go_on_from_marker(bool placing) {
    Marker m;
    const MarkerRead r = read_marker(marker, &m);
    blind = r != MarkerRead::kRead || (!m.work.empty() && !present(m.work));
    if (blind || m.work.empty()) {
        fresh_work();
        return;
    }
    decided = m.work;
    decided_dirs = m.dirs;
    decided_files = m.files;
    decided_tomb.clear();
    if (!placing)
        for (const std::string& d : m.deletes) decided_tomb.insert("/" + d);
    seed();
}

// A decided commit whose marker no longer names its folder was finished (or replaced) by another open: the open no longer goes on from it.
void Volume::Impl::drop_spent_decided() {
    if (decided.empty() || marker_holds(decided)) return;
    let_go(decided);
    decided.clear();
    decided_dirs.clear();
    decided_files.clear();
    decided_tomb.clear();
}

// The open goes on from the decided commit: a fresh work folder (fresh_work) holding the folders and files its marker places, over the
// tombstones of its deletions not made yet. Only what the marker places is copied, not the rest of its folder: a held file's change
// (set_commit_hold) went with the work folder at the decide, as it does after a commit that applies, and is never committed later. A file
// the marker places that its folder no longer has was moved already: it is copied from the committed folder when a tombstone hides it
// there. The decided folder is only read. False when it could not be copied: the open then sees a fresh empty work folder and its
// transaction is tainted, so no commit is made from that view (the commit refused for it copies again; the next start finishes the
// marker).
bool Volume::Impl::seed() {
    tomb = decided_tomb;
    std::error_code ec;
    bool ok = fresh_work();
    for (const std::string& d : decided_dirs) {
        if (!ok) break;
        stdfs::create_directories(work / u8(d), ec);
        ok = !ec;
    }
    for (const std::string& f : decided_files) {
        if (!ok) break;
        stdfs::path from = decided / u8(f);
        const bool there = stdfs::exists(from, ec);
        if (ec) {
            ok = false;
            break;
        }
        if (!there) {
            if (committed_visible("/" + f)) continue;
            from = root / u8(f);
            const bool placed = stdfs::exists(from, ec);
            ok = !ec;
            if (!placed) continue;
        }
        const stdfs::path to = work / u8(f);
        stdfs::create_directories(to.parent_path(), ec);
        if (!ec) stdfs::copy_file(from, to, stdfs::copy_options::overwrite_existing, ec);
        ok = !ec;
    }
    if (ok) return true;
    const DWORD e = ec.value() ? static_cast<DWORD>(ec.value()) : ERROR_GEN_FAILURE;
    let_go(work);
    fresh_work();
    tomb = decided_tomb;
    taint->set(e);
    NXLOG_E("fs", "save of %s: its decided commit could not be copied to go on from (%s); the next commit is refused, the next start "
            "finishes it", to_u8(root).c_str(), ec.message().c_str());
    return false;
}

uint32_t Volume::commit() {
    if (!p_->journal) return 0;
    if (read_only_) return 0;
    Impl& s = *p_;
    std::lock_guard<std::mutex> lk(s.mu);
    RootLock lock(to_u8(s.root));
    std::error_code ec;
    if (s.tomb.empty() && !stdfs::exists(s.work, ec)) return 0;
    const std::string root_u8 = to_u8(s.root);

    // A commit that cannot go ahead. The committed folder is not touched either way. `drop` (the work folder holds a truncated or torn
    // file) also discards the uncommitted changes, so the game's next save starts again from the last good one; otherwise they stay and
    // the next Commit tries again. Either way the player is told (fsapi::save_failures) and the game gets a failure result.
    auto refuse = [&](DWORD e, const char* what, bool drop) -> uint32_t {
        std::error_code e2;
        stdfs::remove(s.journal_file, e2);
        bool left = false;
        if (drop) {
            // The last good state is a decided commit's when one stands unapplied: the view goes back to it, not to the committed folder
            // (seed taints the transaction again when it cannot be copied). One another open finished is spent.
            s.drop_spent_decided();
            if (!s.decided.empty()) {
                s.let_go(s.work);
                s.seed();
            } else {
                left = !s.discard_work();
                if (left) s.taint->set(e);   // still tainted: the next commit is refused again and retries the discard
            }
        }
        NXLOG_E("fs", "save commit of %s refused: %s (host error %lu); the last committed save is kept%s", root_u8.c_str(), what,
                static_cast<unsigned long>(e), !drop ? ", the changes stay for the next commit"
                                           : left ? "; [the work folder could not be emptied: files are still held open]"
                                                  : ", the uncommitted changes were dropped");
        report_save_failure(e);
        return host_rc(e);
    };
    // A blind open (go_on_from_marker) commits nothing the game saved from the half-applied view. Each commit looks at the marker again:
    // gone (another open finished it), the view starts again from the committed folder; readable, the open goes on from it when it can
    // (blind again when its work folder is not there). Either way what the game saved is dropped, and this commit is still refused. Still
    // unreadable, the changes stay where they are (the folder cannot be told apart from the marker's), and the next commit looks again.
    // A readable marker whose work folder is not there is tried again first (apply_marker): one placed whole that the open could not
    // finish (a transient error, EMFILE on a console) is finished now, and the view starts again from the committed folder.
    if (s.blind) {
        bool marked = present(s.marker);
        Marker m;
        const bool readable = marked && read_marker(s.marker, &m) == MarkerRead::kRead;
        if (readable && !m.work.empty() && !present(m.work)) {
            apply_marker(s.marker);
            marked = present(s.marker);
        }
        if (!marked || readable) {
            s.taint->err.exchange(0);
            // The marker names this open's own folder, which could not be removed nor moved aside: it stays blind, and nothing goes on
            // from the marker (it would find its folder there, and seed from what the game saved).
            if (s.drop_colliding_work()) {
                s.let_go(s.work);
                s.tomb.clear();
                if (marked) {
                    s.go_on_from_marker(false);
                } else {
                    s.blind = false;
                    s.fresh_work();
                }
            }
        }
        NXLOG_E("fs", "save commit of %s refused: the save was opened while its decided commit could not be read or finished%s",
                root_u8.c_str(), s.blind ? "; it still cannot be" : ": what was saved since is dropped, the save goes on from that commit");
        report_save_failure(kErrorStuckCommit);
        return host_rc(kErrorStuckCommit);
    }
    if (const uint32_t e = s.taint->err.exchange(0)) return refuse(e, "a save write failed since the last commit", true);
    // A marker of another work folder (another open's, or one that could not be read when this open began) names files only that folder
    // holds. This commit's marker would replace it, and its deletions would be applied without those files: it is finished first, and
    // while it cannot be, nothing is decided over it. A marker of the decided commit this open goes on from (phase 2 below failed, or it
    // stood at the open) is replaced by this commit's: the work folder started as a copy of what it places and the tombstones as its
    // deletions not made, so this marker lists all of it.
    if (stdfs::exists(s.marker, ec) || ec) {
        const stdfs::path named = marker_work(s.marker).filename();
        if (named != s.work.filename() && (s.decided.empty() || named != s.decided.filename())) {
            const int n = apply_marker(s.marker);
            std::error_code me;
            if (stdfs::exists(s.marker, me) || me)
                return refuse(ERROR_SHARING_VIOLATION, "an earlier decided commit of this save could not be finished", false);
            NXLOG_W("fs", "an earlier decided commit of %s is finished now (%d changes)", root_u8.c_str(), n);
        }
    }

    // Phase 1: flush the changed files, write the change list, make it the decided marker with one rename.
    // Held files (set_commit_hold) get no line: their committed state stays. A deleted folder that holds held files is replaced by
    // the deletions of its other committed files, so the held ones survive it.
    const HoldFn hold = g_hold.load(std::memory_order_acquire);
    std::string body = "W " + to_u8(s.work) + "\nR " + root_u8 + "\n";
    int changes = 0;
    for (const std::string& t : s.tomb) {
        const std::string rel = rel_of(t);
        if (hold && hold(root_u8, rel)) continue;
        std::vector<std::string> others;   // the folder's committed files that are not held, when one of them is
        bool any_held = false;
        // A folder whose files cannot all be seen may hold a held one: its D line would delete it. The commit waits (changes kept). A
        // path that is not there (gone: a deletion already applied, or made by another open) holds nothing.
        std::error_code de;
        const stdfs::file_status st = hold ? stdfs::symlink_status(s.cpath(t), de) : stdfs::file_status();
        if (de && !gone(de)) return refuse(static_cast<DWORD>(de.value()), "a deleted folder could not be listed", false);
        if (!de && stdfs::is_directory(st)) {
            std::error_code we;
            stdfs::recursive_directory_iterator it(s.cpath(t), we);
            const bool went = gone(we);   // it went since: nothing of it is listed
            if (!went) {
                for (const stdfs::recursive_directory_iterator end; !we && it != end; it.increment(we)) {
                    std::error_code fe;
                    const bool file = it->is_regular_file(fe);
                    if (fe && !gone(fe)) {   // gone: the entry went while it was listed
                        we = fe;
                        break;
                    }
                    if (!file) continue;
                    std::string g = to_u8(it->path().lexically_relative(s.root));
                    std::replace(g.begin(), g.end(), '\\', '/');
                    if (hold(root_u8, g)) any_held = true;
                    else others.push_back(g);
                }
            }
            // A listing cut short (an increment error, gone or not) is not whole.
            if (we && !went) return refuse(static_cast<DWORD>(we.value()), "a deleted folder could not be listed", false);
        }
        if (!any_held) {
            body += "D " + rel + "\n";
            changes++;
            continue;
        }
        for (const std::string& g : others) body += "D " + g + "\n";
        changes += static_cast<int>(others.size());
    }
    std::vector<std::string> files, dirs;
    std::error_code walk;
    for (stdfs::recursive_directory_iterator it(s.work, walk), end; !walk && it != end; it.increment(walk)) {
        std::error_code e2;
        std::string g = to_u8(stdfs::relative(it->path(), s.work, e2));
        std::replace(g.begin(), g.end(), '\\', '/');
        const bool is_dir = !e2 && it->is_directory(e2);
        if (e2) return refuse(static_cast<DWORD>(e2.value()), "the changed files could not be listed", false);
        if (is_dir) {
            dirs.push_back(g);
            continue;
        }
        if (hold && hold(root_u8, g)) continue;   // held: the committed file stays; this change goes with the work folder
        files.push_back(g);
        bool opened = false;
        if (const DWORD fe = flush_path(it->path(), &opened)) {
            // Could not open it: the data the game wrote is intact, only held (try again later). Opened but the flush failed: a full
            // disk or an I/O error lost cached data, the file is suspect.
            return refuse(fe, opened ? "flushing a changed file failed" : "a changed file is held by another program", opened);
        }
    }
    if (walk) return refuse(static_cast<DWORD>(walk.value()), "the changed files could not be listed", false);
    for (const std::string& d : dirs) body += "M " + d + "\n";
    for (const std::string& f : files) body += "F " + f + "\n";
    changes += static_cast<int>(dirs.size() + files.size());
    {
        std::ofstream j(s.journal_file, std::ios::binary | std::ios::trunc);
        j << body;
        j.flush();
        if (!j) return refuse(ERROR_DISK_FULL, "writing the commit journal failed", false);   // ofstream keeps no error code; a full disk is the likely one
    }
    {
        bool opened = false;
        if (const DWORD fe = flush_path(s.journal_file, &opened)) return refuse(fe, "flushing the commit journal failed", false);
    }
    // The work folder's entries (the changed files' names) are on the disk before the marker can move them (flush_dir: the POSIX shim's
    // renames do not write through), and so is the work folder's own entry beside the save: a file system without metadata ordering
    // could otherwise keep the marker and lose the folder it names after a power loss.
    bool listed = flush_dir(s.work);
    for (const std::string& d : dirs) listed = flush_dir(s.work / u8(d)) && listed;
    if (!listed) return refuse(ERROR_GEN_FAILURE, "flushing the changed folders failed", false);
    if (!flush_dir(s.marker.parent_path())) return refuse(ERROR_GEN_FAILURE, "flushing the save's folder failed", false);
    DWORD me = 0;
    if (injected_failure(IoPoint::kDecide, &me) ||
        !MoveFileExW(s.journal_file.c_str(), s.marker.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (!me) me = GetLastError();
        return refuse(me, "the commit marker could not be written", false);
    }
    // From the rename on, the work folder is the marker's, whatever happens next: nothing writes to it again (a later write, half done or
    // dropped, would be applied with it, or a dropped commit would delete what the marker moves). Every way out below that leaves the
    // marker standing hands it over: the game goes on in a copy of what the marker places (seed), over the tombstones still to apply, in
    // a folder of a new name. `placing`: every deletion and folder was applied, so the tombstones are spent.
    auto hand_over = [&](bool placing) {
        if (placing) s.tomb.clear();
        // An earlier one: this marker, decided over it, lists all of it. It goes once this marker is on the disk (remove_folder); until
        // then the marker there may still be the one that names it.
        s.let_go(s.decided);
        s.decided = s.work;
        s.decided_dirs = std::move(dirs);
        s.decided_files = std::move(files);
        s.decided_tomb = s.tomb;
        s.seed();
    };
    // Decided once the marker's name is on the disk. Not flushed, a power loss may undo it: the game is told the save failed. Its changes
    // stay, in the copy: the next commit replaces this marker, or the next open finishes it.
    if (!flush_dir(s.marker.parent_path())) {
        hand_over(false);
        NXLOG_E("fs", "save commit of %s: decided, but flushing the commit marker's folder failed; the next commit or the next start "
                "finishes it", root_u8.c_str());
        report_save_failure(ERROR_GEN_FAILURE);
        return host_rc(ERROR_GEN_FAILURE);
    }
    if (g_crash_point == 1) {   // decided, nothing applied: the folders are as a crash leaves them
        hand_over(false);
        return rc::kGenericFailure;
    }

    // Phase 2: apply. The commit is decided and on the disk, so the save is made whatever happens here: a failure leaves the marker, which
    // the next open of the save finishes (recover()) or the next commit replaces, and the game is told the save succeeded (a failure
    // result would end the game over a save that is kept). A failure while moving the files comes after every deletion and folder was
    // applied: the committed folder and the files left in the work folder are then the decided state, so the tombstones are spent, and
    // the next commit's marker lists those files with whatever changed since (its D lines only the deletions made since, which never touch
    // the files moved here). A failure before keeps the tombstones, so the next marker repeats those deletions.
    bool placing = false;
    const int applied = apply_marker(s.marker, g_crash_point == 2 ? 1 : 0, &placing);
    if (g_crash_point == 2) {   // stopped inside phase 2: the folders are as a crash leaves them
        hand_over(placing);
        return rc::kGenericFailure;
    }
    if (applied < 0) {
        hand_over(placing);
        NXLOG_E("fs", "save commit of %s: decided, but applying it failed; the next commit or the next start finishes it", root_u8.c_str());
        return 0;
    }
    // Applied: the next changes go to a work folder of a new name, never one a marker of this save named.
    s.tomb.clear();
    s.let_go(s.work);
    if (!s.decided.empty()) {   // its marker was replaced by this one, which listed all of it
        s.let_go(s.decided);
        s.decided.clear();
        s.decided_dirs.clear();
        s.decided_files.clear();
        s.decided_tomb.clear();
    }
    s.fresh_work();
    s.sweep();
    NXLOG_D("fs", "commit %s: %d changes", root_u8.c_str(), changes);
    return 0;
}

}  // namespace nxrt::services::fs

namespace nxrt::services::fsapi {

SaveFailures save_failures() {
    SaveFailures f;
    f.host_error = fs::g_save_fail_err.load();
    f.count = fs::g_save_fail_count.load();
    return f;
}

const char* save_failure_reason(uint32_t host_error) {
    switch (host_error) {
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL: return "the disk is full";
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_ACCESS_DENIED: return "a save file is held by another program";
        case fs::kErrorStuckCommit: return "an earlier save could not be finished";
        default: return "a disk error";
    }
}

}  // namespace nxrt::services::fsapi
