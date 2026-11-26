// M0 (docs/ps5/DESIGN.md): does RADV present on this console's firmware?
//
// Opens the VideoOut display through RADV's VK_KHR_display, presents SMOKE_FRAMES frames (a blue-to-teal sweep with one
// triangle drawn by a vertex and a fragment shader over it), logs frame pacing, checks a draw off-screen (what the GPU
// wrote, read back), and closes the title. The log goes to the kernel log only. The last line is "M0 RESULT: PASS ..."
// or "M0 RESULT: FAIL ...".
#include <stdio.h>
#include <string.h>

#include "title_common.h"
#include "vk_base.h"

#define SMOKE_FRAMES 600u   // 10 s at 60 Hz

void smoke_color(uint32_t n, uint32_t count, float rgb[3]);
uint32_t smoke_checksum(const uint8_t *data, uint32_t n);

// Filled in by build_titles.py: the checksum of SMOKE_CHECK_TEXT computed on the build machine.
#ifndef SMOKE_CHECK_EXPECTED
#define SMOKE_CHECK_EXPECTED 0u
#endif
#define SMOKE_CHECK_TEXT "recompia-ps5 M0"

int main(void) {
    title_init("recompia-ps5 M0");
    log_system();
    uint32_t sum = smoke_checksum((const uint8_t *)SMOKE_CHECK_TEXT, (uint32_t)strlen(SMOKE_CHECK_TEXT));
    say("zig-compiled unit: checksum %#x, expected %#x: %s", sum, SMOKE_CHECK_EXPECTED,
        sum == SMOKE_CHECK_EXPECTED ? "ok" : "MISMATCH");

    VkBase vk;
    uint64_t t0 = now_ns();
    if (!vkb_init(&vk, false)) {
        say("M0 RESULT: FAIL step=\"%s\" vk=%d", vk.failed_step ? vk.failed_step : "?", (int)vk.failed_result);
        vkb_destroy(&vk);
        return 1;
    }
    say("vk: ready in %.1f ms", (now_ns() - t0) / 1e6);
    bool tri = vkb_triangle_init(&vk);
    say("triangle pipeline: %s", tri ? "made" : "FAILED (frames are only cleared)");
    MemCensus c;
    mem_census(&c);
    mem_census_log("after vulkan init", &c);

    uint64_t first = 0, last = 0, worst = 0, prev = 0;
    uint32_t over_20ms = 0, failures = 0;
    for (uint32_t i = 0; i < SMOKE_FRAMES; i++) {
        float rgb[3];
        smoke_color(i, SMOKE_FRAMES, rgb);
        vk.tri_color[0] = 1.0f - rgb[0], vk.tri_color[1] = 0.75f, vk.tri_color[2] = 0.25f + rgb[0], vk.tri_color[3] = 1;
        if (!vkb_present_color(&vk, rgb[0], rgb[1], rgb[2])) {
            if (vk.failed_step) break;   // a fence that never signalled: stop, do not queue more
            if (++failures > 30) break;
            continue;
        }
        uint64_t t = now_ns();
        if (!first) first = t;
        if (prev) {
            uint64_t d = t - prev;
            if (d > worst) worst = d;
            if (d > 20000000ull) over_20ms++;
        }
        prev = last = t;
        if (i % 120 == 0) say("frame %u presented", i);
    }
    double seconds = last > first ? (last - first) / 1e9 : 0;
    double fps = seconds > 0 && vk.frames > 1 ? (vk.frames - 1) / seconds : 0;
    say("presented %u of %u frames in %.2f s: %.2f fps, worst interval %.1f ms, %u intervals over 20 ms, "
        "%u acquire and %u present failures", vk.frames, SMOKE_FRAMES, seconds, fps, worst / 1e6, over_20ms,
        vk.acquire_failures, vk.present_failures);
    VkbDrawCheck dc = {0};
    if (tri && !vk.failed_step) dc = vkb_triangle_check(&vk);
    say("draw check: %s; %u of %ux%u pixels hold the triangle's colour (its area allows %u-%u), centre %#010x %s, "
        "corner %#010x corners %s, GPU %.2f ms", dc.done == 1 ? (dc.ok ? "PASS" : "FAIL") : dc.done ? "GPU STUCK" : "not run",
        dc.covered, VKB_CHECK_SIZE, VKB_CHECK_SIZE, dc.expected_lo, dc.expected_hi, dc.center_px,
        dc.center_ok ? "ok" : "wrong", dc.corner_px, dc.corners_ok ? "ok" : "wrong", dc.gpu_ms);
    bool pass = !vk.failed_step && vk.frames >= SMOKE_FRAMES * 9 / 10 && sum == SMOKE_CHECK_EXPECTED && tri && dc.ok;
    mem_census(&c);
    mem_census_log("end", &c);
    if (pass)
        say("M0 RESULT: PASS frames=%u fps=%.2f worst_ms=%.1f display=%ux%u@%.3f draw=ok covered=%u", vk.frames, fps,
            worst / 1e6, vk.extent.width, vk.extent.height, vk.refresh_mhz / 1000.0, dc.covered);
    else
        say("M0 RESULT: FAIL frames=%u of %u step=\"%s\" vk=%d checksum=%s pipeline=%s draw=%s", vk.frames, SMOKE_FRAMES,
            vk.failed_step ? vk.failed_step : "none", (int)vk.failed_result,
            sum == SMOKE_CHECK_EXPECTED ? "ok" : "mismatch", tri ? "ok" : "failed",
            dc.done == 1 ? (dc.ok ? "ok" : "wrong") : dc.done ? "gpu-stuck" : "not-run");
    vkb_destroy(&vk);
    return pass ? 0 : 1;
}
