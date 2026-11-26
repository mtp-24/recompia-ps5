// M1.5 (docs/ps5/DESIGN.md): replays Recompia's memory pattern on the console and measures it.
//
//   1. flexible memory: param.json sets 640 MiB; the log shows what the kernel configured and the direct memory total
//   2. section: one 8 GiB reservation at 0x1000000000 (Recompia's relocated guest base), backed in 64 KiB direct-memory
//      units, in steps, logging direct memory and page-table units after each
//   3. alias views: a second reservation whose 64 KiB units map the same physical units as the section's first ones
//      (Recompia's heap/pool/MapMemory views of one section), checked for coherence both ways
//   4. import: an 80 MiB piece of the alias view imported into RADV (VK_EXT_external_memory_host, Recompia's pool
//      chunk), then a GPU fill and copy through it, checked from the CPU through the section view. The same fill and
//      copy run first on an ordinary RADV allocation as a control: PS5 RADV does fills and copies of 4 KiB or more with
//      a compute shader (radv_meta_buffer.c radv_prefer_compute_or_cp_dma: no dedicated VRAM), so a failure there is a
//      compute problem, not an import problem, and the summary says which
//   5. mprotect churn: 16 KiB protection changes on section pages that no alias maps and the GPU never sees, timed
//      singly, in runs, and as simulated frames. These are the calls only: no write fault is taken (a write watch's
//      faults cost more, Pit Stop docs/ps5/ps5.md "Page protection costs") and one thread makes them. The frame rates
//      are 32, 128, 512 and PROBE_CHURN_RATE when the build sets it (M1's measured arms a frame)
// Everything goes to the kernel log; the last lines are "M15 SUMMARY ...", "M15 SUMMARY2 ..." and
// "M15 RESULT: PASS|FAIL ...".
//
// Console safety (docs/ps5/DESIGN.md section 3, rules 1 and 6):
//   - the probe's direct-memory allocations stay within 80% of the free direct memory when it started (every free area
//     added up), and it stops before the free amount would drop below 20% of that;
//   - before every step it checks that the CPU and GPU page-table units in use stay within 80% of the pool, using the
//     cost measured by the previous step (the first step is small);
//   - the GPU only fills and copies (RADV's own compute or DMA paths; no shader of ours, no draws) inside two buffers,
//     a 32 MiB RADV allocation and the imported one, whose 80 MiB are fully backed before the import and stay mapped
//     until the GPU is known idle; a GPU that does not finish in time leaves all memory mapped and the title exits;
//   - physical units are released only once neither view maps them;
//   - protection changes never touch imported pages or the pages an alias maps;
//   - writes only to its own reservations; no file.
//
// The calls and their signatures follow Pit Stop's tools/ps5/memory_probe.c, alias_probe.c and page_table_probe.c and
// runtime/platform/ps5_memory.c (exploitizm/mkw-pit-stop at 5e797ad, MIT; see tools/ps5/licenses/). Mapping one
// physical unit at more than one address is what page_table_probe.c probe_alias_2m did on the console (one 2 MiB unit
// 1,024 times, with CPU and GPU protections); doing it at 64 KiB with a GPU import on one view is new, and is what this
// probe tests. PS5 RADV imports
// host memory by sceKernelMprotect(CPU_RW | GPU_RW) on the pointer itself (PS5_Mesa 0f86253,
// src/amd/vulkan/winsys/ps5/radv_ps5_bo.c radv_ps5_buffer_from_ptr), so the GPU reads the alias view's addresses.
#include <ps5platform/kernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "title_common.h"
#include "vk_base.h"

#define UNIT ((uint64_t)PS5_KERNEL_DIRECT_ALIGNMENT)   // 64 KiB direct-memory unit
#define PAGE ((uint64_t)PS5_KERNEL_PAGE_SIZE)          // 16 KiB protection page
#define IMPORT_SIZE MIB(80)                            // Recompia's pool import chunk
#define CHURN_SIZE MIB(64)
// Addresses and sizes the host model (host_model.c, tools/ps5/test_probe_host.py) moves and scales down; the console
// build uses these.
#ifndef SECTION_BASE
#define SECTION_BASE 0x1000000000ull                   // 64 GiB: Recompia's relocated guest base (PLAN section 2)
#endif
#ifndef ALIAS_BASE
#define ALIAS_BASE 0x1400000000ull                     // 80 GiB: inside the 64-128 GiB guest window, after the section
#endif
#ifndef SECTION_SIZE
#define SECTION_SIZE GIB(8)
#endif
#ifndef ALIAS_SIZE
#define ALIAS_SIZE GIB(1)
#endif
#ifndef CHURN_MIN_OFFSET
#define CHURN_MIN_OFFSET GIB(1)                        // churn pages start at least this far into the section
#endif
#define CAP_PERCENT 80                                 // docs/ps5/DESIGN.md section 3, rule 1
#define BACKING_TIME_LIMIT_NS 180000000000ull          // stop backing after 3 minutes, whatever the size
#define GPU_TIMEOUT_NS 5000000000ull
#define MAGIC 0x5245434f4d504941ull                    // "RECOMPIA"
// M1's measured write-watch arms a frame, when the build passes it (build_titles.py --churn-rate); 0: not measured yet.
#ifndef PROBE_CHURN_RATE
#define PROBE_CHURN_RATE 0
#endif

static const int cpu_rw = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;

