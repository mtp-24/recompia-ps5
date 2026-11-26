// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt_ps5_scene: the runtime on the PS5 without a game (M2a in docs/ps5/DESIGN.md). One run, every result in the kernel log:
//   1. memory: the guest layout, a heap section with an alias view (both views must show one write), and a plain region committed,
//      written, decommitted and released, through the PS5 memory backend (src/os/os_ps5_vm.cpp);
//   2. the graphics shell's test scene (scene.h: a clear and two textured quads through a graphics pipeline) on the TV, through the
//      Vulkan device and renderer the NVN back end uses, for kFrames frames;
//   3. the pad: read every frame; each button press is logged and answered with a beep (the run is unattended, so presses are
//      information; no pad connected is a warning, not a failure);
//   4. audio: the host audio sink (sceAudioOut) plays a quiet beep every second;
//   5. after the scene: write tracking (an armed page written, caught by the fault handler), then everything the memory checks made is
//      released and the platform layer's counters of direct-memory objects, views and committed bytes must be back where they were.
// Lines start "M2A"; the last one is "M2A RESULT: PASS ..." or "M2A RESULT: FAIL <why>". A watchdog gives every phase a deadline
// and ends the title when one passes (a GPU that stopped, a fault that repeats), so a run never hangs the console; a result line is
// never printed after it fired.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>
#include <vector>

#include "nxrt/audio_sink.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/nvn.h"
#include "nxrt/platform.h"
#include "nxrt/scene.h"
#include "nxrt/write_watch.h"

#include "nx_os.h"   // nxos_ps5_direct_free

#include "ps5platform/kernel.h"
#include "ps5platform/klog.h"
#include "ps5platform/shm.h"

extern "C" [[noreturn]] void catchReturnFromMain(int status);   // src/os/os_ps5_title.cpp

namespace {
constexpr const char* kTag = "M2A";
constexpr uint32_t kFrames = 1200;          // 20 s at 60 Hz
constexpr uint64_t kHeapBytes = 1ull << 30; // the test heap section: eager, so 1 GiB of direct memory while the run lasts
constexpr uint64_t kRegionBytes = 4ull << 20;
constexpr uint32_t kRate = 48000;
constexpr int16_t kBeepLevel = 2000;        // about -24 dBFS
constexpr double kTwoPi = 6.283185307179586;

uint64_t now_ns() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
}

int64_t direct_largest_free() {
    int64_t start = 0;
    size_t avail = 0;
    return sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), PS5_KERNEL_DIRECT_ALIGNMENT, &start, &avail) == 0
               ? static_cast<int64_t>(avail)
               : -1;
}

// All free direct memory, every free area added up (the shim's scan: nx_os.h nxos_ps5_direct_free).
int64_t direct_total_free(bool* cut) { return static_cast<int64_t>(nxos_ps5_direct_free(cut)); }

// ---- the watchdog ---------------------------------------------------------------------------------------------------------
std::atomic<uint64_t> g_deadline_ns{0};
std::atomic<const char*> g_phase{"start"};
std::atomic<bool> g_failed{false};

void phase(const char* name, double seconds) {
    g_phase.store(name);
    g_deadline_ns.store(now_ns() + static_cast<uint64_t>(seconds * 1e9));
}

// ---- 1, 5. memory ---------------------------------------------------------------------------------------------------------
struct MemoryRun {
    ps5_shm_stats live_before{};
    int64_t free_before = 0, free_with_checks = 0, largest_before = 0;   // direct memory: before the checks, and while they hold it
    bool scan_cut = false;                                              // a direct_total_free() hit its call limit
    uint64_t alias = 0;
    bool heap = false;
};

