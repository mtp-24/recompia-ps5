// SPDX-License-Identifier: GPL-3.0-or-later
// Memory pools as Vulkan memory. A pool's storage is the game's own memory (a view of the runtime's pagefile-backed heap); it is
// imported with VK_EXT_external_memory_host and wrapped in one VkBuffer, so a GPU address (= host address) resolves to
// (buffer, offset) with no copy, and anything the GPU writes (compute, copies, queries, events) is visible to the CPU through
// the same pages. Measured on the RTX 3080 and the UHD 770 with MapViewOfFile views: imports work with 4096-byte alignment,
// and GPU writes are visible through every view of the section.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <new>
#include <unordered_map>
#include <unordered_set>

#include "nxrt/census.h"
#include "nxrt/config.h"
#include "nxrt/ftrace.h"
#include "nxrt/host_device.h"
#include "nxrt/log.h"
#include "nxrt/gauge.h"
#include "nxrt/memory.h"
#include "nxrt/write_watch.h"
#include "vk_gauges.h"
#include "nvn_gpu_internal.h"
#include "nvn_thread.h"
#include "nvn_mirror_cap.h"
#include "nvn_gpu_pool_internal.h"
#include "../../os/os_android_ahb.h"

namespace nxrt::nvn::be {

// PoolChunk and PoolGpu: nvn_gpu_internal.h (shared with nvn_pool_copy.cpp).

MemoryPool::~MemoryPool() {
    if (gpu) gpu::destroy_pool_gpu(gpu);
    gpu = nullptr;
    if (PoolGpu* pf = prefetched.exchange(nullptr)) gpu::destroy_pool_gpu(pf);   // imported in the background and never used
}

namespace gpu {
using namespace pool_detail;   // the pool and sparse files share these (nvn_gpu_pool_internal.h)

namespace {

constexpr const char* kTag = "nvn.pool";
// The mirror's largest chunk (chunk_bytes() below; the small one divides it): import strides are a multiple of it, so a chunk lies in one import
constexpr uint64_t kMirrorChunkBytes = kMirrorChunkLarge;

VkBuffer g_dummy = VK_NULL_HANDLE;
gfx::Buffer g_dummy_buf;
std::once_flag g_dummy_once;
std::mutex g_log_mu;
std::unordered_set<uint64_t> g_logged;
std::mutex g_live_mu;
std::unordered_set<PoolGpu*> g_live;
nxrt::GaugeCounter g_gauge_pools_live("nvn.pools_live");   // pools imported and not yet destroyed (g_live)

// ---- memory census (nxrt/census.h) ------------------------------------------------------------------------------------------------
// Every host-pointer import by its VkDeviceMemory, as a guest range [start, end): a host that must back imported memory in full holds their
// union (chunks overlap their neighbour; the census merges them). Pool-copy shadows are VMA buffers and are not imports.
std::mutex g_census_mu;
std::unordered_map<VkDeviceMemory, std::pair<uint64_t, uint64_t>> g_census_imports;

void census_import(VkDeviceMemory m, uint64_t start, uint64_t size) {
    std::lock_guard<std::mutex> lk(g_census_mu);
    g_census_imports[m] = {start, start + size};
}

void census_release(VkDeviceMemory m) {
    std::lock_guard<std::mutex> lk(g_census_mu);
    g_census_imports.erase(m);
}

// The memory census (nxrt/census.h) reads the live pools and the imports through this.
void census_pools(census::PoolRanges* out) {
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        for (const PoolGpu* g : g_live) out->pools.emplace_back(reinterpret_cast<uint64_t>(g->base), reinterpret_cast<uint64_t>(g->base) + g->size);
    }
    std::lock_guard<std::mutex> lk(g_census_mu);
    for (const auto& kv : g_census_imports) {
        out->imports.push_back(kv.second);
        out->import_sum += kv.second.second - kv.second.first;
    }
}
struct CensusSource {     // after g_live and the import table: taken back before they are destroyed
    CensusSource() { census::set_pool_source(&census_pools); }
    ~CensusSource() { census::set_pool_source(nullptr); }
} g_census_source;

// [nvn] pool_import_chunk_mb (default 64, rounded up to a multiple of 64; 0 = import every pool whole). A pool larger than one chunk is imported
// in chunks of that many MiB plus a quarter of it overlapping the next chunk, each on the render thread the first time a draw, copy or texture
// touches it. vkAllocateMemory of an import pins every page of it (about a quarter of a millisecond per MiB) and a vkQueueSubmit2 running beside
// it waits: the game's 3500 MiB graphics heap took ~0.9 s as one import, while draws read only a few MiB of it.
uint64_t import_stride() {
    static const uint64_t s = [] {
        const int64_t mb = std::max<int64_t>(0, config_get_int("nvn", "pool_import_chunk_mb", 64));
        const uint64_t b = static_cast<uint64_t>(mb) << 20;
        return b ? (b + kMirrorChunkBytes - 1) / kMirrorChunkBytes * kMirrorChunkBytes : uint64_t{0};
    }();
    return s;
}
uint64_t import_overlap() { return import_stride() / 4; }

// [nvn] pool_lazy = auto (default: on on Linux) | on | off. On Linux (Proton or native) the heap is private memory (no section, no private
// views), so every pool was imported whole: ~4.7 GiB of amdgpu userptr memory. RADV puts every allocation on its global BO list and amdgpu
// walks the pages of every userptr BO of a submission again (hmm_range_fault), so each kernel submission cost ~2-5 ms (HANDOFF session 4b).
// Draws read a small part of a pool in place (LASRecomp measured 15-28 MB a frame of a 3.2 GB heap): with pool_lazy a pool larger than one
// cell ([nvn] pool_lazy_chunk_mb, default 16) is imported a run of cells at a time, the first time a bind touches them, imports nobody bound
// for a while are dropped, and textures whose storage is not imported are untiled on the CPU (gpu_untile) instead of importing it. Approach
// after peiikai/LASRecomp runtime/nvn/vulkan/exec.c (lazy 16 MB heap chunks, MIT).
bool lazy_on() {
    static const bool on = [] {
        const std::string v = config_get_str("nvn", "pool_lazy", "auto");
        const bool r = v == "auto" ? host_is_linux() : (v == "on" || v == "1" || v == "true");
        NXLOG_I(kTag, "pool_lazy %s (%s%s)", r ? "on" : "off", v.c_str(), v == "auto" ? (host_is_linux() ? ", Linux" : ", not Linux") : "");
        return r;
    }();
    return on;
}

uint64_t lazy_cell() {
    static const uint64_t c = [] {
        const int64_t mb = std::clamp<int64_t>(config_get_int("nvn", "pool_lazy_chunk_mb", 16), 1, 1024);
        return static_cast<uint64_t>(mb) << 20;
    }();
    return c;
}

uint32_t lazy_idle() {
    static const uint32_t n = static_cast<uint32_t>(std::clamp<int64_t>(config_get_int("nvn", "pool_lazy_idle", 1800), 0, 1 << 30));
    return n;
}

bool lazy_cpu_untile() {
    static const bool on = config_get_bool("nvn", "pool_lazy_cpu_untile", true);
    return on;
}

// statistics of the lazy imports (the summary line, gauges)
std::atomic<int64_t> g_lz_live_bytes{0};
std::atomic<uint64_t> g_lz_imported_bytes{0}, g_lz_imports{0}, g_lz_dropped{0}, g_lz_dropped_bytes{0}, g_lz_spans{0}, g_lz_cpu_untiles{0};

// After a failed import: what the pages of [p, p + size) are (runs of one state, protection and allocation), for the log. Drivers refuse
// host pointers that are not committed read-write memory (amdgpu, and the AMD Windows driver with VK_ERROR_INVALID_EXTERNAL_HANDLE).
void log_pages(const void* p, uint64_t size) {
    const uint8_t* a = static_cast<const uint8_t*>(p);
    const uint8_t* end = a + size;
    int n = 0;
    while (a < end && n < 8) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(a, &mbi, sizeof mbi)) break;
        const uint8_t* rend = std::min<const uint8_t*>(static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize, end);
        NXLOG_W(kTag, "  pages %p..%p: state 0x%lx, protect 0x%lx, type 0x%lx, allocation %p", static_cast<const void*>(a),
                static_cast<const void*>(rend), static_cast<unsigned long>(mbi.State), static_cast<unsigned long>(mbi.Protect),
                static_cast<unsigned long>(mbi.Type), mbi.AllocationBase);
        a = rend;
        ++n;
    }
    if (a < end) NXLOG_W(kTag, "  (more runs up to %p)", static_cast<const void*>(end));
}

// [diag] stutter_logs (WP01): every successful import is counted by size (MiB, <=), by duration (ms, <) and by the pool_reason() current
// on the importing thread; every 64th import logs the three histograms. Gauges nvn.pool.import.{size_le*,ms_lt*,reason.*}; atomics only.
bool stutter_logs_on() {
    static const bool on = config_get_bool("diag", "stutter_logs", true);
    return on;
}
struct ImportHist {
    nxrt::GaugeCounter size[5] = {nxrt::GaugeCounter("nvn.pool.import.size_le1"), nxrt::GaugeCounter("nvn.pool.import.size_le4"),
                                  nxrt::GaugeCounter("nvn.pool.import.size_le16"), nxrt::GaugeCounter("nvn.pool.import.size_le64"),
                                  nxrt::GaugeCounter("nvn.pool.import.size_leinf")};
    nxrt::GaugeCounter ms[5] = {nxrt::GaugeCounter("nvn.pool.import.ms_lt1"), nxrt::GaugeCounter("nvn.pool.import.ms_lt4"),
                                nxrt::GaugeCounter("nvn.pool.import.ms_lt16"), nxrt::GaugeCounter("nvn.pool.import.ms_lt50"),
                                nxrt::GaugeCounter("nvn.pool.import.ms_ltinf")};
    nxrt::GaugeCounter reason[kReasonCount] = {
        nxrt::GaugeCounter("nvn.pool.import.reason.other"), nxrt::GaugeCounter("nvn.pool.import.reason.vertex"),
        nxrt::GaugeCounter("nvn.pool.import.reason.index"), nxrt::GaugeCounter("nvn.pool.import.reason.uniform"),
        nxrt::GaugeCounter("nvn.pool.import.reason.storage"), nxrt::GaugeCounter("nvn.pool.import.reason.texel"),
        nxrt::GaugeCounter("nvn.pool.import.reason.indirect"), nxrt::GaugeCounter("nvn.pool.import.reason.copy"),
        nxrt::GaugeCounter("nvn.pool.import.reason.imagecopy"), nxrt::GaugeCounter("nvn.pool.import.reason.update"),
        nxrt::GaugeCounter("nvn.pool.import.reason.untile")};
    std::atomic<uint64_t> n{0};
};
ImportHist& import_hist() {
    static ImportHist* h = new ImportHist;     // leaked: the gauges outlive the render thread's last import
    return *h;
}
void note_import(uint64_t size, double ms) {
    ImportHist& h = import_hist();
    const int si = size <= (1ull << 20) ? 0 : size <= (4ull << 20) ? 1 : size <= (16ull << 20) ? 2 : size <= (64ull << 20) ? 3 : 4;
    const int mi = ms < 1.0 ? 0 : ms < 4.0 ? 1 : ms < 16.0 ? 2 : ms < 50.0 ? 3 : 4;
    h.size[si].add(1);
    h.ms[mi].add(1);
    h.reason[pool_reason()].add(1);
    if (!stutter_logs_on() || (h.n.fetch_add(1, std::memory_order_relaxed) + 1) % 64) return;
    NXLOG_I(kTag, "pool imports so far, by size (MiB <=1/4/16/64/more): %lld/%lld/%lld/%lld/%lld; by time (ms <1/4/16/50/more): %lld/%lld/%lld/%lld/%lld; "
            "by reason (other/vertex/index/uniform/storage/texel/indirect/copy/imagecopy/update/untile): %lld/%lld/%lld/%lld/%lld/%lld/%lld/%lld/%lld/%lld/%lld",
            (long long)h.size[0].get(), (long long)h.size[1].get(), (long long)h.size[2].get(), (long long)h.size[3].get(), (long long)h.size[4].get(),
            (long long)h.ms[0].get(), (long long)h.ms[1].get(), (long long)h.ms[2].get(), (long long)h.ms[3].get(), (long long)h.ms[4].get(),
            (long long)h.reason[0].get(), (long long)h.reason[1].get(), (long long)h.reason[2].get(), (long long)h.reason[3].get(),
            (long long)h.reason[4].get(), (long long)h.reason[5].get(), (long long)h.reason[6].get(), (long long)h.reason[7].get(),
            (long long)h.reason[8].get(), (long long)h.reason[9].get(), (long long)h.reason[10].get());
}

void destroy_chunk(PoolChunk& c);

// A failed import is tried again, never given up on: a driver refuses to pin more host memory for a while (vkAllocateMemory
// VK_ERROR_OUT_OF_DEVICE_MEMORY on a GTX 1060, #304), and with no retry every draw reading that chunk bound the dummy buffer until a
// restart. The next attempt waits kRetryFirst presents after the first failure, twice that after each further one, at most kRetryMax: one
// attempt per backoff, so a range that keeps failing costs a failing vkAllocateMemory every few seconds, not one per bind.
constexpr uint32_t kRetryFirst = 30, kRetryMax = 240;
nxrt::GaugeCounter g_gauge_import_failures("nvn.pool.import.failures");    // failed import attempts (first ones and retries)
nxrt::GaugeCounter g_gauge_import_recovered("nvn.pool.import.recovered");  // imports that worked on a retry
// An import ran out of memory: the next lazy_drop_idle drops the idle imports of every pool (oom_drop_idle), so the retry finds the pages
// they pinned released.
std::atomic<bool> g_oom_sweep{false};

uint32_t retry_wait(uint16_t fails) { return std::min<uint32_t>(kRetryFirst << std::min<uint32_t>(fails ? fails - 1u : 0u, 8u), kRetryMax); }
bool retry_due(const PoolChunk& c) { return c.failed && presents_now() - c.failed_at >= retry_wait(c.fails); }

// The end of a failed attempt: c keeps nothing but its range and when it failed (destroy_chunk frees the view, memory or buffer made before
// the step that failed, so a retry starts clean). A retry's failure is logged at info, at attempts 2, 4, 8, ... (the first one is an error).
bool import_failed(PoolGpu* g, PoolChunk& c, VkResult r, const char* what, size_t index, size_t count) {
    const uint64_t off = c.off, size = c.size;
    const uint16_t fails = c.fails;
    const uint32_t since = c.failed ? c.fail_since : presents_now();
    destroy_chunk(c);
    c.off = off;
    c.size = size;
    c.tried = c.failed = true;
    c.fails = static_cast<uint16_t>(std::min<uint32_t>(fails + 1u, 0xffffu));
    c.failed_at = presents_now();
    c.fail_since = since;
    g_gauge_import_failures.add(1);
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) g_oom_sweep.store(true, std::memory_order_relaxed);
    if (fails && !(c.fails & (c.fails - 1)))
        NXLOG_I(kTag, "pool %p %s %zu of %zu (offset 0x%llx, 0x%llx bytes): retry %u failed (%d), %u presents after the first failure; tried again in %u presents",
                static_cast<void*>(g->base), what, index, count, static_cast<unsigned long long>(off), static_cast<unsigned long long>(size),
                static_cast<unsigned>(fails), static_cast<int>(r), c.failed_at - since, retry_wait(c.fails));
    return false;
}

// A retry that worked (an import, or a copy pool's shadow): logged once per recovery.
void import_recovered(const PoolGpu* g, PoolChunk& c, uint16_t fails, uint32_t since, const char* what, size_t index, size_t count) {
    g_gauge_import_recovered.add(1);
    NXLOG_I(kTag, "pool %p %s %zu of %zu (offset 0x%llx, 0x%llx bytes) %s on retry %u, %u presents after it first failed", static_cast<const void*>(g->base),
            what, index, count, static_cast<unsigned long long>(c.off), static_cast<unsigned long long>(c.size), c.is_shadow ? "copied into a shadow" : "imported",
            static_cast<unsigned>(fails), presents_now() - since);
    c.fails = 0;
}

// Every use a pool's bytes have on the GPU (the buffer over an import).
VkBufferUsageFlags pool_buffer_usage() {
    return VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
           VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
           (device().features().transform_feedback ? VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT : 0u);
}