typedef struct {
    // limits fixed at the start
    int64_t free_start, dmem_cap, dmem_floor;
    int pt_cpu_total, pt_gpu_total, pt_cpu_limit, pt_gpu_limit;
    // what the probe holds
    int64_t *phys;           // physical offset of section unit i, -1 when not allocated
    uint64_t units_alloc;    // section units allocated and mapped
    uint64_t alias_units;    // alias units mapped
    bool section_reserved, alias_reserved;
    // results
    int pt_cpu_used_peak, pt_gpu_used_peak;
    double section_cpu_units_per_gib, alias_cpu_units_per_gib, import_gpu_units, import_cpu_units;
    const char *backing_stop;
    bool aliases_ok, import_ok, gpu_ok, control_ok, churn_ok, cleanup_ok, gpu_stuck;
    int limit_refusals;      // phases a limit ended (safe, but it can make the gate look worse than it is); the halving
                             // of a section step near a limit is not counted, only the final stop
    double import_ms;
    double churn_single_med_us, churn_single_p99_us, churn_run_med_us, churn_frame_ms[4];
} Probe;

static void census(Probe *p, MemCensus *c, const char *step) {
    mem_census(c);
    if (step) mem_census_log(step, c);
    int cpu_used = c->pt_cpu_total - c->pt_cpu_free, gpu_used = c->pt_gpu_total - c->pt_gpu_free;
    if (cpu_used > p->pt_cpu_used_peak) p->pt_cpu_used_peak = cpu_used;
    if (gpu_used > p->pt_gpu_used_peak) p->pt_gpu_used_peak = gpu_used;
}

// Whether a step that allocates dmem_bytes of direct memory and may use cpu_units/gpu_units more page-table units keeps
// every limit. Logs the reason when it does not.
static bool step_fits(Probe *p, const char *what, uint64_t dmem_bytes, int cpu_units, int gpu_units) {
    MemCensus c;
    census(p, &c, NULL);
    int64_t held = (int64_t)(p->units_alloc * UNIT);
    const char *why = NULL;
    if (c.dmem_rc || c.pt_rc || c.dmem_free < 0) why = "a census call failed";
    else if (held + (int64_t)dmem_bytes > p->dmem_cap) why = "the probe's direct memory would pass 80% of the start's";
    else if (c.dmem_free - (int64_t)dmem_bytes < p->dmem_floor) why = "free direct memory would drop below 20%";
    else if (c.pt_cpu_total - c.pt_cpu_free + cpu_units > p->pt_cpu_limit) why = "CPU page-table units would pass 80%";
    else if (c.pt_gpu_total - c.pt_gpu_free + gpu_units > p->pt_gpu_limit) why = "GPU page-table units would pass 80%";
    if (why)
        say("%s: stopping before the next step (%llu MiB, ~%d CPU / ~%d GPU units): %s", what,
            (unsigned long long)(dmem_bytes >> 20), cpu_units, gpu_units, why);
    return !why;
}

static bool reserve_exact(const char *name, uint64_t base, uint64_t size) {
    void *at = (void *)(uintptr_t)base;
    int rc = sceKernelReserveVirtualRange(&at, size, 0, UNIT);
    say("reserve %s: requested=%#llx size=%llu MiB returned=%p rc=%#x", name, (unsigned long long)base,
        (unsigned long long)(size >> 20), at, (unsigned)rc);
    if (rc) return false;
    if (at != (void *)(uintptr_t)base) {   // relocated: give it back, it is not the layout being tested
        int u = sceKernelMunmap(at, size);
        say("reserve %s: relocated, released (rc=%#x)", name, (unsigned)u);
        return false;
    }
    return true;
}

// ---- 2. the section

static bool back_unit(Probe *p, uint64_t i) {
    int64_t phys = -1;
    int rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), UNIT, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU,
                                           &phys);
    if (rc) {
        say("section unit %llu: allocate failed rc=%#x", (unsigned long long)i, (unsigned)rc);
        return false;
    }
    void *at = (void *)(uintptr_t)(SECTION_BASE + i * UNIT);
    void *want = at;
    rc = sceKernelMapDirectMemory(&at, UNIT, cpu_rw, PS5_KERNEL_MAP_FIXED, phys, UNIT);
    if (rc || at != want) {
        say("section unit %llu: map failed rc=%#x at=%p", (unsigned long long)i, (unsigned)rc, at);
        if (!rc) sceKernelMunmap(at, UNIT);   // placed elsewhere (should not happen with MAP_FIXED)
        sceKernelReleaseDirectMemory(phys, UNIT);
        return false;
    }
    p->phys[i] = phys;
    p->units_alloc = i + 1;
    volatile uint64_t *q = (volatile uint64_t *)want;
    for (uint64_t off = 0; off < UNIT; off += PAGE) q[off / 8] = MAGIC ^ (SECTION_BASE + i * UNIT + off);
    return true;
}

