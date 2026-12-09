#pragma once

// Even Frame Pacing for the Native cadence of per-eye frame generation
// (Flat3D_FrameGenEvenPacing). D3D-free and clock-free (every time is passed
// in, in seconds) so tests/Flat3DFramePacerTests.cpp can replay it.
//
// The Native cadence presents once per engine tick from the Present hook:
//   heavy tick (draws the scene)  -> GENERATED     (the in-between pair)
//   light tick (skips the draw)   -> PRESENT_ONLY  (the real new pair)
// The two ticks do not take the same time (Jedi Survivor: generated -> real
// about 12 ms, real -> generated about 20 ms), so the shown frames alternate
// short / long. On a G-Sync / VRR display that makes the panel brightness
// pulse, on a fixed refresh display it is judder. The pacer holds the real
// pair's present so it lands half a pair period after the generated one.
//
// Per present: hold_for() before the present (how long to wait, 0 = none),
// then on_present() with the time the present actually happens (after the
// hold). The intervals are measured whenever frame generation generates on
// the Native cadence, with the option on or off, so the log shows the
// imbalance either way.
//
// Estimator:
//   P             EMA (kAlpha) of the time between consecutive GENERATED
//                 presents with exactly one PRESENT_ONLY present between them;
//                 a sample outside [kBandLow * P, kBandHigh * P] is ignored (and
//                 ends the run of stable pairs); kOutlierRelearn of them in a
//                 row are a new frame rate and P starts over from the last.
//   stable pairs  consecutive accepted samples; a hold needs kStablePairs.
//   reset         a gap longer than kGapS between presents, a present while
//                 generation is not active, a REAL present (a fresh frame shown
//                 real: the cadence broke), two GENERATED presents in a row, or
//                 a PRESENT_ONLY present that does not follow a GENERATED one.
//   hold          t_generated + P / 2 - now, for a PRESENT_ONLY present right
//                 after a GENERATED one; 0 below kMinHoldS, capped at
//                 min(kMaxHoldS, kMaxHoldFrac * P).
// Feedback: when the GPU is the limit, a hold lengthens the pair period and P
// follows it. That is not fought; the caps bound it (the hold never exceeds
// 0.4 P nor 10 ms, so P cannot run away).

#include <algorithm>
#include <cstdint>

namespace vrmod::flat3d::framegen {

// Which pair a present shows. REAL: the real pair (frame generation off, or a
// fresh frame that did not generate); GENERATED: the interpolated pair;
// PRESENT_ONLY: Native Stereo's skipped tick / draw, showing the real pair.
enum class PresentKind : uint8_t { REAL = 0, GENERATED, PRESENT_ONLY };

class FramePacer {
public:
    static constexpr double kAlpha = 0.1;        // EMA weight of P and of the two intervals
    static constexpr uint32_t kStablePairs = 8;  // accepted P samples in a row before any hold
    static constexpr double kGapS = 0.250;       // a longer gap between presents resets
    static constexpr double kBandLow = 0.5;      // P samples outside [0.5 P, 2 P] are ignored
    static constexpr double kBandHigh = 2.0;
    static constexpr uint32_t kOutlierRelearn = 3; // out-of-band samples in a row: P starts over from the last
    static constexpr double kMinHoldS = 0.0003;  // shorter holds are not worth a wait
    static constexpr double kMaxHoldS = 0.010;   // absolute cap
    static constexpr double kMaxHoldFrac = 0.4;  // cap as a fraction of P

    // Hold totals since the last consume_window() (the 5 s log line).
    struct Window {
        double hold_sum_s{0.0};  // holds applied
        uint32_t eligible{0};    // PRESENT_ONLY presents right after a GENERATED one
        uint32_t held{0};        // of those, presents that were held
        double avg_hold_s() const { return eligible != 0 ? hold_sum_s / (double)eligible : 0.0; }
    };

    // How long to hold this present (seconds, 0 = present now). Pure: does not
    // change the state. generating: frame generation is in its generating
    // state on the Native cadence for this present. enabled: the option.
    double hold_for(double now, PresentKind kind, bool generating, bool enabled) const {
        if (!enabled || !generating || kind != PresentKind::PRESENT_ONLY) {
            return 0.0;
        }
        if (m_last != Last::GENERATED || !m_have_last || now - m_t_last > kGapS || now < m_t_last) {
            return 0.0;
        }
        if (m_stable < kStablePairs || !(m_period > 0.0)) {
            return 0.0;
        }
        const double wait = m_t_gen + m_period * 0.5 - now;
        if (!(wait >= kMinHoldS)) {
            return 0.0;
        }
        const double cap = (std::min)(kMaxHoldS, kMaxHoldFrac * m_period);
        return (std::min)(wait, cap);
    }