// Imports pool bytes [off, off + size) of g into c, the first time or as a retry (c failed and holds nothing). False (c.failed) when it
// cannot; the first failure is logged as an error with the pages, the retries by import_failed.
bool import_range(PoolGpu* g, PoolChunk& c, uint64_t off, uint64_t size, const char* what, size_t index, size_t count) {
    const bool first = !c.failed;
    const uint16_t fails = c.fails;
    const uint32_t since = c.fail_since;
    c.tried = true;
    c.off = off;
    c.size = size;
    ft::Scope zs(ft::zone_id("pool.import"), 0, static_cast<uint32_t>(g->flags) << 16 | static_cast<uint32_t>(std::min<uint64_t>(size >> 20, 0xffff)));
    nxrt::HitchTimer ht(nxrt::kHpPoolImport);      // the hitch line: an import running beside a slow vkQueueSubmit2 shows here
    gfx::Device& dev = device();
    const uint64_t start = reinterpret_cast<uint64_t>(g->base) + off;

    // Import through a small private view of the same section pages when the range lies in the heap's primary view (see mem::heap_private_view).
    uint8_t* import_ptr = reinterpret_cast<uint8_t*>(start);
    if (g->viewed) {
        const uint64_t soff = start - mem::kHeapBase;
        const uint64_t voff = soff & ~(mem::kAllocGranularity - 1);
        const uint64_t delta = soff - voff;
        const uint64_t vsize = (delta + size + mem::kAllocGranularity - 1) & ~(mem::kAllocGranularity - 1);
        if (void* v = mem::heap_private_view(voff, std::min<uint64_t>(vsize, mem::heap_reserved() - voff))) {
            c.view = v;
            import_ptr = static_cast<uint8_t*>(v) + delta;
        }
    }

    // A host that backs memory as it is touched backs the range first: the GPU must never meet a page with no backing (nxrt/memory.h).
    if (!mem::back(reinterpret_cast<uint64_t>(import_ptr), size)) {
        if (first)
            NXLOG_E(kTag, "pool %p %s %zu of %zu: the host could not back the range for the import", static_cast<void*>(g->base), what, index,
                    count);
        return import_failed(g, c, VK_ERROR_OUT_OF_HOST_MEMORY, what, index, count);
    }
    VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult r;
    const auto tm0 = std::chrono::steady_clock::now();
    { NXFT("pool.hostprops"); r = vkGetMemoryHostPointerPropertiesEXT(dev.device(), VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, import_ptr, &hp); }
    if (r != VK_SUCCESS || !hp.memoryTypeBits) {
        if (first)
            NXLOG_E(kTag, "vkGetMemoryHostPointerPropertiesEXT failed (%d) for %p (%s %zu of %zu)", static_cast<int>(r), reinterpret_cast<void*>(start), what, index, count);
        return import_failed(g, c, r, what, index, count);
    }
    uint32_t ty = 0;
    while (!(hp.memoryTypeBits & (1u << ty))) ++ty;
    VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    imp.pHostPointer = import_ptr;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
    mai.allocationSize = size;
    mai.memoryTypeIndex = ty;
    const auto tm1 = std::chrono::steady_clock::now();
    { NXFT("pool.alloc"); r = vkAllocateMemory(dev.device(), &mai, nullptr, &c.mem); }
    const auto tm2 = std::chrono::steady_clock::now();
    if (r != VK_SUCCESS) {
        if (first) {
            NXLOG_E(kTag, "importing pool %p %s %zu of %zu (offset 0x%llx, 0x%llx bytes) failed (%d): tried again in %u presents", static_cast<void*>(g->base),
                    what, index, count, static_cast<unsigned long long>(off), static_cast<unsigned long long>(size), static_cast<int>(r), kRetryFirst);
            log_pages(import_ptr, size);
        }
        c.mem = VK_NULL_HANDLE;
        return import_failed(g, c, r, what, index, count);
    }
    vk_gauge_memory_allocs().add(1);
    vk_gauge_memory_bytes().add(static_cast<int64_t>(size));
    VkExternalMemoryBufferCreateInfo ebi = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ebi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ebi};
    bci.size = size;
    bci.usage = pool_buffer_usage();
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    r = vkCreateBuffer(dev.device(), &bci, nullptr, &c.buffer);
    if (r == VK_SUCCESS) vk_gauge_buffers().add(1);
    else c.buffer = VK_NULL_HANDLE;
    if (r == VK_SUCCESS) r = vkBindBufferMemory(dev.device(), c.buffer, c.mem, 0);
    if (r != VK_SUCCESS) {
        if (first) NXLOG_E(kTag, "buffer over pool %p %s %zu of %zu failed (%d)", static_cast<void*>(g->base), what, index, count, static_cast<int>(r));
        return import_failed(g, c, r, what, index, count);
    }
    c.failed = false;
    if (!first) import_recovered(g, c, fails, since, what, index, count);
    counters().pools_imported.fetch_add(1);
    census_import(c.mem, start, size);
    {   // a slow import stalls a vkQueueSubmit2 running beside it (the driver): size and where the time went, to tell page pinning from the rest
        const auto tm3 = std::chrono::steady_clock::now();
        auto msd = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        const double total = msd(tm0, tm3);
        note_import(size, total);
        if (total >= 20.0)
            NXLOG_I(kTag, "slow pool import: %p, %llu MiB (flags 0x%x, %s %zu of %zu, %s): %.1f ms (host pointer properties %.1f, vkAllocateMemory %.1f, buffer and bind %.1f) on %s",
                    reinterpret_cast<void*>(start), static_cast<unsigned long long>(size >> 20), static_cast<unsigned>(g->flags), what, index, count,
                    c.view ? "through a private view" : "at its own address", total, msd(tm0, tm1), msd(tm1, tm2), msd(tm2, tm3),
                    nxrt::hitch_on_render_thread() ? "the render thread" : "the import worker");
    }
    NXLOG_D(kTag, "pool %p %s %zu of %zu imported: offset 0x%llx, 0x%llx bytes, memory type %u", static_cast<void*>(g->base), what, index, count,
            static_cast<unsigned long long>(off), static_cast<unsigned long long>(size), ty);
    return true;
}

// [nvn] pool_ahb = auto (default) | off. On a device that imports AHardwareBuffers (features().ahb_import: Android drivers; Adreno
// and Mali), a pool_copy cell is moved onto an AHardwareBuffer at its own address (os_android_ahb.h) and imported, instead
// of getting a shadow: the CPU and the GPU share its pages as with a host-pointer import, so it needs no copies and no landings, and its
// bytes are not held twice (guest pages plus shadow). Spans stay shadows (a span can cross two buffers); a cell that cannot be moved or
// imported gets its shadow as before. Dropping the chunk (idle, pool gone) moves the bytes back onto private memory.
bool ahb_on_once() {
    static const bool on = [] {
        const std::string v = config_get_str("nvn", "pool_ahb", "auto");
        const bool can = device().features().ahb_import;
        const bool r = can && v != "off" && v != "0" && v != "false";
        if (can)   // logged only where it can apply (desktop logs stay as they were)
            NXLOG_I(kTag, "pool_ahb %s (%s)", r ? "on: cells are moved onto AHardwareBuffers and imported, not copied" : "off", v.c_str());
        return r;
    }();
    return on;
}
// [nvn] pool_ahb_idle (default 5400 presents, about 3 minutes at 30 fps): presents without a bind before a cell on an AHardwareBuffer is dropped.
uint32_t ahb_idle() {
    static const uint32_t n = static_cast<uint32_t>(std::clamp<int64_t>(config_get_int("nvn", "pool_ahb_idle", 5400), 0, 1 << 30));
    return n;
}
std::atomic<int64_t> g_ahb_live{0};
std::atomic<uint64_t> g_ahb_moves{0}, g_ahb_failed{0}, g_ahb_move_us{0};
struct AhbGauges {
    AhbGauges() {
        nxrt::gauge_register("nvn.pool.ahb.live_mb", [] { return g_ahb_live.load(std::memory_order_relaxed) >> 20; });
        nxrt::gauge_register("nvn.pool.ahb.moves", [] { return static_cast<int64_t>(g_ahb_moves.load(std::memory_order_relaxed)); });
        nxrt::gauge_register("nvn.pool.ahb.failed", [] { return static_cast<int64_t>(g_ahb_failed.load(std::memory_order_relaxed)); });
        nxrt::gauge_register("nvn.pool.ahb.move_ms", [] { return static_cast<int64_t>(g_ahb_move_us.load(std::memory_order_relaxed) / 1000); });
    }
    ~AhbGauges() {
        for (const char* n : {"nvn.pool.ahb.live_mb", "nvn.pool.ahb.moves", "nvn.pool.ahb.failed", "nvn.pool.ahb.move_ms"}) nxrt::gauge_unregister(n);
    }
} g_ahb_gauges;

// Moves pool bytes [off, off + size) of g between private memory and an AHardwareBuffer (back) or the other way (unback). Armed pages
// of the range are released first and none is armed meanwhile (they count as written); the texture watch's worker waits.
os::ahb::Backing* ahb_move(PoolGpu* g, uint64_t off, uint64_t size, os::ahb::Backing* unback) {
    const uint64_t addr = reinterpret_cast<uint64_t>(g->base) + off;
    const auto t0 = std::chrono::steady_clock::now();
    os::ahb::Backing* b = nullptr;
    {
        std::lock_guard<std::mutex> ilk(tex_arm_import_mutex());
        mem::ww::OsWriteScope scope(reinterpret_cast<const void*>(addr), size);
        if (unback) os::ahb::unback(unback);
        else b = os::ahb::back(addr, size);
    }
    g_ahb_move_us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
                            std::memory_order_relaxed);
    g_ahb_moves.fetch_add(1, std::memory_order_relaxed);
    return b;
}