static void back_section(Probe *p) {
    const uint64_t total_units = SECTION_SIZE / UNIT;
    uint64_t step = MIB(64) / UNIT;   // the first step is small; later ones are 512 MiB
    double cpu_per_unit = 1.0;        // worst case before anything is measured: one page-table unit per 64 KiB
    double gpu_per_unit = 1.0;        // the same for the GPU pool, measured separately
    uint64_t t_start = now_ns();
    MemCensus before, after;
    census(p, &before, "section before backing");
    int cpu0 = before.pt_cpu_total - before.pt_cpu_free;
    p->backing_stop = "the whole section is backed";
    while (p->units_alloc < total_units) {
        uint64_t n = step < total_units - p->units_alloc ? step : total_units - p->units_alloc;
        int est = (int)(n * cpu_per_unit * 1.5) + 16, gest = (int)(n * gpu_per_unit * 1.5) + 16;
        if (!step_fits(p, "section", n * UNIT, est, gest)) {
            if (step > MIB(64) / UNIT) {   // near a limit: smaller steps, down to 64 MiB
                step /= 2;
                continue;
            }
            p->backing_stop = "a limit (see the line above)";
            p->limit_refusals++;
            break;
        }
        MemCensus c0, c1;
        census(p, &c0, NULL);
        uint64_t t0 = now_ns(), first = p->units_alloc;
        for (uint64_t i = first; i < first + n; i++)
            if (!back_unit(p, i)) break;
        uint64_t done = p->units_alloc - first, t1 = now_ns();   // before the census, whose free-area scan takes time
        census(p, &c1, NULL);
        int d = (c1.pt_cpu_total - c1.pt_cpu_free) - (c0.pt_cpu_total - c0.pt_cpu_free);
        int dg = (c1.pt_gpu_total - c1.pt_gpu_free) - (c0.pt_gpu_total - c0.pt_gpu_free);
        if (done) cpu_per_unit = (double)(d > 0 ? d : 0) / (double)done;
        if (cpu_per_unit < 1.0 / 32.0) cpu_per_unit = 1.0 / 32.0;   // 2 MiB per unit at least, as Pit Stop measured
        if (done) gpu_per_unit = (double)(dg > 0 ? dg : 0) / (double)done;
        if (gpu_per_unit < 1.0 / 32.0) gpu_per_unit = 1.0 / 32.0;
        say("section: backed %llu MiB (+%llu MiB in %.1f ms, %.2f us a unit); dmem free %lld MiB; pt cpu %d/%d "
            "(+%d) gpu %d/%d", (unsigned long long)(p->units_alloc * UNIT >> 20), (unsigned long long)(done * UNIT >> 20),
            (t1 - t0) / 1e6, done ? (t1 - t0) / 1e3 / done : 0.0, (long long)(c1.dmem_free >> 20),
            c1.pt_cpu_total - c1.pt_cpu_free, c1.pt_cpu_total, d, c1.pt_gpu_total - c1.pt_gpu_free, c1.pt_gpu_total);
        if (done < n) {
            p->backing_stop = "an allocation or mapping failed (see above)";
            break;
        }
        if (now_ns() - t_start > BACKING_TIME_LIMIT_NS) {
            p->backing_stop = "the time limit";
            break;
        }
        if (p->units_alloc * UNIT >= MIB(64) && step == MIB(64) / UNIT && first == 0) step = MIB(512) / UNIT;
    }
    census(p, &after, "section after backing");
    int dcpu = (after.pt_cpu_total - after.pt_cpu_free) - cpu0;
    double gib = (double)(p->units_alloc * UNIT) / (double)GIB(1);
    p->section_cpu_units_per_gib = gib > 0 ? dcpu / gib : 0;
    say("section: %.2f GiB backed in 64 KiB units in %.1f s; stopped because %s; %.1f CPU page-table units a GiB",
        gib, (now_ns() - t_start) / 1e9, p->backing_stop, p->section_cpu_units_per_gib);
}

// ---- 3. alias views

static bool check_aliases(Probe *p) {
    uint64_t bad = 0, checked = 0;
    for (uint64_t i = 0; i < p->alias_units; i += 61) {
        volatile uint64_t *s = (volatile uint64_t *)(uintptr_t)(SECTION_BASE + i * UNIT);
        volatile uint64_t *a = (volatile uint64_t *)(uintptr_t)(ALIAS_BASE + i * UNIT);
        uint64_t mark = MAGIC ^ (SECTION_BASE + i * UNIT);
        if (a[0] != mark) bad++;                      // written through the section at backing
        a[1] = mark + 1;                              // through the alias, read through the section
        if (s[1] != mark + 1) bad++;
        s[2] = ~mark;                                 // and back
        if (a[2] != ~mark) bad++;
        checked++;
    }
    say("alias views: %llu units checked both ways, %llu mismatches", (unsigned long long)checked,
        (unsigned long long)bad);
    return checked && !bad;
}

static void map_aliases(Probe *p) {
    uint64_t want = ALIAS_SIZE / UNIT;
    if (want > p->units_alloc) want = p->units_alloc;
    if (want * UNIT < IMPORT_SIZE) {
        say("alias views: only %llu MiB of section backed, need %llu MiB", (unsigned long long)(want * UNIT >> 20),
            (unsigned long long)(IMPORT_SIZE >> 20));
        return;
    }
    if (!step_fits(p, "alias reservation", 0, 0, 0)) {
        p->limit_refusals++;
        return;
    }
    if (!reserve_exact("alias", ALIAS_BASE, ALIAS_SIZE)) return;
    p->alias_reserved = true;
    MemCensus before, after;
    census(p, &before, "alias before mapping");
    int cpu0 = before.pt_cpu_total - before.pt_cpu_free;
    uint64_t step = MIB(64) / UNIT;
    double cpu_per_unit = 1.0, gpu_per_unit = 1.0;
    while (p->alias_units < want) {
        uint64_t n = step < want - p->alias_units ? step : want - p->alias_units;
        int est = (int)(n * cpu_per_unit * 1.5) + 16, gest = (int)(n * gpu_per_unit * 1.5) + 16;
        if (!step_fits(p, "alias views", 0, est, gest)) {
            p->limit_refusals++;
            break;
        }
        MemCensus c0, c1;
        census(p, &c0, NULL);
        uint64_t first = p->alias_units;
        for (uint64_t i = first; i < first + n; i++) {
            void *at = (void *)(uintptr_t)(ALIAS_BASE + i * UNIT), *wanted = at;
            int rc = sceKernelMapDirectMemory(&at, UNIT, cpu_rw, PS5_KERNEL_MAP_FIXED, p->phys[i], UNIT);
            if (rc || at != wanted) {
                say("alias unit %llu: map failed rc=%#x at=%p", (unsigned long long)i, (unsigned)rc, at);
                if (!rc) sceKernelMunmap(at, UNIT);
                break;
            }
            p->alias_units = i + 1;
        }
        census(p, &c1, NULL);
        uint64_t done = p->alias_units - first;
        int d = (c1.pt_cpu_total - c1.pt_cpu_free) - (c0.pt_cpu_total - c0.pt_cpu_free);
        int dg = (c1.pt_gpu_total - c1.pt_gpu_free) - (c0.pt_gpu_total - c0.pt_gpu_free);
        if (done) cpu_per_unit = (double)(d > 0 ? d : 0) / (double)done;
        if (cpu_per_unit < 1.0 / 32.0) cpu_per_unit = 1.0 / 32.0;
        if (done) gpu_per_unit = (double)(dg > 0 ? dg : 0) / (double)done;
        if (gpu_per_unit < 1.0 / 32.0) gpu_per_unit = 1.0 / 32.0;
        if (done < n) break;
        step = MIB(256) / UNIT;
    }
    census(p, &after, "alias after mapping");
    double gib = (double)(p->alias_units * UNIT) / (double)GIB(1);
    p->alias_cpu_units_per_gib = gib > 0 ? ((after.pt_cpu_total - after.pt_cpu_free) - cpu0) / gib : 0;
    say("alias views: %llu MiB mapped in 64 KiB units over the section's first units; %.1f CPU page-table units a GiB",
        (unsigned long long)(p->alias_units * UNIT >> 20), p->alias_cpu_units_per_gib);
    p->aliases_ok = p->alias_units * UNIT >= IMPORT_SIZE && check_aliases(p);
}

