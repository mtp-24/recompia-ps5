// SPDX-License-Identifier: GPL-3.0-or-later
// Memory census (src/mem/census.cpp): gauges (nxrt/gauge.h, read by the soak sampler) that say what a host would have to hold for the
// guest, for porting decisions: guest pages touched (resident or compressed), split by the GPU memory pools and by the pool ranges imported
// into the GPU API, the stack and kernel regions, plus the process' threads, host stacks and footprint where the host can tell (macOS).
//
//   census.guest_resident            guest pages touched, heap alias views left out (they show the same pages again)
//   census.guest_resident_pools      ... inside a pool             census.guest_resident_imported   ... inside an imported range
//   census.guest_resident_heap / _stack / _kernel                    ... inside those regions of the layout
//   census.pool_bytes                the live pools' size          census.pool_imported / _sum      union / sum of the imported ranges
//   census.guest_resident_64k / census.guest_outside_pools_64k / census.guest_resident_heap_64k   the same pages in 64 KiB units (a unit
//                                    counts when any touched host page lies in it, outside the pools, or in the heap): what a host that backs
//                                    memory in 64 KiB pieces holds. A unit holding both a touched page outside the pools and pool pages
//                                    counts whole here while the import census counts its pool part too: an upper bound by at most
//                                    48 KiB per pool or import edge
//   census.scan_us, census.scan_skipped   time of one scan, bytes a scan could not look at (a region unmapped meanwhile)
//   census.host_threads, host_stack_reserved / _resident / _regions, footprint, footprint_peak, resident_peak   (macOS)
// Bytes are whole host pages (16 KiB on Apple Silicon). The guest page values are -1 where the host cannot tell (only macOS, Linux and
// Android answer). One scan serves every gauge of a sampler tick.
#pragma once
#include <cstdint>
#include <utility>
#include <vector>

namespace nxrt::census {

using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;   // [start, end) guest addresses

// The GPU back end's pools: every live pool's guest range, and every range it imported into the GPU API (overlaps allowed: the census
// merges them; import_sum is their plain sum). Called on the sampler thread; it must take the locks of what it reads.
struct PoolRanges {
    Ranges pools, imports;
    uint64_t import_sum = 0;
};
using PoolSource = void (*)(PoolRanges* out);
void set_pool_source(PoolSource fn);       // the back end registers it once; nullptr: no pools

}  // namespace nxrt::census
