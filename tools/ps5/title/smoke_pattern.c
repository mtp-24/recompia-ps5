// The smoke title's frame colours. This file is compiled with `zig cc -target x86_64-freebsd`, the compiler the
// player-side builder uses for the lifted game code (Pit Stop tools/ps5/prepare_ps5.py), so the M0 title also proves
// that such objects link and run beside the PS5-target objects. Freestanding: no libc, no TLS, no globals.
#include <stdint.h>

// Frame n of count: a slow blue-to-teal sweep, so a frozen picture is visible on screen.
void smoke_color(uint32_t n, uint32_t count, float rgb[3]) {
    float t = count > 1 ? (float)n / (float)(count - 1) : 0.0f;
    rgb[0] = 0.05f;
    rgb[1] = 0.10f + 0.55f * t;
    rgb[2] = 0.60f + 0.30f * (1.0f - t);
}

// An FNV-1a checksum the title logs, checked against the value computed on the build machine (build_titles.py), so a
// miscompiled or mislinked zig object shows up in the log as a mismatch rather than going unnoticed.
uint32_t smoke_checksum(const uint8_t *data, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ data[i]) * 16777619u;
    return h;
}
