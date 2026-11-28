// The DSV Observer's depth shape rules and adoption policy (DepthShape.hpp).
#include <cstdint>
#include <iostream>
#include <string>
#include "mods/vr/d3d12/DepthShape.hpp"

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
} // namespace

int test_flat3d_depth_shape() {
    int failures{};
    Checker c{failures};
    test_classify(c);
    test_policy(c);
    return failures;
}
