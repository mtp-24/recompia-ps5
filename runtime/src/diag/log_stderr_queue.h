// SPDX-License-Identifier: GPL-3.0-or-later
// The log's stderr on a host whose stderr is the log channel (facts::kLogIsStderr: the PS5 title, whose stderr is a pipe a platform
// thread empties into the kernel log at about 25 KB/s). A line is queued and a thread of its own writes it, so a burst of lines never
// blocks the thread that logs: a blocked pipe writer only wakes when the reader has emptied the whole 64 KiB pipe, which held the game
// thread 2.7 s the first time the PC's shop list was built (~350 journal lines in a millisecond). Used by diag/log.cpp only.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace nxrt::log_stderr {

// Queues one line (its '\n' included) for stderr, in call order. Waits only while kMaxQueued bytes are already waiting, which keeps
// every line and bounds the memory. Falls back to writing at once if the writer thread cannot be started.
void write(std::string line);

// Bytes queued and not yet written to stderr. Lock-free: the title's end reads it while other threads may hold any lock.
size_t pending();

// Milliseconds until the bytes already written to stderr have left the channel: the pipe holds up to 64 KiB, emptied at about 25 KB/s,
// estimated from what the writer wrote and when. Lock-free, as pending().
uint32_t drain_ms();

}  // namespace nxrt::log_stderr