bool import_ahb(PoolGpu* g, PoolChunk& c, uint64_t off, uint64_t size) {
    if (!ahb_on_once() || g->viewed || size > os::ahb::kMaxBytes) return false;
    os::ahb::Backing* b = ahb_move(g, off, size, nullptr);
    if (!b) {
        g_ahb_failed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    uint64_t buf = 0, mem = 0;
    if (const int r = os::ahb::import(b, device().device(), reinterpret_cast<void*>(vkGetDeviceProcAddr), pool_buffer_usage(), &buf, &mem)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            NXLOG_W(kTag, "pool_ahb: importing a moved cell failed (%d): it gets a shadow (logged once; gauge nvn.pool.ahb.failed)", r);
        }
        ahb_move(g, off, size, b);
        g_ahb_failed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    c.buffer = reinterpret_cast<VkBuffer>(buf);
    c.mem = reinterpret_cast<VkDeviceMemory>(mem);
    c.ahb = b;
    c.view = nullptr;
    c.off = off;
    c.size = size;
    c.tried = true;
    c.failed = false;
    vk_gauge_buffers().add(1);
    vk_gauge_memory_allocs().add(1);
    vk_gauge_memory_bytes().add(static_cast<int64_t>(size));
    g_ahb_live.fetch_add(static_cast<int64_t>(size), std::memory_order_relaxed);
    counters().pools_imported.fetch_add(1);
    NXLOG_D(kTag, "pool %p: cell at offset 0x%llx (%llu KiB) moved onto an AHardwareBuffer and imported", static_cast<void*>(g->base),
            static_cast<unsigned long long>(off), static_cast<unsigned long long>(size >> 10));
    return true;
}

void destroy_chunk(PoolChunk& c) {
    gfx::Device& dev = device();
    if (c.buffer) buffer_views_forget(c.buffer);
    if (c.is_shadow) {          // [nvn] pool_copy: a VMA buffer, and land records may still point at it (dropped there)
        pcopy_free(c);
        c = PoolChunk{};
        return;
    }
    if (c.buffer) { vkDestroyBuffer(dev.device(), c.buffer, nullptr); vk_gauge_buffers().sub(1); }
    if (c.mem) {
        census_release(c.mem);
        vkFreeMemory(dev.device(), c.mem, nullptr);
        vk_gauge_memory_allocs().sub(1);
        vk_gauge_memory_bytes().sub(static_cast<int64_t>(c.size));   // the size the allocation was made with
    }
    if (c.view) mem::heap_private_view_unmap(c.view);
    if (c.ahb) {     // the GPU is done with it (the callers drop completed chunks only): the bytes go back onto private memory
        ahb_move(c.owner, c.off, c.size, c.ahb);
        g_ahb_live.fetch_sub(static_cast<int64_t>(c.size), std::memory_order_relaxed);
    }
    c = PoolChunk{};
}

// The Vulkan side of a pool. A pool no larger than one chunk (every pool, with [nvn] pool_import_chunk_mb = 0) is imported here, whole; a
// larger one only gets its chunk table here, and its chunks are imported as they are touched (pool_chunk).
PoolGpu* import_pool(MemoryPool* p) {
    auto* g = new PoolGpu();
    g->flags = p->flags;
    gfx::Device& dev = device();
    // [nvn] pool_copy: no import at all (shadows), so VK_EXT_external_memory_host is only needed for a shadow that cannot be made (fallback)
    const bool copy = pool_copy_on();
    if ((!copy && !dev.features().external_memory_host) || !p->base || !p->size) {
        g->failed = true;
        NXLOG_E(kTag, "pool at %p size 0x%llx cannot be imported (%s)", static_cast<void*>(p->base), static_cast<unsigned long long>(p->size),
                !dev.features().external_memory_host ? "VK_EXT_external_memory_host is missing" : "no storage");
        return g;
    }
    const uint64_t align = std::max<uint64_t>(dev.limits_ext().min_imported_host_alignment, 4096);
    const uint64_t start = reinterpret_cast<uint64_t>(p->base) & ~(align - 1);
    const uint64_t end = (reinterpret_cast<uint64_t>(p->base) + p->size + align - 1) & ~(align - 1);
    VkDeviceSize size = end - start;
    static const bool use_view = config_get_bool("nvn", "pool_view", true);      // [nvn] pool_view = 0: import the pool's own address (slow)
    const bool viewed = use_view && mem::heap_has_section() && start >= mem::kHeapBase && start + size <= mem::kHeapBase + mem::heap_reserved();
    const uint64_t stride = import_stride();
    // [nvn] pool_lazy: a pool larger than one cell is imported in runs of cells as binds touch them (lazy_chunk), viewed or not.
    const bool lazy = !copy && lazy_on() && size > lazy_cell();
    // Chunks overlap, and without private views two of them would import the same host pages: the driver refuses the second
    // (VK_ERROR_INVALID_EXTERNAL_HANDLE, seen on the RX 9060 XT with [memory] heap_section = 0). Unviewed pools are imported whole.
    const bool chunked = !copy && !lazy && viewed && stride && size > stride + import_overlap();
    if (!copy && !chunked && !lazy && size > dev.limits_ext().max_buffer_size && dev.limits_ext().max_buffer_size) {
        NXLOG_W(kTag, "pool of 0x%llx bytes is larger than maxBufferSize 0x%llx: the tail is not reachable by the GPU",
                static_cast<unsigned long long>(size), static_cast<unsigned long long>(dev.limits_ext().max_buffer_size));
        size = dev.limits_ext().max_buffer_size & ~(align - 1);
    }
    g->base = reinterpret_cast<uint8_t*>(start);
    g->size = size;
    g->viewed = viewed;
    if (copy) {
        // [nvn] pool_copy: cells of pool_copy_cell_mb (a pool no larger than one cell is one cell), each a shadow made when a bind first
        // touches it (lazy_chunk); pool_lazy is ignored. lazy is set for the shared cell structure (and so the pool gets no mirror).
        g->copy = true;
        g->lazy = true;
        g->stride = std::min<uint64_t>(pool_copy_cell(), size);
        g->clen = g->stride;
        g->cell_ext.assign(static_cast<size_t>((size + g->stride - 1) / g->stride), -1);
        pcopy_pool_init(g);
        NXLOG_I(kTag, "pool %p, %llu MiB (flags 0x%x): copied into shadows in cells of %llu KiB as binds first touch them", static_cast<void*>(g->base),
                static_cast<unsigned long long>(size >> 20), static_cast<unsigned>(p->flags), static_cast<unsigned long long>(g->stride >> 10));
    } else if (lazy) {
        g->lazy = true;
        g->stride = lazy_cell();
        g->clen = g->stride;
        g->cell_ext.assign(static_cast<size_t>((size + g->stride - 1) / g->stride), -1);
        NXLOG_I(kTag, "pool %p, %llu MiB (flags 0x%x): imported lazily in cells of %llu MiB as binds first touch them (%s)", static_cast<void*>(g->base),
                static_cast<unsigned long long>(size >> 20), static_cast<unsigned>(p->flags), static_cast<unsigned long long>(g->stride >> 20),
                viewed ? "through private views" : "at its own address");
    } else if (chunked) {
        g->stride = stride;
        g->clen = stride + import_overlap();
        g->chunks.resize(static_cast<size_t>((size + stride - 1) / stride));
        NXLOG_I(kTag, "pool %p, %llu MiB (flags 0x%x): imported in %zu chunks of %llu MiB (%llu MiB overlapping the next) as they are first used",
                static_cast<void*>(g->base), static_cast<unsigned long long>(size >> 20), static_cast<unsigned>(p->flags), g->chunks.size(),
                static_cast<unsigned long long>(g->clen >> 20), static_cast<unsigned long long>(import_overlap() >> 20));
    } else {
        g->stride = size;
        g->clen = size;
        g->chunks.resize(1);
        import_range(g, g->chunks[0], 0, size, "whole", 0, 1);   // a failure is tried again at a bind (pool_chunk), like a chunk's
    }
    { std::lock_guard<std::mutex> lk(g_live_mu); g_live.insert(g); }
    g_gauge_pools_live.add(1);
    return g;
}

// The bind's mark on an import: oom_drop_idle (and lazy_drop_idle for lazy pools) drops it only once that submission has completed.
void note_used(PoolChunk& c) {
    c.used_at = presents_now();
    c.used_serial = current_serial();
}

// Chunk k of g, imported now if it was not tried yet or a failed import's retry is due (render thread). Null when it is not imported.
PoolChunk* pool_chunk(PoolGpu* g, uint64_t k) {
    if (k >= g->chunks.size()) return nullptr;
    PoolChunk& c = g->chunks[static_cast<size_t>(k)];
    if (!c.tried || retry_due(c)) {
        const uint64_t off = k * g->stride;
        import_range(g, c, off, std::min<uint64_t>(g->clen, g->size - off), g->chunks.size() == 1 ? "whole" : "chunk", static_cast<size_t>(k), g->chunks.size());
    }
    if (c.failed || !c.buffer) return nullptr;
    note_used(c);
    return &c;
}

// An import holding pool bytes [off, off + size) when no chunk does: an existing span, or a new one over the strides the range touches. A
// failed span keeps its range and is tried again when its retry is due. *made: the span was imported now (new, or a retry that worked).
PoolChunk* pool_span(PoolGpu* g, uint64_t off, uint64_t size, bool* made = nullptr) {
    for (size_t i = 0; i < g->spans.size(); ++i) {
        PoolChunk& s = g->spans[i];
        if (off < s.off || off + size > s.off + s.size) continue;
        if (retry_due(s) && import_range(g, s, s.off, s.size, "span", i, g->spans.size()) && made) *made = true;
        if (s.failed || !s.buffer) return nullptr;
        note_used(s);
        return &s;
    }
    const uint64_t s0 = off / g->stride * g->stride;
    const uint64_t s1 = std::min<uint64_t>((off + size + g->stride - 1) / g->stride * g->stride, g->size);
    const uint64_t maxb = device().limits_ext().max_buffer_size;
    if (s1 <= s0 || (maxb && s1 - s0 > maxb)) return nullptr;
    NXLOG_I(kTag, "pool %p: a range of %llu KiB at offset 0x%llx crosses a chunk boundary: span import of %llu MiB at offset 0x%llx",
            static_cast<void*>(g->base), static_cast<unsigned long long>(size >> 10), static_cast<unsigned long long>(off),
            static_cast<unsigned long long>((s1 - s0) >> 20), static_cast<unsigned long long>(s0));
    g->spans.emplace_back();
    PoolChunk& s = g->spans.back();
    if (!import_range(g, s, s0, s1 - s0, "span", g->spans.size() - 1, g->spans.size())) return nullptr;   // kept: its range, for the retry
    if (made) *made = true;
    note_used(s);
    return &s;
}

// [nvn] pool_lazy (and pool_copy): cells [xo, xo + xs) of g into ext entry x, the first time or as a retry of a failed one; counted when it
// works. Pages a write watch made read-only (tex_write_watch) go back to read-write first: neither amdgpu (userptr) nor the Windows AMD driver
// (VK_ERROR_INVALID_EXTERNAL_HANDLE) imports read-only pages. They count as written, so the texture watch uploads its textures there again
// and arms them after the import, which the import survives (a whole pool's import does the same). [nvn] pool_copy: a shadow instead
// (read-only pages are fine, nothing is imported); an import only when it cannot be made.
bool lazy_import_cells(PoolGpu* g, PoolChunk& x, uint64_t xo, uint64_t xs) {
    const bool retry = x.failed;
    const uint16_t fails = x.fails;
    const uint32_t since = x.fail_since;
    const size_t c0 = static_cast<size_t>(xo / g->stride);
    bool ok = g->copy && import_ahb(g, x, xo, xs);
    if (ok) x.owner = g;
    if (!ok) ok = g->copy && pcopy_alloc(g, x, xo, xs, "copy cell", true);
    if (ok && retry) import_recovered(g, x, fails, since, "copy cell", c0, g->cell_ext.size());
    if (!ok && g->copy && !device().features().external_memory_host) {
        // No import to fall back to (and no vkGetMemoryHostPointerPropertiesEXT to call, #589): the cell fails and is tried again as a shadow.
        x.off = xo;
        x.size = xs;
        return import_failed(g, x, VK_ERROR_FEATURE_NOT_PRESENT, "copy cell", c0, g->cell_ext.size());
    }
    if (!ok) {
        if (g->copy) pcopy_track_stop(g);                          // an import must not see pages the copy tracker made read-only
        std::lock_guard<std::mutex> ilk(tex_arm_import_mutex());   // no arm of the worker in between
        mem::ww::forget(reinterpret_cast<uint64_t>(g->base) + xo, xs, false);
        ok = import_range(g, x, xo, xs, "lazy chunk", c0, g->cell_ext.size());
    }
    if (!ok) return false;
    if (!x.is_shadow) {
        g_lz_imports.fetch_add(1, std::memory_order_relaxed);
        g_lz_imported_bytes.fetch_add(xs, std::memory_order_relaxed);
    }
    g_lz_live_bytes.fetch_add(static_cast<int64_t>(xs), std::memory_order_relaxed);   // live cells, imported or shadows
    return true;
}

// [nvn] pool_ahb: a range that runs from one AHB cell import into another got a shadow span, a second copy of bytes the two imports
// also hold; GPU writes through one were not seen through the other (a target written on alternate frames read stale data). So such a range is queued here, and at the start of the next submission (ahb_merge_pending, before anything of it is recorded)
// the imports and shadow spans over those cells are retired once the GPU has run them, and one AHB import over all their cells replaces
// them: every later bind of those bytes resolves to that one import. The shadow serves the submissions until then. Render thread.
struct AhbMerge {
    PoolGpu* g;
    size_t c0, c1;
};
std::vector<AhbMerge> g_ahb_merges;
std::atomic<uint64_t> g_ahb_merged{0};

void ahb_merge_request(PoolGpu* g, size_t c0, size_t c1) {
    for (const AhbMerge& m : g_ahb_merges)
        if (m.g == g && m.c0 <= c0 && c1 <= m.c1) return;
    g_ahb_merges.push_back({g, c0, c1});
}

PoolChunk* ahb_merge(PoolGpu* g, size_t c0, size_t c1) {   // with g_live_mu held, g live; null when it cannot be done now
    const uint64_t cell = g->stride;
    size_t u0 = c0, u1 = c1;
    for (size_t k = c0; k <= c1; ++k) {   // the union of the imports the range touches
        const int32_t e = g->cell_ext[k];
        if (e < 0) continue;
        const PoolChunk& x = g->ext[static_cast<size_t>(e)];
        if (!x.ahb || x.failed || !x.buffer) return nullptr;    // only AHB cell imports are merged
        u0 = std::min<size_t>(u0, static_cast<size_t>(x.off / cell));
        u1 = std::max<size_t>(u1, static_cast<size_t>((x.off + x.size - 1) / cell));
    }
    const uint64_t uo = u0 * cell, us = std::min<uint64_t>((u1 + 1) * cell, g->size) - uo;
    if (us > os::ahb::kMaxBytes) return nullptr;
    // the GPU must have run every submission that used them (none of the one being recorded may: it is the start of it)
    const uint64_t cur = current_serial();
    uint64_t need = 0;
    const auto over = [&](const PoolChunk& x) { return x.buffer && x.off < uo + us && uo < x.off + x.size; };
    for (size_t k = u0; k <= u1; ++k)
        if (const int32_t e = g->cell_ext[k]; e >= 0) need = std::max(need, g->ext[static_cast<size_t>(e)].used_serial);
    for (const PoolChunk& sp : g->spans)
        if (over(sp)) need = std::max(need, sp.used_serial);
    if (need >= cur) return nullptr;
    if (need && !wait_serial_run(need)) return nullptr;       // also lands the shadows' GPU writes into guest memory
    for (PoolChunk& sp : g->spans)
        if (over(sp)) {
            if (pcopy_busy(sp)) return nullptr;
            pool_drop_span(g, sp);           // copy pools keep the empty slot (land records point into the deque)
        }
    for (size_t k = u0; k <= u1; ++k)
        if (const int32_t e = g->cell_ext[k]; e >= 0) pool_drop_ext(g, static_cast<size_t>(e));   // its bytes go back to private memory
    int32_t idx;
    if (!g->ext_free.empty()) { idx = g->ext_free.back(); g->ext_free.pop_back(); }
    else { idx = static_cast<int32_t>(g->ext.size()); g->ext.emplace_back(); }
    PoolChunk& x = g->ext[static_cast<size_t>(idx)];
    const bool ok = lazy_import_cells(g, x, uo, us);
    for (size_t k = u0; k <= u1; ++k) g->cell_ext[k] = idx;
    if (ok) {
        g_ahb_merged.fetch_add(1, std::memory_order_relaxed);
        NXLOG_I(kTag, "pool %p: cells %zu..%zu (%llu KiB at 0x%llx) are now one AHardwareBuffer import, so a range across them needs no shadow",
                static_cast<void*>(g->base), u0, u1, static_cast<unsigned long long>(us >> 10), static_cast<unsigned long long>(uo));
    }
    return ok ? &x : nullptr;
}

void ahb_merge_pending() {
    if (g_ahb_merges.empty()) return;
    std::vector<AhbMerge> todo;
    todo.swap(g_ahb_merges);
    std::lock_guard<std::mutex> lk(g_live_mu);
    for (const AhbMerge& m : todo)   // one that cannot be done now (in use, too large, not AHB) is asked again by the next range across it
        if (g_live.count(m.g)) ahb_merge(m.g, m.c0, m.c1);
}

// [nvn] pool_lazy: the import of a lazy pool holding bytes [off, off + size) (clipped to the pool), imported now when no import holds the
// cells it touches yet: one import over exactly those cells. A range that starts in one import and runs into cells another import holds
// gets a span (pool_span). Null: it is not imported (a failed import keeps its cells and is tried again when its retry is due). Render thread.
PoolChunk* lazy_chunk(PoolGpu* g, uint64_t off, uint64_t size) {
    const uint64_t cell = g->stride;
    const uint64_t end = std::min<uint64_t>(off + std::max<uint64_t>(size, 1), g->size);
    const size_t c0 = static_cast<size_t>(off / cell), c1 = static_cast<size_t>((end - 1) / cell);
    PoolChunk* c = nullptr;
    const int32_t e = g->cell_ext[c0];
    if (e >= 0) {
        PoolChunk& x = g->ext[static_cast<size_t>(e)];
        if (retry_due(x)) lazy_import_cells(g, x, x.off, x.size);
        if (x.failed || !x.buffer) return nullptr;
        if (end <= x.off + x.size) c = &x;
    } else {
        bool free = true;
        for (size_t k = c0 + 1; k <= c1 && free; ++k) free = g->cell_ext[k] < 0;
        if (free) {
            int32_t idx;
            if (!g->ext_free.empty()) { idx = g->ext_free.back(); g->ext_free.pop_back(); }
            else { idx = static_cast<int32_t>(g->ext.size()); g->ext.emplace_back(); }
            PoolChunk& x = g->ext[static_cast<size_t>(idx)];
            const uint64_t xo = c0 * cell, xs = std::min<uint64_t>((c1 + 1) * cell, g->size) - xo;
            const bool ok = lazy_import_cells(g, x, xo, xs);
            for (size_t k = c0; k <= c1; ++k) g->cell_ext[k] = idx;    // a failure too: the entry keeps its cells for the retry
            if (!ok) return nullptr;
            c = &x;
        }
    }
    if (!c && g->copy && ahb_on_once() && !g->viewed) ahb_merge_request(g, c0, c1);   // the shadow below serves until the merge
    if (!c && g->copy) {        // [nvn] pool_copy: a shadow span (pcopy_span counts it); an import span below only when it cannot be made
        bool made = false;
        c = pcopy_span(g, off, end - off, &made);
        if (c && made) g_lz_live_bytes.fetch_add(static_cast<int64_t>(c->size), std::memory_order_relaxed);
    }
    if (!c) {
        bool made = false;
        const uint64_t s0 = off / cell * cell, s1 = std::min<uint64_t>((end + cell - 1) / cell * cell, g->size);   // pool_span's range
        {
            std::lock_guard<std::mutex> ilk(tex_arm_import_mutex());
            mem::ww::forget(reinterpret_cast<uint64_t>(g->base) + s0, s1 - s0, false);
            c = pool_span(g, off, end - off, &made);
        }
        if (made && c) {
            g_lz_spans.fetch_add(1, std::memory_order_relaxed);
            g_lz_imported_bytes.fetch_add(c->size, std::memory_order_relaxed);
            g_lz_live_bytes.fetch_add(static_cast<int64_t>(c->size), std::memory_order_relaxed);
        }
    }
    if (c) note_used(*c);
    return c;
}

// True when a lazy pool holds [off, off + size) in one import already (nothing is imported).
bool lazy_resident(const PoolGpu* g, uint64_t off, uint64_t size) {
    if (off >= g->size) return false;
    const uint64_t end = std::min<uint64_t>(off + std::max<uint64_t>(size, 1), g->size);
    const int32_t e = g->cell_ext[static_cast<size_t>(off / g->stride)];
    if (e >= 0) {
        const PoolChunk& x = g->ext[static_cast<size_t>(e)];
        if (x.buffer && !x.failed && end <= x.off + x.size) return true;
    }
    for (const PoolChunk& sp : g->spans)
        if (sp.buffer && !sp.failed && off >= sp.off && end <= sp.off + sp.size) return true;
    return false;
}

// ---- background import --------------------------------------------------------------------------------------------------
// One worker thread imports pools as they are created. The pool is kept alive by a reference while it is queued or running; the render
// thread, when it needs a pool that is still in flight, waits for it instead of importing a second time.
std::mutex g_pf_mu;
std::condition_variable g_pf_cv;
std::deque<Ref<MemoryPool>> g_pf_queue;
BigThread g_pf_thread;
bool g_pf_stop = false;

void prefetch_loop() {
    log_set_thread_name("nvn-pool-import");
    for (;;) {
        Ref<MemoryPool> p;
        {
            std::unique_lock<std::mutex> lk(g_pf_mu);
            g_pf_cv.wait(lk, [] { return g_pf_stop || !g_pf_queue.empty(); });
            if (g_pf_stop) return;
            p = std::move(g_pf_queue.front());
            g_pf_queue.pop_front();
        }
        int expect = 1;
        if (!p->prefetch.compare_exchange_strong(expect, 3)) continue;   // the render thread needed it first and imports it itself
        PoolGpu* g = nullptr;
        if (!p->dead.load()) g = import_pool(p.get());
        {
            std::lock_guard<std::mutex> lk(g_pf_mu);
            p->prefetched.store(g);
            p->prefetch.store(2);
        }
        g_pf_cv.notify_all();
    }
}

void make_dummy() {
    gfx::Device& dev = device();
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                     VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    if (dev.create_buffer(65536, usage, gfx::MemoryUse::Upload, &g_dummy_buf, "nvn dummy buffer") == VK_SUCCESS) {
        std::memset(g_dummy_buf.mapped, 0, 65536);
        // What the console delivers for a vertex attribute the game did not set up: (0, 0, 0, 1) in the shader's own type.
        const float f1[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const uint32_t i1[4] = {0, 0, 0, 1};
        std::memcpy(static_cast<uint8_t*>(g_dummy_buf.mapped) + kDummyAttrFloatOffset, f1, 16);
        std::memcpy(static_cast<uint8_t*>(g_dummy_buf.mapped) + kDummyAttrIntOffset, i1, 16);
        g_dummy = g_dummy_buf.buffer;
    }
}

}  // namespace

bool pool_ahb_on() { return ahb_on_once(); }

void prefetch_pool(MemoryPool* p) {
    static const bool enabled = config_get_bool("nvn", "pool_prefetch", true);   // [nvn] pool_prefetch = false: import on first use only
    if (!enabled || !p || p->is_virtual || !p->base || !p->size || !active()) return;
    // a pool larger than one chunk is imported chunk by chunk as the render thread touches it (pool_chunk), never whole
    if (import_stride() && p->size > import_stride() + import_overlap()) return;
    if (lazy_on() && p->size > lazy_cell()) return;   // [nvn] pool_lazy: imported as binds touch it (lazy_chunk)
    std::lock_guard<std::mutex> lk(g_pf_mu);
    if (g_pf_stop) return;
    int expect = 0;
    if (!p->prefetch.compare_exchange_strong(expect, 1)) return;
    if (!g_pf_thread.joinable()) g_pf_thread.start("nvn-pool-import", 16, prefetch_loop);
    g_pf_queue.push_back(Ref<MemoryPool>::share(p));
    g_pf_cv.notify_all();
}

VkBuffer dummy_buffer() {
    std::call_once(g_dummy_once, make_dummy);
    return g_dummy;
}

namespace {
BufRef resolve_in_pool(uint64_t gpu_address, uint64_t size, MemoryPool** pool_out, PoolGpu** gpu_out, uint64_t* pool_off_out = nullptr);
}

BufRef resolve_buffer(uint64_t gpu_address, uint64_t size) { return resolve_in_pool(gpu_address, size, nullptr, nullptr); }

namespace {
// out.buffer / out.offset name the chunk (or span) import holding the range; *pool_off_out receives the offset from the pool's aligned base
// (what the mirror's pages count from). out.avail is what is left of that import, at least the chunk overlap for a chunked pool.
BufRef resolve_in_pool(uint64_t gpu_address, uint64_t size, MemoryPool** pool_out, PoolGpu** gpu_out, uint64_t* pool_off_out) {
    BufRef out;
    const PoolHit hit = pool_lookup(gpu_address);
    PoolGpu* pg = nullptr;
    if (hit.pool) {
        if (!hit.pool->gpu) {
            MemoryPool* mp = hit.pool;
            int expect = 1;
            if (mp->prefetch.load() == 1 && mp->prefetch.compare_exchange_strong(expect, 4)) {
                // still queued: import it here and now rather than behind the pools queued before it
            } else if (mp->prefetch.load() == 3) {
                NXFT("pool.wait");
                nxrt::HitchTimer ht(nxrt::kHpRenderLockWait);
                std::unique_lock<std::mutex> lk(g_pf_mu);
                g_pf_cv.wait(lk, [mp] { return mp->prefetch.load() == 2 || g_pf_stop; });
            }
            if (mp->prefetch.load() == 2) mp->gpu = mp->prefetched.exchange(nullptr);
            if (!mp->gpu) mp->gpu = import_pool(mp);
            ft::mark("pool.used", static_cast<uint32_t>(mp->flags) << 16 | static_cast<uint32_t>(std::min<uint64_t>(mp->size >> 20, 0xffff)));
        }
        pg = hit.pool->gpu;
    }
    // the import starts at the aligned base, which may be below the pool's own base
    const uint64_t off = pg ? gpu_address - reinterpret_cast<uint64_t>(pg->base) : 0;
    const PoolChunk* c = nullptr;
    if (pg && !pg->failed && off < pg->size && pg->lazy) {
        c = lazy_chunk(pg, off, size);
    } else if (pg && !pg->failed && off < pg->size) {
        c = pool_chunk(pg, off / pg->stride);
        // a range longer than the overlap that runs past its chunk (and not past the pool): a span import holds all of it
        if (c && size && off + size > c->off + c->size && off + size <= pg->size)
            if (const PoolChunk* sp = pool_span(pg, off, size)) c = sp;
    }
    if (!pg || pg->failed || (off < pg->size && !c)) {
        counters().unresolved_addresses.fetch_add(1);
        std::lock_guard<std::mutex> lk(g_log_mu);
        if (g_logged.insert(gpu_address >> 12).second)
            NXLOG_W(kTag, "GPU address 0x%llx (+0x%llx) is not in an importable memory pool: the dummy buffer is bound", static_cast<unsigned long long>(gpu_address),
                    static_cast<unsigned long long>(size));
        out.buffer = dummy_buffer();
        out.avail = 65536;
        return out;
    }
    if (off >= pg->size) {
        counters().unresolved_addresses.fetch_add(1);
        out.buffer = dummy_buffer();
        out.avail = 65536;
        return out;
    }
    out.buffer = c->buffer;
    out.offset = off - c->off;
    out.avail = c->off + c->size - off;
    out.ok = size <= out.avail;
    // [nvn] pool_copy: the GPU reads the shadow, so what the CPU wrote into the range goes there first (once per submission per page)
    if (c->is_shadow) pcopy_touch(pg, const_cast<PoolChunk*>(c), off, size);
    if (pool_out) *pool_out = hit.pool;
    if (gpu_out) *gpu_out = pg;
    if (pool_off_out) *pool_off_out = off;
    return out;
}
}  // namespace

void pool_shutdown() {
    pcopy_shutdown();   // [nvn] pool_copy: the landing thread stops and pending records go (the device is idle; the pools go below)
    {   // stop the importer first: a pool it is working on finishes, queued ones are dropped
        std::unique_lock<std::mutex> lk(g_pf_mu);
        g_pf_stop = true;
        g_pf_queue.clear();
    }
    g_pf_cv.notify_all();
    if (g_pf_thread.joinable()) g_pf_thread.join();
    {
        std::lock_guard<std::mutex> lk(g_pf_mu);
        g_pf_stop = false;           // a later back end (tests bring it up and down) starts clean
    }
    std::vector<PoolGpu*> left;
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        left.assign(g_live.begin(), g_live.end());
    }
    for (PoolGpu* p : left) pool_gpu_destroy(p);
    if (g_dummy_buf.buffer) buffer_views_forget(g_dummy_buf.buffer);
    if (g_dummy_buf.buffer) device().destroy_buffer(g_dummy_buf);
    g_dummy = VK_NULL_HANDLE;
    g_dummy_buf = gfx::Buffer();
    new (&g_dummy_once) std::once_flag();
}