// ---- 4. GPU fill and copy: a control on RADV's own memory, then through the imported alias view

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkFence fence;
} GpuBuf;

#define FILL_WORD 0xC0FFEE11u

static uint32_t pattern(uint64_t i) { return (uint32_t)(i * 0x9E3779B1u) ^ 0x5EC7104Eu; }

// The layout both tests use, in units of len: [0,1) filled by the GPU, [1,2) untouched, [2,3) the copy's source,
// [3,4) its destination, [4,size) untouched.
static void layout_write(uint8_t *cpu, uint64_t size, uint64_t len) {
    memset(cpu, 0, len);
    memset(cpu + len, 0x5A, len);
    uint32_t *src = (uint32_t *)(cpu + 2 * len);
    for (uint64_t i = 0; i < len / 4; i++) src[i] = pattern(i);
    memset(cpu + 3 * len, 0, len);
    memset(cpu + 4 * len, 0xA5, size - 4 * len);
}

static bool layout_check(const char *what, const uint8_t *cpu, uint64_t size, uint64_t len) {
    uint64_t bad_fill = 0, bad_copy = 0, bad_rest = 0;
    const uint32_t *fill = (const uint32_t *)cpu, *src = (const uint32_t *)(cpu + 2 * len),
                   *dst = (const uint32_t *)(cpu + 3 * len);
    for (uint64_t i = 0; i < len / 4; i++) bad_fill += fill[i] != FILL_WORD;
    for (uint64_t i = 0; i < len / 4; i++) bad_copy += (dst[i] != pattern(i)) + (src[i] != pattern(i));
    for (uint64_t i = len; i < 2 * len; i++) bad_rest += cpu[i] != 0x5A;
    for (uint64_t i = 4 * len; i < size; i++) bad_rest += cpu[i] != 0xA5;
    say("%s: checked by the CPU: fill %llu, copy %llu, untouched %llu mismatches", what, (unsigned long long)bad_fill,
        (unsigned long long)bad_copy, (unsigned long long)bad_rest);
    return !bad_fill && !bad_copy && !bad_rest;
}

// One submission: fill [0,len) and copy [2len,3len) to [3len,4len) inside buf, then a barrier to the host. Returns 1
// when the GPU finished, 0 when nothing was submitted, -1 when it did not finish in time (p->gpu_stuck is then set:
// nothing the GPU may use is freed or unmapped from here on).
static int gpu_fill_copy(Probe *p, VkBase *vk, GpuBuf *g, uint64_t len, const char *what) {
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!g->fence && vkCreateFence(vk->device, &fci, NULL, &g->fence) != VK_SUCCESS) return 0;
    if (vkWaitForFences(vk->device, 1, &vk->fence, VK_TRUE, GPU_TIMEOUT_NS) != VK_SUCCESS) {
        say("%s: the last frame did not finish; not submitting", what);
        p->gpu_stuck = true;
        return -1;
    }
    vkResetCommandBuffer(vk->cmd, 0);
    VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VkResult r = vkBeginCommandBuffer(vk->cmd, &cbi);
    if (r != VK_SUCCESS) {
        say("%s: vkBeginCommandBuffer rc=%d; not submitting", what, (int)r);
        return 0;
    }
    vkCmdFillBuffer(vk->cmd, g->buf, 0, len, FILL_WORD);
    VkBufferCopy region = {.srcOffset = 2 * len, .dstOffset = 3 * len, .size = len};
    vkCmdCopyBuffer(vk->cmd, g->buf, g->buf, 1, &region);
    VkBufferMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = g->buf, .offset = 0,
                                .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(vk->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &mb, 0,
                         NULL);
    // RADV records a failure inside the commands (its compute fill/copy pipelines are created here) and returns it from
    // vkEndCommandBuffer: such a command buffer is never submitted.
    r = vkEndCommandBuffer(vk->cmd);
    if (r != VK_SUCCESS) {
        say("%s: vkEndCommandBuffer rc=%d (recording failed); not submitting", what, (int)r);
        return 0;
    }
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &vk->cmd};
    uint64_t t1 = now_ns();
    r = vkQueueSubmit(vk->queue, 1, &si, g->fence);
    if (r != VK_SUCCESS) {
        say("%s: vkQueueSubmit rc=%d", what, (int)r);
        return 0;
    }
    r = vkWaitForFences(vk->device, 1, &g->fence, VK_TRUE, GPU_TIMEOUT_NS);
    if (r != VK_SUCCESS) {
        say("%s: the GPU did not finish in %.0f s (rc=%d): leaving every mapping in place", what,
            GPU_TIMEOUT_NS / 1e9, (int)r);
        p->gpu_stuck = true;
        return -1;
    }
    say("%s: GPU fill and copy of %llu MiB done in %.2f ms", what, (unsigned long long)(len >> 20),
        (now_ns() - t1) / 1e6);
    return 1;
}

