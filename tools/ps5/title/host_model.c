// A host model of the console calls probe_main.c (M1.5) and lazy_main.c (M1.5b) make, so their stepping, limits, fault
// handling and cleanup run on the build machine (tools/ps5/test_probe_host.py). Direct memory is a shared-memory file mapped with MAP_SHARED, so two views of one
// unit really alias. Page-table units are modelled as Pit Stop measured them: one CPU unit per 2 MiB of VA holding a
// mapping. No GPU: vkb_init reports a device without VK_EXT_external_memory_host, so the import step is skipped, and
// there is no triangle. A reserved range is PROT_NONE host memory, so a first touch faults as on the console and
// lazy_main.c's handler maps the unit with the modelled sceKernelMapDirectMemory.
//
// It also checks the probe's safety rules and aborts on a breach:
//   - a mapping only inside a range the probe reserved;
//   - mprotect never on a page whose physical unit another view maps (aliased or imported pages);
//   - direct memory released only once nothing maps it;
//   - every unit released by the end (checked by the test through the log).
//
// Environment: MODEL_DMEM_MIB (direct memory, default 2048), MODEL_FILE (the backing file's path), MODEL_FRAGMENT (every
// 8th unit taken by someone else, so the largest free area is 448 KiB while the free total is 7/8 of the memory).
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <ps5platform/kernel.h>

#include "title_common.h"
#include "vk_base.h"

#define UNIT 0x10000ull
#ifndef WIN_BASE
#define WIN_BASE 0x1000000000ull   // the modelled window: 64-128 GiB on the console; the test moves it
#endif
#define WIN_SIZE 0x1000000000ull
#define WIN_UNITS (WIN_SIZE / UNIT)
#define GRANULE (2ull << 20)

static int fd = -1;
static int64_t total;
static uint8_t *used;          // per physical unit: allocated
static uint16_t *map_count;    // per physical unit: views mapping it
static int64_t *va_phys;       // per window unit: the physical unit mapped there, or -1
static uint16_t *granule_maps; // per 2 MiB of window VA: mapped units in it
static struct { uint64_t base, size; } reserved[8];
static int n_reserved;

static void die(const char *what, uint64_t a) {
    fprintf(stderr, "HOST MODEL SAFETY BREACH: %s (%#llx)\n", what, (unsigned long long)a);
    abort();
}

static void init(void) {
    if (fd >= 0) return;
    const char *mib = getenv("MODEL_DMEM_MIB");
    total = (int64_t)(mib ? atoll(mib) : 2048) << 20;
    const char *path = getenv("MODEL_FILE");
    if (!path) die("MODEL_FILE not set", 0);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, total)) die("backing file", 0);
    used = calloc((size_t)(total / UNIT), 1);
    map_count = calloc((size_t)(total / UNIT), sizeof *map_count);
    va_phys = malloc(WIN_UNITS * sizeof *va_phys);
    granule_maps = calloc(WIN_SIZE / GRANULE, sizeof *granule_maps);
    for (uint64_t i = 0; i < WIN_UNITS; i++) va_phys[i] = -1;
    if (getenv("MODEL_FRAGMENT"))   // every 8th unit held by someone else: many small free areas
        for (int64_t i = 0; i < total / (int64_t)UNIT; i += 8) used[i] = 1;
}

static int in_window(uint64_t a, uint64_t n) { return a >= WIN_BASE && a + n <= WIN_BASE + WIN_SIZE; }

int64_t sceKernelGetDirectMemorySize(void) { init(); return total; }