uint64_t pool_imports() { return counters().pools_imported.load(); }

PoolLazyStats pool_lazy_stats() {
    PoolLazyStats st;
    st.on = lazy_on();
    st.live_bytes = g_lz_live_bytes.load();
    st.imported_bytes = g_lz_imported_bytes.load();
    st.imports = g_lz_imports.load();
    st.spans = g_lz_spans.load();
    st.dropped = g_lz_dropped.load();
    st.cpu_untiles = g_lz_cpu_untiles.load();
    return st;
}

bool pool_lazy_wants_cpu(uint64_t gpu_address, uint64_t size) {
    // [nvn] pool_copy: the untile's resolve copies the tiled storage into the shadow, so the GPU untile always has it
    if (pool_copy_on() || !lazy_on() || !lazy_cpu_untile()) return false;
    const PoolHit hit = pool_lookup(gpu_address);
    if (!hit.pool) return false;
    bool cpu;
    if (const PoolGpu* pg = hit.pool->gpu) {
        if (!pg->lazy || pg->failed) return false;
        cpu = !lazy_resident(pg, gpu_address - reinterpret_cast<uint64_t>(pg->base), size);
    } else {
        cpu = !hit.pool->is_virtual && hit.pool->size > lazy_cell();   // a lazy pool nothing has touched yet
    }
    if (cpu) g_lz_cpu_untiles.fetch_add(1, std::memory_order_relaxed);
    return cpu;
}

// Removes import (or shadow) ext_index of a lazy pool from its cells and destroys it: its cells are imported (copied) again at the next bind.
// Render thread.
void pool_drop_ext(PoolGpu* g, size_t ext_index) {
    PoolChunk& c = g->ext[ext_index];
    for (size_t k = static_cast<size_t>(c.off / g->stride); k < g->cell_ext.size() && k * g->stride < c.off + c.size; ++k)
        g->cell_ext[k] = -1;
    g_lz_dropped.fetch_add(1, std::memory_order_relaxed);
    g_lz_dropped_bytes.fetch_add(c.size, std::memory_order_relaxed);
    g_lz_live_bytes.fetch_sub(static_cast<int64_t>(c.size), std::memory_order_relaxed);
    destroy_chunk(c);
    g->ext_free.push_back(static_cast<int32_t>(ext_index));
}

// A span of a lazy pool: the statistics of a drop and destroy_chunk. The caller erases it (lazy) or leaves the empty slot (copy pools:
// land records point into the deque, which an erase in the middle would move). Render thread.
void pool_drop_span(PoolGpu* g, PoolChunk& c) {
    (void)g;
    g_lz_dropped.fetch_add(1, std::memory_order_relaxed);
    g_lz_dropped_bytes.fetch_add(c.size, std::memory_order_relaxed);
    g_lz_live_bytes.fetch_sub(static_cast<int64_t>(c.size), std::memory_order_relaxed);
    destroy_chunk(c);
}

// Eviction of a copy pool's chunk (an ext entry or a span): with g_live_mu held and only if the pool is still live (lazy_drop_idle's order).
bool pool_drop_chunk_if_live(PoolGpu* g, PoolChunk* c) {
    std::lock_guard<std::mutex> lk(g_live_mu);
    if (!g || !g_live.count(g) || !c->buffer || pcopy_busy(*c)) return false;
    for (size_t i = 0; i < g->ext.size(); ++i)
        if (&g->ext[i] == c) { pool_drop_ext(g, i); return true; }
    pool_drop_span(g, *c);     // a span: its slot stays empty
    return true;
}

// After an import ran out of memory (g_oom_sweep): imports of every pool, chunked and whole ones too, that no bind used for kOomIdle presents
// and whose last submission has completed are destroyed, so the pages they pinned are free for the retry (retry_due). Same rules as
// lazy_drop_idle; a dropped chunk is imported again at its next bind (tried is reset). Shadows are not imports and stay (pcopy_evict_for).
// At most once per kRetryFirst presents; one summary line per 600 presents at most. Render thread, start of a submission.
constexpr uint32_t kOomIdle = 300;
void oom_drop_idle(uint32_t now) {
    static uint32_t last = 0, last_log = 0;
    static uint64_t n_acc = 0, bytes_acc = 0;
    if (now - last < kRetryFirst || !g_oom_sweep.exchange(false, std::memory_order_relaxed)) return;
    last = now;
    const uint64_t done = poll_completed();
    const uint64_t cur = current_serial();
    const auto idle_now = [&](const PoolChunk& c) {
        return c.buffer && !c.failed && !c.is_shadow && now - c.used_at > kOomIdle && c.used_serial <= done && c.used_serial < cur;
    };
    uint64_t n = 0, bytes = 0;
    const auto count = [&](const PoolChunk& c) { ++n; bytes += c.size; };
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        for (PoolGpu* g : g_live) {
            for (PoolChunk& c : g->chunks)
                if (idle_now(c)) { count(c); destroy_chunk(c); }
            for (size_t i = 0; i < g->ext.size(); ++i)
                if (idle_now(g->ext[i])) { count(g->ext[i]); pool_drop_ext(g, i); }
            for (auto it = g->spans.begin(); it != g->spans.end();) {
                if (!idle_now(*it)) { ++it; continue; }
                count(*it);
                if (g->lazy) pool_drop_span(g, *it);   // the lazy statistics count lazy pools' spans only
                else destroy_chunk(*it);
                if (g->copy) ++it;                     // the empty slot stays (pcopy_span reuses it)
                else it = g->spans.erase(it);
            }
        }
    }
    n_acc += n;
    bytes_acc += bytes;
    if (n_acc && now - last_log >= 600) {
        last_log = now;
        NXLOG_I(kTag, "an import ran out of memory: dropped %llu idle imports (%llu MiB) unused for %u presents or more, so the retry has room",
                static_cast<unsigned long long>(n_acc), static_cast<unsigned long long>(bytes_acc >> 20), kOomIdle);
        n_acc = bytes_acc = 0;
    }
}

// [nvn] pool_lazy: imports of lazy pools no bind resolved to for [nvn] pool_lazy_idle presents, whose last submission has completed, are
// destroyed (their cells are imported again at the next bind). Their pages leave every later submission's BO list. Nothing outside one
// submission keeps a pool buffer except texel buffer views, which destroy_chunk forgets. Checked every 64 presents, and a summary line every
// 1200. Render thread, start of a submission (mirror_begin_submit), before anything of it is recorded.
// [nvn] pool_copy: the same for shadows, after [nvn] pool_copy_idle presents and only once every GPU write into them has landed
// (pcopy_busy). One log line per drop (both modes). Any mode: the out-of-memory sweep first (oom_drop_idle).
void lazy_drop_idle() {
    const uint32_t now = presents_now();
    ahb_merge_pending();
    oom_drop_idle(now);
    const bool copy = pool_copy_on();
    if (!lazy_on() && !copy) return;
    static uint32_t last = 0, last_log = 0;
    const uint32_t idle = copy ? pool_copy_idle() : lazy_idle();
    if (now - last < (idle ? std::min<uint32_t>(64, idle) : 64)) return;
    last = now;
    if (idle) {
        const uint64_t done = poll_completed();
        const uint64_t cur = current_serial();
        // A cell on an AHardwareBuffer waits longer ([nvn] pool_ahb_idle): dropping it frees no memory (its bytes move back onto private
        // pages, still resident) and the next bind pays the move again (1922: 254 idle drops in 9 min, a move each ~13 ms).
        const auto idle_now = [&](const PoolChunk& c) {
            return c.buffer && !c.failed && now - c.used_at > (c.ahb ? std::max(idle, ahb_idle()) : idle) && c.used_serial <= done && c.used_serial < cur &&
                   !(c.is_shadow && pcopy_busy(c));
        };
        const auto log_drop = [&](const PoolGpu* g, const PoolChunk& c, const char* what) {
            NXLOG_I(kTag, "pool %p: %s %s at offset 0x%llx (%llu KiB) dropped, unused for %u presents", static_cast<const void*>(g->base),
                    c.is_shadow ? "shadow" : "import", what, static_cast<unsigned long long>(c.off), static_cast<unsigned long long>(c.size >> 10),
                    now - c.used_at);
        };
        std::lock_guard<std::mutex> lk(g_live_mu);
        for (PoolGpu* g : g_live) {
            if (!g->lazy) continue;
            for (size_t i = 0; i < g->ext.size(); ++i) {
                PoolChunk& c = g->ext[i];
                if (!idle_now(c)) continue;
                log_drop(g, c, "cells");
                pool_drop_ext(g, i);
            }
            for (auto it = g->spans.begin(); it != g->spans.end();) {
                if (!idle_now(*it)) { ++it; continue; }
                log_drop(g, *it, "span");
                pool_drop_span(g, *it);
                if (g->copy) ++it;                 // the empty slot stays (pcopy_span reuses it)
                else it = g->spans.erase(it);
            }
        }
    }
    if (now - last_log >= 1200) {
        last_log = now;
        if (copy) pcopy_log_summary(now);
        else
            NXLOG_I(kTag, "lazy pool imports: %lld MiB live; imported %llu MiB in %llu chunks and %llu spans so far, dropped %llu MiB in %llu; %llu texture uploads on the CPU instead of an import",
                    static_cast<long long>(g_lz_live_bytes.load() >> 20), static_cast<unsigned long long>(g_lz_imported_bytes.load() >> 20),
                    static_cast<unsigned long long>(g_lz_imports.load()), static_cast<unsigned long long>(g_lz_spans.load()),
                    static_cast<unsigned long long>(g_lz_dropped_bytes.load() >> 20), static_cast<unsigned long long>(g_lz_dropped.load()),
                    static_cast<unsigned long long>(g_lz_cpu_untiles.load()));
    }
}

void pool_gpu_destroy(PoolGpu* p) {
    if (!p) return;
    bool was_live = false;
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        was_live = g_live.erase(p) != 0;
        if (!was_live && !p->failed) return;   // already destroyed by pool_shutdown
    }
    if (was_live) g_gauge_pools_live.sub(1);
    if (p->mirror) mirror_destroy(p);
    for (PoolChunk& c : p->chunks) destroy_chunk(c);
    for (PoolChunk& c : p->spans) {
        if (p->lazy && c.buffer) g_lz_live_bytes.fetch_sub(static_cast<int64_t>(c.size), std::memory_order_relaxed);
        destroy_chunk(c);
    }
    for (PoolChunk& c : p->ext) {
        if (c.buffer) g_lz_live_bytes.fetch_sub(static_cast<int64_t>(c.size), std::memory_order_relaxed);
        destroy_chunk(c);
    }
    if (p->copy) pcopy_pool_destroy(p);
    delete p;
}


// ---- device-local copies of pool pages (S38) ---------------------------------------------------------------------
// The game's vertex, index and uniform data live in its memory pools, which are host memory: every draw read them over PCIe (S34). A pool
// that draws read from gets a device-local buffer of the same size (the mirror). A page is copied into it, in a transfer at the start of a
// submission, after some draw wanted it; from then on draws whose whole range is in valid pages read the mirror. A page stops being valid
// when the CPU writes it (the write tracker made it read-only when it was copied, nxrt/write_watch.h) or when the GPU writes it (copies,
// UpdateUniformBuffer, reports, storage buffers: the replay calls note_gpu_write). Until it is copied again, draws that touch it read the
// pool itself, as before. A page written again soon after every copy (a ring buffer the game refills each frame) is "hot": it is left in
// host memory for a while instead of faulting and being copied every frame.
//
// The copy is made of chunks (64 MiB, or 16 MiB under a smaller cap: nvn_mirror_cap.h), each created the first time a draw wants one of
// its pages, so a pool of gigabytes (the game's 3.5 GiB graphics heap) costs video memory only for the parts draws read. A bind that spans
// two chunks reads the pool. When the cap is used up, chunks no draw used for a while are released for new ones (release_idle_chunks).
//
// Sparse copies ([nvn] mirror_sparse, nvn_mirror_cap.h: a cap under kMirrorLargeCap on a discrete GPU that can bind sparse buffers): the
// copy is one sparse buffer the size of the pool instead of chunks, bound to device-local memory in granules of kMirrorGranule, each the
// first time a draw wants one of its pages, so the cap holds the granules draws read rather than whole chunks around them, and no bind is
// across two chunks. Idea from pokopia-native (MIT), windows/src/nxrt/vk/vk_mem.c: one sparse device-local buffer per pool with 2 MB
// granules bound on first use. A granule a bind, fill or copy wants is bound by one vkQueueBindSparse at the start of a later submission
// (sparse_submit) and used once that bind has run (sparse_poll); until then its pages are read from the pool. Idle granules are unbound
// when the cap is used up (sparse_release). The memory is 32 MiB blocks cut into granules (sparse_piece).
//
// [nvn] pool_mirror = on (default) | off.

