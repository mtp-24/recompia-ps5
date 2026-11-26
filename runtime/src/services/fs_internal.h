// SPDX-License-Identifier: GPL-3.0-or-later
// fsp-srv (fs.cpp), its volumes (fs_volume.cpp, fs_commit.cpp, fs_journal.cpp), the save archive (fs_archive.cpp) and the adoption of
// the saves from before per-user folders (fs_adopt.cpp): what one of those files calls in another. Internal to the fs family.
#pragma once
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace nxrt::services::fs {

// A UTF-8 string as a host path.
inline std::filesystem::path u8(const std::string& s) { return std::filesystem::u8path(s); }

// A host path as UTF-8 (std::filesystem gives char8_t).
inline std::string to_u8(const std::filesystem::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

// The host folder of the title's account saves: [fs] save_dir / "account". Each save is a folder named by the user id (32 hex digits)
// with its .meta file beside it (fs.cpp save_key, meta_of); the game layer may keep files of its own there too.
std::string account_saves_dir();

// fs_adopt.cpp: the saves kept in save_base_dir() before each console user had a folder of their own go to one user, by a claim each of
// that user's starts finishes. register_fs calls it once, first.
void adopt_shared_saves();

// A host path's state: one that cannot be read counts as there, so nothing overwrites or skips it unseen.
inline bool present(const std::filesystem::path& p) {
    std::error_code ec;
    return std::filesystem::exists(p, ec) || ec;
}

// An error that only says the path is not there (ENOENT, or ENOTDIR: a parent is a file). std::filesystem's status queries
// (is_directory, is_regular_file, symlink_status) and folder listings report it as an error; exists() does not. It means "not there"
// for a path asked about and for a listing that could not start; a listing cut short by it (an increment error) is incomplete.
inline bool gone(const std::error_code& ec) {
    return ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory;
}

// One plain name in a folder: never empty, ".", "..", a path, a line break (the claim and the requests are line files), or a name Windows
// changes (a trailing dot or space: "account." is "account").
inline bool plain_name(const std::string& n) {
    return !n.empty() && n != "." && n != ".." && n.back() != '.' && n.back() != ' ' && n.find_first_of("/\\:\r\n") == std::string::npos;
}

// A save's commit marker is <root>.commit beside its folder (fs_journal.h).
inline constexpr const char* kCommitSuffix = ".commit";
inline bool commit_marker_name(const std::string& n) {
    const size_t k = std::char_traits<char>::length(kCommitSuffix);
    return n.size() > k && n.compare(n.size() - k, k, kCommitSuffix) == 0;
}

// A host operation with the short retries a commit uses: an antivirus scan or a sync client (OneDrive) may hold a file for a moment.
// True as soon as op() is.
template <class Op>
bool with_retries(Op op) {
    for (int tries = 0; tries < 6; ++tries) {
        if (tries) std::this_thread::sleep_for(std::chrono::milliseconds(50 * tries));
        if (op()) return true;
    }
    return false;
}

// fs_journal.cpp: fsyncs a folder, so the entries made, moved or removed in it are on the disk (the POSIX shim's MoveFileExW does not write
// through). True when they are, or the host does not flush folders this way (Windows: MOVEFILE_WRITE_THROUGH); false, logged, when the
// flush failed.
bool flush_dir(const std::filesystem::path& dir);

// fs_archive.cpp, shared with the other files that move saves whole.
inline constexpr const char* kArchiveSuffix = "-archive";
// A save folder's archive: the folder beside it with kArchiveSuffix added to its name ("save" -> "save-archive"); "save-archive" in it when
// it is a drive's or the file system's root.
std::filesystem::path archive_root_of(const std::string& saves);
// An archive's name in an archive folder: YYYYMMDD-HHMMSS, or with -N when two archives were made in one second.
bool is_archive_name(const std::string& name);
// The name for an archive made now that none of `roots` holds (a name whose state cannot be read counts as held). Empty, logged, when
// 1000 tries found none.
std::string new_archive_name(const std::vector<std::filesystem::path>& roots);
// One rename, with the short retries a commit uses (with_retries: an antivirus scan or a sync client may hold a file for a moment). Empty
// when it moved, else why not (logged). A folder made for it and left empty is removed again.
std::string move_path(const std::filesystem::path& from, const std::filesystem::path& to);
// A save's transaction file (fs_commit.cpp): <root>.commit, <root>.work.<pid>.<n> (a folder) or <root>.journal.<pid>.<n>.
bool transaction_file(const std::string& name);
// The user saves of an account folder: its folders without a dot (a 32-hex-digit user id). A save's .meta, work folders, journals and
// commit marker have one. *err (when given) is set when the folder, or the type of an entry without a dot, could not be read; a folder
// that is not there has none.
std::vector<std::string> user_saves(const std::filesystem::path& account_dir, std::error_code* err = nullptr);
// fs_archive.cpp: carries out the save archive request (fsapi::request_save_archive) the previous run left. register_fs calls it once,
// before the game can open a save.
void apply_save_archive_request();

}  // namespace nxrt::services::fs