static void free_gpubuf(Probe *p, VkBase *vk, GpuBuf *g) {
    if (p->gpu_stuck) return;   // the GPU may still use it
    if (g->buf) vkDestroyBuffer(vk->device, g->buf, NULL);
    if (g->mem) vkFreeMemory(vk->device, g->mem, NULL);
    if (g->fence) vkDestroyFence(vk->device, g->fence, NULL);
    memset(g, 0, sizeof *g);
}

#define CONTROL_SIZE MIB(32)
#define CONTROL_LEN MIB(4)

// The control: the same commands on a buffer RADV allocates itself (host-visible, mapped), before any import.
static void control_test(Probe *p, VkBase *vk) {
    GpuBuf g = {0};
    if (!vk->device) {   // only in the host model
        say("control: no device");
        return;
    }
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = CONTROL_SIZE,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkResult r = vkCreateBuffer(vk->device, &bi, NULL, &g.buf);
    if (r != VK_SUCCESS) {
        say("control: vkCreateBuffer rc=%d", (int)r);
        return;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk->device, g.buf, &req);
    int type = vkb_memory_type(vk, req.memoryTypeBits,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void *cpu = NULL;
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                               .memoryTypeIndex = (uint32_t)type};
    bool fits = type >= 0 && step_fits(p, "control", req.size, 64, 64);
    if (type >= 0 && !fits) p->limit_refusals++;
    if (!fits ||
        (r = vkAllocateMemory(vk->device, &ai, NULL, &g.mem)) != VK_SUCCESS ||
        (r = vkBindBufferMemory(vk->device, g.buf, g.mem, 0)) != VK_SUCCESS ||
        (r = vkMapMemory(vk->device, g.mem, 0, CONTROL_SIZE, 0, &cpu)) != VK_SUCCESS) {
        say("control: no host-visible buffer (type %d, rc=%d)", type, (int)r);
        free_gpubuf(p, vk, &g);
        return;
    }
    layout_write(cpu, CONTROL_SIZE, CONTROL_LEN);
    int done = gpu_fill_copy(p, vk, &g, CONTROL_LEN, "control (RADV memory)");
    if (done == 1) p->control_ok = layout_check("control (RADV memory)", cpu, CONTROL_SIZE, CONTROL_LEN);
    if (done >= 0) vkUnmapMemory(vk->device, g.mem);
    free_gpubuf(p, vk, &g);
}

#define IMPORT_LEN MIB(16)

static void import_alias(Probe *p, VkBase *vk, GpuBuf *im) {
    memset(im, 0, sizeof *im);
    if (!vk->has_emh || !vkGetMemoryHostPointerPropertiesEXT) {
        say("import: VK_EXT_external_memory_host is not available");
        return;
    }
    if (!p->aliases_ok) {
        say("import: skipped, the alias views did not pass");
        return;
    }
    if (!p->control_ok) {
        say("import: skipped, the control fill and copy on RADV's own memory did not pass");
        return;
    }
    if (vk->emh_alignment && (ALIAS_BASE % vk->emh_alignment || IMPORT_SIZE % vk->emh_alignment)) {
        say("import: the alias range is not aligned to %#llx", (unsigned long long)vk->emh_alignment);
        return;
    }
    // Worst case one GPU and one CPU unit per 64 KiB.
    if (!step_fits(p, "import", 0, (int)(IMPORT_SIZE / UNIT), (int)(IMPORT_SIZE / UNIT))) {
        p->limit_refusals++;
        return;
    }

    // Contents first, written through the section view (CPU-only addresses of the same physical memory).
    uint8_t *sec = (uint8_t *)(uintptr_t)SECTION_BASE;
    layout_write(sec, IMPORT_SIZE, IMPORT_LEN);

    MemCensus c0, c1;
    census(p, &c0, "import before");
    void *host = (void *)(uintptr_t)ALIAS_BASE;
    uint64_t t0 = now_ns();
    VkMemoryHostPointerPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult r = vkGetMemoryHostPointerPropertiesEXT(vk->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                     host, &hp);
    say("import: host pointer properties rc=%d memoryTypeBits=%#x", (int)r, hp.memoryTypeBits);
    if (r != VK_SUCCESS || !hp.memoryTypeBits) return;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = IMPORT_SIZE,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    r = vkCreateBuffer(vk->device, &bi, NULL, &im->buf);
    if (r != VK_SUCCESS) {
        say("import: vkCreateBuffer rc=%d", (int)r);
        im->buf = VK_NULL_HANDLE;
        return;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk->device, im->buf, &req);
    int type = vkb_memory_type(vk, req.memoryTypeBits & hp.memoryTypeBits,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    say("import: buffer needs %#llx bytes, alignment %#llx, types %#x; chosen type %d",
        (unsigned long long)req.size, (unsigned long long)req.alignment, req.memoryTypeBits, type);
    if (type < 0 || req.size > IMPORT_SIZE) return;
    VkImportMemoryHostPointerInfoEXT ih = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                           .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                           .pHostPointer = host};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ih,
                               .allocationSize = IMPORT_SIZE, .memoryTypeIndex = (uint32_t)type};
    r = vkAllocateMemory(vk->device, &ai, NULL, &im->mem);
    if (r != VK_SUCCESS) {
        say("import: vkAllocateMemory (import of the alias view) rc=%d", (int)r);
        im->mem = VK_NULL_HANDLE;
        return;
    }
    r = vkBindBufferMemory(vk->device, im->buf, im->mem, 0);
    p->import_ms = (now_ns() - t0) / 1e6;
    census(p, &c1, "import after");
    p->import_cpu_units = (c1.pt_cpu_total - c1.pt_cpu_free) - (c0.pt_cpu_total - c0.pt_cpu_free);
    p->import_gpu_units = (c1.pt_gpu_total - c1.pt_gpu_free) - (c0.pt_gpu_total - c0.pt_gpu_free);
    say("import: %llu MiB of the alias view at %p imported in %.2f ms (bind rc=%d); page-table units +%.0f CPU +%.0f GPU",
        (unsigned long long)(IMPORT_SIZE >> 20), host, p->import_ms, (int)r, p->import_cpu_units, p->import_gpu_units);
    if (r != VK_SUCCESS) return;
    p->import_ok = true;

    // GPU work through the alias view's addresses, checked through the section view's.
    if (gpu_fill_copy(p, vk, im, IMPORT_LEN, "import (alias view)") == 1)
        p->gpu_ok = layout_check("import (alias view, read through the section)", sec, IMPORT_SIZE, IMPORT_LEN);
}

