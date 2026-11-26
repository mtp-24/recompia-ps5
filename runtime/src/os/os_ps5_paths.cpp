// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_paths.cpp: the working directory of a PS5 title.
//
// The runtime works in a game folder: the app's main makes it the working directory with SetCurrentDirectoryW, and from then on
// opens the settings, the package, the shader cache, saves and logs by relative paths, through the shim and through libc and libc++
// (fopen, std::ifstream, std::filesystem). A title's sandbox may refuse chdir, as it refuses access() and realpath() (ps5platform/libc.h),
// and libc's getcwd faults for a title (its __getcwd is only in libkernel_sys). So the shim keeps the title's working directory itself:
//   chdir (wrapped)  chdir when the kernel allows it; when it refuses, the folder (if it is one) becomes the shim's working directory,
//                    and the kernel's error number goes to the kernel log
//   __wrap_<call>    every libc path call the runtime's code makes (tools/ps5/build_runtime.py links each with --wrap=<call>) resolves a
//                    relative path against that directory first; getcwd answers it, or walks up from "." (ps5_getcwd); access, opendir
//                    and realpath go to the platform layer's versions, which a title may use
// The shim's SetCurrentDirectoryW is chdir, so it gets this too. What the title creates is open to every user (open_to_all below).
// With chdir allowed nothing is resolved: relative paths reach the kernel as they are, against the directory chdir made current.
#include "nx_os.h"

#if defined(NXRT_PS5)

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>

#include "ps5platform/klog.h"

extern "C" {
int __real_open(const char* path, int flags, ...);
FILE* __real_fopen(const char* path, const char* mode);
FILE* __real_freopen(const char* path, const char* mode, FILE* stream);
int __real_stat(const char* path, struct stat* st);
int __real_lstat(const char* path, struct stat* st);
int __real_chmod(const char* path, mode_t mode);
int __real_truncate(const char* path, off_t length);
int __real_utimes(const char* path, const struct timeval times[2]);
int __real_mkdir(const char* path, mode_t mode);
int __real_rmdir(const char* path);
int __real_unlink(const char* path);
int __real_remove(const char* path);
int __real_rename(const char* from, const char* to);
int __real_chdir(const char* path);
int ps5_access(const char* path, int mode);
DIR* ps5_opendir(const char* path);
char* ps5_realpath(const char* path, char* resolved);
char* ps5_getcwd(char* buffer, size_t size);
int ps5_openat(int dir, const char* path, int flags, ...);
int ps5_unlinkat(int dir, const char* path, int flags);
int ps5_fchmodat(int dir, const char* path, mode_t mode, int flags);
int ps5_utimensat(int dir, const char* path, const struct timespec times[2], int flags);
int ps5_statvfs(const char* path, struct statvfs* out);
ssize_t ps5_readlink(const char* path, char* buf, size_t size);
int ps5_symlink(const char* target, const char* path);
int ps5_link(const char* from, const char* to);
int ps5_mkstemp(char* path_template);
}

namespace {

// The shim's working directory: an absolute path with no trailing slash, or null when the kernel's is the one. Set rarely (at start),
// read by every path call: published as a pointer, and an old string is kept rather than freed under a reader.
std::atomic<const std::string*> g_cwd{nullptr};
std::mutex g_set_mu;

// A path the kernel resolves the same way the shim means it: a relative one joined to the shim's directory, if it has one.
struct Resolved {
    std::string buf;
    const char* path;
    explicit Resolved(const char* p) : path(p) {
        const std::string* cwd = g_cwd.load(std::memory_order_acquire);
        if (!cwd || !p || p[0] == '/' || p[0] == '\0') return;
        while (p[0] == '.' && p[1] == '/') p += 2;   // "./x"
        buf = *cwd;
        if (!(p[0] == '.' && p[1] == '\0')) {
            buf += '/';
            buf += p;
        }
        path = buf.c_str();
    }
};

bool same_file(const struct stat& a, const struct stat& b) { return a.st_dev == b.st_dev && a.st_ino == b.st_ino; }

// What the title makes in its folder (saves, the pipeline cache, screenshots) stays replaceable from outside it: a file the title creates
// is owned by the title's own user, and the tools that copy a new save or a backup in run as another. So files are made 0666 and folders
// 0777 (the kernel applies no mask to a title: ps5platform/libc.h), and a file the title opens for writing that lacks it is given it.
constexpr mode_t kFileMode = 0666, kDirMode = 0777;
void open_to_all(int fd) {
    struct stat st {};
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & kFileMode) != kFileMode) fchmod(fd, (st.st_mode & 07777) | kFileMode);
}