namespace {

enum class MirrorMode { Off, On };
constexpr uint64_t kMaxBindPages = (64ull << 20) / kPageBytes;      // a binding over more than 64 MiB stays in the pool
constexpr uint64_t kCopyBudget = 64ull << 20;                        // bytes copied per submission at most (an area load can want hundreds of MiB)
constexpr uint8_t kHotHits = 2;                                      // two copies in a row overwritten before any draw read them: the page is hot ...
constexpr uint32_t kHotHold = 600;                                   // ... and is not copied for 600 presents, twice that the next time, ...
constexpr uint8_t kHotMaxShift = 4;                                  // ... up to 16 times
constexpr uint32_t kHotWindow = 4;                                   // a write this many presents or fewer after the copy counts even when draws read it

// [nvn] mirror_hot_used (default on): a page the CPU rewrites within kHotWindow presents of its copy, kHotHits times in a row, goes hot even
// when draws read it (per-frame vertices, uniforms and texels). Each such rewrite was a write fault on the game's thread (a vectored exception
// and a VirtualProtect, tens of microseconds) and a copy; hot, the page stays writable and draws read it from the pool, like data the console
// streams, while geometry the game writes once stays in the device-local copy. It is tried again after the hold, like any hot page.
bool hot_used_on() {
    static const bool on = config_get_bool("nvn", "mirror_hot_used", true);
    return on;
}

}  // namespace

namespace pool_detail {
std::vector<Mirror*> g_mirrors;      // render thread
uint64_t g_mirror_bytes = 0;         // video memory of the chunks made
uint64_t g_released_bytes = 0;       // video memory of the chunks released for new ones (release_idle_chunks), ever
uint64_t g_released_n = 0;
std::atomic<uint64_t> g_st_chunk_bytes_made{0};   // video memory of the copy chunks made, ever (the hitch line: new chunks during a slow frame)
std::atomic<int64_t> g_st_live_bytes{0};   // video memory of the chunks made, for the gauge
uint32_t presents_now() { return static_cast<uint32_t>(counters().presents.load(std::memory_order_relaxed)); }
}  // namespace pool_detail

namespace {
uint32_t g_release_tried_at = UINT32_MAX;   // present count of the last release attempt: at most one search per present
bool g_mirror_on = false;            // this submission reads mirrors (mode on and, with [nvn] gpuperf_ab, an "on" window)
std::vector<uint64_t> g_written_tmp;
std::vector<VkBufferCopy> g_copy_tmp;

// Arming budget of one submission ([nvn] mirror_arm_ms, default 3; 0 = no limit). Each arm is a VirtualQuery walk and a VirtualProtect; while
// the game streams an area they took the render thread up to 490 ms a frame (hitch line "write-watch arming"). Past the budget no page is
// armed or copied in this submission: draws read those pages from the pool itself (always current), and the copies wait for the next
// submissions. Render thread.
int64_t g_arm_spent_ns = 0;
std::atomic<uint64_t> g_st_arm_deferred{0};

int64_t arm_budget_ns() {
    static const int64_t ns = std::max<int64_t>(0, config_get_int("nvn", "mirror_arm_ms", 3)) * 1000000;
    return ns;
}

bool arm_in_budget() {
    const int64_t b = arm_budget_ns();
    if (!b || g_arm_spent_ns < b) return true;
    g_st_arm_deferred.fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool arm_timed(mem::ww::Region* r, uint64_t first, uint64_t count) {
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = mem::ww::arm(r, first, count);
    g_arm_spent_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    return ok;
}

std::atomic<int64_t> g_st_dev_binds{0}, g_st_host_binds{0}, g_st_copied{0}, g_st_hot{0};
// statistics for the summary line (render thread): binds by use (to the copy / to the pool / not eligible), pages made stale by GPU writes by use
int64_t g_use_dev[3] = {}, g_use_host[3] = {}, g_use_skip[3] = {};
int64_t g_skip_why[5] = {};          // binds not eligible: outside a pool (or past its end), over 64 MiB, pool without a copy, two chunks, no chunk
int64_t g_wr_pages[6] = {}, g_wr_calls[6] = {};

MirrorMode mirror_mode() {
    static const MirrorMode m = [] {
        // Apple silicon has one memory for the CPU and the GPU, so a device-local copy of a pool page is a copy of the same memory: it
        // buys nothing and costs a copy per draw. Off by default there; [nvn] pool_mirror = on still turns it on.
#if defined(__APPLE__)
        const std::string v = config_get_str("nvn", "pool_mirror", "off");
#else
        const std::string v = config_get_str("nvn", "pool_mirror", "on");
#endif
        if (v == "on" || v == "1" || v == "true") return MirrorMode::On;
        return MirrorMode::Off;
    }();
    return m;
}

// The cap of the copies ([nvn] pool_mirror_mb, or from the card's video memory when it is not set) and their chunk size (nvn_mirror_cap.h),
// logged once.
MirrorCap mirror_budget() {
    uint64_t vram = 0;
    bool shared = false, discrete = false;
    if (VkPhysicalDevice pd = device().physical()) {
        VkPhysicalDeviceProperties pp{};
        vkGetPhysicalDeviceProperties(pd, &pp);
        shared = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU || pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        discrete = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(pd, &mp);
        for (uint32_t h = 0; h < mp.memoryHeapCount; ++h)
            if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram = std::max<uint64_t>(vram, mp.memoryHeaps[h].size);
    }
    const int64_t set_mb = config_has("nvn", "pool_mirror_mb") ? std::max<int64_t>(0, config_get_int("nvn", "pool_mirror_mb", 0)) : -1;
    MirrorCap c = mirror_cap(vram, set_mb, shared);
    // [nvn] mirror_sparse = auto (default: nvn_mirror_cap.h mirror_sparse) | off
    const std::string sv = config_get_str("nvn", "mirror_sparse", "auto");
    const bool allowed = !(sv == "off" || sv == "0" || sv == "false");
    const gfx::DeviceFeatures& ft = device().features();
    const bool supported = ft.sparse_binding && ft.sparse_residency_buffer && ft.sparse_queue;
    c.sparse = mirror_sparse(c, discrete, supported, allowed);
    const char* not_sparse = "";      // a small cap that keeps its chunks: why (a large cap or no copies say nothing, as before)
    if (!c.sparse && c.bytes && c.bytes < kMirrorLargeCap)
        not_sparse = !allowed ? " ([nvn] mirror_sparse = off)" : !discrete ? " (not a discrete GPU)" : " (no sparse buffer binding on this device)";
    if (c.sparse)
        NXLOG_I(kTag, "pool copies: cap %llu MiB (%s; largest device-local heap %llu MiB), granules of %llu MiB (sparse)", static_cast<unsigned long long>(c.bytes >> 20),
                c.why, static_cast<unsigned long long>(vram >> 20), static_cast<unsigned long long>(kMirrorGranule >> 20));
    else
        NXLOG_I(kTag, "pool copies: cap %llu MiB (%s; largest device-local heap %llu MiB), chunks of %llu MiB%s%s", static_cast<unsigned long long>(c.bytes >> 20),
                c.why, static_cast<unsigned long long>(vram >> 20), static_cast<unsigned long long>(c.chunk_bytes >> 20), not_sparse,
                c.bytes ? "" : ": no device-local copies");
    return c;
}

const MirrorCap& mirror_cfg() {
    static const MirrorCap c = mirror_budget();
    return c;
}
}  // namespace

namespace pool_detail {
uint64_t mirror_cap_bytes() { return mirror_cfg().bytes; }
uint64_t chunk_bytes() { return mirror_cfg().chunk_bytes; }
}  // namespace pool_detail

namespace {
bool sparse_on() { return mirror_cfg().sparse; }

bool bit_get(const std::vector<uint64_t>& v, uint64_t i) { return (v[static_cast<size_t>(i >> 6)] >> (i & 63)) & 1; }
}  // namespace

namespace pool_detail {
void bit_put(std::vector<uint64_t>& v, uint64_t i, bool on) {
    if (on) v[static_cast<size_t>(i >> 6)] |= uint64_t{1} << (i & 63);
    else v[static_cast<size_t>(i >> 6)] &= ~(uint64_t{1} << (i & 63));
}
}  // namespace pool_detail

namespace {

bool page_valid(const Mirror& m, uint64_t p) { return mem::ww::page_valid(m.ww, p); }
void out_register(Mirror* m);
bool new_servable(const Mirror& m, uint64_t first, uint64_t last);

bool range_valid(const Mirror& m, uint64_t first, uint64_t count) { return mem::ww::all_valid(m.ww, first, count); }

Mirror* mirror_for(PoolGpu* pg, MemoryPool* mp) {
    if (pg->mirror || pg->mirror_tried) return pg->mirror;
    pg->mirror_tried = true;
    if (!mp || mp->is_virtual || mp->is_shader_code || mp->dead.load() || pg->failed) return nullptr;
    // Tracked copies change the protection of the CPU's view of the pages. With [nvn] pool_view = false the GPU import is that same view;
    // that combination is not tried: no copy.
    if (!pg->viewed) return nullptr;
    // A lazy pool's imports are runs of cells, not the 64 MiB-aligned chunks the copy's chunks read from (mirror_src), and come and go.
    if (pg->lazy) return nullptr;
    const uint64_t budget = mirror_cap_bytes();
    if (budget == 0) return nullptr;

    auto m = std::make_unique<Mirror>();
    // Without tracking of the CPU's writes there is no copy: a copy that misses a write serves old vertices and indices, and after an area
    // load those can point anywhere (an untracked experiment lost the Vulkan device at the first load).
    m->ww = mem::ww::region_create(reinterpret_cast<uint64_t>(pg->base), pg->size);
    if (!m->ww) {
        NXLOG_I(kTag, "pool %p (%llu KiB) gets no device-local copy: its writes cannot be tracked (not in the heap's primary view)",
                static_cast<void*>(pg->base), static_cast<unsigned long long>(pg->size >> 10));
        return nullptr;
    }
    m->pg = pg;
    if (!sparse_on() || !sparse_create(*m)) {    // sparse_create fills chunk_used_* per granule
        m->chunks.resize(static_cast<size_t>((pg->size + chunk_bytes() - 1) / chunk_bytes()));
        m->chunk_used_at.assign(m->chunks.size(), 0);
        m->chunk_used_serial.assign(m->chunks.size(), 0);
    }
    m->pool_flags = mp->flags;
    m->npages = pg->size / kPageBytes;
    const size_t words = static_cast<size_t>((m->npages + 63) / 64);
    m->want.assign(words, 0);
    m->copied_at.assign(static_cast<size_t>(m->npages), 0);
    m->used.assign(words, 0);
    m->score.assign(static_cast<size_t>(m->npages), 0);
    m->backoff.assign(static_cast<size_t>(m->npages), 0);
    m->hot_until.assign(static_cast<size_t>(m->npages), 0);
    m->pool_bytes = pg->size;
    m->gpu_new.reset(new std::atomic<uint64_t>[words]);
    m->cpu_read.reset(new std::atomic<uint64_t>[words]);
    for (size_t i = 0; i < words; ++i) { m->gpu_new[i].store(0, std::memory_order_relaxed); m->cpu_read[i].store(0, std::memory_order_relaxed); }
    out_register(m.get());
    if (m->sparse)
        NXLOG_I(kTag, "pool %p: device-local copy (%llu KiB in %zu granules of %llu MiB bound on demand (sparse), pool flags 0x%x, %s)", static_cast<void*>(pg->base),
                static_cast<unsigned long long>(pg->size >> 10), m->gstate.size(), static_cast<unsigned long long>(kMirrorGranule >> 20),
                static_cast<unsigned>(mp->flags), "writes tracked");
    else
        NXLOG_I(kTag, "pool %p: device-local copy (%llu KiB in %zu chunks made on demand, pool flags 0x%x, %s)", static_cast<void*>(pg->base),
                static_cast<unsigned long long>(pg->size >> 10), m->chunks.size(), static_cast<unsigned>(mp->flags), "writes tracked");
    pg->mirror = m.release();
    g_mirrors.push_back(pg->mirror);
    return pg->mirror;
}

// The CPU wrote these pages since their copy: they wait for the next draw that wants them. A copy the CPU overwrote before any draw read it
// was wasted (data the game writes for one frame, a ring buffer): after kHotHits of those in a row the page is hot and stays in the pool for
// a hold that doubles every time it comes back.
void absorb_writes(Mirror& m, uint32_t now) {
    g_written_tmp.clear();
    const uint64_t w0 = ft::g_split_on ? mem::ww::take_stats().words : 0;
    mem::ww::take_written(m.ww, g_written_tmp);
    if (ft::g_split_on) {
        ft::split_count(ft::kCntAbsorb);
        if (g_written_tmp.empty()) ft::split_count(ft::kCntAbsorbEmpty);
        ft::split_add(ft::kCntAbsorbPages, g_written_tmp.size());
        ft::split_add(ft::kCntWwWords, mem::ww::take_stats().words - w0);
    }
    m.st_written += static_cast<int64_t>(g_written_tmp.size());
    for (uint64_t p : g_written_tmp) {
        const size_t i = static_cast<size_t>(p);
        bit_put(m.want, p, false);
        if (m.copied_at[i] == 0) continue;                     // never copied: nothing was wasted
        const bool soon = hot_used_on() && now - m.copied_at[i] <= kHotWindow;   // rewritten right after its copy: per-frame data
        if (bit_get(m.used, p) && !soon) {
            m.score[i] = 0;
            m.backoff[i] = 0;
            continue;
        }
        if (++m.score[i] >= kHotHits) {
            if (m.hot_until[i] <= now) g_st_hot.fetch_add(1, std::memory_order_relaxed);
            m.hot_until[i] = now + (kHotHold << m.backoff[i]);
            if (m.backoff[i] < kHotMaxShift) ++m.backoff[i];
            m.score[i] = 0;
        }
    }
}

bool new_get(const Mirror& m, uint64_t p) { return (m.gpu_new[static_cast<size_t>(p >> 6)].load(std::memory_order_acquire) >> (p & 63)) & 1; }

bool copyable(const Mirror& m, uint64_t i, uint32_t now) {
    return bit_get(m.want, i) && !page_valid(m, i) && !new_get(m, i) && m.hot_until[static_cast<size_t>(i)] <= now && !mem::ww::page_banned(m.ww, i);
}

void log_summary(uint32_t now) {
    static uint32_t last = 0;
    if (now - last < 1200) return;
    last = now;
    uint64_t valid = 0, hot = 0;
    for (const Mirror* m : g_mirrors)
        for (uint64_t p = 0; p < m->npages; ++p) {
            valid += page_valid(*m, p) ? 1 : 0;
            hot += m->hot_until[static_cast<size_t>(p)] > now ? 1 : 0;
        }
    char sp[224] = "";
    if (sparse_live()) sparse_log(sp, sizeof sp);   // sparse copies: granules bound now, and the binds of this period (since the last summary)
    NXLOG_I(kTag, "pool mirrors: %zu, %llu MiB, valid %llu MiB, hot %llu KiB; binds to mirrors %lld, to pools %lld; copied %lld MiB; write faults %llu; "
            "chunks released for new ones %llu (%llu MiB)%s",
            g_mirrors.size(), static_cast<unsigned long long>(g_mirror_bytes >> 20), static_cast<unsigned long long>(valid * kPageBytes >> 20),
            static_cast<unsigned long long>(hot * kPageBytes >> 10), static_cast<long long>(g_st_dev_binds.load()), static_cast<long long>(g_st_host_binds.load()),
            static_cast<long long>(g_st_copied.load() >> 20), static_cast<unsigned long long>(mem::ww::faults()),
            static_cast<unsigned long long>(g_released_n), static_cast<unsigned long long>(g_released_bytes >> 20), sp);
    NXLOG_I(kTag, "pool mirror binds (copy/pool/not eligible): vertex %lld/%lld/%lld index %lld/%lld/%lld uniform %lld/%lld/%lld; GPU writes (calls/pages): storage %lld/%lld "
            "stream-out %lld/%lld image copy %lld/%lld update %lld/%lld fill %lld/%lld copy %lld/%lld",
            (long long)g_use_dev[0], (long long)g_use_host[0], (long long)g_use_skip[0], (long long)g_use_dev[1], (long long)g_use_host[1], (long long)g_use_skip[1],
            (long long)g_use_dev[2], (long long)g_use_host[2], (long long)g_use_skip[2], (long long)g_wr_calls[0], (long long)g_wr_pages[0], (long long)g_wr_calls[1],
            (long long)g_wr_pages[1], (long long)g_wr_calls[2], (long long)g_wr_pages[2], (long long)g_wr_calls[3], (long long)g_wr_pages[3], (long long)g_wr_calls[4],
            (long long)g_wr_pages[4], (long long)g_wr_calls[5], (long long)g_wr_pages[5]);
    NXLOG_I(kTag, "pool mirror binds not eligible: outside a pool %lld, over 64 MiB %lld, pool without a copy %lld, across two chunks %lld, no chunk %lld",
            (long long)g_skip_why[0], (long long)g_skip_why[1], (long long)g_skip_why[2], (long long)g_skip_why[3], (long long)g_skip_why[4]);
    std::vector<const Mirror*> top(g_mirrors.begin(), g_mirrors.end());
    std::sort(top.begin(), top.end(), [](const Mirror* a, const Mirror* b) { return a->st_copied > b->st_copied; });
    for (size_t i = 0; i < top.size() && i < 6; ++i) {
        uint64_t v = 0;
        for (uint64_t p = 0; p < top[i]->npages; ++p) v += page_valid(*top[i], p) ? 1 : 0;
        NXLOG_I(kTag, "  mirror of %llu KiB (flags 0x%x): valid %llu KiB, copied %lld KiB, written by the CPU after a copy %lld KiB", (unsigned long long)(top[i]->npages * 4),
                top[i]->pool_flags, (unsigned long long)(v * 4), (long long)(top[i]->st_copied * 4), (long long)(top[i]->st_written * 4));
    }
}

struct MirrorGauges {
    MirrorGauges() {
        nxrt::gauge_register("nvn.mirror.bytes", [] { return g_st_live_bytes.load(std::memory_order_relaxed); });
        nxrt::gauge_register("nvn.mirror.copied_mb", [] { return g_st_copied.load(std::memory_order_relaxed) >> 20; });
        nxrt::gauge_register("nvn.mirror.dev_binds", [] { return g_st_dev_binds.load(std::memory_order_relaxed); });
        nxrt::gauge_register("nvn.mirror.host_binds", [] { return g_st_host_binds.load(std::memory_order_relaxed); });
        nxrt::gauge_register("nvn.mirror.hot_pages", [] { return g_st_hot.load(std::memory_order_relaxed); });
        nxrt::gauge_register("nvn.pool.lazy_mb", [] { return g_lz_live_bytes.load(std::memory_order_relaxed) >> 20; });
        // the hitch log (nxrt/gauge.h): growth during a slow frame
        nxrt::hitch_add_counter("pool_mirror_copied_kb", []() -> uint64_t { return static_cast<uint64_t>(g_st_copied.load(std::memory_order_relaxed)) >> 10; });
        nxrt::hitch_add_counter("write_faults", []() -> uint64_t { return mem::ww::faults(); });
        nxrt::hitch_add_counter("mirror_arms_deferred", []() -> uint64_t { return g_st_arm_deferred.load(std::memory_order_relaxed); });
        nxrt::hitch_add_counter("pool_mirror_chunks_mb", []() -> uint64_t { return g_st_chunk_bytes_made.load(std::memory_order_relaxed) >> 20; });
        nxrt::hitch_add_counter("pool_mirror_bind_us", []() -> uint64_t { return sparse_bind_us(); });   // vkQueueBindSparse (sparse copies)
        nxrt::hitch_add_counter("pool_lazy_imported_mb", []() -> uint64_t { return g_lz_imported_bytes.load(std::memory_order_relaxed) >> 20; });
        nxrt::hitch_add_counter("pools_imported", []() -> uint64_t { Counters* c = counters_if(); return c ? c->pools_imported.load(std::memory_order_relaxed) : 0; });
    }
    ~MirrorGauges() {
        for (const char* n : {"nvn.mirror.bytes", "nvn.mirror.copied_mb", "nvn.mirror.dev_binds", "nvn.mirror.host_binds", "nvn.mirror.hot_pages", "nvn.pool.lazy_mb"}) nxrt::gauge_unregister(n);
    }
};
MirrorGauges g_mirror_gauges;

}  // namespace

void out_unregister(Mirror* m);
void out_retire();
void out_log();
bool out_holds(VkBuffer buf, VkDeviceSize lo, VkDeviceSize hi);

bool mirror_enabled() { return mirror_mode() != MirrorMode::Off; }

namespace pool_detail {

// A chunk (sparse: a granule) that may be released: made (bound), named by nothing for kChunkIdle presents, its last submission completed,
// and holding no compute result newer than the pool (gpu_new pages, or an out entry that still copies back from it).
bool chunk_idle(const Mirror& m, size_t ci, uint32_t now, uint64_t done, uint64_t cur) {
    if (!(m.sparse ? m.gstate[ci] == kGranBound : m.chunks[ci].buffer != VK_NULL_HANDLE) || now - m.chunk_used_at[ci] <= kChunkIdle) return false;
    if (m.chunk_used_serial[ci] > done || m.chunk_used_serial[ci] >= cur) return false;
    const uint64_t unit = m.sparse ? kMirrorGranule : chunk_bytes();
    const uint64_t cpages = unit / kPageBytes, first = ci * cpages, end = std::min(m.npages, first + cpages);
    for (uint64_t p = first; p < end; ++p)
        if (new_get(m, p)) return false;
    return m.sparse ? !out_holds(m.sbuf, ci * unit, (ci + 1) * unit) : !out_holds(m.chunks[ci].buffer, 0, UINT64_MAX);
}

}  // namespace pool_detail

namespace {

// The cap is used up and `need` more bytes are wanted: releases idle chunks (chunk_idle) of any mirror, the least recently used first, until
// they fit. Their pages stop being valid (still armed: write_watch.h), so a draw that wants them again reads the pool until they are copied
// into a chunk again. Without this the chunks made for the first areas visited held the whole cap for the session and later areas read the
// pools (#694). At most one search per present: draws that find no chunk in that present read the pools, as before. Render thread.
bool release_idle_chunks(uint64_t need) {
    const uint32_t now = presents_now();
    if (g_release_tried_at == now) return false;
    g_release_tried_at = now;
    const uint64_t cap = mirror_cap_bytes(), done = poll_completed(), cur = current_serial();
    const uint64_t cpages = chunk_bytes() / kPageBytes;
    while (g_mirror_bytes + need > cap) {
        Mirror* best = nullptr;
        size_t bi = 0;
        for (Mirror* m : g_mirrors)
            for (size_t i = 0; i < m->chunks.size(); ++i)
                if ((!best || now - m->chunk_used_at[i] > now - best->chunk_used_at[bi]) && chunk_idle(*m, i, now, done, cur)) { best = m; bi = i; }
        if (!best) return false;
        Mirror& m = *best;
        gfx::Buffer old = m.chunks[bi];
        m.chunks[bi] = gfx::Buffer{};
        const uint64_t first = bi * cpages, n = std::min(m.npages, first + cpages) - first;
        mem::ww::invalidate(m.ww, first, n);
        for (uint64_t p = first; p < first + n; ++p) {
            bit_put(m.want, p, false);
            bit_put(m.used, p, false);
            m.copied_at[static_cast<size_t>(p)] = 0;
            m.score[static_cast<size_t>(p)] = 0;
        }
        forget_buffer_views(old.buffer);     // compute texel buffers bound to the copy
        defer_destroy([old]() mutable { if (active()) device().destroy_buffer(old); });
        g_mirror_bytes -= std::min<uint64_t>(g_mirror_bytes, old.size);
        g_released_bytes += old.size;
        ++g_released_n;
    }
    g_st_live_bytes.store(static_cast<int64_t>(g_mirror_bytes), std::memory_order_relaxed);
    return true;
}

}  // namespace

// The chunk of the copy that holds page `page`, made now if it is not yet (null: over the budget or out of video memory). Every call marks
// the chunk used by the submission being recorded (release_idle_chunks).
VkBuffer mirror_chunk(Mirror& m, uint64_t page) {
    const size_t ci = static_cast<size_t>(page * kPageBytes / chunk_bytes());
    if (ci >= m.chunks.size()) return VK_NULL_HANDLE;
    gfx::Buffer& c = m.chunks[ci];
    m.chunk_used_at[ci] = presents_now();
    m.chunk_used_serial[ci] = current_serial();
    if (c.buffer) return c.buffer;
    const uint64_t budget = mirror_cap_bytes();
    const uint64_t bytes = std::min<uint64_t>(chunk_bytes(), m.pool_bytes - ci * chunk_bytes());
    if (g_mirror_bytes + bytes > budget && !release_idle_chunks(bytes)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            NXLOG_I(kTag, "pool copies: the budget is used up (%llu MiB): chunks no draw used for %u presents are released for new ones, until then "
                    "further chunks stay in the pools", static_cast<unsigned long long>(g_mirror_bytes >> 20), kChunkIdle);
        }
        return VK_NULL_HANDLE;
    }
    if (device().create_buffer(bytes, kMirrorUsage, gfx::MemoryUse::GpuOnly, &c, "nvn pool mirror") != VK_SUCCESS) {
        c = gfx::Buffer{};
        static bool logged = false;
        if (!logged) { logged = true; NXLOG_W(kTag, "a device-local chunk of %llu MiB could not be made: those pages stay in the pool", static_cast<unsigned long long>(bytes >> 20)); }
        return VK_NULL_HANDLE;
    }
    g_mirror_bytes += bytes;
    g_st_chunk_bytes_made.fetch_add(bytes, std::memory_order_relaxed);
    g_st_live_bytes.store(static_cast<int64_t>(g_mirror_bytes), std::memory_order_relaxed);
    return c.buffer;
}

