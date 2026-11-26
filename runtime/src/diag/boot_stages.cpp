// SPDX-License-Identifier: GPL-3.0-or-later
// Start-up stages (declared in nxrt/diag.h): the milestones of a run on its way into the game, one log line each, and the stage watchdog.
//
// Each stage is named once by the code that reaches it: the game's boot code (runtime up, modules loaded, guest entered), the NVN front
// end (the guest's first nvnBootstrapLoader: its loader has relocated the modules, its graphics start-up has begun), the present path (the
// first presented frame) and the game layer (a screen of its own). The line carries the seconds since the log started, the seconds
// since the stage before, and the host's memory pools where it has any (memguard_pools_text: the PS5's direct and flexible memory and
// page-table units), so a run that stops between two stages says where, and a run that fails at the memory floor says what each stage cost.
//
// The thread below starts with the first stage when either key asks for it:
//   [boot] stage_timeout_s > 0: no new stage within that many seconds of the last one ends the run (exit code 70) with the thread dump.
//     It stops counting once [boot] end_at_stage is reached.
//   [boot] end_at_stage = NAME: [boot] end_after_s seconds (default 10) after the stage NAME the run ends (exit code 0): a run with nobody
//     at the controller stops where it was asked to.
//   [boot] shots_dir = DIR: a screenshot of the next presented frame at each stage (DIR/<n>-<stage>.png) and every [boot] shot_every_s
//     seconds (DIR/t<seconds>.png), at most [boot] shots_max (default 30) files, so a run nobody watches shows where it was. The folder is
//     made if missing. A stage before the graphics are up has nothing to capture: no file. Requests come from this thread only.
// The end is TerminateProcess, which ends a PS5 title through the shell (os_posix_thread.cpp).
#include "nxrt/diag.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/memguard.h"
#include "nxrt/screenshot.h"