bool set_current_directory(const char* path) {
    if (!path || !*path) {
        errno = ENOENT;
        return false;
    }
    std::lock_guard<std::mutex> lk(g_set_mu);
    const Resolved where(path);   // relative to the shim's directory, if it has one
    if (__real_chdir(where.path) == 0) {
        g_cwd.store(nullptr, std::memory_order_release);   // the old string is kept: a reader may hold it
        return true;
    }
    const int refused = errno;
    struct stat target {}, here {};
    if (__real_stat(where.path, &target) != 0 || !S_ISDIR(target.st_mode)) {
        errno = refused;
        return false;
    }
    if (__real_stat(".", &here) == 0 && same_file(here, target)) {   // the kernel's directory is that folder already
        g_cwd.store(nullptr, std::memory_order_release);
        return true;
    }
    std::string abs = where.path;
    if (abs[0] != '/') {   // relative to a kernel directory the title cannot name: ask the platform layer where "." is
        char cwd[1024];
        if (!ps5_getcwd(cwd, sizeof cwd)) {
            errno = refused;
            return false;
        }
        abs = std::string(cwd) + (cwd[1] ? "/" : "") + abs;
    }
    char canonical[1024];   // "..", "." and "//" resolved by name (the folder exists: stat said so), so getcwd answers a plain path
    if (ps5_realpath(abs.c_str(), canonical)) abs = canonical;
    while (abs.size() > 1 && abs.back() == '/') abs.pop_back();
    g_cwd.store(new std::string(abs), std::memory_order_release);
    const std::string line = "[nxrt] chdir(\"" + abs + "\") refused (errno " + std::to_string(refused) +
                             "): the shim resolves relative paths against it instead\n";
    sceKernelDebugOutText(0, line.c_str());
    return true;
}

}  // namespace