// The pool import the copies of mirror chunk `page` belongs to read from (imported now if it is not yet), and in *base the pool offset of its
// byte 0. A mirror chunk lies wholly in one import chunk: import strides are multiples of every chunk size (kMirrorChunkBytes). Null: the pool part cannot be imported.
VkBuffer mirror_src(Mirror& m, uint64_t page, uint64_t* base) {
    const PoolChunk* c = pool_chunk(m.pg, page * kPageBytes / m.pg->stride);
    if (!c) return VK_NULL_HANDLE;
    *base = c->off;
    return c->buffer;
}

// The mirror window of `size` bytes at pool offset `poff`: its pages, all in one chunk of the pool's mirror (made here if missing), the
// chunk's buffer, the offset in it and the bytes to its end. 0 when there is one, else why not (1 too many pages, 2 no mirror or past its
// end, 3 across chunks, 4 no chunk buffer, kWinBinding: a sparse copy whose granules are not bound yet, asked for; m, first and last are
// set). resolve_read and mirror_span share it.
struct MirrorWindow { Mirror* m = nullptr; uint64_t first = 0, last = 0; VkBuffer chunk = VK_NULL_HANDLE; uint64_t offset = 0, avail = 0; };
constexpr int kWinBinding = 5;
static int mirror_window(PoolGpu* pg, MemoryPool* mp, uint64_t poff, uint64_t size, MirrorWindow* w) {
    const uint64_t first = poff / kPageBytes, last = (poff + size - 1) / kPageBytes;
    if (last - first + 1 > kMaxBindPages) return 1;
    Mirror* m = mirror_for(pg, mp);
    if (!m || last >= m->npages) return 2;
    if (m->sparse) {     // one buffer: never across chunks, offset = pool offset
        w->m = m;
        w->first = first;
        w->last = last;
        if (!sparse_ready(*m, first, last)) return sparse_starved() ? 4 : kWinBinding;
        w->chunk = m->sbuf;
        w->offset = poff;
        w->avail = std::min<uint64_t>(m->pool_bytes, (gran_of(last) + 1ull) * kMirrorGranule) - poff;   // to the end of the last granule
        return 0;
    }
    const uint64_t chunk_pages = chunk_bytes() / kPageBytes;
    if (first / chunk_pages != last / chunk_pages) return 3;
    const VkBuffer cb = mirror_chunk(*m, first);
    if (!cb) return 4;
    w->m = m;
    w->first = first;
    w->last = last;
    w->chunk = cb;
    w->offset = poff - (first / chunk_pages) * chunk_bytes();
    w->avail = std::min<uint64_t>(chunk_bytes(), m->pool_bytes - (first / chunk_pages) * chunk_bytes()) - w->offset;
    return 0;
}

BufRef resolve_read(uint64_t gpu_address, uint64_t size, int use) {
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff);
    if (!g_mirror_on) return out;
    if (!out.ok || !pg || !size) { g_use_skip[use % 3]++; g_skip_why[0]++; return out; }
    MirrorWindow w;
    const int why = mirror_window(pg, mp, poff, size, &w);
    if (why && why != kWinBinding) { g_use_skip[use % 3]++; g_skip_why[why]++; return out; }
    Mirror* m = w.m;
    const uint64_t first = w.first, last = w.last;
    // kWinBinding: the pool now; the pages are wanted, copied once their granules are bound
    if (!why && (range_valid(*m, first, last - first + 1) || (out_lazy() && new_servable(*m, first, last)))) {
        out.buffer = w.chunk;
        out.offset = w.offset;
        out.avail = w.avail;
        for (uint64_t p = first; p <= last; ++p) bit_put(m->used, p, true);
        g_st_dev_binds.fetch_add(1, std::memory_order_relaxed);
        g_use_dev[use % 3]++;
        return out;
    }
    g_use_host[use % 3]++;
    for (uint64_t p = first; p <= last; ++p) bit_put(m->want, p, true);
    m->any_want = true;
    m->want_lo = std::min(m->want_lo, first);
    m->want_hi = std::max(m->want_hi, last);
    g_st_host_binds.fetch_add(1, std::memory_order_relaxed);
    return out;
}

MirrorSpan mirror_span(uint64_t gpu_address, uint64_t size) {
    MirrorSpan s;
    if (!g_mirror_on || !size) return s;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff);
    if (!out.ok || !pg) return s;
    MirrorWindow w;
    if (mirror_window(pg, mp, poff, size, &w)) return s;
    s.buf = w.chunk;
    s.offset = w.offset;
    s.valid = range_valid(*w.m, w.first, w.last - w.first + 1) || (out_lazy() && new_servable(*w.m, w.first, w.last));
    s.avail = w.avail;
    return s;
}

void mirror_span_written(uint64_t gpu_address, uint64_t size) {
    if (!g_mirror_on || !size) return;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff);
    if (!out.ok || !pg || !pg->mirror) return;
    Mirror& m = *pg->mirror;
    const uint64_t first = (poff + kPageBytes - 1) / kPageBytes, end = (poff + size) / kPageBytes;   // pages wholly inside
    if (first >= end || end > m.npages) return;
    if (m.sparse && !sparse_bound(m, first, end - 1)) return;   // the copy does not hold these bytes
    const uint32_t now = presents_now();
    for (uint64_t p = first; p < end; ++p)
        if (m.hot_until[static_cast<size_t>(p)] > now || mem::ww::page_banned(m.ww, p)) return;     // per-frame CPU data: leave it untracked
    if (!arm_in_budget() || !arm_timed(m.ww, first, end - first)) return;   // not armed: the pages stay invalid and are read from the pool
    for (uint64_t p = first; p < end; ++p) {
        m.copied_at[static_cast<size_t>(p)] = now ? now : 1;
        bit_put(m.want, p, false);
    }
}

bool mirror_fill(VkCommandBuffer cb, uint64_t gpu_address, uint64_t size, uint64_t* bytes) {
    if (bytes) *bytes = 0;
    if (!g_mirror_on || !size) return false;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff);
    if (!out.ok || !pg || !pg->mirror) return false;
    Mirror& m = *pg->mirror;
    const uint64_t first = poff / kPageBytes, last = (poff + size - 1) / kPageBytes;
    const uint64_t chunk_pages = chunk_bytes() / kPageBytes;
    VkBuffer chunk = VK_NULL_HANDLE;
    uint64_t base = 0;                 // pool offset of the copy buffer's byte 0
    if (m.sparse) {                    // one source import (mirror_src), granules bound
        if (last >= m.npages || last - first + 1 > kMaxBindPages || first * kPageBytes / m.pg->stride != last * kPageBytes / m.pg->stride) return false;
        if (!sparse_ready(m, first, last)) return false;
        chunk = m.sbuf;
    } else {
        if (last >= m.npages || last - first + 1 > kMaxBindPages || first / chunk_pages != last / chunk_pages) return false;
        chunk = mirror_chunk(m, first);
        if (!chunk) return false;
        base = (first / chunk_pages) * chunk_bytes();
    }
    uint64_t src_base = 0;
    const VkBuffer src = mirror_src(m, first, &src_base);
    if (!src) return false;
    const uint32_t now = presents_now();
    for (uint64_t p = first; p <= last; ++p)      // per-frame CPU data (hot) or pages with another view (banned) stay in the pool
        if (!page_valid(m, p) && (m.hot_until[static_cast<size_t>(p)] > now || mem::ww::page_banned(m.ww, p))) return false;
    static std::vector<VkBufferCopy> copies;
    copies.clear();
    bool ok = true;
    for (uint64_t p = first; p <= last;) {
        if (page_valid(m, p) || new_get(m, p)) { ++p; continue; }
        uint64_t q = p + 1;
        while (q <= last && !page_valid(m, q) && !new_get(m, q)) ++q;
        if (arm_in_budget() && arm_timed(m.ww, p, q - p)) {   // valid from now until the CPU writes a page; the copy below reads the pool when it runs
            for (uint64_t i = p; i < q; ++i) {
                m.copied_at[static_cast<size_t>(i)] = now ? now : 1;
                bit_put(m.used, i, true);
                bit_put(m.want, i, false);
            }
            copies.push_back(VkBufferCopy{p * kPageBytes - src_base, p * kPageBytes - base, (q - p) * kPageBytes});
            m.st_copied += static_cast<int64_t>(q - p);
            g_st_copied.fetch_add(static_cast<int64_t>((q - p) * kPageBytes), std::memory_order_relaxed);
            if (bytes) *bytes += (q - p) * kPageBytes;
        } else {
            ok = false;
        }
        p = q;
    }
    if (!copies.empty()) vkCmdCopyBuffer(cb, src, chunk, static_cast<uint32_t>(copies.size()), copies.data());
    return ok && (range_valid(m, first, last - first + 1) || new_servable(m, first, last));
}

