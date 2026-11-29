#pragma once

// D3D-free shape rules of the DSV Observer (DepthStencilCaptureObserver): which
// depth buffers it may adopt as the scene depth, and which of several it keeps
// (AdoptionPolicy: by shape; SceneDepthPicker: among targets of the same shape).
// Unit-tested in tests/Flat3DDepthShapeTests.cpp.
//
// The observer knows the presentation source extent (the engine's stereo target).
// A game that renders at display resolution has its scene depth at exactly that
// extent (or one view's half of it). A game that upscales (DLSS, TSR, FSR, XeSS, a
// screen percentage, dynamic resolution) renders its depth at a RENDER resolution:
// the same shape scaled down, padded by a few texels because UE quantizes scene
// texture extents (multiples of 4 or 8) after rounding each axis on its own.

#include <cstddef>
#include <cstdint>

namespace d3d12::depth_shape {

enum class Shape : uint8_t {
    NONE,
    FULL,        // exactly the presentation source extent
    EYE,         // exactly half its width at its full height (one view of a double-wide source)
    SCALED_FULL, // the full extent at a render resolution
    SCALED_EYE,  // one view's extent at a render resolution
};

constexpr bool is_exact(Shape s) {
    return s == Shape::FULL || s == Shape::EYE;
}

constexpr bool is_scaled(Shape s) {
    return s == Shape::SCALED_FULL || s == Shape::SCALED_EYE;
}

constexpr const char* name(Shape s) {
    switch (s) {
    case Shape::FULL: return "full-size exact";
    case Shape::EYE: return "per-eye exact";
    case Shape::SCALED_FULL: return "full-size, render resolution";
    case Shape::SCALED_EYE: return "per-eye, render resolution";
    default: return "no match";
    }
}

// Padding tolerance per axis, in texels (quantization plus per-axis rounding).
constexpr uint64_t kPadTexels = 12;
// Below this fraction of the reference extent a same-shaped depth is a downsampled
// buffer, not the scene's (DLSS / FSR / XeSS Ultra Performance render at 33%).
constexpr uint64_t kMinScalePercent = 20;

// Whether w x h is rw x rh scaled by one factor on both axes, at most 100% (plus
// padding) and at least kMinScalePercent.
constexpr bool is_scaled_of(uint64_t w, uint64_t h, uint64_t rw, uint64_t rh) {
    if (rw == 0 || rh == 0 || w == 0 || h == 0) {
        return false;
    }
    if (w > rw + kPadTexels || h > rh + kPadTexels) {
        return false;
    }
    if (w * 100 < rw * kMinScalePercent || h * 100 < rh * kMinScalePercent) {
        return false;
    }
    // Same aspect up to the padding: |w / rw - h / rh| <= pad / rw + pad / rh.
    const auto a = w * rh;
    const auto b = h * rw;
    const auto cross = a > b ? a - b : b - a;
    return cross <= kPadTexels * (rw + rh);
}

// w x h: a depth buffer. exp_w x exp_h: the presentation source. eye_w: one view's
// width when the source holds two views side by side, 0 when it is a single view
// (then no per-eye render-resolution shape exists).
constexpr Shape classify(uint64_t w, uint64_t h, uint64_t exp_w, uint64_t exp_h, uint64_t eye_w) {
    if (exp_w == 0 || exp_h == 0 || w == 0 || h == 0) {
        return Shape::NONE;
    }
    // The exact rules are the observer's original ones, unchanged.
    if (h == exp_h) {
        if (w == exp_w) {
            return Shape::FULL;
        }
        if (exp_w / 2 != 0 && w == exp_w / 2) {
            return Shape::EYE;
        }
    }
    if (is_scaled_of(w, h, exp_w, exp_h)) {
        return Shape::SCALED_FULL;
    }
    if (eye_w != 0 && is_scaled_of(w, h, eye_w, exp_h)) {
        return Shape::SCALED_EYE;
    }
    return Shape::NONE;
}

// Which depth windows may be captured, frame by frame (a frame = one consumer
// re-arm). Exact shapes always, as before render-resolution support. A render-
// resolution shape only:
//  - once no exact shape has taken a depth window for kExactGraceFrames frames,
//    so a title that has display-size depth keeps exactly the depth it had;
//  - and only the largest one: a frame's scene depth is its largest same-shaped
//    depth, downsampled copies (half-resolution translucency, scene captures) are
//    smaller. The largest of the recent frames is held across frames that saw no
//    window at all (present-only frames, loading screens) for kBestHoldFrames, and
//    replaced by the next frame that sees one (a smaller render resolution takes
//    one frame to be accepted).
struct AdoptionPolicy {
    static constexpr uint64_t kExactGraceFrames = 30;
    static constexpr uint64_t kBestHoldFrames = 120;

    uint64_t frame{0};
    bool exact_seen{false};
    uint64_t exact_frame{0};      // the frame of the last exact window
    uint64_t best_area{0};        // the largest render-resolution area of the previous frames
    uint64_t best_frame{0};
    uint64_t frame_best_area{0};  // the largest seen in this frame so far

    bool scaled_allowed() const {
        return exact_seen ? frame - exact_frame >= kExactGraceFrames : frame >= kExactGraceFrames;
    }

    // A depth window of a buffer of this shape and size: may it be captured?
    bool on_window(Shape s, uint64_t w, uint64_t h) {
        if (is_exact(s)) {
            exact_seen = true;
            exact_frame = frame;
            return true;
        }
        if (!is_scaled(s)) {
            return false;
        }
        const auto area = w * h;
        if (area > frame_best_area) {
            frame_best_area = area;
        }
        if (!scaled_allowed()) {
            return false;
        }
        return area >= best_area && area >= frame_best_area;
    }