    // The present happened at `now` (after the hold, if any). held: the hold
    // applied before it (seconds, for the window totals).
    void on_present(double now, PresentKind kind, bool generating, double held = 0.0) {
        if (!generating) {
            reset();
            return;
        }
        if (m_have_last && (now - m_t_last > kGapS || now < m_t_last)) {
            reset();
        }

        switch (kind) {
        case PresentKind::REAL:
            // A fresh frame shown real: the cadence broke.
            reset();
            return;

        case PresentKind::GENERATED:
            if (m_last == Last::GENERATED) {
                // Two generated presents in a row (no present-only between).
                reset();
            }
            if (m_last == Last::PRESENT_ONLY) {
                ema(m_real_to_gen, now - m_t_po);
                if (m_have_gen) {
                    sample_period(now - m_t_gen);
                }
            }
            m_t_gen = now;
            m_have_gen = true;
            m_last = Last::GENERATED;
            break;

        case PresentKind::PRESENT_ONLY:
            if (m_last != Last::GENERATED) {
                // Present-only without the generated present before it.
                reset();
                break;
            }
            ema(m_gen_to_real, now - m_t_gen);
            m_t_po = now;
            m_last = Last::PRESENT_ONLY;
            ++m_window.eligible;
            if (held > 0.0) {
                m_window.hold_sum_s += held;
                ++m_window.held;
            }
            break;
        }

        m_t_last = now;
        m_have_last = true;
    }

    void reset() {
        m_have_last = false;
        m_have_gen = false;
        m_last = Last::NONE;
        m_period = 0.0;
        m_stable = 0;
        m_outliers = 0;
        m_gen_to_real = 0.0;
        m_real_to_gen = 0.0;
    }

    Window consume_window() {
        const Window w = m_window;
        m_window = {};
        return w;
    }

    // Smoothed values (seconds, 0 = not measured since the last reset).
    double period() const { return m_period; }
    double gen_to_real() const { return m_gen_to_real; }
    double real_to_gen() const { return m_real_to_gen; }
    uint32_t stable_pairs() const { return m_stable; }
    // Enough stable pairs for a hold.
    bool ready() const { return m_stable >= kStablePairs && m_period > 0.0; }

private:
    enum class Last : uint8_t { NONE = 0, GENERATED, PRESENT_ONLY };

    static void ema(double& v, double sample) {
        if (!(sample > 0.0)) {
            return;
        }
        v = v > 0.0 ? v + kAlpha * (sample - v) : sample;
    }

    void sample_period(double sample) {
        if (!(sample > 0.0)) {
            m_stable = 0;
            return;
        }
        if (!(m_period > 0.0)) {
            m_period = sample;
            m_stable = 1;
            m_outliers = 0;
            return;
        }
        if (sample < kBandLow * m_period || sample > kBandHigh * m_period) {
            // Ignored, and not a good pair. A run of them is a new frame rate
            // (otherwise P could never follow a halving): start over from it.
            m_stable = 0;
            if (++m_outliers >= kOutlierRelearn) {
                m_period = sample;
                m_stable = 1;
                m_outliers = 0;
            }
            return;
        }
        m_outliers = 0;
        m_period += kAlpha * (sample - m_period);
        if (m_stable < 0xffffffffu) {
            ++m_stable;
        }
    }

    bool m_have_last{false};
    bool m_have_gen{false};
    Last m_last{Last::NONE};
    double m_t_last{0.0}; // the last present fed
    double m_t_gen{0.0};  // the last GENERATED present
    double m_t_po{0.0};   // the last PRESENT_ONLY present
    double m_period{0.0};
    uint32_t m_stable{0};
    uint32_t m_outliers{0}; // P samples out of band in a row
    double m_gen_to_real{0.0};
    double m_real_to_gen{0.0};
    Window m_window{};
};

} // namespace vrmod::flat3d::framegen