bool note_gpu_write(uint64_t gpu_address, uint64_t size, int use) {
    if (size && pool_copy_any()) pcopy_note_write(gpu_address, size);   // [nvn] pool_copy: lands in guest memory at completion
    if (g_mirrors.empty() || !size) return false;
    const PoolHit hit = pool_lookup(gpu_address);
    if (!hit.pool || !hit.pool->gpu || !hit.pool->gpu->mirror) return false;
    PoolGpu* pg = hit.pool->gpu;
    Mirror& m = *pg->mirror;
    const uint64_t off = gpu_address - reinterpret_cast<uint64_t>(pg->base);
    if (off >= pg->size) return false;
    const uint64_t first = off / kPageBytes, last = std::min<uint64_t>((off + size - 1) / kPageBytes, m.npages - 1);
    g_wr_calls[use % 6]++;
    g_wr_pages[use % 6] += static_cast<int64_t>(last - first + 1);
    bool stale = false;
    for (uint64_t p = first; p <= last && !stale; ++p) stale = page_valid(m, p);
    mem::ww::invalidate(m.ww, first, last - first + 1);
    for (uint64_t p = first; p <= last; ++p) bit_put(m.want, p, false);
    return stale;
}

void mirror_begin_submit(Frame& f, bool on) {
    const bool coalesce = setup_coalesce_on();
    lazy_drop_idle();
    g_mirror_on = on && mirror_mode() != MirrorMode::Off;
    out_retire();
    out_log();
    if (!g_mirror_on) {
        if (out_any()) out_flush(f.cb, 0, UINT64_MAX, kOutMirrorOff);   // draws of this submission read the pools: results go back first
        return;
    }
    const uint32_t now = presents_now();
    log_summary(now);
    if (sparse_live()) sparse_poll(false);    // granules whose bind has run serve this submission's copies and draws
    uint64_t budget = kCopyBudget;
    bool barrier_done = false;
    g_arm_spent_ns = 0;          // the arming budget is per submission (mirror_fill and mirror_span_written during recording count too)
    for (Mirror* mp : g_mirrors) {
        Mirror& m = *mp;
        absorb_writes(m, now);
        if (!m.any_want) continue;
        if (!arm_in_budget()) continue;   // the wanted pages wait (any_want stays set)
        m.any_want = false;
        g_copy_tmp.clear();
        // setup_coalesce: only [want_lo, want_hi] can hold a wanted page (bits are set only by mirror_bind, which widens the range; outside
        // it every word is zero, which the full walk skips anyway). The range is reset here and set again from where a budget stop leaves.
        uint64_t p = coalesce ? std::min(m.want_lo, m.npages) : 0;
        const uint64_t p_end = coalesce ? std::min(m.want_hi + 1, m.npages) : m.npages;
        m.want_lo = UINT64_MAX;
        m.want_hi = 0;
        while (p < p_end) {
            if (!m.want[static_cast<size_t>(p >> 6)]) { p = (p | 63) + 1; continue; }     // a word with nothing wanted
            if (!bit_get(m.want, p)) { ++p; continue; }
            if (!copyable(m, p, now)) { bit_put(m.want, p, false); ++p; continue; }     // valid already, hot or banned: the next draw asks again
            if (budget < kPageBytes || !arm_in_budget()) {     // the rest waits for the next submission (copy budget or arming time used up)
                m.any_want = true;
                m.want_lo = std::min(m.want_lo, p);
                m.want_hi = std::max(m.want_hi, p_end - 1);
                break;
            }
            const uint64_t chunk_pages = chunk_bytes() / kPageBytes;
            uint64_t src_base = 0;
            // sparse: a granule not bound yet is asked for (sparse_ready); its pages wait, the next draw wants them again
            if (!(m.sparse ? sparse_ready(m, p, p) : mirror_chunk(m, p) != VK_NULL_HANDLE) || !mirror_src(m, p, &src_base)) { bit_put(m.want, p, false); ++p; continue; }
            const uint64_t chunk_end = m.sparse ? sparse_run_end(m, p) : (p / chunk_pages + 1) * chunk_pages;
            uint64_t q = p + 1;
            while (q < m.npages && q < chunk_end && copyable(m, q, now) && (q - p + 1) * kPageBytes <= budget) ++q;
            if (m.sparse) sparse_ready(m, p, q - 1);     // the granules the run reaches (bound: sparse_run_end) are used by this submission
            const bool armed = arm_timed(m.ww, p, q - p);
            for (uint64_t i = p; i < q; ++i) {
                bit_put(m.want, i, false);
                if (!armed) continue;
                m.copied_at[static_cast<size_t>(i)] = now ? now : 1;
                bit_put(m.used, i, false);
            }
            if (armed) {
                const uint64_t base = m.sparse ? 0 : (p / chunk_pages) * chunk_bytes();
                g_copy_tmp.push_back(VkBufferCopy{p * kPageBytes, p * kPageBytes - base, (q - p) * kPageBytes});
                budget -= (q - p) * kPageBytes;
                m.st_copied += static_cast<int64_t>(q - p);
                g_st_copied.fetch_add(static_cast<int64_t>((q - p) * kPageBytes), std::memory_order_relaxed);
            }
            p = q;
        }
        if (g_copy_tmp.empty()) continue;
        if (!barrier_done) {
            memory_barrier(f.cb);      // earlier GPU writes into the pools, and draws still reading the mirrors, come first
            barrier_done = true;
        }
        // the source is the pool's own buffer: the copy reads what the CPU and earlier GPU work left in the pages. The runs are in pool
        // order and never span two chunks: one copy command per chunk. Sparse: never two imports of the pool (sparse_run_end): one copy
        // command per import into the one buffer.
        const uint64_t unit = m.sparse ? m.pg->stride : chunk_bytes();
        for (size_t i = 0; i < g_copy_tmp.size();) {
            const size_t ci = static_cast<size_t>(g_copy_tmp[i].srcOffset / unit);
            size_t j = i + 1;
            while (j < g_copy_tmp.size() && g_copy_tmp[j].srcOffset / unit == ci) ++j;
            uint64_t src_base = 0;
            const VkBuffer src = mirror_src(m, g_copy_tmp[i].srcOffset / kPageBytes, &src_base);   // imported when the run was made
            for (size_t k = i; k < j; ++k) g_copy_tmp[k].srcOffset -= src_base;
            if (src) vkCmdCopyBuffer(f.cb, src, m.sparse ? m.sbuf : m.chunks[ci].buffer, static_cast<uint32_t>(j - i), g_copy_tmp.data() + i);
            i = j;
        }
    }
    if (barrier_done) {
        VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &b;
        ft::split_count(ft::kCntCmdBarrier);
        vkCmdPipelineBarrier2(f.cb, &di);
        if (gpass_on()) gpass_stamp(f, "mirror", 0);      // GPU pass profiler: the copies of this submission
    }
    if (sparse_live()) sparse_submit();       // the granules asked for so far: used by a later submission, once bound
}

void mirror_destroy(PoolGpu* p) {
    Mirror* m = p->mirror;
    if (!m) return;
    p->mirror = nullptr;
    out_unregister(m);
    g_mirrors.erase(std::remove(g_mirrors.begin(), g_mirrors.end(), m), g_mirrors.end());
    if (m->ww) mem::ww::region_destroy(m->ww);
    if (m->sparse) sparse_destroy(*m);
    for (gfx::Buffer& c : m->chunks)
        if (c.buffer) {
            forget_buffer_views(c.buffer);     // compute texel buffers bound to the copy
            g_mirror_bytes -= std::min<uint64_t>(g_mirror_bytes, c.size);
            device().destroy_buffer(c);
        }
    g_st_live_bytes.store(static_cast<int64_t>(g_mirror_bytes), std::memory_order_relaxed);
    delete m;
}


// ---- compute out: results of direct compute bindings held in the copy (nvn_gpu_internal.h) ---------------------------------------
// The copy-back of compute results to the pool streamed ~0.8 GB/s over PCIe, while most results are only read by later GPU work. With
// [nvn] compute_out_lazy (default on) a result stays in the copy after its submission: its pages are marked newer-in-the-copy (gpu_new)
// and guarded (PAGE_NOACCESS, mem::ww::guard). Draws bind the copy for them (resolve_read); a GPU reader of the pool gets them copied back
// first, in queue order (out_flush, called by the replay before such a command); the CPU's first touch of a guarded page faults, and the
// handler waits for the submission that wrote the result and copies it back on its own small submission (out_fetch, also called for
// nvnMemoryPool/BufferInvalidateMappedRange). A page the CPU read once (cpu_read) has its later results copied back at the end of their
// submission, as before, so a result the game reads every frame costs one wait, not one per frame.
namespace {

struct OutEntry {
    uint64_t addr = 0;
    VkDeviceSize size = 0;
    Mirror* m = nullptr;
    uint64_t first = 0, last = 0;       // pool pages it touches
    VkBuffer mbuf = VK_NULL_HANDLE;     // its place in the copy
    VkDeviceSize moff = 0;
    VkBuffer hbuf = VK_NULL_HANDLE;     // its place in the pool's own buffer
    VkDeviceSize hoff = 0;
    bool pending = false;               // written by the submission being recorded
    bool guarded = false;               // its pages are guarded
    uint64_t serial = 0;                // the submission whose result the copy holds (0: only the one being recorded)
    uint64_t flushed = 0;               // a copy-back is recorded in this submission: the guard goes when it completes
};

std::mutex g_out_mu;                    // g_out, g_out_mirrors; never held while touching guest memory
std::vector<OutEntry> g_out;
std::vector<Mirror*> g_out_mirrors;
std::atomic<size_t> g_out_n{0};
std::atomic<uint64_t> g_out_lo{UINT64_MAX}, g_out_hi{0};   // address bounds of the entries (render thread; a quick filter)

// statistics (bytes and counts; the 10 s line)
std::atomic<uint64_t> g_ob_end{0}, g_ob_gpu{0}, g_ob_fault{0}, g_ob_inval{0};
std::atomic<uint64_t> g_why_bytes[kOutWhyCount], g_why_n[kOutWhyCount];   // GPU-reader copy-backs by reason
std::atomic<uint64_t> g_on_fault{0}, g_on_inval{0}, g_on_deferred{0}, g_on_eager_read{0}, g_on_eager_noguard{0}, g_on_gpu_flush{0};

void bits_set(std::atomic<uint64_t>* bm, uint64_t first, uint64_t last, bool on) {
    for (uint64_t p = first; p <= last; ++p) {
        const uint64_t b = uint64_t{1} << (p & 63);
        if (on) bm[p >> 6].fetch_or(b, std::memory_order_acq_rel);
        else bm[p >> 6].fetch_and(~b, std::memory_order_acq_rel);
    }
}
bool bits_any(const std::atomic<uint64_t>* bm, uint64_t first, uint64_t last) {
    for (uint64_t p = first; p <= last; ++p)
        if ((bm[p >> 6].load(std::memory_order_acquire) >> (p & 63)) & 1) return true;
    return false;
}

void out_register(Mirror* m) {
    std::lock_guard<std::mutex> lk(g_out_mu);
    g_out_mirrors.push_back(m);
    static std::once_flag once;
    std::call_once(once, [] { mem::ww::set_guard_handler([](uint64_t addr) { out_fetch(addr, kPageBytes, true); }); });
}

bool new_servable(const Mirror& m, uint64_t first, uint64_t last) {
    for (uint64_t p = first; p <= last; ++p) {
        if (page_valid(m, p)) continue;
        if (!new_get(m, p) || !mem::ww::all_armed(m.ww, p, 1)) return false;   // armed: the CPU has not written it since
    }
    return true;
}

bool overlaps(const OutEntry& e, uint64_t lo, uint64_t hi) {      // page granular: [lo, hi) of addresses
    const uint64_t a0 = e.addr & ~(kPageBytes - 1), a1 = (e.addr + e.size + kPageBytes - 1) & ~(kPageBytes - 1);
    return a0 < hi && lo < a1;
}

// After entries of m covering [first, last] were removed or changed (lock held): pages no entry covers any more are not newer in the
// copy; pages no guarded entry covers lose their guard.
void settle(Mirror* m, uint64_t first, uint64_t last) {
    const uint64_t n = last - first + 1;
    std::vector<uint8_t> cov(static_cast<size_t>(n), 0);     // 1: some entry, 2: some guarded entry
    for (const OutEntry& e : g_out) {
        if (e.m != m || e.last < first || e.first > last) continue;
        const uint64_t a = std::max(e.first, first), b = std::min(e.last, last);
        for (uint64_t p = a; p <= b; ++p) cov[static_cast<size_t>(p - first)] |= static_cast<uint8_t>(1 | (e.guarded ? 2 : 0));
    }
    for (uint64_t p = first; p <= last;) {
        const uint8_t c = cov[static_cast<size_t>(p - first)];
        if (c & 2) { ++p; continue; }
        if (!(c & 1)) bits_set(m->gpu_new.get(), p, p, false);
        uint64_t q = p + 1;
        while (q <= last && !(cov[static_cast<size_t>(q - first)] & 2)) {
            if (!(cov[static_cast<size_t>(q - first)] & 1)) bits_set(m->gpu_new.get(), q, q, false);
            ++q;
        }
        mem::ww::unguard(m->ww, p, q - p);
        p = q;
    }
}

void recompute_bounds() {
    uint64_t lo = UINT64_MAX, hi = 0;
    for (const OutEntry& e : g_out) { lo = std::min(lo, e.addr); hi = std::max(hi, e.addr + e.size); }
    g_out_lo.store(lo, std::memory_order_relaxed);
    g_out_hi.store(hi, std::memory_order_relaxed);
    g_out_n.store(g_out.size(), std::memory_order_release);
}

void copy_barrier_in(VkCommandBuffer cb) { memory_barrier(cb); }   // the writes of the results (and anything earlier) before the copies

void copy_barrier_host(VkCommandBuffer cb) {                         // the copies before everything after, the host's reads included
    VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    ft::split_count(ft::kCntCmdBarrier);
    vkCmdPipelineBarrier2(cb, &di);
}

uint64_t record_copies(VkCommandBuffer cb, const std::vector<size_t>& idx) {
    if (idx.empty()) return 0;
    copy_barrier_in(cb);
    uint64_t bytes = 0;
    for (size_t i : idx) {
        const OutEntry& e = g_out[i];
        VkBufferCopy c = {e.moff, e.hoff, e.size};
        vkCmdCopyBuffer(cb, e.mbuf, e.hbuf, 1, &c);
        bytes += e.size;
    }
    copy_barrier_host(cb);
    return bytes;
}

// Removes the entries at idx (ascending or not) and settles their pages. Lock held.
void remove_entries(std::vector<size_t> idx) {
    if (idx.empty()) return;
    std::sort(idx.begin(), idx.end());
    struct Span { Mirror* m; uint64_t first, last; };
    std::vector<Span> spans;
    for (size_t k = idx.size(); k-- > 0;) {
        const OutEntry& e = g_out[idx[k]];
        spans.push_back({e.m, e.first, e.last});
        g_out.erase(g_out.begin() + static_cast<std::ptrdiff_t>(idx[k]));
    }
    for (const Span& s : spans) settle(s.m, s.first, s.last);
    recompute_bounds();
}

uint64_t page_size_kb(uint64_t bytes) { return bytes >> 10; }

}  // namespace

bool out_lazy() {
    // [nvn] pool_copy: ignored (off). Its guard / fault path assumes the pool buffer aliases guest memory, which a shadow does not:
    // results go back into the shadow at the end of the submission, are recorded as GPU writes and land at completion.
    static const bool on = !pool_copy_on() && config_get_bool("nvn", "compute_out_lazy", true);
    return on;
}