// ---- 5. mprotect churn on CPU-only section pages

static uint64_t tsc_freq;
static double tsc_us(uint64_t ticks) { return (double)ticks * 1e6 / (double)tsc_freq; }

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static void stats(const char *what, uint32_t *ticks, size_t n, double *med_us, double *p99_us) {
    qsort(ticks, n, sizeof *ticks, cmp_u32);
    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += ticks[i];
    *med_us = tsc_us(ticks[n / 2]);
    *p99_us = tsc_us(ticks[n * 99 / 100]);
    say("mprotect %s: %zu calls, min %.1f us, median %.1f us, p90 %.1f us, p99 %.1f us, max %.1f us, mean %.1f us", what,
        n, tsc_us(ticks[0]), *med_us, tsc_us(ticks[n * 9 / 10]), *p99_us, tsc_us(ticks[n - 1]), tsc_us(sum) / n);
}

static void churn(Probe *p) {
    // CPU-only section pages: past every alias and every imported unit, inside what is backed.
    uint64_t first_free = p->alias_units * UNIT;
    uint64_t base_off = first_free > CHURN_MIN_OFFSET ? first_free : CHURN_MIN_OFFSET;
    if (p->units_alloc * UNIT < base_off + CHURN_SIZE) {
        say("mprotect: skipped, only %llu MiB backed", (unsigned long long)(p->units_alloc * UNIT >> 20));
        return;
    }
    if (base_off + CHURN_MIN_OFFSET <= p->units_alloc * UNIT - CHURN_SIZE) base_off += CHURN_MIN_OFFSET;
    uint8_t *base = (uint8_t *)(uintptr_t)(SECTION_BASE + base_off);
    tsc_freq = sceKernelGetTscFrequency();
    say("mprotect: %llu MiB at %p (section offset %llu MiB), TSC %llu Hz", (unsigned long long)(CHURN_SIZE >> 20),
        (void *)base, (unsigned long long)(base_off >> 20), (unsigned long long)tsc_freq);
    if (!tsc_freq) return;
    enum { SINGLE = 4096, RUNS = 1024, RUN_PAGES = 8 };
    uint32_t *t = malloc(sizeof(uint32_t) * 2 * SINGLE);
    if (!t) return;
    bool ok = true;
    double med, p99;

    // A: one 16 KiB page armed read-only, then made writable again, 4096 different pages.
    for (size_t i = 0; i < SINGLE && ok; i++) {
        uint8_t *pg = base + (i % (CHURN_SIZE / PAGE)) * PAGE;
        uint64_t a = sceKernelReadTsc();
        int r1 = sceKernelMprotect(pg, PAGE, PS5_KERNEL_PROT_CPU_READ);
        uint64_t b = sceKernelReadTsc();
        int r2 = sceKernelMprotect(pg, PAGE, cpu_rw);
        uint64_t c = sceKernelReadTsc();
        if (r1 || r2) {
            say("mprotect: page %p failed rc=%#x/%#x", (void *)pg, (unsigned)r1, (unsigned)r2);
            if (r1 == 0 && r2) sceKernelMprotect(pg, PAGE, cpu_rw);
            ok = false;
        }
        t[2 * i] = (uint32_t)(b - a);
        t[2 * i + 1] = (uint32_t)(c - b);
    }
    if (ok) {
        stats("single 16 KiB page (arm and disarm)", t, 2 * SINGLE, &med, &p99);
        p->churn_single_med_us = med;
        p->churn_single_p99_us = p99;
    }
    // B: runs of 8 pages (128 KiB) per call, as a batched write watch does.
    for (size_t i = 0; i < RUNS && ok; i++) {
        uint8_t *pg = base + (i % (CHURN_SIZE / (PAGE * RUN_PAGES))) * PAGE * RUN_PAGES;
        uint64_t a = sceKernelReadTsc();
        int r1 = sceKernelMprotect(pg, PAGE * RUN_PAGES, PS5_KERNEL_PROT_CPU_READ);
        uint64_t b = sceKernelReadTsc();
        int r2 = sceKernelMprotect(pg, PAGE * RUN_PAGES, cpu_rw);
        uint64_t c = sceKernelReadTsc();
        if (r1 || r2) {
            say("mprotect: run %p failed rc=%#x/%#x", (void *)pg, (unsigned)r1, (unsigned)r2);
            if (r1 == 0 && r2) sceKernelMprotect(pg, PAGE * RUN_PAGES, cpu_rw);
            ok = false;
        }
        t[2 * i] = (uint32_t)(b - a);
        t[2 * i + 1] = (uint32_t)(c - b);
    }
    if (ok) {
        stats("run of 8 pages (arm and disarm)", t, 2 * RUNS, &med, &p99);
        p->churn_run_med_us = med;
    }
    // C: frames that arm and then release R distinct pages each, 30 frames per rate.
    const unsigned rates[4] = {32, 128, 512, PROBE_CHURN_RATE};
    for (int k = 0; k < 4 && ok; k++) {
        if (!rates[k] || (k == 3 && rates[k] > 4096)) continue;
        double worst = 0, sum = 0;
        for (int f = 0; f < 30 && ok; f++) {
            uint64_t a = sceKernelReadTsc();
            unsigned armed = 0;
            for (unsigned i = 0; i < rates[k]; i++, armed++)
                if (sceKernelMprotect(base + ((f * 977u + i * 7u) % (CHURN_SIZE / PAGE)) * PAGE, PAGE,
                                      PS5_KERNEL_PROT_CPU_READ)) {
                    ok = false;
                    break;
                }
            for (unsigned i = 0; i < armed; i++)
                if (sceKernelMprotect(base + ((f * 977u + i * 7u) % (CHURN_SIZE / PAGE)) * PAGE, PAGE, cpu_rw))
                    ok = false;
            double ms = tsc_us(sceKernelReadTsc() - a) / 1000.0;
            sum += ms;
            if (ms > worst) worst = ms;
        }
        p->churn_frame_ms[k] = sum / 30;
        say("mprotect frames (calls only, no write faults, one thread): %u pages armed and released a frame: mean %.2f "
            "ms, worst %.2f ms a frame", rates[k], sum / 30, worst);
    }
    if (!ok) {   // leave nothing read-only behind
        int rc = sceKernelMprotect(base, CHURN_SIZE, cpu_rw);
        say("mprotect: a call failed; whole churn range restored to read-write (rc=%#x)", (unsigned)rc);
    }
    // Every churned page writable and intact again.
    uint64_t bad = 0;
    for (uint64_t off = 0; off < CHURN_SIZE && ok; off += PAGE) {
        volatile uint64_t *q = (volatile uint64_t *)(base + off);
        if (q[0] != (MAGIC ^ (SECTION_BASE + base_off + off))) bad++;
        q[1] = off;
        if (q[1] != off) bad++;
    }
    say("mprotect: churned pages checked: %llu mismatches", (unsigned long long)bad);
    p->churn_ok = ok && !bad;
    free(t);
}