extern "C" {

int __wrap_open(const char* path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    const int fd = __real_open(Resolved(path).path, flags, mode | kFileMode);
    if (fd >= 0 && (flags & (O_WRONLY | O_RDWR))) open_to_all(fd);
    return fd;
}
FILE* __wrap_fopen(const char* path, const char* mode) { return __real_fopen(Resolved(path).path, mode); }
FILE* __wrap_freopen(const char* path, const char* mode, FILE* stream) { return __real_freopen(Resolved(path).path, mode, stream); }
int __wrap_stat(const char* path, struct stat* st) { return __real_stat(Resolved(path).path, st); }
int __wrap_lstat(const char* path, struct stat* st) { return __real_lstat(Resolved(path).path, st); }
int __wrap_chmod(const char* path, mode_t mode) { return __real_chmod(Resolved(path).path, mode); }
int __wrap_truncate(const char* path, off_t length) { return __real_truncate(Resolved(path).path, length); }
int __wrap_utimes(const char* path, const struct timeval times[2]) { return __real_utimes(Resolved(path).path, times); }
int __wrap_mkdir(const char* path, mode_t mode) { return __real_mkdir(Resolved(path).path, mode | kDirMode); }
int __wrap_rmdir(const char* path) { return __real_rmdir(Resolved(path).path); }
int __wrap_unlink(const char* path) { return __real_unlink(Resolved(path).path); }
int __wrap_remove(const char* path) { return __real_remove(Resolved(path).path); }
int __wrap_rename(const char* from, const char* to) { return __real_rename(Resolved(from).path, Resolved(to).path); }
int __wrap_access(const char* path, int mode) { return ps5_access(Resolved(path).path, mode); }
DIR* __wrap_opendir(const char* path) { return ps5_opendir(Resolved(path).path); }
char* __wrap_realpath(const char* path, char* resolved) { return ps5_realpath(Resolved(path).path, resolved); }
int __wrap_chdir(const char* path) { return set_current_directory(path) ? 0 : -1; }

// The *at calls resolve a relative path against the shim's directory only when they are given the working directory (AT_FDCWD); against
// a directory descriptor the platform layer resolves them itself. libc++'s std::filesystem makes these (remove_all, permissions,
// last_write_time, space, read_symlink, create_symlink, create_hard_link); each goes to the platform layer's version, which a title may use.
static const char* at(int dir, const char* path, Resolved& r) { return dir == AT_FDCWD ? r.path : path; }

int __wrap_openat(int dir, const char* path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    Resolved r(dir == AT_FDCWD ? path : nullptr);
    const int fd = ps5_openat(dir, at(dir, path, r), flags, mode | kFileMode);
    if (fd >= 0 && (flags & (O_WRONLY | O_RDWR))) open_to_all(fd);
    return fd;
}
int __wrap_unlinkat(int dir, const char* path, int flags) {
    Resolved r(dir == AT_FDCWD ? path : nullptr);
    return ps5_unlinkat(dir, at(dir, path, r), flags);
}
int __wrap_fchmodat(int dir, const char* path, mode_t mode, int flags) {
    Resolved r(dir == AT_FDCWD ? path : nullptr);
    return ps5_fchmodat(dir, at(dir, path, r), mode, flags);
}
int __wrap_utimensat(int dir, const char* path, const struct timespec times[2], int flags) {
    Resolved r(dir == AT_FDCWD ? path : nullptr);
    return ps5_utimensat(dir, at(dir, path, r), times, flags);
}
int __wrap_statvfs(const char* path, struct statvfs* out) { return ps5_statvfs(Resolved(path).path, out); }
ssize_t __wrap_readlink(const char* path, char* buf, size_t size) { return ps5_readlink(Resolved(path).path, buf, size); }
int __wrap_symlink(const char* target, const char* path) { return ps5_symlink(target, Resolved(path).path); }   // the target stays as given
int __wrap_link(const char* from, const char* to) { return ps5_link(Resolved(from).path, Resolved(to).path); }

// The template is a path too, and the caller reads the file's name back from it: the X's are filled in the resolved copy, then copied
// back into the caller's own (the resolved path ends with the caller's relative one).
int __wrap_mkstemp(char* path_template) {
    Resolved r(path_template);
    if (r.path == path_template) {
        const int fd = ps5_mkstemp(path_template);
        if (fd >= 0) open_to_all(fd);   // mkstemp makes it 0600; a file renamed over a setting or a save must stay open to all
        return fd;
    }
    std::string full = r.path;
    const int fd = ps5_mkstemp(full.data());
    if (fd >= 0) open_to_all(fd);
    // Only the trailing X's change, and both strings end with them ("./" may lead the caller's and not the resolved one).
    size_t xs = 0;
    for (size_t n = strlen(path_template); xs < n && path_template[n - 1 - xs] == 'X';) ++xs;
    if (fd >= 0 && full.size() >= xs) memcpy(path_template + strlen(path_template) - xs, full.data() + full.size() - xs, xs);
    return fd;
}

char* __wrap_getcwd(char* buffer, size_t size) {
    const std::string* cwd = g_cwd.load(std::memory_order_acquire);
    if (!cwd) return ps5_getcwd(buffer, size);
    if (!buffer) {   // POSIX's allocating form, as ps5_getcwd has it
        if (size < cwd->size() + 1) size = cwd->size() + 1;
        buffer = static_cast<char*>(malloc(size));
        if (!buffer) {
            errno = ENOMEM;
            return nullptr;
        }
    } else if (size == 0) {
        errno = EINVAL;
        return nullptr;
    } else if (size < cwd->size() + 1) {
        errno = ERANGE;
        return nullptr;
    }
    memcpy(buffer, cwd->c_str(), cwd->size() + 1);
    return buffer;
}

}  // extern "C"

#endif  // NXRT_PS5