// Like the console (Pit Stop's finding): the largest free run inside [s, e), not the free total.
int32_t sceKernelAvailableDirectMemorySize(int64_t s, int64_t e, size_t al, int64_t *start, size_t *avail) {
    (void)al;
    init();
    int64_t lo = s / (int64_t)UNIT, hi = (e > total ? total : e) / (int64_t)UNIT, best = 0, best_at = 0;
    for (int64_t i = lo; i < hi;) {
        if (used[i]) { i++; continue; }
        int64_t j = i;
        while (j < hi && !used[j]) j++;
        if (j - i > best) best = j - i, best_at = i;
        i = j;
    }
    *start = best_at * (int64_t)UNIT;
    *avail = (size_t)(best * (int64_t)UNIT);
    return 0;
}

int32_t sceKernelAllocateDirectMemory(int64_t s, int64_t e, size_t len, size_t al, int type, int64_t *phys) {
    (void)s; (void)e; (void)al; (void)type;
    init();
    if (len != UNIT) die("allocation other than 64 KiB", len);
    for (int64_t i = 0; i < total / (int64_t)UNIT; i++)
        if (!used[i]) {
            used[i] = 1;
            *phys = i * (int64_t)UNIT;
            return 0;
        }
    return (int32_t)0x8002000c;   // ENOMEM
}

int32_t sceKernelReleaseDirectMemory(int64_t start, size_t len) {
    for (uint64_t u = (uint64_t)start / UNIT; u < ((uint64_t)start + len) / UNIT; u++) {
        if (map_count[u]) die("release of mapped direct memory", u * UNIT);
        if (!used[u]) die("release of free direct memory", u * UNIT);
        used[u] = 0;
    }
    return 0;
}

static int prot_of(int p) {
    return ((p & PS5_KERNEL_PROT_CPU_READ) ? PROT_READ : 0) | ((p & PS5_KERNEL_PROT_CPU_WRITE) ? PROT_WRITE : 0);
}