// ---- cleanup

static void cleanup(Probe *p) {
    bool ok = true;
    if (p->gpu_stuck) {
        say("cleanup: skipped, the GPU may still use the imported range; the process exit frees it");
        p->cleanup_ok = false;
        return;
    }
    bool unmapped = true;   // both views gone
    if (p->alias_reserved) {
        int rc = sceKernelMunmap((void *)(uintptr_t)ALIAS_BASE, ALIAS_SIZE);
        say("cleanup: alias reservation unmapped rc=%#x", (unsigned)rc);
        ok &= !rc;
        unmapped &= !rc;
    }
    if (p->section_reserved) {
        int rc = sceKernelMunmap((void *)(uintptr_t)SECTION_BASE, SECTION_SIZE);
        say("cleanup: section reservation unmapped rc=%#x", (unsigned)rc);
        ok &= !rc;
        unmapped &= !rc;
        if (!unmapped)
            say("cleanup: a view is still mapped, so no physical unit is released; the process exit frees them");
        else {   // physical units only once neither view maps them
            uint64_t failed = 0;
            for (uint64_t i = 0; i < p->units_alloc; i++)
                if (p->phys[i] >= 0 && sceKernelReleaseDirectMemory(p->phys[i], UNIT)) failed++;
            say("cleanup: %llu physical units released, %llu failed", (unsigned long long)p->units_alloc,
                (unsigned long long)failed);
            ok &= !failed;
        }
    }
    p->cleanup_ok = ok;
}

