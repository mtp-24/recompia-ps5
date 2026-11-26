// SPDX-License-Identifier: GPL-3.0-or-later
// Memory guard: a background thread polls the process's private commit (PrivateUsage); past the limit it calls the
// on_exceed callback (default: write the report file, flush, TerminateProcess(3)). The footprint is logged every 30 s; one warning at 75% of the limit.
// The report goes to crash_report_path() (the crash report's file name): reason "memory limit", the footprint, every gauge, the last 30 s of frame times.
// Config: [memory] limit_gb (default 8) / env NXRT_MEMORY_LIMIT_GB; [memory] poll_ms (250).
//
// A host with memory pools of its own (the PS5's direct and flexible memory and page-table units: nxos_host_pools in src/os/nx_os.h) can
// run out of one long before the footprint reaches the limit. There the guard also ends the run when a pool's free amount falls below its
// floor ([memory] floor_<pool id>: MiB of memory, or page-table units; the host gives the defaults), before an allocation is refused: the
// same report with reason "memory floor", exit code 3. And every [memory] census_s seconds (default 5 on such a host, 0 = off) it logs
// one census line instead of the 30 s footprint line: every pool, then the gauges [memory] census_gauges names (a comma list).
#pragma once
#include <cstdint>
#include <string>

namespace nxrt {

struct MemGuardOptions {
    uint64_t limit_bytes = 0;   // 0: read [memory] limit_gb from the config (default 8 GB)
    uint32_t poll_ms = 0;       // 0: [memory] poll_ms (default 250)
    // Called once from the guard thread when the footprint exceeds the limit (it must not call memguard_stop: that joins this thread). Null = default (terminate the process).
    void (*on_exceed)(uint64_t footprint, uint64_t limit, void* user) = nullptr;
    void* user = nullptr;
};

uint64_t memguard_footprint();       // bytes of private commit of this process (0 if the query fails)
// Private commit includes the video memory a process has allocated (WDDM keeps a commit charge for it). The guard is about host memory, so it
// subtracts what this function returns (the GPU's dedicated usage of this process; the Vulkan device sets it). Null: no subtraction.
// Without it a game at 4K, with 5 GB of textures and render targets in video memory, ran into the 8 GB limit with only 3 GB of host memory.
void memguard_set_discount(uint64_t (*gpu_bytes)());
uint64_t memguard_footprint_host();  // memguard_footprint() minus the discount (what the guard compares with the limit)
double memguard_limit_gb(const char* env_text);   // positive number or 8.0
void memguard_start(const MemGuardOptions& opt = {});
// The host's pools now, as the census line shows them ("" on a host without pools): for other lines that want them (start-up stages).
std::string memguard_pools_text();
void memguard_stop();                // joins the guard thread

}  // namespace nxrt