int32_t sceKernelReserveVirtualRange(void **addr, size_t len, int flags, size_t al) {
    (void)flags; (void)al;
    init();
    void *at = mmap(*addr, len, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (at == MAP_FAILED) return (int32_t)0x8002000c;
    if (at != *addr && in_window((uint64_t)*addr, len)) {
        // macOS ignores most hints; the window is unused by this small test process, so take it as asked.
        munmap(at, len);
        at = mmap(*addr, len, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        if (at == MAP_FAILED) return (int32_t)0x8002000c;
    }
    *addr = at;
    if (n_reserved < 8) reserved[n_reserved++].base = (uint64_t)at, reserved[n_reserved - 1].size = len;
    return 0;
}

int32_t sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, int64_t phys, size_t al) {
    (void)al;
    uint64_t a = (uint64_t)*addr;
    if (!(flags & PS5_KERNEL_MAP_FIXED) || !in_window(a, len)) die("map outside the modelled window", a);
    int ok = 0;
    for (int i = 0; i < n_reserved; i++)
        if (a >= reserved[i].base && a + len <= reserved[i].base + reserved[i].size) ok = 1;
    if (!ok) die("map outside the probe's reservations", a);
    void *at = mmap(*addr, len, prot_of(prot), MAP_SHARED | MAP_FIXED, fd, phys);
    if (at == MAP_FAILED) return (int32_t)0x80020016;
    for (uint64_t off = 0; off < len; off += UNIT) {
        uint64_t w = (a + off - WIN_BASE) / UNIT, u = ((uint64_t)phys + off) / UNIT;
        if (!used[u]) die("map of unallocated direct memory", u * UNIT);
        if (va_phys[w] >= 0) die("map over a mapping", a + off);
        va_phys[w] = (int64_t)u;
        map_count[u]++;
        granule_maps[(a + off - WIN_BASE) / GRANULE]++;
    }
    return 0;
}

int32_t sceKernelMunmap(void *addr, size_t len) {
    uint64_t a = (uint64_t)addr;
    if (in_window(a, len))
        for (uint64_t off = 0; off < len; off += UNIT) {
            uint64_t w = (a + off - WIN_BASE) / UNIT;
            if (va_phys[w] >= 0) {
                map_count[va_phys[w]]--;
                granule_maps[(a + off - WIN_BASE) / GRANULE]--;
                va_phys[w] = -1;
            }
        }
    for (int i = 0; i < n_reserved; i++)
        if (reserved[i].base == a && reserved[i].size == len) reserved[i].size = 0;
    return munmap(addr, len) ? (int32_t)0x80020016 : 0;
}

int32_t sceKernelMprotect(const void *addr, size_t len, int prot) {
    uint64_t a = (uint64_t)addr;
    if (a % 0x4000 || len % 0x4000) die("mprotect not on 16 KiB pages", a);
    if (!in_window(a, len)) die("mprotect outside the window", a);
    for (uint64_t off = 0; off < len; off += 0x4000) {
        int64_t u = va_phys[(a + off - WIN_BASE) / UNIT];
        if (u < 0) die("mprotect of an unmapped page", a + off);
        if (map_count[u] > 1) die("mprotect of a page whose physical unit another view maps", a + off);
    }
    return mprotect((void *)addr, len, prot_of(prot)) ? (int32_t)0x80020016 : 0;
}

int sceKernelGetPageTableStats(int *ct, int *cf, int *gt, int *gf) {
    init();
    int n = 0;
    for (uint64_t g = 0; g < WIN_SIZE / GRANULE; g++) n += granule_maps[g] != 0;
    *ct = 16384;
    *cf = 16384 - 300 - n;   // 300 units for everything else in the title
    *gt = 16384;
    *gf = 16384 - 200;
    return 0;
}

int32_t sceKernelQueryMemoryProtection(void *a, void **s, void **e, uint32_t *p) {
    (void)a; (void)s; (void)e; (void)p;
    return -1;
}
int32_t sceKernelConfiguredFlexibleMemorySize(size_t *n) { *n = 640u << 20; return 0; }
int32_t sceKernelAvailableFlexibleMemorySize(size_t *n) { *n = 600u << 20; return 0; }
uint64_t sceKernelReadTsc(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
uint64_t sceKernelGetTscFrequency(void) { return 1000000000ull; }
int32_t sceKernelGetSystemSwVersion(struct ps5_kernel_sw_version *v) {
    snprintf(v->text, sizeof v->text, "host model");
    v->version = 0;
    return 0;
}
int ps5_klog_capture_stderr(const char *prefix) { (void)prefix; return -1; }
int sceKernelDebugOutText(int channel, const char *text) {
    (void)channel;
    fputs(text, stderr);
    return 0;
}
int sceSystemServiceHideSplashScreen(void) { return 0; }
int sceSystemServiceLoadExec(const char *path, const char *const *argv) { (void)path; (void)argv; return 0; }
int sceKernelUsleep(uint32_t us) { return usleep(us); }

// Vulkan: a device without the import extension, frames that "present".
#define VKB_DEFINE(name) PFN_##name name;
VKB_INSTANCE_FUNCS(VKB_DEFINE)
VKB_DEVICE_FUNCS(VKB_DEFINE)
#undef VKB_DEFINE
PFN_vkGetMemoryHostPointerPropertiesEXT vkGetMemoryHostPointerPropertiesEXT;

bool vkb_init(VkBase *b, bool want_emh) {
    (void)want_emh;
    memset(b, 0, sizeof *b);
    return true;
}
bool vkb_triangle_init(VkBase *b) {
    (void)b;
    return false;
}
VkbDrawCheck vkb_triangle_check(VkBase *b) {
    (void)b;
    VkbDrawCheck c = {0};
    return c;
}
bool vkb_present_color(VkBase *b, float r, float g, float bl) {
    (void)r; (void)g; (void)bl;
    b->frames++;
    return true;
}
void vkb_destroy(VkBase *b) { memset(b, 0, sizeof *b); }
int vkb_memory_type(const VkBase *b, uint32_t allowed, VkMemoryPropertyFlags want) {
    (void)b; (void)allowed; (void)want;
    return -1;
}
