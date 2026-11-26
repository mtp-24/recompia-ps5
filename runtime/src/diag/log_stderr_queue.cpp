// SPDX-License-Identifier: GPL-3.0-or-later
// The log's queued stderr (log_stderr_queue.h). One mutex guards the queue; the writer takes up to kBatch bytes of lines at a time and
// writes them outside the lock, so a logging thread only ever waits for a push, or for room when kMaxQueued bytes wait (a log that
// outruns the channel for that long: the old behaviour, every line kept).
#include "log_stderr_queue.h"

#include "nxrt/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

namespace nxrt::log_stderr {
namespace {

constexpr size_t kMaxQueued = 2u << 20;   // ~80 s of the PS5 kernel log's rate; the play log averages ~3 KB/s, its bursts ~200 KB
constexpr size_t kBatch = 16u << 10;      // bytes handed to one fwrite: whole lines, the platform reader splits them again
constexpr uint64_t kChannelRate = 25000;   // bytes per second the channel's reader empties (the PS5 kernel log, header)
constexpr uint64_t kChannelBuffer = 64u << 10;   // bytes the channel holds once fwrite returned (the pipe)

struct Queue {
    std::mutex m;
    std::condition_variable work, room;
    std::deque<std::string> lines;
    size_t queued = 0;                    // bytes in `lines`
    bool started = false, failed = false;
};
// Bytes in the queue and in the batch being written. Outside Queue, constant-initialised: pending() must not construct the queue (the
// title's end may run on a thread that faulted inside the allocator).
std::atomic<size_t> g_pending{0};
// The steady clock's time (microseconds) at which the channel is estimated empty. Same rules as g_pending.
std::atomic<uint64_t> g_empty_at_us{0};
uint64_t now_us() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
Queue& queue() {
    static Queue* q = new Queue;   // never destroyed: threads log during static destruction too
    return *q;
}

void run() {
    log_set_thread_name("log-stderr");
    Queue& q = queue();
    std::string batch;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(q.m);
            q.work.wait(lk, [&] { return !q.lines.empty(); });
            batch.clear();
            while (!q.lines.empty() && (batch.empty() || batch.size() + q.lines.front().size() <= kBatch)) {
                batch += q.lines.front();
                q.queued -= q.lines.front().size();
                q.lines.pop_front();
            }
        }
        q.room.notify_all();
        std::fwrite(batch.data(), 1, batch.size(), stderr);
        std::fflush(stderr);
        const uint64_t now = now_us();
        const uint64_t at = std::max(g_empty_at_us.load(std::memory_order_relaxed), now) + batch.size() * 1000000 / kChannelRate;
        g_empty_at_us.store(std::min(at, now + kChannelBuffer * 1000000 / kChannelRate), std::memory_order_relaxed);
        g_pending.fetch_sub(batch.size(), std::memory_order_release);
    }
}

}  // namespace

void write(std::string line) {
    Queue& q = queue();
    std::unique_lock<std::mutex> lk(q.m);
    if (!q.started) {
        q.started = true;
        try {
            std::thread(run).detach();
        } catch (...) {
            q.failed = true;
        }
    }
    if (q.failed) {
        std::fwrite(line.data(), 1, line.size(), stderr);
        return;
    }
    q.room.wait(lk, [&] { return q.queued == 0 || q.queued + line.size() <= kMaxQueued; });
    q.queued += line.size();
    g_pending.fetch_add(line.size(), std::memory_order_relaxed);
    q.lines.push_back(std::move(line));
    lk.unlock();
    q.work.notify_one();
}

size_t pending() { return g_pending.load(std::memory_order_acquire); }

uint32_t drain_ms() {
    const uint64_t at = g_empty_at_us.load(std::memory_order_relaxed), now = now_us();
    return at > now ? static_cast<uint32_t>((at - now + 999) / 1000) : 0;
}

}  // namespace nxrt::log_stderr