namespace nxrt {
namespace {

using Clock = std::chrono::steady_clock;

struct Stages {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> seen;   // in the order reached
    std::string last = "start";
    Clock::time_point last_at = Clock::now();
    double last_s = 0;               // log_elapsed() at the last stage
    bool started = false;            // the thread runs
    double timeout_s = 0;
    std::string end_at;
    double end_after_s = 10;
    bool end_armed = false;          // end_at reached: the run ends at end_due
    Clock::time_point end_due;
    std::string shots_dir;           // absolute; empty: no screenshots
    double shot_every_s = 0;
    int shots_max = 30, shots_taken = 0;
    std::vector<std::string> shots_wanted;   // file names, taken by the thread
    Clock::time_point next_shot;
};

// Never destroyed: the thread holds it until the process ends.
Stages& st() {
    static Stages* s = new Stages;
    return *s;
}

// The lines below take the log's lock and the thread dump takes the registry's: should a stuck thread hold one, a second thread ends
// the run 20 s later without them (on the PS5 with no lock at all; elsewhere TerminateProcess still flushes stdio first).
[[noreturn]] void end_run(int code, const std::string& why, bool dump) {
    end_process_after(code, 20);
    const std::string pools = memguard_pools_text();
    if (dump) NXLOG_E("boot", "%s; the threads:\n%s", why.c_str(), diag_thread_dump().c_str());
    else if (code) NXLOG_E("boot", "%s", why.c_str());
    else NXLOG_I("boot", "%s", why.c_str());
    if (!pools.empty()) NXLOG_I("boot", "memory at the end: %s", pools.c_str());
    log_flush();
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    for (;;) {}
}

// The next screenshot asked for, while the cap allows: one request a poll (the renderer takes one per presented frame). A request that
// cannot be made (no frame yet, one still pending, or an HDR one still converting on its worker, a 4K one for seconds) is tried
// again at each poll for up to 10 s, then dropped (two stages a moment apart, 'first prompt' and 'title screen', both get theirs). Called with lk held; the request
// is made without it, since the present path names a stage (boot_stage takes the same lock) while it may hold the renderer's.
void take_shot(Stages& s, Clock::time_point now, std::unique_lock<std::mutex>& lk) {
    static int retried = 0;
    if (s.shots_dir.empty()) return;
    if (s.shot_every_s > 0 && now >= s.next_shot && s.shots_taken + static_cast<int>(s.shots_wanted.size()) < s.shots_max) {
        s.next_shot = now + std::chrono::milliseconds(static_cast<int64_t>(s.shot_every_s * 1000));
        s.shots_wanted.push_back("t" + std::to_string(static_cast<long long>(log_elapsed())) + ".png");
    }
    if (s.shots_wanted.empty() || s.shots_taken >= s.shots_max) return;
    const std::string path = s.shots_dir + "/" + s.shots_wanted.front();
    lk.unlock();
    const bool asked = screenshot::request(path.c_str(), true);
    lk.lock();
    constexpr int kTries = 40;   // polls of 250 ms
    if (!asked && ++retried < kTries) return;
    if (asked) ++s.shots_taken;
    const int taken = s.shots_taken, most = s.shots_max;
    retried = 0;
    s.shots_wanted.erase(s.shots_wanted.begin());
    lk.unlock();   // the log takes its own lock: not under the stage lock, which the present path takes to name a stage
    if (asked) NXLOG_I("boot", "screenshot %s (%d of at most %d)", path.c_str(), taken, most);
    else NXLOG_D("boot", "screenshot %s: nothing to capture", path.c_str());
    lk.lock();
}

void run() {
    log_set_thread_name("boot-stages");
    Stages& s = st();
    std::unique_lock<std::mutex> lk(s.m);
    for (;;) {
        s.cv.wait_for(lk, std::chrono::milliseconds(250));
        const Clock::time_point now = Clock::now();
        take_shot(s, now, lk);
        if (s.end_armed && now >= s.end_due) {
            char why[256];
            std::snprintf(why, sizeof why, "ending the run %.0f s after the stage '%s' ([boot] end_at_stage, end_after_s)", s.end_after_s, s.end_at.c_str());
            lk.unlock();
            end_run(0, why, false);
        }
        if (!s.end_armed && s.timeout_s > 0 && std::chrono::duration<double>(now - s.last_at).count() >= s.timeout_s) {
            char why[256];
            std::snprintf(why, sizeof why, "stage watchdog: no new stage within %.0f s of '%s' ([boot] stage_timeout_s): ending the run", s.timeout_s,
                          s.last.c_str());
            lk.unlock();
            end_run(70, why, true);
        }
    }
}

// The settings, read once at the first stage before the stage lock is taken (config and the file system take locks of their own).
struct Settings {
    double timeout_s = 0, end_after_s = 10, shot_every_s = 0;
    std::string end_at, shots_dir;   // shots_dir: absolute, made; empty: no screenshots
    int shots_max = 30;
};
const Settings& settings() {
    static const Settings v = [] {
        Settings r;
        r.timeout_s = config_get_double("boot", "stage_timeout_s", 0.0);
        r.end_at = config_get_str("boot", "end_at_stage", "");
        r.end_after_s = config_get_double("boot", "end_after_s", 10.0);
        if (!(r.end_after_s >= 0)) r.end_after_s = 10.0;
        if (const std::string dir = config_get_str("boot", "shots_dir", ""); !dir.empty()) {
            std::error_code ec;
            const std::filesystem::path abs = std::filesystem::absolute(dir, ec);
            if (!ec) std::filesystem::create_directories(abs, ec);
            if (ec) {
                NXLOG_W("boot", "screenshots: the folder %s cannot be made (%s): none are taken", dir.c_str(), ec.message().c_str());
            } else {
                r.shots_dir = abs.string();
                r.shot_every_s = config_get_double("boot", "shot_every_s", 0.0);
                r.shots_max = static_cast<int>(config_get_int("boot", "shots_max", 30));
                NXLOG_I("boot", "screenshots: at each stage%s into %s, at most %d", r.shot_every_s > 0 ? " and every few seconds" : "",
                        r.shots_dir.c_str(), r.shots_max);
            }
        }
        if (r.timeout_s > 0 || !r.end_at.empty() || !r.shots_dir.empty()) {
            std::string what = r.timeout_s > 0 ? "at most " + std::to_string(static_cast<long long>(r.timeout_s)) + " s per stage" : "no stage limit";
            if (!r.end_at.empty()) what += "; the run ends " + std::to_string(static_cast<long long>(r.end_after_s)) + " s after '" + r.end_at + "'";
            NXLOG_I("boot", "stage watchdog: %s", what.c_str());
            if (r.timeout_s > 0 && r.end_at.empty())
                NXLOG_W("boot", "stage watchdog: no [boot] end_at_stage, so the run ends %.0f s after its last stage even when it is well",
                        r.timeout_s);
        }
        return r;
    }();
    return v;
}

}  // namespace

void boot_stage(const char* name) {
    if (!name || !*name) return;
    Stages& s = st();
    {
        std::lock_guard<std::mutex> lk(s.m);
        for (const std::string& n : s.seen)
            if (n == name) return;
    }
    const Settings& cfg = settings();                  // the first call reads the settings, outside the lock
    const std::string pools = memguard_pools_text();   // outside the lock: it asks the kernel, which may take a moment
    const double now_s = log_elapsed();
    size_t number = 0;
    double since = 0;
    std::string before;
    bool start_thread = false, ends = false;
    {
        std::lock_guard<std::mutex> lk(s.m);
        for (const std::string& n : s.seen)   // a second thread may have named it meanwhile
            if (n == name) return;
        s.seen.emplace_back(name);
        number = s.seen.size();
        since = now_s - s.last_s;
        before = s.last;
        s.last = name;
        s.last_at = Clock::now();
        s.last_s = now_s;
        if (!s.started) {
            s.started = true;
            s.timeout_s = cfg.timeout_s;
            s.end_at = cfg.end_at;
            s.end_after_s = cfg.end_after_s;
            s.shots_dir = cfg.shots_dir;
            s.shot_every_s = cfg.shot_every_s;
            s.shots_max = cfg.shots_max;
            s.next_shot = Clock::now() + std::chrono::milliseconds(static_cast<int64_t>(std::max(0.0, s.shot_every_s) * 1000));
            start_thread = s.timeout_s > 0 || !s.end_at.empty() || !s.shots_dir.empty();
        }
        if (!s.shots_dir.empty()) {
            std::string file = std::to_string(number) + "-" + name + ".png";
            for (char& c : file)
                if (c == ' ' || c == '/' || c == '\\') c = '-';
            s.shots_wanted.push_back(std::move(file));
        }
        if (!s.end_at.empty() && s.end_at == name) {
            s.end_armed = true;
            s.end_due = Clock::now() + std::chrono::milliseconds(static_cast<int64_t>(s.end_after_s * 1000));
            ends = true;
        }
    }
    s.cv.notify_all();
    NXLOG_I("boot", "stage %zu '%s' at %.1f s (%.1f s after '%s')%s%s", number, name, now_s, since, before.c_str(), pools.empty() ? "" : ": ",
            pools.c_str());
    if (ends) NXLOG_I("boot", "the run ends in %.0f s ([boot] end_at_stage '%s')", cfg.end_after_s, name);
    if (start_thread) {
        try {
            std::thread(run).detach();
        } catch (const std::system_error&) {
            NXLOG_E("boot", "the stage thread could not be started: no stage watchdog, end or screenshots");
        }
    }
}

bool boot_stage_reached(const char* name) {
    if (!name) return false;
    Stages& s = st();
    std::lock_guard<std::mutex> lk(s.m);
    for (const std::string& n : s.seen)
        if (n == name) return true;
    return false;
}

}  // namespace nxrt
