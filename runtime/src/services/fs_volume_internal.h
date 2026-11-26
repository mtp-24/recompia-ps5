// SPDX-License-Identifier: GPL-3.0-or-later
// A volume's state, shared by fs_volume.cpp (the layers, the guest operations) and fs_commit.cpp (commit and the work folder around it).
// Internal to those two files.
#pragma once
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "fs_internal.h"
#include "fs_volume.h"
#include "nxrt/log.h"

namespace stdfs = std::filesystem;

namespace nxrt::services::fs {

// fs_volume.cpp: test hook (set_io_failure_for_tests). True when the host operation at `point` is to fail now, with *err.
bool injected_failure(Volume::IoPoint point, DWORD* err);

// The host error a refused commit reports while the save's decided commit cannot be read or finished (a blind open): a Win32
// application error (bit 29 set), so no host error is taken for it.
constexpr DWORD kErrorStuckCommit = 0x20000001;

inline bool disk_full(DWORD e) { return e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL; }
// The guest result of a failed host operation: "usable space not enough" for a full disk, a generic failure otherwise.
inline uint32_t host_rc(DWORD e) { return disk_full(e) ? rc::kUsableSpaceNotEnough : rc::kGenericFailure; }
// FlushFileBuffers results that mean "this file system does not flush" (Wine maps an fsync EINVAL to one of these): the data written is
// in the cache and not suspect, so they neither fail a flush nor taint a save.
inline bool flush_unsupported(DWORD e) { return e == ERROR_INVALID_FUNCTION || e == ERROR_NOT_SUPPORTED || e == ERROR_INVALID_PARAMETER; }

// The first host failure while changing a journalled volume since its last commit (Win32 error, 0 = none). The game does not check the
// results of Write / SetSize and commits anyway, so a full disk or a file held by an antivirus or OneDrive would otherwise commit a
// truncated or torn file over the last good save. commit() refuses a tainted transaction and drops its work folder. The policy is
// The parent project's (MIT), windows/src/nxrt/hle/hle_fs.c @7c3655d (save_poison_txn, the refusal in commit_mount_locked); the code is new.
struct Taint {
    std::atomic<uint32_t> err{0};
    void set(DWORD e) {
        uint32_t z = 0;
        if (err.compare_exchange_strong(z, e ? e : ERROR_GEN_FAILURE))
            NXLOG_E("fs", "save write failed (host error %lu): the next commit of this save is refused", static_cast<unsigned long>(e));
    }
};

inline std::string rel_of(const std::string& path) { return path.size() > 1 ? path.substr(1) : std::string(); }

inline std::string parent_of(const std::string& path) {
    const size_t i = path.rfind('/');
    return i == 0 || i == std::string::npos ? std::string("/") : path.substr(0, i);
}

struct Volume::Impl {
    stdfs::path root, work, marker, journal_file;
    std::mutex mu;
    std::set<std::string> tomb;   // committed paths deleted since the last commit (journalled volumes)
    // A decided commit whose apply failed, this open's (commit() phase 2) or a run's before it (standing at the open): its work folder,
    // which its marker names and nothing writes to again, the folders and files its marker places, and its deletions not made yet. The
    // work folder starts as a copy of what it places (seed), so the game sees that commit's result, and the next marker, which replaces
    // its marker, lists every change of it again.
    stdfs::path decided;
    std::vector<std::string> decided_dirs, decided_files;
    std::set<std::string> decided_tomb;
    // The open began while a decided commit stood that it could not go on from (go_on_from_marker): what the game loads is the committed
    // folder half applied, and nothing saved from that view is committed. Every commit is refused while it holds.
    bool blind = false;
    // Folders of this open that could not be removed yet (remove_folder): retried after the next commit that applies, and at the close.
    std::vector<stdfs::path> leftovers;
    std::shared_ptr<Taint> taint = std::make_shared<Taint>();   // shared with the write handles: they may outlive the volume
    bool journal = false, ro = false, ok = false;

    // A host failure while changing a journalled volume taints its transaction (see Taint). Returns the guest result.
    uint32_t host_fail(DWORD e) {
        if (journal) {
            taint->set(e);
        }
        return host_rc(e);
    }
    uint32_t host_fail(const std::error_code& ec) { return host_fail(ec.value() ? static_cast<DWORD>(ec.value()) : ERROR_GEN_FAILURE); }

    // fs_commit.cpp: the work folder's lifetime around a commit, and the decided commit an open goes on from.
    bool marker_holds(const stdfs::path& folder) const;
    bool remove_folder(const stdfs::path& folder);
    void let_go(const stdfs::path& folder);
    void sweep();
    bool discard_work();
    bool drop_colliding_work();
    void name_work(const stdfs::path& held, bool unknown);
    bool fresh_work();
    void go_on_from_marker(bool placing);
    void drop_spent_decided();
    bool seed();

