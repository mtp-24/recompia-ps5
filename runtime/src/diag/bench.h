// SPDX-License-Identifier: GPL-3.0-or-later
// Benchmark (nxrt/perf_report.h bench_on, src/diag/bench.cpp): the hooks the hitch monitor (gauge.cpp) drives. Nothing here runs with
// [bench] seconds = 0 (the default).
#pragma once
#include <cstdint>

namespace nxrt::diag {

// Every presented frame, on the presenting thread (soak_note_frame), with its QueryPerformanceCounter tick: the frame's interval and its
// work (the interval less the frame limiter's wait) go into two cumulative histograms. A few relaxed adds, no lock, no allocation.
void bench_frame(uint64_t qpc_ticks);
// The hitch monitor's summary tick (its own thread), after the thread CPU table's: starts the measurement, closes a window, and writes the
// results when the last window is in.
void bench_tick(double period_s);

}  // namespace nxrt::diag
