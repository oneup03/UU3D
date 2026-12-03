// The DSV Observer's depth shape rules, adoption policy and scene depth picker
// (DepthShape.hpp).
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include "mods/vr/d3d12/DepthShape.hpp"
#include "mods/vr/flat3d/Flat3DShaders.hpp"

namespace {
namespace ds = d3d12::depth_shape;
using ds::Shape;

struct Checker {
    int& failures;
    void expect(bool ok, const std::string& what) {
        if (!ok) {
            ++failures;
            std::cerr << "FAILED: depth shape: " << what << '\n';
        }
    }
};

// A double-wide 2x 1920x1080 stereo source (eye width 1920) unless stated.
Shape dw(uint64_t w, uint64_t h) {
    return ds::classify(w, h, 3840, 1080, 1920);
}

void test_classify(Checker& c) {
    // The original exact rules.
    c.expect(dw(3840, 1080) == Shape::FULL, "the source extent is full-size exact");
    c.expect(dw(1920, 1080) == Shape::EYE, "half its width is per-eye exact");

    // Render resolution, per eye (Native Stereo Fix: one view per scene pass).
    c.expect(dw(1284, 724) == Shape::SCALED_EYE, "Hogwarts DLSS Quality 1281x721 padded to 1284x724");
    c.expect(dw(960, 540) == Shape::SCALED_EYE, "DLSS Performance 50%");
    c.expect(dw(640, 360) == Shape::SCALED_EYE, "Ultra Performance 33%");
    c.expect(dw(1116, 628) == Shape::SCALED_EYE, "FSR Balanced 58% (1114x627 padded to 1116x628)");
    // Render resolution, both views (AFR / Synced / Native: one double-wide family).
    c.expect(dw(2564, 724) == Shape::SCALED_FULL, "double-wide DLSS Quality");
    c.expect(dw(1920, 540) == Shape::SCALED_FULL, "double-wide at 50% is the full shape, not one eye");
    // 100% with padding (a 1366 wide display quantizes its depth to 1368).
    c.expect(ds::classify(1368, 768, 2732, 768, 1366) == Shape::SCALED_EYE, "100% quantized above the eye width");

    // Not the scene depth.
    c.expect(dw(6144, 2048) == Shape::NONE, "a shadow atlas");
    c.expect(dw(2048, 2048) == Shape::NONE, "a square shadow map");
    c.expect(dw(1024, 1024) == Shape::NONE, "a small square shadow map");
    c.expect(dw(1158, 724) == Shape::NONE, "16:10 at a 16:9 height");
    c.expect(dw(1284, 760) == Shape::NONE, "aspect off by more than the padding");
    c.expect(dw(288, 162) == Shape::NONE, "15% is a downsampled buffer");
    c.expect(dw(2880, 1620) == Shape::NONE, "supersampled (above 100%)");
    c.expect(dw(0, 0) == Shape::NONE, "empty");
    c.expect(ds::classify(1284, 724, 0, 0, 0) == Shape::NONE, "no source extent yet");

    // A single-view source (eye width 0): no per-eye render-resolution shape,
    // the exact half-width rule is unchanged.
    c.expect(ds::classify(1284, 724, 1920, 1080, 0) == Shape::SCALED_FULL, "single view at render resolution");
    c.expect(ds::classify(960, 1080, 1920, 1080, 0) == Shape::EYE, "single view: half width stays exact");
    c.expect(ds::classify(642, 724, 1920, 1080, 0) == Shape::NONE, "single view: no scaled per-eye shape");

    c.expect(ds::is_exact(Shape::FULL) && ds::is_exact(Shape::EYE) && !ds::is_exact(Shape::SCALED_EYE),
             "is_exact");
    c.expect(ds::is_scaled(Shape::SCALED_FULL) && ds::is_scaled(Shape::SCALED_EYE) && !ds::is_scaled(Shape::FULL),
             "is_scaled");
}

constexpr uint64_t kGrace = ds::AdoptionPolicy::kExactGraceFrames;
constexpr uint64_t kHold = ds::AdoptionPolicy::kBestHoldFrames;

void test_policy(Checker& c) {
    // A display-resolution title: exact every frame, a smaller same-shaped buffer
    // too. Nothing but the exact depth is ever captured.
    {
        ds::AdoptionPolicy p{};
        bool scaled_taken = false;
        bool exact_refused = false;
        for (int f = 0; f < 300; ++f) {
            exact_refused |= !p.on_window(Shape::EYE, 1920, 1080);
            scaled_taken |= p.on_window(Shape::SCALED_EYE, 960, 540);
            p.end_frame();
        }
        c.expect(!exact_refused, "exact title: exact always captured");
        c.expect(!scaled_taken, "exact title: a scaled buffer never captured");
    }

    // An upscaling title: only render-resolution depth, the scene depth first and
    // a half-resolution copy after it.
    {
        ds::AdoptionPolicy p{};
        bool early = false;
        for (uint64_t f = 0; f < kGrace; ++f) {
            early |= p.on_window(Shape::SCALED_EYE, 1284, 724);
            p.end_frame();
        }
        c.expect(!early, "upscaling: nothing captured during the grace frames");
        c.expect(p.on_window(Shape::SCALED_EYE, 1284, 724), "upscaling: the scene depth after the grace frames");
        c.expect(!p.on_window(Shape::SCALED_EYE, 640, 360), "upscaling: a smaller copy later in the frame refused");
        c.expect(p.on_window(Shape::SCALED_EYE, 1284, 724), "upscaling: the scene depth again (a second pass)");
        p.end_frame();
        // A smaller one seen FIRST in a frame is refused too (the largest of the
        // previous frames is known).
        c.expect(!p.on_window(Shape::SCALED_EYE, 640, 360), "upscaling: a smaller one first in the frame refused");
        c.expect(p.on_window(Shape::SCALED_EYE, 1284, 724), "upscaling: then the scene depth");
        p.end_frame();
        c.expect(!p.on_window(Shape::NONE, 1284, 724), "no-match shape never captured");
    }

    // A lower render resolution (the user picks a faster DLSS mode): refused for
    // one frame, then followed.
    {
        ds::AdoptionPolicy p{};
        for (uint64_t f = 0; f < kGrace + 5; ++f) {
            p.on_window(Shape::SCALED_EYE, 1284, 724);
            p.end_frame();
        }
        c.expect(!p.on_window(Shape::SCALED_EYE, 960, 540), "resolution drop: first frame refused");
        p.end_frame();
        c.expect(p.on_window(Shape::SCALED_EYE, 960, 540), "resolution drop: followed the next frame");
        p.end_frame();
        c.expect(p.on_window(Shape::SCALED_EYE, 1284, 724), "resolution rise: followed at once");
    }

    // Frames without any window (present-only frames, loading screens) keep the
    // largest for kBestHoldFrames, then forget it.
    {
        ds::AdoptionPolicy p{};
        for (uint64_t f = 0; f < kGrace + 5; ++f) {
            p.on_window(Shape::SCALED_EYE, 1284, 724);
            p.end_frame();
        }
        for (uint64_t f = 0; f < 10; ++f) {
            p.end_frame();
        }
        c.expect(!p.on_window(Shape::SCALED_EYE, 640, 360), "empty frames: the largest is held");
        p.on_window(Shape::SCALED_EYE, 1284, 724);
        p.end_frame();
        for (uint64_t f = 0; f < kHold + 1; ++f) {
            p.end_frame();
        }
        c.expect(p.on_window(Shape::SCALED_EYE, 640, 360), "long empty stretch: the held size is forgotten");
    }

    // Display-size depth showing up in an upscaling title takes over, and blocks
    // render-resolution depth until it has been gone for kExactGraceFrames.
    {
        ds::AdoptionPolicy p{};
        for (uint64_t f = 0; f < kGrace + 5; ++f) {
            p.on_window(Shape::SCALED_EYE, 1284, 724);
            p.end_frame();
        }
        c.expect(p.on_window(Shape::EYE, 1920, 1080), "exact later: captured");
        c.expect(!p.on_window(Shape::SCALED_EYE, 1284, 724), "exact later: scaled refused in the same frame");
        p.end_frame();
        bool blocked = true;
        for (uint64_t f = 1; f < kGrace; ++f) {
            blocked &= !p.on_window(Shape::SCALED_EYE, 1284, 724);
            p.end_frame();
        }
        c.expect(blocked, "exact later: scaled refused during the grace frames");
        c.expect(p.on_window(Shape::SCALED_EYE, 1284, 724), "exact gone: scaled again after the grace frames");
    }
}

// Which of several same-shaped depth targets is the scene depth.
void test_picker(Checker& c) {
    using Picker = ds::SceneDepthPicker;
    using V = Picker::Verdict;
    const uintptr_t S = 0x1000, S2 = 0x2000, D = 0x3000, COPY = 0x4000, A = 0x5000, B = 0x6000;

    // Hogwarts Legacy: the scene depth (two windows per scene pass) and CustomDepth
    // (one), the same 1284x724 shape; DLSS takes the scene depth as its input, the
    // hint arriving AFTER the frame's depth windows.
    {
        Picker p{};
        // First frame: nothing is known yet, both are captured.
        c.expect(p.on_window(S) == V::ACCEPT && p.on_window(D) == V::ACCEPT && p.on_window(S) == V::ACCEPT,
                 "upscaler hint: the first frame accepts every resource (no history)");
        p.hint(S);
        p.end_frame();
        bool scene_ok = true, side_refused = true;
        for (int f = 0; f < 300; ++f) {
            scene_ok &= p.on_window(S) == V::ACCEPT;
            side_refused &= p.on_window(D) == V::NOT_UPSCALER_INPUT;
            scene_ok &= p.on_window(S) == V::ACCEPT;
            p.hint(S);
            p.end_frame();
        }
        c.expect(scene_ok, "upscaler hint: the scene depth is always captured");
        c.expect(side_refused, "upscaler hint: the side target is never captured after the first frame");
        c.expect(p.hinted_resource() == S, "upscaler hint: the hinted resource is reported");

        // The scene depth is reallocated: the new one is captured at once (new),
        // then by its own hint; the side target stays out.
        c.expect(p.on_window(S2) == V::ACCEPT, "reallocated scene depth: captured in its first frame");
        c.expect(p.on_window(D) == V::NOT_UPSCALER_INPUT, "reallocated scene depth: the side target stays out");
        p.hint(S2);
        p.end_frame();
        c.expect(p.on_window(S2) == V::ACCEPT, "reallocated scene depth: captured by its hint");
        p.hint(S2);
        p.end_frame();

        // The upscaler is switched off: the hints run out, the window counts decide.
        bool ok = true;
        for (uint64_t f = 0; f < Picker::kHintFrames + 2; ++f) {
            p.on_window(S2);
            p.on_window(D);
            p.on_window(S2);
            p.end_frame();
        }
        ok &= p.on_window(S2) == V::ACCEPT;
        c.expect(ok, "hints expired: the busier resource is captured");
        c.expect(p.on_window(D) == V::FEWER_WINDOWS, "hints expired: the side target is refused by its window count");
    }

    // No upscaler: window counts. Two windows per frame against one.
    {
        Picker p{};
        p.on_window(S);
        p.on_window(D);
        p.on_window(S);
        p.end_frame();
        c.expect(p.on_window(S) == V::ACCEPT, "counts: the scene depth (2 windows a frame)");
        c.expect(p.on_window(D) == V::FEWER_WINDOWS, "counts: the side target (1 window a frame)");
        p.on_window(S);
        p.end_frame();
        // A present-only frame (no windows) changes nothing.
        p.end_frame();
        c.expect(p.on_window(D) == V::FEWER_WINDOWS && p.on_window(S) == V::ACCEPT,
                 "counts: a frame without windows keeps the verdicts");
    }

    // Two scene depths (two scene passes with their own depth): both stay in,
    // also when one pass has a window more than the other.
    {
        Picker p{};
        for (int f = 0; f < 4; ++f) {
            p.on_window(S);
            p.on_window(S);
            p.on_window(S);
            p.on_window(S2);
            p.on_window(S2);
            p.end_frame();
        }
        c.expect(p.on_window(S) == V::ACCEPT && p.on_window(S2) == V::ACCEPT,
                 "two scene depths (3 and 2 windows): both captured");
    }

    // An engine rotating two pooled depth targets frame by frame: both stay in.
    {
        Picker p{};
        bool ok = true;
        for (int f = 0; f < 40; ++f) {
            const uintptr_t r = (f & 1) != 0 ? B : A;
            ok &= p.on_window(r) == V::ACCEPT;
            ok &= p.on_window(r) == V::ACCEPT;
            p.end_frame();
        }
        c.expect(ok, "rotating pooled depth targets: every frame captured");
    }

    // An upscaler fed a COPY of the depth: the hinted resource never takes a
    // depth window, so the hints are not used and the counts decide.
    {
        Picker p{};
        for (int f = 0; f < 4; ++f) {
            p.on_window(S);
            p.on_window(D);
            p.on_window(S);
            p.hint(COPY);
            p.end_frame();
        }
        c.expect(p.on_window(S) == V::ACCEPT, "hint on a copy: the scene depth by its window count");
        c.expect(p.on_window(D) == V::FEWER_WINDOWS, "hint on a copy: the side target by its window count");
        c.expect(p.hinted_resource() == 0, "hint on a copy: no usable hint");
    }

    // A single depth target is never refused, whatever its count.
    {
        Picker p{};
        bool ok = true;
        for (int f = 0; f < 20; ++f) {
            ok &= p.on_window(S) == V::ACCEPT;
            p.end_frame();
        }
        c.expect(ok, "a single depth target is always captured");
    }
}

// The HUD tile depth's eye anchor (Flat3DShaders.hpp): which presents resolve
// from the depth buffer and which carry the last resolve.
void test_hud_anchor(Checker& c) {
    using vrmod::flat3d::HudDepthEyeAnchor;
    const float L = 1.0f, R = -1.0f;

    { // A buffer that is always one eye (Native Stereo Fix): every present resolves.
        HudDepthEyeAnchor a{};
        bool ok = true;
        for (uint32_t s = 1; s <= 20; ++s) {
            ok = ok && a.resolve_now(R, s);
        }
        c.expect(ok, "a single-eye depth buffer resolves every present");
    }
    { // Alternating eyes: the first eye resolves, the other always carries.
        HudDepthEyeAnchor a{};
        bool ok = true;
        for (uint32_t s = 1; s <= 40; ++s) {
            const bool left = (s % 2) == 1;
            ok = ok && a.resolve_now(left ? L : R, s) == left;
        }
        c.expect(ok, "alternating eyes resolve on the anchor eye only");
    }
    { // The cadence stops alternating on the other eye: it takes over.
        HudDepthEyeAnchor a{};
        uint32_t s = 1;
        c.expect(a.resolve_now(L, s++), "first present resolves");
        c.expect(!a.resolve_now(R, s++), "other eye carries (1)");
        c.expect(!a.resolve_now(R, s++), "other eye carries (2)");
        c.expect(!a.resolve_now(R, s++), "other eye carries (3)");
        c.expect(a.resolve_now(R, s++), "a fourth present on the other eye makes it the anchor");
        c.expect(a.resolve_now(R, s++), "and it keeps resolving");
        c.expect(!a.resolve_now(L, s++), "the old anchor eye now carries");
    }
    { // A repeated eye inside an alternating run does not move the anchor.
        HudDepthEyeAnchor a{};
        uint32_t s = 1;
        a.resolve_now(L, s++);
        a.resolve_now(R, s++);
        c.expect(!a.resolve_now(R, s++), "one repeated off-eye present still carries");
        c.expect(a.resolve_now(L, s++), "the anchor eye resolves again");
        c.expect(!a.resolve_now(R, s++), "and the other eye still carries");
    }
    { // A gap (the pre-pass did not run on the previous present): nothing to carry.
        HudDepthEyeAnchor a{};
        a.resolve_now(L, 1);
        c.expect(a.resolve_now(R, 3), "a skipped present forces a resolve");
        c.expect(!a.resolve_now(L, 4), "and the eye that resolved is the anchor now");
    }
    { // reset(): released targets hold nothing to carry.
        HudDepthEyeAnchor a{};
        a.resolve_now(L, 1);
        a.reset();
        c.expect(a.resolve_now(R, 2), "after a reset the next present resolves");
    }

    // Synchronized Sequential + Skip Draw: the pair's second present has the UI
    // one world tick ahead of the depth buffer (exact = false there).
    { // Hogwarts eye order (L R, R L, ...): only the anchor eye's pair-first present resolves.
        HudDepthEyeAnchor a{};
        const float eyes[4] = {L, R, R, L};
        bool ok = true;
        for (uint32_t s = 0; s < 40; ++s) {
            const bool first = (s % 2) == 0;
            ok = ok && a.resolve_now(eyes[s % 4], s + 1, first) == (s % 4 == 0);
        }
        c.expect(ok, "swapping eye order resolves on the anchor eye's pair-first present only");

        const auto st = a.take_stats();
        c.expect(st.resolves == 10 && st.carries == 30 && st.inexact == 20, "the counters follow the cadence");
        c.expect(st.inexact_resolves == 0 && st.eye_changes == 0, "no resolve that could flip the depth");
        c.expect(a.take_stats().resolves == 0, "taking the counters clears them");
    }
    { // The same cadence joined on a pair's second present: the anchor moves to an exact one.
        HudDepthEyeAnchor a{};
        const float eyes[4] = {L, R, R, L};
        uint32_t resolves_inexact = 0, resolves_right = 0, resolves = 0;
        for (uint32_t s = 1; s < 41; ++s) { // s = 1: R, the pair's second present
            const bool first = (s % 2) == 0;
            if (a.resolve_now(eyes[s % 4], s, first) && s > 1) {
                ++resolves;
                resolves_inexact += first ? 0 : 1;
                resolves_right += eyes[s % 4] == R ? 1 : 0;
            }
        }
        c.expect(resolves == 10, "one resolve per four presents after joining mid-pair");
        c.expect(resolves_inexact == 0, "no resolve on a present whose UI is ahead of the depth");
        c.expect(resolves_right == resolves, "and every resolve is the same eye");
    }
    { // Fixed eye order (L R, L R, ...): every pair's first present resolves.
        HudDepthEyeAnchor a{};
        bool ok = true;
        for (uint32_t s = 0; s < 40; ++s) {
            const bool first = (s % 2) == 0;
            ok = ok && a.resolve_now(first ? L : R, s + 1, first) == first;
        }
        c.expect(ok, "fixed eye order resolves on every pair-first present");
    }
    { // Fixed eye order joined on the second present: the first exact present takes over.
        HudDepthEyeAnchor a{};
        c.expect(a.resolve_now(R, 1, false), "the first present resolves even when inexact");
        c.expect(a.resolve_now(L, 2, true), "the next exact present becomes the anchor");
        c.expect(!a.resolve_now(R, 3, false), "the inexact eye carries from then on");
        c.expect(a.resolve_now(L, 4, true), "and the exact eye resolves");
    }
    { // Nothing is ever exact (a cadence we mislabel): the depth still refreshes.
        HudDepthEyeAnchor a{};
        uint32_t resolves = 0;
        for (uint32_t s = 1; s <= 40; ++s) {
            resolves += a.resolve_now((s % 2) == 1 ? L : R, s, false) ? 1 : 0;
        }
        c.expect(resolves == 10, "an all-inexact cadence resolves every fourth present");
    }
}

// Output layout geometry (Flat3DShaders.hpp): which outputs are packed-native,
// what the engine is shown of them, and where the eye sits in the UI target.
void test_native_pack(Checker& c) {
    using namespace vrmod::flat3d;
    using M = Flat3DOutputMode;
    const auto near_eq = [](float a, float b) { return (a > b ? a - b : b - a) < 1e-4f; };
    // What the client-rect spoof hands the engine for a real rect of w x h.
    const auto seen = [](const NativePack& p, long w, long h, long& sw, long& sh) {
        sw = std::lround((float)w * p.w_frac);
        sh = std::lround((float)h * p.h_frac);
    };
    long sw = 0, sh = 0;

    { // Full SbS panel: half the width.
        const auto p = native_pack_for(M::SBS, 3840, 1080);
        seen(p, 3840, 1080, sw, sh);
        c.expect(p.engaged && sw == 1920 && sh == 1080, "full SbS shows the engine 1920x1080");
        c.expect(native_pack_for(M::DUAL_DISPLAY, 3840, 1080).engaged, "a two-monitor span is packed-native");
    }
    { // Half SbS / half TaB / frame-sequential modes on a 16:9 display: never.
        c.expect(!native_pack_for(M::SBS, 3840, 2160).engaged, "half SbS is not packed-native");
        c.expect(!native_pack_for(M::SBS, 3440, 1440).engaged, "21:9 SbS is not packed-native");
        c.expect(!native_pack_for(M::TAB, 1920, 1080).engaged, "half TaB is not packed-native");
        c.expect(!native_pack_for(M::ROW_INTERLACED, 3840, 1080).engaged, "interlaced never is");
        c.expect(!native_pack_for(M::LEIA_SR, 3840, 1080).engaged, "LeiaSR never is");
        c.expect(!native_pack_for(M::SBS, 0, 0).engaged, "no output size yet");
    }
    { // Frame Packed at its timing: one eye's rows, the gap excluded.
        const auto p = native_pack_for(M::FRAMEPACKED_1080P60, 1920, 2205);
        seen(p, 1920, 2205, sw, sh);
        c.expect(p.engaged && sw == 1920 && sh == 1080, "frame packed 1080p shows the engine 1920x1080");
        const auto p24 = native_pack_for(M::FRAMEPACKED_1080P24, 1920, 2205);
        c.expect(p24.engaged && near_eq(p24.h_frac, p.h_frac), "1080p24 is the same slice");
        const auto p720 = native_pack_for(M::FRAMEPACKED_720P60, 1280, 1470);
        seen(p720, 1280, 1470, sw, sh);
        c.expect(p720.engaged && sw == 1280 && sh == 720, "frame packed 720p shows the engine 1280x720");
        // A DPI-virtualized client rect (150%) of the same window.
        seen(p, 1280, 1470, sw, sh);
        c.expect(sw == 1280 && sh == 720, "the slice is a fraction, so it holds on a virtualized rect");
    }
    { // The timing not applied (still 16:9), or reached through a GPU-scaled
      // 16:9 desktop mode: the engine already has a 16:9 window.
        c.expect(!native_pack_for(M::FRAMEPACKED_1080P60, 1920, 1080).engaged, "frame packed on a 16:9 mode");
        c.expect(!native_pack_for(M::FRAMEPACKED_1080P60, 3840, 2205).engaged, "frame packed on a scaled 3840x2205");
    }
    { // A full top-and-bottom surface: half the height.
        const auto p = native_pack_for(M::TAB, 1920, 2160);
        seen(p, 1920, 2160, sw, sh);
        c.expect(p.engaged && sw == 1920 && sh == 1080, "full TaB shows the engine 1920x1080");
    }
    { // The slice of the output an eye is shown in.
        float w = 0.0f, h = 0.0f;
        output_eye_slice(M::SBS, 3840.0f, 1080.0f, w, h);
        c.expect(near_eq(w, 1920.0f) && near_eq(h, 1080.0f), "SbS slice");
        output_eye_slice(M::FRAMEPACKED_1080P60, 1920.0f, 2205.0f, w, h);
        c.expect(near_eq(w, 1920.0f) && near_eq(h, 1080.0f), "frame packed 1080p slice excludes the 45-row gap");
        output_eye_slice(M::FRAMEPACKED_720P60, 1280.0f, 1470.0f, w, h);
        c.expect(near_eq(h, 720.0f), "frame packed 720p slice excludes the 30-row gap");
        output_eye_slice(M::TAB, 1920.0f, 1080.0f, w, h);
        c.expect(near_eq(h, 540.0f), "TaB slice");
        output_eye_slice(M::ANAGLYPH_RC_DUBOIS, 1920.0f, 1080.0f, w, h);
        c.expect(near_eq(w, 1920.0f) && near_eq(h, 1080.0f), "full-frame modes use the whole output");
        c.expect(near_eq(tab_eye_fraction(M::TAB), 0.5f), "TaB eye fraction");
        c.expect(std::lround(2205.0f * tab_eye_fraction(M::FRAMEPACKED_1080P24)) == 1080, "frame packed eye rows");
    }
    { // Where the eye sits in the UI target: eye = (ui - org) / crop.
        c.expect(near_eq(ui_region_origin(false, 1.0f), 0.0f), "no crop starts at the origin");
        c.expect(near_eq(ui_region_origin(false, 0.5f), 0.25f), "the central crop is centred");
        c.expect(near_eq(ui_region_origin(true, 0.5f), 0.0f), "the packed-native crop is anchored top-left");
        // The screen centre in UI uv, and a round trip of an off-centre point.
        const float crop = 1080.0f / 2205.0f;
        const float org = ui_region_origin(true, crop);
        c.expect(near_eq(org + 0.5f * crop, crop * 0.5f), "screen centre under the top-left crop");
        const float ui = org + 0.8f * crop;
        c.expect(near_eq((ui - org) / crop, 0.8f), "screen -> UI -> screen round trip");
    }
}
} // namespace

int test_flat3d_depth_shape() {
    int failures{};
    Checker c{failures};
    test_classify(c);
    test_policy(c);
    test_picker(c);
    test_hud_anchor(c);
    test_native_pack(c);
    return failures;
}
