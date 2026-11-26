// SPDX-License-Identifier: GPL-3.0-or-later
// The save journal's markers, internal to the fs family: fs_commit.cpp decides a commit by renaming its marker into place, fs_journal.cpp
// applies it (now, or at the next open: Volume::recover) and recovers a save's folder from what a run left.
#pragma once
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "fs_volume.h"

namespace nxrt::services::fs {

// A mutex shared by every process that opens the same save folder: commit and recovery do not interleave.
class RootLock {
public:
    explicit RootLock(const std::string& root) {
        size_t h = std::hash<std::string>{}(root);
        wchar_t name[64];
        std::swprintf(name, 64, L"nxrt_save_%016llx", static_cast<unsigned long long>(h));
        m_ = CreateMutexW(nullptr, FALSE, name);
        if (m_) WaitForSingleObject(m_, INFINITE);
    }
    ~RootLock() {
        if (m_) {
            ReleaseMutex(m_);
            CloseHandle(m_);
        }
    }

private:
    HANDLE m_ = nullptr;
};

// A commit marker, its folders taken from where it is: <root>.commit is the marker of the committed folder <root>, and its work folder is
// the folder beside <root> of its W line's name, when that name is one of <root>'s work folders (<root>.work.*); empty otherwise.
struct Marker {
    std::filesystem::path root, work;
    std::vector<std::string> deletes, dirs, files;   // its D, M and F lines: paths under root (and work)
};
// kRead: read whole; kUnopened: it could not be opened (after the commit's retries); kUnread: opened, but a read failed.
enum class MarkerRead { kRead, kUnopened, kUnread };
MarkerRead read_marker(const std::filesystem::path& marker, Marker* out);

// The work folder a commit marker moves its files from (read_marker), empty without a marker, or one that names none or cannot be read.
std::filesystem::path marker_work(const std::filesystem::path& marker);

// A free name beside the save folder `root` for what is moved out of it: <root>.deleted.<pid>.<n>, which recover removes. On a console a
// run often has the last run's pid: a name already there is stepped over.
std::filesystem::path aside_of(const std::filesystem::path& root);

// Applies a decided commit (the comment above its definition says how every step can run again).
int apply_marker(const std::filesystem::path& marker, int stop_after = 0, bool* placing = nullptr);

// Volume::recover: finishes the save's decided commit and discards what dead runs left. kStanding: its marker still stands (it could not
// be finished); then *placing (when given) tells whether every D and M step ran (apply_marker). kOrphan: a marker stands beside no save
// folder (a deleted save's) and could not be removed: it is never applied, and nothing may be built at the save's place.
enum class Recovery { kClean, kStanding, kOrphan };
Recovery recover_save(const std::string& root, bool* placing);

// fs_commit.cpp: what Volume::set_commit_hold set (null: nothing is held).
Volume::HoldFn commit_hold();

// fs_commit.cpp: `n` is an instance number this process gave a work folder or journal (<root>.work.<pid>.<n>): from its first to the
// last given. A folder of this pid with any other number is an earlier run's that had the same pid (a console), never a live one's.
bool this_run_instance(unsigned long long n);

}  // namespace nxrt::services::fs