    // Frame boundary (the consumer re-arm).
    void end_frame() {
        if (frame_best_area != 0) {
            best_area = frame_best_area;
            best_frame = frame;
        } else if (best_area != 0 && frame - best_frame >= kBestHoldFrames) {
            best_area = 0;
        }
        frame_best_area = 0;
        ++frame;
    }
};

// Which of several depth targets of the scene's shape IS the scene depth.
//
// The shape rules above cannot tell them apart: UE allocates CustomDepth (and a
// few other depth-stencil targets) at the scene extent and format, and takes them
// through the same write -> read windows. Following whichever had the last window
// made the snapshot alternate between the scene depth and a nearly empty buffer
// (Hogwarts Legacy: the waypoint's depth flickered between the scene's and none).
//
// Two signals, per resource identity (the pointer), between frame boundaries:
//   - a HINT: the game's upscaler takes this resource as its depth input (DLSS
//     EvaluateFeature). That is the scene depth by definition. While a hinted
//     resource also takes depth windows, only hinted resources are captured.
//   - window COUNTS: without a usable hint, the scene depth is written and read
//     several times per frame (pre-pass, base pass, ...), a side target once. A
//     resource is captured when its recent windows per frame are more than half
//     of the busiest one's, so two scene depths (two scene passes with their own
//     depth, an engine rotating two pooled targets) both stay in.
// A resource never seen before is accepted in its first frame (no history to
// judge it by: a reallocated scene depth must not cost a frame).
class SceneDepthPicker {
public:
    static constexpr size_t kSlots = 8;
    static constexpr uint64_t kHintFrames = 120;   // a hint counts this long without a refresh
    static constexpr uint32_t kPeakHoldFrames = 8; // a resource's busiest frame is remembered this long

    enum class Verdict : uint8_t {
        ACCEPT = 0,
        NOT_UPSCALER_INPUT, // another resource is the upscaler's depth input
        FEWER_WINDOWS,      // fewer depth windows per frame than the busiest resource
    };

    // The upscaler evaluated with `resource` as its depth input this frame.
    void hint(uintptr_t resource) {
        if (resource == 0) {
            return;
        }
        Slot& s = slot(resource);
        s.hinted = true;
        s.hint_frame = m_frame;
    }

    // A capture window of a shape-compatible depth resource: counts it, and says
    // whether it may be captured.
    Verdict on_window(uintptr_t resource) {
        Slot& s = slot(resource);
        ++s.cur;
        s.last_frame = m_frame;
        if (hint_fresh(s) || !s.seen_before) {
            return Verdict::ACCEPT;
        }
        if (hints_usable()) {
            return Verdict::NOT_UPSCALER_INPUT;
        }
        return (uint64_t)s.peak * 2 > m_peak_max ? Verdict::ACCEPT : Verdict::FEWER_WINDOWS;
    }

    // Frame boundary (the consumer re-arm). Frames without any window (present-
    // only frames, loading screens) leave the counts alone.
    void end_frame() {
        bool any = false;
        for (const Slot& s : m_slots) {
            any = any || (s.used && s.cur != 0);
        }
        if (any) {
            m_peak_max = 0;
            for (Slot& s : m_slots) {
                if (!s.used) {
                    continue;
                }
                if (s.cur >= s.peak) {
                    s.peak = s.cur;
                    s.peak_age = 0;
                } else if (++s.peak_age > kPeakHoldFrames) {
                    s.peak = s.cur;
                    s.peak_age = 0;
                }
                s.seen_before = s.seen_before || s.cur != 0;
                s.cur = 0;
                if (s.peak > m_peak_max) {
                    m_peak_max = s.peak;
                }
            }
        }
        ++m_frame;
    }

    void reset() { *this = SceneDepthPicker{}; }

    // The resource a NOT_UPSCALER_INPUT verdict was measured against (log), 0 if none.
    uintptr_t hinted_resource() const {
        for (const Slot& s : m_slots) {
            if (s.used && hint_fresh(s) && (s.peak != 0 || s.cur != 0)) {
                return s.key;
            }
        }
        return 0;
    }

private:
    struct Slot {
        bool used{false};
        bool hinted{false};
        bool seen_before{false}; // took a depth window in an earlier frame
        uintptr_t key{0};
        uint32_t cur{0};         // windows since the last frame boundary
        uint32_t peak{0};        // busiest recent frame
        uint32_t peak_age{0};
        uint64_t hint_frame{0};
        uint64_t last_frame{0};
    };

    bool hint_fresh(const Slot& s) const { return s.hinted && m_frame - s.hint_frame <= kHintFrames; }

    // A hinted resource that also takes depth windows: the hints name the scene
    // depth. (An upscaler fed a COPY of the depth hints a resource that never
    // takes a window; the counts decide then.)
    bool hints_usable() const { return hinted_resource() != 0; }

    Slot& slot(uintptr_t key) {
        Slot* free_slot = nullptr;
        Slot* evict = nullptr;
        for (Slot& s : m_slots) {
            if (s.used && s.key == key) {
                return s;
            }
            if (!s.used) {
                free_slot = free_slot != nullptr ? free_slot : &s;
            } else if (evict == nullptr || s.last_frame < evict->last_frame) {
                evict = &s; // least recently seen
            }
        }
        Slot& s = free_slot != nullptr ? *free_slot : *evict;
        s = Slot{};
        s.used = true;
        s.key = key;
        s.last_frame = m_frame;
        return s;
    }

    Slot m_slots[kSlots]{};
    uint64_t m_frame{0};
    uint32_t m_peak_max{0};
};

} // namespace d3d12::depth_shape