bool memory_check(MemoryRun& m) {
    namespace mem = nxrt::mem;
    ps5_shm_live(&m.live_before);
    m.free_before = direct_total_free(&m.scan_cut);
    m.largest_before = direct_largest_free();
    const uint64_t t0 = now_ns();
    const bool inited = mem::init();
    m.heap = inited && mem::heap_create(kHeapBytes);
    const bool committed = m.heap && mem::heap_commit(0, 1 << 20);
    m.alias = committed ? mem::heap_alias(0, 1 << 16) : 0;
    bool shared = false;
    if (m.alias) {
        auto* primary = reinterpret_cast<volatile uint32_t*>(mem::kHeapBase);
        auto* view = reinterpret_cast<volatile uint32_t*>(m.alias);
        view[1] = 0x5a5aa5a5u;
        primary[2] = 0x12345678u;
        shared = primary[1] == 0x5a5aa5a5u && view[2] == 0x12345678u;
    }
    const int64_t largest_with_heap = direct_largest_free();
    ps5_shm_stats live_pre_region{};
    ps5_shm_live(&live_pre_region);
    const bool region = mem::reserve_fixed(mem::kMainBase, kRegionBytes, "m2a") && mem::commit(mem::kMainBase, kRegionBytes);
    bool pages = region;
    if (region) {
        for (uint64_t off = 0; off < kRegionBytes; off += mem::kPage) *reinterpret_cast<volatile uint64_t*>(mem::kMainBase + off) = off ^ 0xa5;
        for (uint64_t off = 0; off < kRegionBytes; off += mem::kPage)
            pages = pages && *reinterpret_cast<volatile uint64_t*>(mem::kMainBase + off) == (off ^ 0xa5);
    }
    ps5_shm_stats live_region{};
    ps5_shm_live(&live_region);
    const bool released = region && mem::decommit(mem::kMainBase, kRegionBytes) && mem::release_fixed(mem::kMainBase);
    ps5_shm_stats live_after_region{};
    ps5_shm_live(&live_after_region);
    // The region's units: backed while committed, given back by the decommit.
    const uint64_t pre = live_pre_region.committed_bytes;
    const bool units = live_region.committed_bytes == pre + kRegionBytes && live_after_region.committed_bytes == pre;
    const bool ok = inited && m.heap && committed && m.alias && shared && pages && released && units;
    NXLOG_I(kTag, "M2A MEM %s: init=%d heap(%llu MiB)=%d commit=%d alias=%llx shared=%d region=%d pages=%d decommit+release=%d "
                  "units backed %llu KiB then %llu KiB; direct largest free %lld -> %lld MiB; %.0f ms",
            ok ? "PASS" : "FAIL", inited, static_cast<unsigned long long>(kHeapBytes >> 20), m.heap, committed,
            static_cast<unsigned long long>(m.alias), shared, region, pages, released,
            static_cast<unsigned long long>((live_region.committed_bytes - pre) >> 10),
            static_cast<unsigned long long>((live_after_region.committed_bytes - pre) >> 10),
            static_cast<long long>(m.largest_before >> 20), static_cast<long long>(largest_with_heap >> 20),
            static_cast<double>(now_ns() - t0) * 1e-6);
    m.free_with_checks = direct_total_free(&m.scan_cut);
    return ok;
}

// Write tracking over 16 committed heap pages (outside the alias view, whose pages the tracker refuses): armed read-only, one
// written, and the tracker must report that page through its fault handler (sigaction, the console's machine context). A 16 KiB host
// page holds four guest pages, so the pages that share the written one's host page may be reported with it, and no other.
bool write_watch_check() {
    namespace mem = nxrt::mem;
    constexpr uint64_t kAt = mem::kHeapBase + (256u << 10), kPages = 16, kWritten = 6;
    mem::ww::Region* r = mem::ww::region_create(kAt, kPages * mem::kPage);
    const bool armed = r && mem::ww::arm(r, 0, kPages);
    double fault_us = 0;
    std::vector<uint64_t> written;
    if (armed) {
        const uint64_t t0 = now_ns();
        *reinterpret_cast<volatile uint32_t*>(kAt + kWritten * mem::kPage + 8) = 0xc0ffeeu;
        fault_us = static_cast<double>(now_ns() - t0) * 1e-3;
        mem::ww::take_written(r, written);
    }
    if (r) mem::ww::region_destroy(r);
    bool seen = false, stray = false;
    for (uint64_t p : written) {
        seen = seen || p == kWritten;
        stray = stray || p / 4 != kWritten / 4;
    }
    const bool ok = armed && seen && !stray && *reinterpret_cast<volatile uint32_t*>(kAt + kWritten * mem::kPage + 8) == 0xc0ffeeu;
    NXLOG_I(kTag, "M2A WW %s: region=%d armed=%d written pages=%zu (page %llu seen=%d, stray=%d), first write %.1f us", ok ? "PASS" : "FAIL",
            r != nullptr, armed, written.size(), static_cast<unsigned long long>(kWritten), seen, stray, fault_us);
    return ok;
}

