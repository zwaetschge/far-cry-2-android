#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

struct AndroidRenderMode { uint32_t width, height; };

/* Stable, deduplicated, area-sorted list of display modes for Android.
 * Far Cry 2's Dunia engine requires Width >= 800 and Height >= 600 (smaller
 * modes like 960x540 fail display validation with "No suitable display
 * configuration found!" on a fresh profile). Never includes sub-800x600 modes
 * and never changes mid-session between startup enumeration and Reset (#2/#5). */
inline std::vector<AndroidRenderMode> androidDisplayModes(
    uint32_t screenW, uint32_t screenH, uint32_t preferredW = 0, uint32_t preferredH = 0)
{
    if (screenW < 800u || screenH < 600u) { screenW = 1280u; screenH = 720u; }
    std::vector<AndroidRenderMode> modes;
    auto add = [&](uint32_t w, uint32_t h) {
        w &= ~1u; h &= ~1u;
        if (w < 800u || h < 600u) return;
        for (const auto& m : modes)
            if (m.width == w && m.height == h) return;
        modes.push_back({w, h});
    };
    /* Standard PC & 16:9 tiers (800x600 is Dunia's fallback minimum; 1066x600 = 16:9 Mali/fast) */
    add(800u, 600u);
    add(1066u, 600u);
    add(1024u, 768u);
    add(1280u, 720u);
    add(1600u, 900u);
    add(1920u, 1080u);
    /* Device-aspect scaled tiers (50%, 75%, 100% native) for 20:9 / 16:10 displays */
    auto addScaled = [&](uint32_t pct) {
        uint32_t w = ((screenW * pct / 100u) + 8u) & ~15u;
        uint32_t h = ((screenH * pct / 100u) + 8u) & ~15u;
        if (w >= 800u && h >= 600u) add(w, h);
    };
    addScaled(50u);
    addScaled(75u);
    add(screenW, screenH);
    if (preferredW >= 800u && preferredH >= 600u) add(preferredW, preferredH);

    std::sort(modes.begin(), modes.end(), [](const AndroidRenderMode& a, const AndroidRenderMode& b) {
        uint64_t pa = uint64_t(a.width) * a.height, pb = uint64_t(b.width) * b.height;
        return pa != pb ? pa < pb : a.width < b.width;
    });
    return modes;
}