bool out_any() { return g_out_n.load(std::memory_order_acquire) != 0; }

uint64_t out_bytes_total() {
    return g_ob_end.load(std::memory_order_relaxed) + g_ob_gpu.load(std::memory_order_relaxed) + g_ob_fault.load(std::memory_order_relaxed) +
           g_ob_inval.load(std::memory_order_relaxed);
}

bool out_add(uint64_t addr, VkDeviceSize size, VkBuffer mbuf, VkDeviceSize moff, const BufRef& host) {
    if (!size || !host.ok) return false;
    const PoolHit hit = pool_lookup(addr);
    Mirror* m = hit.pool && hit.pool->gpu ? hit.pool->gpu->mirror : nullptr;
    std::lock_guard<std::mutex> lk(g_out_mu);
    for (OutEntry& e : g_out)
        if (e.addr == addr && e.size == size && e.m == m) {
            e.pending = true;
            e.mbuf = mbuf; e.moff = moff; e.hbuf = host.buffer; e.hoff = host.offset;
            if (m) bits_set(m->gpu_new.get(), e.first, e.last, true);    // a copy-back recorded earlier in this submission cleared them
            return true;
        }
    OutEntry e;
    e.addr = addr; e.size = size; e.m = m;
    e.mbuf = mbuf; e.moff = moff; e.hbuf = host.buffer; e.hoff = host.offset;
    e.pending = true;
    if (m) {
        const uint64_t base = reinterpret_cast<uint64_t>(m->pg->base);
        e.first = (addr - base) / kPageBytes;
        e.last = std::min<uint64_t>((addr + size - 1 - base) / kPageBytes, m->npages - 1);
        bits_set(m->gpu_new.get(), e.first, e.last, true);
    }
    g_out.push_back(e);
    g_out_lo.store(std::min(g_out_lo.load(std::memory_order_relaxed), addr), std::memory_order_relaxed);
    g_out_hi.store(std::max(g_out_hi.load(std::memory_order_relaxed), addr + size), std::memory_order_relaxed);
    g_out_n.store(g_out.size(), std::memory_order_release);
    return false;
}

bool out_exact(uint64_t addr, VkDeviceSize size, VkBuffer* buf, VkDeviceSize* off) {
    if (!out_any()) return false;
    std::lock_guard<std::mutex> lk(g_out_mu);
    for (const OutEntry& e : g_out)
        if (e.addr == addr && e.size == size && e.mbuf) {
            // a copy-back recorded in this submission (flushed) leaves the copy as current as the pool: still the right place
            *buf = e.mbuf;
            *off = e.moff;
            return true;
        }
    return false;
}

bool out_overlaps(uint64_t addr, uint64_t size) {
    if (!out_any() || !size) return false;
    const uint64_t lo = addr & ~(kPageBytes - 1), hi = size >= UINT64_MAX - addr ? UINT64_MAX : (addr + size + kPageBytes - 1) & ~(kPageBytes - 1);
    if (hi <= (g_out_lo.load(std::memory_order_relaxed) & ~(kPageBytes - 1)) || lo >= g_out_hi.load(std::memory_order_relaxed) + kPageBytes) return false;
    std::lock_guard<std::mutex> lk(g_out_mu);
    for (const OutEntry& e : g_out)
        if (!e.flushed || e.pending)
            if (overlaps(e, lo, hi)) return true;
    return false;
}

bool out_servable(uint64_t addr, uint64_t size) {
    if (!out_lazy() || !g_mirror_on || !size) return false;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef r = resolve_in_pool(addr, size, &mp, &pg, &poff);
    if (!r.ok || !pg || !pg->mirror) return false;
    const Mirror& m = *pg->mirror;
    const uint64_t first = poff / kPageBytes, last = (poff + size - 1) / kPageBytes;
    const uint64_t chunk_pages = chunk_bytes() / kPageBytes;
    if (m.sparse) {
        if (last >= m.npages || last - first + 1 > kMaxBindPages || !sparse_bound(m, first, last)) return false;
    } else {
        if (last >= m.npages || last - first + 1 > kMaxBindPages || first / chunk_pages != last / chunk_pages) return false;
        if (!m.chunks[static_cast<size_t>(first / chunk_pages)].buffer) return false;
    }
    return range_valid(m, first, last - first + 1) || new_servable(m, first, last);
}

uint64_t out_flush(VkCommandBuffer cb, uint64_t addr, uint64_t size, int why) {
    if (!out_any()) return 0;
    const uint64_t lo = size == UINT64_MAX ? 0 : addr & ~(kPageBytes - 1);
    const uint64_t hi = size == UINT64_MAX || size >= UINT64_MAX - addr ? UINT64_MAX : (addr + size + kPageBytes - 1) & ~(kPageBytes - 1);
    const uint64_t cur = current_serial();
    std::vector<std::pair<uint64_t, uint64_t>> rearm;     // results copied back in queue order: tracked again (mirror_span_written)
    uint64_t bytes = 0;
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        std::vector<size_t> idx, gone;
        for (size_t i = 0; i < g_out.size(); ++i) {
            const OutEntry& e = g_out[i];
            if (e.flushed && !e.pending) continue;          // copied back already in this submission, nothing newer since
            if (overlaps(e, lo, hi)) idx.push_back(i);
        }
        if (idx.empty()) return 0;
        bytes = record_copies(cb, idx);
        for (size_t i : idx) {
            OutEntry& e = g_out[i];
            if (e.guarded) {                                // the CPU may still read old bytes until the copy has run: guarded until then;
                e.pending = false;                          // the copy stays as current as the pool for it (gpu_new kept until retired)
                e.flushed = cur;
            } else {
                rearm.emplace_back(e.addr, e.size);
                gone.push_back(i);
            }
        }
        remove_entries(gone);
    }
    for (const auto& r : rearm) mirror_span_written(r.first, r.second);
    (why == kOutSubmitEnd ? g_ob_end : g_ob_gpu).fetch_add(bytes, std::memory_order_relaxed);
    if (why != kOutSubmitEnd) g_on_gpu_flush.fetch_add(1, std::memory_order_relaxed);
    const int w = why >= 0 && why < kOutWhyCount ? why : kOutGpuReader;
    g_why_bytes[w].fetch_add(bytes, std::memory_order_relaxed);
    g_why_n[w].fetch_add(1, std::memory_order_relaxed);
    return bytes;
}

void out_end_submit(VkCommandBuffer cb, uint64_t serial) {
    if (!out_any()) return;
    std::vector<std::pair<uint64_t, uint64_t>> rearm;
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        std::vector<size_t> eager, gone;
        for (size_t i = 0; i < g_out.size(); ++i) {
            OutEntry& e = g_out[i];
            if (!e.pending) continue;
            bool hold = out_lazy() && e.m && e.m->ww;
            if (hold && bits_any(e.m->cpu_read.get(), e.first, e.last)) { hold = false; g_on_eager_read.fetch_add(1, std::memory_order_relaxed); }
            else if (hold && !e.guarded && !mem::ww::guard(e.m->ww, e.first, e.last - e.first + 1)) { hold = false; g_on_eager_noguard.fetch_add(1, std::memory_order_relaxed); }
            if (hold) {
                e.guarded = true;
                e.pending = false;
                e.serial = serial;
                e.flushed = 0;
                g_on_deferred.fetch_add(1, std::memory_order_relaxed);
            } else {
                eager.push_back(i);
            }
        }
        const uint64_t bytes = record_copies(cb, eager);
        g_ob_end.fetch_add(bytes, std::memory_order_relaxed);
        for (size_t i : eager) {
            OutEntry& e = g_out[i];
            e.pending = false;
            if (e.guarded) { e.flushed = serial; e.serial = serial; }   // guarded from before: the guard goes when this submission is done
            else { rearm.emplace_back(e.addr, e.size); gone.push_back(i); }
        }
        remove_entries(gone);
    }
    for (const auto& r : rearm) mirror_span_written(r.first, r.second);
}

void out_retire() {
    if (!out_any()) return;
    const uint64_t done = poll_completed();
    std::vector<std::pair<uint64_t, uint64_t>> rearm;
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        std::vector<size_t> gone;
        for (size_t i = 0; i < g_out.size(); ++i) {
            OutEntry& e = g_out[i];
            if (!e.flushed || e.pending || e.flushed > done) continue;
            e.guarded = false;
            rearm.emplace_back(e.addr, e.size);
            gone.push_back(i);
        }
        remove_entries(gone);
    }
    for (const auto& r : rearm) mirror_span_written(r.first, r.second);
}

void out_fetch(uint64_t addr, uint64_t size, bool by_fault) {
    if (!size || (!by_fault && !out_lazy())) return;
    const uint64_t lo = addr & ~(kPageBytes - 1), hi = (addr + size + kPageBytes - 1) & ~(kPageBytes - 1);
    std::unique_lock<std::mutex> lk(g_out_mu);
    // later results in these pages go back at the end of their submission
    for (Mirror* m : g_out_mirrors) {
        const uint64_t base = reinterpret_cast<uint64_t>(m->pg->base), end = base + m->npages * kPageBytes;
        if (hi <= base || lo >= end) continue;
        bits_set(m->cpu_read.get(), (std::max(lo, base) - base) / kPageBytes, (std::min(hi, end) - 1 - base) / kPageBytes, true);
    }
    for (int waits = 0;; ) {
        // rebuilt after every wait: entries may have changed or gone while the lock was free
        std::vector<size_t> idx, copy;
        uint64_t need = 0;
        const bool rt = on_render_thread();
        const uint64_t cur = rt ? current_serial() : 0;
        for (size_t i = 0; i < g_out.size(); ++i) {
            const OutEntry& e = g_out[i];
            if (!overlaps(e, lo, hi) || !(e.guarded || e.serial)) continue;   // only in the submission being recorded: it goes back at its end
            idx.push_back(i);
            // a copy-back is recorded already (flushed): once that submission is done the pool is current, and later pool writes there
            // (a clear, a copy, an update) must not be overwritten with the held result. Only when this thread is the one recording it
            // (the render thread) can it not wait: then the result is copied now, before those later writes run.
            if (e.flushed && !e.pending && !(rt && e.flushed >= cur)) need = std::max(need, e.flushed);
            else { copy.push_back(i); need = std::max(need, e.serial); }
        }
        if (idx.empty()) return;
        if (need && !serial_done(need) && !(rt && need >= cur) && waits < 8) {
            lk.unlock();
            if (!wait_serial(need, 5ull * 1000 * 1000 * 1000)) NXLOG_W(kTag, "compute out: waited 5 s for submission %llu to read its result", static_cast<unsigned long long>(need));
            lk.lock();
            ++waits;
            continue;
        }
        uint64_t bytes = 0;
        if (!copy.empty()) device().submit_once([&](VkCommandBuffer cb) { bytes = record_copies(cb, copy); });
        (by_fault ? g_ob_fault : g_ob_inval).fetch_add(bytes, std::memory_order_relaxed);
        (by_fault ? g_on_fault : g_on_inval).fetch_add(1, std::memory_order_relaxed);
        std::vector<size_t> gone;
        struct Span { Mirror* m; uint64_t first, last; };
        std::vector<Span> spans;
        for (size_t i : idx) {
            OutEntry& e = g_out[i];
            if (e.pending) {                               // written again by the submission being recorded: it stays out, unguarded
                e.guarded = false;
                e.flushed = 0;
                e.serial = 0;
                if (e.m) spans.push_back({e.m, e.first, e.last});
            } else {
                gone.push_back(i);
            }
        }
        for (const Span& s : spans) settle(s.m, s.first, s.last);
        remove_entries(gone);
        return;
    }
}

void out_unregister(Mirror* m) {
    std::lock_guard<std::mutex> lk(g_out_mu);
    g_out_mirrors.erase(std::remove(g_out_mirrors.begin(), g_out_mirrors.end(), m), g_out_mirrors.end());
    // the pool is going away: its held results with it (the region's destruction makes every page writable again)
    g_out.erase(std::remove_if(g_out.begin(), g_out.end(), [m](const OutEntry& e) { return e.m == m; }), g_out.end());
    recompute_bounds();
}

// An entry still copies back from bytes [lo, hi) of this copy buffer (a chunk: 0, UINT64_MAX; a sparse copy: one granule), so
// release_idle_chunks / sparse_release keep them. Render thread.
bool out_holds(VkBuffer buf, VkDeviceSize lo, VkDeviceSize hi) {
    if (!out_any()) return false;
    std::lock_guard<std::mutex> lk(g_out_mu);
    for (const OutEntry& e : g_out)
        if (e.mbuf == buf && e.moff < hi && e.moff + e.size > lo) return true;
    return false;
}

void out_reset() {
    std::lock_guard<std::mutex> lk(g_out_mu);
    std::vector<size_t> all(g_out.size());
    for (size_t i = 0; i < all.size(); ++i) { all[i] = i; g_out[i].guarded = false; }
    remove_entries(all);
}

// One line every 10 s: what went back to game memory and why, and what the copies hold.
void out_log() {
    static auto last = std::chrono::steady_clock::now();
    static uint64_t p_end = 0, p_gpu = 0, p_fault = 0, p_inval = 0, pn_fault = 0, pn_inval = 0, pn_def = 0, pn_read = 0, pn_ng = 0, pn_gf = 0, p_gfaults = 0;
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - last).count();
    if (secs < 10.0) return;
    last = now;
    const uint64_t end = g_ob_end.load(), gpu = g_ob_gpu.load(), fault = g_ob_fault.load(), inval = g_ob_inval.load();
    const uint64_t nf = g_on_fault.load(), ni = g_on_inval.load(), nd = g_on_deferred.load(), nr = g_on_eager_read.load(), ng = g_on_eager_noguard.load(),
                   ngf = g_on_gpu_flush.load(), gfaults = mem::ww::guard_faults();
    const uint64_t total = (end - p_end) + (gpu - p_gpu) + (fault - p_fault) + (inval - p_inval);
    size_t held = 0;
    uint64_t held_bytes = 0;
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        for (const OutEntry& e : g_out)
            if (e.guarded && !e.flushed) { ++held; held_bytes += e.size; }
    }
    NXLOG_I(kTag, "compute out (%s): copied back %.0f KB/s over %.1f s (end of submission %llu KiB, for GPU readers %llu KiB in %llu flushes, on demand: "
            "CPU touches %llu KiB in %llu copies, invalidates %llu KiB in %llu copies; guard faults %llu); held in the copy %zu results, %llu KiB "
            "(held %llu, sent back at once %llu: CPU-read pages, %llu: not guardable)",
            out_lazy() ? "lazy" : "always", total / 1000.0 / secs, secs, (unsigned long long)page_size_kb(end - p_end), (unsigned long long)page_size_kb(gpu - p_gpu),
            (unsigned long long)(ngf - pn_gf), (unsigned long long)page_size_kb(fault - p_fault), (unsigned long long)(nf - pn_fault),
            (unsigned long long)page_size_kb(inval - p_inval), (unsigned long long)(ni - pn_inval), (unsigned long long)(gfaults - p_gfaults), held,
            (unsigned long long)(held_bytes >> 10), (unsigned long long)(nd - pn_def), (unsigned long long)(nr - pn_read), (unsigned long long)(ng - pn_ng));
    static uint64_t pw_b[kOutWhyCount] = {}, pw_n[kOutWhyCount] = {};
    static const char* const kWhyName[kOutWhyCount] = {"reader", "submit end", "copies off", "dispatch", "draw vertex/index/uniform", "draw storage/xfb",
                                                       "indirect", "buffer write", "buffer read", "texture upload", "event", "other"};
    std::string why;
    for (int w = 0; w < kOutWhyCount; ++w) {
        const uint64_t b = g_why_bytes[w].load(), n = g_why_n[w].load();
        if (b != pw_b[w] || n != pw_n[w]) {
            char t[96];
            snprintf(t, sizeof t, "%s%s %llu KiB/%llu", why.empty() ? "" : ", ", kWhyName[w], (unsigned long long)((b - pw_b[w]) >> 10), (unsigned long long)(n - pw_n[w]));
            why += t;
        }
        pw_b[w] = b; pw_n[w] = n;
    }
    if (!why.empty()) NXLOG_I(kTag, "compute out: copy-backs by reason (KiB/flushes over %.1f s): %s", secs, why.c_str());
    p_end = end; p_gpu = gpu; p_fault = fault; p_inval = inval; pn_fault = nf; pn_inval = ni; pn_def = nd; pn_read = nr; pn_ng = ng; pn_gf = ngf; p_gfaults = gfaults;
}

// The NVNmemoryPoolFlags of the pool holding a GPU address (0: in no pool). [nvn] async_compute's skip rule (do_dispatch). Any thread.
uint32_t pool_flags_at(uint64_t gpu_address) {
    const PoolHit hit = pool_lookup(gpu_address);
    return hit.pool ? static_cast<uint32_t>(hit.pool->flags) : 0u;
}

}  // namespace gpu
}  // namespace nxrt::nvn::be