// Everything the memory checks made goes back: the platform layer's direct-memory objects, views and committed units are what they were
// before them (the guest layout's reservation stays: it is held for the process's life), and the direct memory the release frees is
// what the checks held, within kSlack. That difference is measured across the release alone (all free areas added up), so what the scene
// did in between (the Vulkan driver, cached thread stacks) does not count; the largest free block before and after is logged as well.
bool memory_release(const MemoryRun& m) {
    constexpr int64_t kSlack = 16ll << 20;
    bool cut = m.scan_cut;
    const int64_t free_before_release = direct_total_free(&cut);
    if (m.alias) nxrt::mem::heap_alias_unmap(m.alias);
    nxrt::mem::shutdown();
    const int64_t free_after = direct_total_free(&cut);
    ps5_shm_stats after{};
    ps5_shm_live(&after);
    const ps5_shm_stats& b = m.live_before;
    const int64_t held = m.free_before - m.free_with_checks, freed = free_after - free_before_release;
    const bool counters = after.objects == b.objects && after.views == b.views && after.committed_bytes == b.committed_bytes;
    // Measured, and the checks held at least their heap section: otherwise a scan that found nothing would compare zero with zero.
    const bool measured = !cut && m.free_before > 0 && held >= static_cast<int64_t>(kHeapBytes) - kSlack;
    const bool memory = measured && freed >= held - kSlack;
    const bool ok = counters && memory;
    NXLOG_I(kTag, "M2A MEM RELEASE %s: objects %llu -> %llu, views %llu -> %llu, committed %llu -> %llu KiB; direct memory the checks held "
                  "%lld MiB, the release freed %lld MiB%s; total free %lld MiB at the start, %lld MiB now; largest free %lld -> %lld MiB",
            ok ? "PASS" : "FAIL", static_cast<unsigned long long>(b.objects), static_cast<unsigned long long>(after.objects),
            static_cast<unsigned long long>(b.views), static_cast<unsigned long long>(after.views),
            static_cast<unsigned long long>(b.committed_bytes >> 10), static_cast<unsigned long long>(after.committed_bytes >> 10),
            static_cast<long long>(held >> 20), static_cast<long long>(freed >> 20), measured ? "" : " (NOT MEASURED: a scan was cut short or found nothing)",
            static_cast<long long>(m.free_before >> 20),
            static_cast<long long>(free_after >> 20), static_cast<long long>(m.largest_before >> 20),
            static_cast<long long>(direct_largest_free() >> 20));
    return ok;
}

// ---- 3, 4. the pad and the beeps ------------------------------------------------------------------------------------------
struct Tone {
    std::shared_ptr<nxrt::audio::AudioSink> sink;
    bool open = false;
    double phase = 0;
    uint64_t beep_until = 0;   // in samples written
    double beep_hz = 440;
    uint64_t written = 0;
    void beep(double hz, double seconds) {
        beep_hz = hz;
        beep_until = written + static_cast<uint64_t>(seconds * kRate);
    }
    // Keeps about 50 ms queued: the sink's own clock drains it.
    void feed() {
        if (!open) return;
        const uint32_t queued = sink->queued_frames();
        if (queued >= 2400) return;
        std::vector<int16_t> pcm(static_cast<size_t>(2400 - queued) * 2);
        for (size_t i = 0; i < pcm.size() / 2; ++i, ++written) {
            int16_t v = 0;
            if (written < beep_until) {
                v = static_cast<int16_t>(kBeepLevel * std::sin(phase));
                phase += kTwoPi * beep_hz / kRate;
                if (phase > kTwoPi) phase -= kTwoPi;
            }
            pcm[i * 2] = pcm[i * 2 + 1] = v;
        }
        sink->write(pcm.data(), static_cast<uint32_t>(pcm.size() / 2));
    }
};

}  // namespace

