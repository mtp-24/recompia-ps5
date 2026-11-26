// M3 preparation: which folders can the title write? The game needs one for its saves, the pipeline cache and logs
// (docs/ps5/DESIGN.md section 1), and a title cannot see /data (docs/ps5/GATES.md condition 8).
//
// For each candidate folder: stat it, and when it exists and is a folder, try in order
//   - create a probe file (O_CREAT | O_EXCL, a name no one else uses), write 64 KiB of a pattern, fsync, close;
//   - read it back and compare;
//   - rename it within the folder (the runtime writes its caches atomically: a temporary name, then a rename), read it again;
//   - create and remove a subfolder (saves live in one);
//   - delete the file.
// A folder counts as writable when every step works. The probe's names are fixed (.recompia-probe, .recompia-probe.tmp,
// .recompia-probe.d): any left by an earlier run killed half way are removed first, and everything is removed again after the steps,
// whatever failed; it writes nothing else. A folder that does not exist is
// only reported, never created. statvfs's free space is logged for the folders that answer it.
//
// The candidates: /app0 (the title's own folder, /data/homebrew/<TID>: where docs/ps5/DESIGN.md section 3 allows writes), the
// title's download and temporary data mounts /download0 and /temp0, and /data only to confirm that it is not visible (stat only: nothing
// is ever written there by this title). The savedata API (sceSaveData) is not tried: Pit Stop does not use it (it keeps saves in the
// title's own folder) and the payload SDK has no stub for it.
//
// Lines start "[recompia-ps5 M3paths]"; one "PATH <folder> ..." line per candidate and "M3PATHS RESULT: writable=<list>" last.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "title_common.h"

#define PROBE_BYTES (64u * 1024u)

static unsigned char pattern[PROBE_BYTES], readback[PROBE_BYTES];

static int write_file(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, pattern, sizeof pattern);
    int err = n == (ssize_t)sizeof pattern ? 0 : (n < 0 ? -errno : -EIO);
    if (!err && fsync(fd) != 0) err = -errno;
    if (close(fd) != 0 && !err) err = -errno;
    return err;
}

static int read_back(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    memset(readback, 0, sizeof readback);
    ssize_t n = read(fd, readback, sizeof readback);
    int err = n == (ssize_t)sizeof readback ? 0 : (n < 0 ? -errno : -EIO);
    close(fd);
    if (!err && memcmp(pattern, readback, sizeof pattern) != 0) err = -EILSEQ;
    return err;
}

// One step's outcome for the result line: "ok", "-" (not tried), or the errno's number and name. Each step gets its own buffer:
// strerror may answer from one static buffer, so two failures in one line would otherwise print the same text.
static void step_text(char *out, size_t cap, int v) {
    if (v == 0) snprintf(out, cap, "ok");
    else if (v == 1) snprintf(out, cap, "-");
    else snprintf(out, cap, "errno %d (%s)", -v, strerror(-v));
}

// Removes the probe's names if they exist, whatever made them (this run, or a run killed before its clean-up). Returns how many of them
// are still there afterwards; a name whose stat fails with anything but ENOENT counts as still there.
static int clean(const char *file, const char *renamed, const char *sub) {
    unlink(file);
    unlink(renamed);
    rmdir(sub);
    int left = 0;
    const char *names[3] = {file, renamed, sub};
    for (int i = 0; i < 3; i++) {
        struct stat st;
        if (stat(names[i], &st) == 0 || errno != ENOENT) left++;
    }
    return left;
}

// Probes one folder; returns 1 when a file can be created, written, read back, renamed and deleted there and a subfolder made and
// removed, with nothing left behind.
static int probe(const char *dir, int stat_only) {
    struct stat st;
    if (stat(dir, &st) != 0) {
        say("PATH %s: stat failed: errno %d (%s)", dir, errno, strerror(errno));
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        say("PATH %s: not a folder (mode %#o)", dir, (unsigned)st.st_mode);
        return 0;
    }
    struct statvfs vfs;
    unsigned long long free_mib = 0;
    int have_vfs = statvfs(dir, &vfs) == 0;
    if (have_vfs) free_mib = (unsigned long long)vfs.f_bavail * vfs.f_frsize >> 20;
    if (stat_only) {
        say("PATH %s: a folder (mode %#o), free %llu MiB%s; not written (stat only)", dir, (unsigned)st.st_mode, free_mib,
            have_vfs ? "" : " (statvfs failed)");
        return 0;
    }
    // Fixed names, so a run killed half way leaves names the next run removes first.
    char file[256], renamed[256], sub[256];
    snprintf(file, sizeof file, "%s/.recompia-probe.tmp", dir);
    snprintf(renamed, sizeof renamed, "%s/.recompia-probe", dir);
    snprintf(sub, sizeof sub, "%s/.recompia-probe.d", dir);
    int stale = clean(file, renamed, sub);
    uint64_t t0 = now_ns();
    int w = stale ? 1 : write_file(file);
    int r = w == 0 ? read_back(file) : 1;
    int mv = w == 0 ? (rename(file, renamed) == 0 ? 0 : -errno) : 1;
    int r2 = mv == 0 ? read_back(renamed) : 1;
    int del = mv == 0 ? (unlink(renamed) == 0 ? 0 : -errno) : 1;
    int md = stale ? 1 : (mkdir(sub, 0755) == 0 ? 0 : -errno);
    int rd = md == 0 ? (rmdir(sub) == 0 ? 0 : -errno) : 1;
    double ms = (double)(now_ns() - t0) / 1e6;
    int left = clean(file, renamed, sub);   // whatever failed above
    char tw[48], tr[48], tmv[48], tr2[48], tdel[48], tmd[48], trd[48];
    step_text(tw, sizeof tw, w);
    step_text(tr, sizeof tr, r);
    step_text(tmv, sizeof tmv, mv);
    step_text(tr2, sizeof tr2, r2);
    step_text(tdel, sizeof tdel, del);
    step_text(tmd, sizeof tmd, md);
    step_text(trd, sizeof trd, rd);
    say("PATH %s: %swrite=%s read=%s rename=%s reread=%s delete=%s mkdir=%s rmdir=%s; %s; free %llu MiB%s; %.1f ms", dir,
        stale ? "STALE PROBE NAMES COULD NOT BE REMOVED, nothing tried; " : "", tw, tr, tmv, tr2, tdel, tmd, trd,
        left ? "LEFT SOMETHING BEHIND" : "nothing left behind", free_mib, have_vfs ? "" : " (statvfs failed)", ms);
    return !stale && w == 0 && r == 0 && mv == 0 && r2 == 0 && del == 0 && md == 0 && rd == 0 && !left;
}

int main(void) {
    title_init("recompia-ps5 M3paths");
    log_system();
    for (unsigned i = 0; i < PROBE_BYTES; i++) pattern[i] = (unsigned char)(i * 131u + 7u);
    static const struct {
        const char *dir;
        int stat_only;
    } candidates[] = {{"/app0", 0}, {"/download0", 0}, {"/temp0", 0}, {"/data", 1}};
    char writable[256] = "";
    for (unsigned i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        if (probe(candidates[i].dir, candidates[i].stat_only)) {
            if (writable[0]) strncat(writable, ",", sizeof writable - strlen(writable) - 1);
            strncat(writable, candidates[i].dir, sizeof writable - strlen(writable) - 1);
        }
    }
    say("M3PATHS RESULT: writable=%s", writable[0] ? writable : "none");
    return 0;
}