int main(void) {
    title_init("recompia-ps5 M1.5");
    log_system();
    Probe p;
    memset(&p, 0, sizeof p);
    p.backing_stop = "not run";

    VkBase vk;
    if (!vkb_init(&vk, true)) {
        say("M15 RESULT: FAIL step=\"vulkan: %s\" vk=%d", vk.failed_step ? vk.failed_step : "?", (int)vk.failed_result);
        vkb_destroy(&vk);
        return 1;
    }
    for (int i = 0; i < 30; i++)
        if (!vkb_present_color(&vk, 0.08f, 0.15f, 0.60f)) break;   // a stuck frame waits 2 s: do not wait 30 times

    MemCensus c;
    census(&p, &c, "probe start (after vulkan init)");
    if (c.dmem_rc || c.pt_rc || c.dmem_free <= 0 || c.pt_cpu_total <= 0) {
        say("M15 RESULT: FAIL step=\"census\": the console's counters cannot be read, nothing allocated");
        vkb_destroy(&vk);
        return 1;
    }
    p.free_start = c.dmem_free;
    p.dmem_cap = c.dmem_free / 100 * CAP_PERCENT;
    p.dmem_floor = c.dmem_free / 100 * (100 - CAP_PERCENT);
    p.pt_cpu_total = c.pt_cpu_total;
    p.pt_gpu_total = c.pt_gpu_total;
    p.pt_cpu_limit = c.pt_cpu_total * CAP_PERCENT / 100;
    p.pt_gpu_limit = c.pt_gpu_total * CAP_PERCENT / 100;
    say("limits: probe direct memory <= %lld MiB, free >= %lld MiB, page-table units <= %d CPU / %d GPU",
        (long long)(p.dmem_cap >> 20), (long long)(p.dmem_floor >> 20), p.pt_cpu_limit, p.pt_gpu_limit);

    if (vk.failed_step)
        say("control: skipped, the first frames already failed (%s); nothing more is tried", vk.failed_step);
    else
        control_test(&p, &vk);
    MemCensus start;   // the baseline the cleanup is compared with, after the control has given its buffer back
    census(&p, &start, "baseline (after the control)");

    p.phys = malloc(sizeof(int64_t) * (SECTION_SIZE / UNIT));
    GpuBuf im;
    memset(&im, 0, sizeof im);
    if (p.gpu_stuck || vk.failed_step) {
        say("the GPU or the frames failed before the memory pattern: nothing more is tried");
    } else if (!p.phys) {
        say("could not allocate the unit table");
    } else {
        for (uint64_t i = 0; i < SECTION_SIZE / UNIT; i++) p.phys[i] = -1;
        p.section_reserved = reserve_exact("section", SECTION_BASE, SECTION_SIZE);
        if (p.section_reserved) {
            back_section(&p);
            map_aliases(&p);
            import_alias(&p, &vk, &im);
            if (!p.gpu_stuck) churn(&p);
            census(&p, &c, "before cleanup");
            free_gpubuf(&p, &vk, &im);
            cleanup(&p);
        }
    }
    MemCensus end;
    census(&p, &end, "after cleanup");
    long long leak_mib = (long long)((start.dmem_free - end.dmem_free) >> 20);
    int pt_left = (end.pt_cpu_total - end.pt_cpu_free) - (start.pt_cpu_total - start.pt_cpu_free);
    say("after cleanup: %lld MiB of direct memory and %d CPU page-table units not back since the start", leak_mib,
        pt_left);

    bool pass = p.section_reserved && p.units_alloc * UNIT >= CHURN_MIN_OFFSET + CHURN_SIZE && p.aliases_ok &&
                p.control_ok && p.import_ok && p.gpu_ok && p.churn_ok && p.cleanup_ok;
    // Split in two lines so neither is long enough to be cut.
    say("M15 SUMMARY dmem_total_mib=%lld dmem_free_start_mib=%lld dmem_largest_start_mib=%lld dmem_areas_start=%d "
        "flex_configured_mib=%zu flex_avail_start_mib=%zu pt_cpu_total=%d pt_gpu_total=%d pt_cpu_used_start=%d "
        "pt_cpu_used_peak=%d pt_gpu_used_peak=%d section_exact=%d section_backed_mib=%llu section_stop=\"%s\" "
        "section_cpu_units_per_gib=%.1f alias_mib=%llu alias_cpu_units_per_gib=%.1f limit_refusals=%d",
        (long long)(start.dmem_total >> 20), (long long)(start.dmem_free >> 20), (long long)(start.dmem_avail >> 20),
        start.dmem_areas, start.flex_configured >> 20, start.flex_avail >> 20, p.pt_cpu_total, p.pt_gpu_total,
        start.pt_cpu_total - start.pt_cpu_free, p.pt_cpu_used_peak, p.pt_gpu_used_peak, p.section_reserved,
        (unsigned long long)(p.units_alloc * UNIT >> 20), p.backing_stop, p.section_cpu_units_per_gib,
        (unsigned long long)(p.alias_units * UNIT >> 20), p.alias_cpu_units_per_gib, p.limit_refusals);
    say("M15 SUMMARY2 aliases_ok=%d control_ok=%d import_ok=%d import_ms=%.2f import_gpu_units=%.0f "
        "import_cpu_units=%.0f gpu_ok=%d mprotect_single_median_us=%.1f mprotect_single_p99_us=%.1f "
        "mprotect_run8_median_us=%.1f frame_ms_at_32=%.2f frame_ms_at_128=%.2f frame_ms_at_512=%.2f "
        "frame_ms_at_m1_rate=%.2f m1_rate=%u churn_ok=%d cleanup_ok=%d leak_mib=%lld gpu_stuck=%d",
        p.aliases_ok, p.control_ok, p.import_ok, p.import_ms, p.import_gpu_units, p.import_cpu_units, p.gpu_ok,
        p.churn_single_med_us, p.churn_single_p99_us, p.churn_run_med_us, p.churn_frame_ms[0], p.churn_frame_ms[1],
        p.churn_frame_ms[2], p.churn_frame_ms[3], (unsigned)PROBE_CHURN_RATE, p.churn_ok, p.cleanup_ok, leak_mib,
        p.gpu_stuck);
    // The first failed stage, so a FAIL is never read as "the import fails" when the import was not tried.
    const char *reason = p.gpu_stuck                      ? "gpu-stuck"
                         : vk.failed_step                 ? "frames"
                         : !p.control_ok                  ? "control"
                         : !p.section_reserved            ? "section-reserve"
                         : p.units_alloc * UNIT < CHURN_MIN_OFFSET + CHURN_SIZE ? "section-backing"
                         : !p.aliases_ok                  ? "aliases"
                         : !p.import_ok                   ? "import"
                         : !p.gpu_ok                      ? "import-gpu"
                         : !p.churn_ok                    ? "churn"
                         : !p.cleanup_ok                  ? "cleanup"
                                                          : "none";
    if (pass)
        say("M15 RESULT: PASS");
    else
        say("M15 RESULT: FAIL reason=%s limit_refusals=%d", reason, p.limit_refusals);

    if (!p.gpu_stuck) {
        for (int i = 0; i < 180 && !vk.failed_step; i++)
            if (!vkb_present_color(&vk, pass ? 0.10f : 0.70f, pass ? 0.60f : 0.10f, 0.10f)) break;
        vkb_destroy(&vk);
    }
    free(p.phys);
    return pass ? 0 : 1;
}