int main() {
    nxrt::LogOptions lo;
    lo.path = "";            // a title cannot write /data: the log goes to klog through stderr (src/os/os_ps5_title.cpp)
    lo.stderr_all = true;
    nxrt::log_init(lo);
    NXLOG_I(kTag, "M2A START: the runtime on the PS5 without a game");

    std::atomic<bool> done{false};
    phase("memory", 30);
    std::thread watchdog([&] {
        while (!done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!done.load() && now_ns() > g_deadline_ns.load()) {
                // No log or stdio here: a stuck main thread may hold their locks. One raw klog line, then the shell is asked to close
                // the title (catchReturnFromMain takes no lock either, and traps if the shell does not).
                g_failed.store(true);
                char line[160];
                std::snprintf(line, sizeof line, "[nxrt] M2A RESULT: FAIL watchdog: the %s phase passed its deadline\n", g_phase.load());
                sceKernelDebugOutText(0, line);
                catchReturnFromMain(2);
            }
        }
    });

    MemoryRun mrun;
    const bool mem_ok = memory_check(mrun);

    nxrt::platform::init();   // the user service and the pad, before the audio port opens (the order Pit Stop's title has)
    Tone tone;
    tone.sink = nxrt::audio::sink();
    tone.open = std::strcmp(tone.sink->name(), "ps5") == 0 && tone.sink->open(kRate, 2);   // the null sink would accept anything
    NXLOG_I(kTag, "M2A AUDIO sink %s open=%d", tone.sink->name(), tone.open ? 1 : 0);

    uint32_t presses = 0, pad_reads = 0, last_buttons = 0;
    uint64_t armed_frame = UINT64_MAX;   // the frame the scene deadline was last set for
    nxrt::gfx::SceneRunDesc d;
    d.headless = false;
    d.frames = kFrames;
    d.width = 1920;
    d.height = 1080;
    d.validation = 0;
    d.warmup_frames = 30;
    d.per_frame = [&](uint64_t frame, nxrt::gfx::Renderer&) {
        // The first frame waits for the device and the pipelines, and the last one for the teardown after it (the device waits for
        // the GPU, the swapchain and the device go): 60 and 30 s. Every other frame 5 s at most.
        // Only when a frame was rendered: the loop calls this again for the same frame when begin_frame failed, and re-arming then would
        // let a begin_frame that keeps failing run forever.
        if (frame != armed_frame) {
            armed_frame = frame;
            phase("scene", frame == 0 ? 60 : frame + 1 >= kFrames ? 30 : 5);
        }
        nxrt::platform::GamepadRaw pad;
        if (nxrt::platform::gamepad_poll(1, &pad)) {
            ++pad_reads;
            const uint32_t down = pad.buttons & ~last_buttons;
            for (uint32_t b = 0; b < 32; ++b)
                if (down & (1u << b)) {
                    ++presses;
                    NXLOG_I(kTag, "M2A PAD button %u down at frame %llu (sticks %d,%d %d,%d)", b, static_cast<unsigned long long>(frame),
                            pad.axes[0], pad.axes[1], pad.axes[2], pad.axes[3]);
                    tone.beep(660 + 40.0 * b, 0.12);
                }
            last_buttons = pad.buttons;
        }
        if (frame % 60 == 0) {
            tone.beep(440, 0.15);
            if (frame % 300 == 0) NXLOG_I(kTag, "M2A FRAME %llu", static_cast<unsigned long long>(frame));
        }
        tone.feed();
    };
    phase("device", 60);
    nxrt::nvn::install();
    const nxrt::gfx::SceneRunResult r = nxrt::gfx::run_scene(d);
    phase("scene end", 30);

    const nxrt::audio::SinkStats as = tone.sink->stats();
    if (tone.open) tone.sink->close();
    // Played, not only accepted: the frames the port took, at least half of the scene's wall time (the run keeps 50 ms queued all along;
    // the display's rate sets how long kFrames lasts).
    const bool audio_ok = tone.open && static_cast<double>(as.frames_played) > 0.5 * r.wall_seconds * kRate && as.frames_dropped == 0 &&
                          as.device_errors == 0;
    NXLOG_I(kTag, "M2A AUDIO written=%llu accepted=%llu played=%llu dropped=%llu underruns=%llu device_errors=%llu",
            static_cast<unsigned long long>(as.frames_written), static_cast<unsigned long long>(as.frames_accepted),
            static_cast<unsigned long long>(as.frames_played),
            static_cast<unsigned long long>(as.frames_dropped), static_cast<unsigned long long>(as.underruns),
            static_cast<unsigned long long>(as.device_errors));
    // The run is unattended: a pad that was read is the input path working; presses are information. No pad is a warning, not a
    // failure (the console may have none connected).
    if (pad_reads)
        NXLOG_I(kTag, "M2A PAD reads=%u presses=%u", pad_reads, presses);
    else
        NXLOG_W(kTag, "M2A PAD pad: none (no controller was read; the pad path is not proven by this run)");
    if (r.ok)
        NXLOG_I(kTag, "M2A SCENE gpu=\"%s\" frames=%llu fps=%.2f p99=%.3fms gpu_ms=%.3f wall=%.1fs", r.gpu_name.c_str(),
                static_cast<unsigned long long>(r.frames), r.pacing.fps, r.pacing.p99_ms, r.renderer.gpu_ms_avg, r.wall_seconds);
    else
        NXLOG_E(kTag, "M2A SCENE failed: %s", r.error.c_str());
    nxrt::log_flush();

    // The write-watch check takes a fault on purpose: it runs after the scene's lines are in the log, under its own deadline.
    phase("write watch", 5);
    const bool ww_ok = mrun.heap && write_watch_check();
    phase("memory release", 30);
    const bool release_ok = memory_release(mrun);
    done.store(true);
    watchdog.join();

    const char* why = !mem_ok ? "memory" : !r.ok ? r.error.c_str() : r.frames != kFrames ? "frames" : !audio_ok ? "audio"
                    : !ww_ok ? "write watch"
                    : !release_ok ? "memory release" : nullptr;
    if (g_failed.load()) {
        // the watchdog has given its verdict and closes the title
    } else if (why) {
        NXLOG_E(kTag, "M2A RESULT: FAIL %s", why);
    } else {
        NXLOG_I(kTag, "M2A RESULT: PASS frames=%llu fps=%.2f pad_reads=%u presses=%u audio_played=%llu underruns=%llu",
                static_cast<unsigned long long>(r.frames), r.pacing.fps, pad_reads, presses,
                static_cast<unsigned long long>(as.frames_played), static_cast<unsigned long long>(as.underruns));
    }
    nxrt::log_flush();
    return why || g_failed.load() ? 1 : 0;
}