    bool direct() const { return !journal; }
    stdfs::path cpath(const std::string& path) const { return root / u8(rel_of(path)); }
    stdfs::path wpath(const std::string& path) const { return (journal ? work : root) / u8(rel_of(path)); }

    // The committed layer shows `path` unless it or one of its parents was deleted since the last commit.
    bool committed_visible(const std::string& path) const {
        if (!journal) return false;   // direct volumes have one layer (wpath == cpath)
        for (size_t i = 1; i <= path.size(); ++i)
            if (i == path.size() || path[i] == '/')
                if (tomb.count(path.substr(0, i))) return false;
        std::error_code ec;
        return stdfs::exists(cpath(path), ec);
    }

    struct Found {
        bool exists = false, is_dir = false, in_work = false;
        stdfs::path host;
    };
    Found lookup(const std::string& path) const {
        Found f;
        std::error_code ec;
        if (path == "/") {
            f.exists = f.is_dir = f.in_work = true;
            f.host = wpath(path);
            return f;
        }
        const stdfs::path w = wpath(path);
        if (stdfs::exists(w, ec)) {
            f.exists = f.in_work = true;
            f.is_dir = stdfs::is_directory(w, ec);
            f.host = w;
            return f;
        }
        if (committed_visible(path)) {
            const stdfs::path c = cpath(path);
            f.exists = true;
            f.is_dir = stdfs::is_directory(c, ec);
            f.host = c;
        }
        return f;
    }

    // The parents of `path` exist as directories (in some layer); creates them in the work layer.
    uint32_t ensure_parents(const std::string& path) {
        const std::string par = parent_of(path);
        const Found f = lookup(par);
        if (!f.exists || !f.is_dir) return rc::kPathNotFound;
        std::error_code ec;
        stdfs::create_directories(wpath(par), ec);
        return ec ? host_fail(ec) : 0;
    }

    // Makes sure a committed file also exists in the work layer (copy on write).
    uint32_t materialize_file(const std::string& path) {
        std::error_code ec;
        if (!journal || stdfs::exists(wpath(path), ec)) return 0;
        if (!committed_visible(path)) return rc::kPathNotFound;
        if (const uint32_t r = ensure_parents(path)) return r;
        stdfs::copy_file(cpath(path), wpath(path), stdfs::copy_options::overwrite_existing, ec);
        if (!ec) return 0;
        std::error_code e2;
        stdfs::remove(wpath(path), e2);   // a partial copy must not stand in for the committed file
        return host_fail(ec);
    }

    // Copies the visible committed subtree under `path` into the work layer (before a directory rename).
    uint32_t materialize_tree(const std::string& path) {
        std::vector<DirItem> items;
        if (const uint32_t r = list(path, &items)) return r;
        std::error_code ec;
        stdfs::create_directories(wpath(path), ec);
        for (const DirItem& it : items) {
            const std::string child = (path == "/" ? "" : path) + "/" + it.name;
            if (it.is_dir) {
                if (const uint32_t r = materialize_tree(child)) return r;
            } else if (const uint32_t r = materialize_file(child)) {
                return r;
            }
        }
        return 0;
    }

    uint32_t list(const std::string& path, std::vector<DirItem>* out) {
        const Found f = lookup(path);
        if (!f.exists || !f.is_dir) return rc::kPathNotFound;
        std::map<std::string, DirItem> m;
        std::error_code ec;
        auto scan = [&](const stdfs::path& dir, bool committed) {
            for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                DirItem d;
                d.name = to_u8(it->path().filename());
                const std::string child = (path == "/" ? "" : path) + "/" + d.name;
                if (committed && tomb.count(child)) continue;
                std::error_code e2;
                d.is_dir = it->is_directory(e2);
                d.size = d.is_dir ? 0 : static_cast<int64_t>(it->file_size(e2));
                if (committed && m.count(d.name)) continue;
                m[d.name] = d;
            }
        };
        if (stdfs::exists(wpath(path), ec)) scan(wpath(path), false);
        if (journal && committed_visible(path)) scan(cpath(path), true);
        out->clear();
        for (auto& kv : m) out->push_back(kv.second);
        std::sort(out->begin(), out->end(), [](const DirItem& a, const DirItem& b) { return a.name < b.name; });
        return 0;
    }

    uint64_t used(const std::string& path) {
        std::vector<DirItem> items;
        if (list(path, &items)) return 0;
        uint64_t total = 0;
        for (const DirItem& it : items) {
            const std::string child = (path == "/" ? "" : path) + "/" + it.name;
            total += it.is_dir ? used(child) : static_cast<uint64_t>(it.size);
        }
        return total;
    }
};

}  // namespace nxrt::services::fs
