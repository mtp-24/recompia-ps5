// SPDX-License-Identifier: GPL-3.0-or-later
// Thread CPU table ([diag] thread_cpu): with every frame summary of the hitch monitor, one log line that says which threads of this process
// used the processor since the previous summary. Threads are taken from the system's list of this process, so driver, audio-engine and
// other threads the runtime never named are counted too; the names are those of log_set_thread_name. Nothing runs between two summaries.
#pragma once
#include <string>
#include <vector>

namespace nxrt::diag {

// Called from the hitch monitor's summary tick (one thread at a time).
void thread_cpu_tick();
// The calling thread records its own CPU time where the host cannot read another thread's (nx_os.h nxos_publish_thread_cpu; nothing on
// Windows). Any thread, from a busy path every so often.
void thread_cpu_publish();

// The last tick's figures (the benchmark, src/diag/bench.cpp, on the same thread right after the tick): every entry, busiest first, in ms
// of CPU per second of wall time. Empty before the second tick, or with [diag] thread_cpu off.
struct ThreadCpuRow {
    std::string label;               // the thread's name ("tid <id>" without one); threads of one name are one row
    unsigned count = 0;
    double ms_per_s = 0;
};
struct ThreadCpuSample {
    double seconds = 0;              // 0: no sample
    double process_ms_per_s = 0, threads_ms_per_s = 0;
    std::vector<ThreadCpuRow> rows;
};
const ThreadCpuSample& thread_cpu_last();

}  // namespace nxrt::diag
