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
// pulse, on a fixed refresh display it is judder. The pacer moves the real
// pair's Present so it lands half a pair period after the generated one.
//
// Two ways to move it:
//   deferred (default)  defer_for(): the present hook returns to the engine at
//                       once and the same Present call is made later from a
//                       worker thread (DeferredPresent). Nothing is blocked, so
//                       the frame rate is kept. Its target is clamped to
//                       a guard (kDeferGuardFrac * P, at least kDeferGuardMinS)
//                       before the next generated present is predicted
//                       (t_generated + P): the deferred Present must be CALLED
//                       before the engine submits its next heavy frame, or it
//                       queues behind that frame's GPU work and is shown a
//                       whole frame late. Every deferral that was still late
//                       (the engine's next Present flushed it) widens the
//                       guard by kDeferBackoffStepS, on-time ones give it back
//                       slowly; a late one does not reset the cadence.
//   inline wait         hold_for(): the present thread (the engine's RHI
//                       thread) waits before the Present. It delays the
//                       engine's next frame, so it costs frame rate (25% in
//                       Jedi Survivor). NOT used by UU3D any more (where the
//                       hook cannot defer, presents are not paced); kept as
//                       the tested reference of the target.
// The kMaxHoldS / kMaxHoldFrac caps apply to the wait only; a deferral has the
// guard and the kMaxDeferS sanity cap.
//
// Per present: defer_for() or hold_for() before the present (0 = none), then
// on_present() with the time the present happens (after the hold, or the
// deferral's target). The intervals are measured whenever frame generation
// generates on the Native cadence, with the option on or off, so the log shows
// the imbalance either way. A few presents later, on_gpu_done() with the time
// the GPU finished that present's command list (a timestamp read back by the
// compositor; the list is submitted before the hold), matched by the present's
// sequence number (last_seq()). A deferred present gets on_deferred_shown()
// instead (its command list finishes long before its Present is called): when
// the queue had finished everything submitted before the deferred Present call
// (a fence signalled right before it). Both feed the same "shown" intervals, in
// sequence order.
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
//                 GPU samples of presents from before a reset are ignored.
//   GPU lag       per kind, EMA of max(0, GPU done - Present called): the
//                 generated pair follows the scene's heavy command lists, so
//                 the GPU finishes it (and the display flips it) several ms
//                 after its Present call, while the real pair has almost no GPU
//                 work and flips at once. A held present's command list was
//                 submitted before the hold, so the GPU is usually done before
//                 its Present call: lag 0. A difference beyond kLagMaxS either
//                 way is rejected.
//   shown         Present call + lag: when a present can reach the display.
//                 The "gpu" intervals are measured between these.
//   hold          t_generated + P / 2 + comp - now, for a PRESENT_ONLY present
//                 right after a GENERATED one, with comp = lag_generated -
//                 lag_real once both have kLagSamples samples (else 0), clamped
//                 to +/- P / 2: the real pair then FLIPS half a pair period after
//                 the generated one, not just gets presented then. 0 below
//                 kMinHoldS, capped at min(kMaxHoldS, kMaxHoldFrac * P).
//   defer         the same target, clamped to t_generated + (1 - kDeferGuardFrac)
//                 * P, minus now; 0 below kMinHoldS, at most kMaxDeferS. A
//                 deferred real present's lag is its fence time minus its
//                 Present call: the heavy frame's GPU work submitted before
//                 the call is ahead of it, which the compensation then answers
//                 by calling it earlier.
// Feedback: when the GPU is the limit, a hold lengthens the pair period and P
// follows it. That is not fought; the caps bound it (the hold never exceeds
// 0.6 P nor 25 ms, so P cannot run away). The real present's lag shrinks when
// a hold lets the GPU finish the generated pair first (the real pair's small
// command list then runs at once), so the compensation converges on the
// remaining difference rather than oscillating. A deferral does not lengthen
// the pair period (the engine is not blocked).

#include <algorithm>
#include <cstdint>

namespace vrmod::flat3d::framegen {

// Which pair a present shows. REAL: the real pair (frame generation off, or a
// fresh frame that did not generate); GENERATED: the interpolated pair;
// PRESENT_ONLY: Native Stereo's skipped tick / draw, showing the real pair.
enum class PresentKind : uint8_t { REAL = 0, GENERATED, PRESENT_ONLY };

class FramePacer {
public:
    static constexpr double kAlpha = 0.1;        // EMA weight of P, the intervals and the GPU lags
    static constexpr uint32_t kStablePairs = 8;  // accepted P samples in a row before any hold
    static constexpr double kGapS = 0.250;       // a longer gap between presents resets
    static constexpr double kBandLow = 0.5;      // P samples outside [0.5 P, 2 P] are ignored
    static constexpr double kBandHigh = 2.0;
    static constexpr uint32_t kOutlierRelearn = 3; // out-of-band samples in a row: P starts over from the last
    static constexpr double kMinHoldS = 0.0003;  // shorter holds are not worth a wait
    static constexpr double kMaxHoldS = 0.025;   // absolute cap
    static constexpr double kMaxHoldFrac = 0.6;  // cap as a fraction of P
    static constexpr double kLagMaxS = 0.100;    // GPU done further than this from the Present call: rejected
    static constexpr uint32_t kLagSamples = 8;   // samples of each lag before the compensation applies
    static constexpr double kDeferGuardFrac = 0.15; // a deferred Present is called by t_generated + 0.85 P ...
    static constexpr double kDeferGuardMinS = 0.004; // ... and at least this long before t_generated + P
    static constexpr double kDeferBackoffStepS = 0.002;  // a late deferral moves the next ones this much earlier
    static constexpr double kDeferBackoffMaxFrac = 0.35; // at most this fraction of P in total
    static constexpr double kDeferBackoffDecay = 0.98;   // an on-time deferral gives 2% of it back
    static constexpr double kMaxDeferS = 0.050;  // sanity cap of a deferral

    // Hold totals since the last consume_window() (the 5 s log line). A
    // deferral counts as a hold of its length.
    struct Window {
        double hold_sum_s{0.0};  // holds applied
        uint32_t eligible{0};    // PRESENT_ONLY presents right after a GENERATED one
        uint32_t held{0};        // of those, presents that were held
        uint32_t deferred{0};    // deferred presents completed (on_deferred_done)
        uint32_t deferred_late{0}; // of those, presented early because the next Present arrived first
        double avg_hold_s() const { return eligible != 0 ? hold_sum_s / (double)eligible : 0.0; }
    };

    // How long to hold this present (seconds, 0 = present now). Pure: does not
    // change the state. generating: frame generation is in its generating
    // state on the Native cadence for this present. enabled: the option.
    double hold_for(double now, PresentKind kind, bool generating, bool enabled) const {
        if (!eligible(now, kind, generating, enabled)) {
            return 0.0;
        }
        const double wait = target() - now;
        if (!(wait >= kMinHoldS)) {
            return 0.0;
        }
        const double cap = (std::min)(kMaxHoldS, kMaxHoldFrac * m_period);
        return (std::min)(wait, cap);
    }

    // How long from now to defer this present (seconds, 0 = present now). Same
    // eligibility and target as hold_for(), but the target is clamped to the
    // guard before the next generated present (see the top), and only the
    // kMaxDeferS sanity cap applies (nothing waits). Pure.
    double defer_for(double now, PresentKind kind, bool generating, bool enabled) const {
        if (!eligible(now, kind, generating, enabled)) {
            return 0.0;
        }
        const double guard = (std::max)(kDeferGuardFrac * m_period, kDeferGuardMinS) +
                             (std::min)(m_defer_backoff, kDeferBackoffMaxFrac * m_period);
        const double latest = m_t_gen + m_period - guard;
        const double wait = (std::min)(target(), latest) - now;
        if (!(wait >= kMinHoldS)) {
            return 0.0;
        }
        return (std::min)(wait, kMaxDeferS);
    }

    // The present happened at `now` (after the hold, if any; a deferred present:
    // the deferral's target). held: the hold or deferral applied before it
    // (seconds, for the window totals). Every call is a new
    // present sequence number (last_seq()), also one that ends in a reset.
    // planned: a deferred present, `now` is its target time, not a time that
    // has passed. When the next present comes before it, that present flushed
    // the deferred one (it happened then): the cadence is kept, not reset.
    void on_present(double now, PresentKind kind, bool generating, double held = 0.0, bool planned = false) {
        ++m_seq;
        if (!generating) {
            reset();
            return;
        }
        if (m_have_last && m_last_planned && now < m_t_last) {
            m_t_last = now;
            m_t_po = now;
        }
        m_last_planned = false;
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
            m_last_planned = planned;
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

    // The GPU finished the command list of present `seq` (its last_seq() right
    // after its on_present()) at t_gpu_done; t_present: when that present was
    // called (after the hold). Fed a few presents late, in present order.
    void on_gpu_done(uint64_t seq, PresentKind kind, bool generating, double t_present, double t_gpu_done) {
        if (seq < m_lag_valid_from || !generating || kind == PresentKind::REAL) {
            // From before a reset, or not the Native cadence: no interval spans it.
            m_have_gpu_prev = false;
            return;
        }
        // The command list is submitted before the hold, so the GPU can finish a
        // held present before its Present call (a negative difference): that
        // present is shown at its Present call, a lag of 0. Anything further off
        // than kLagMaxS either way is a bad timestamp or calibration.
        sample_shown(seq, kind, t_present, t_gpu_done - t_present);
    }

    // The measured truth for a deferred real present (always PRESENT_ONLY,
    // generating), fed INSTEAD of on_gpu_done() for it and in the same sequence
    // order: its Present was called at t_present_call (on the worker), and the
    // queue had finished everything submitted before that call at t_shown.
    // Same lag rules and the same "shown" intervals as on_gpu_done().
    void on_deferred_shown(uint64_t seq, double t_present_call, double t_shown) {
        if (seq < m_lag_valid_from) {
            m_have_gpu_prev = false;
            return;
        }
        sample_shown(seq, PresentKind::PRESENT_ONLY, t_present_call, t_shown - t_present_call);
    }

    // A deferred present's Present call was made (its result came back): for
    // the window totals. late: the engine's next Present arrived before the
    // deferral's target and presented it early.
    void on_deferred_done(bool late) {
        ++m_window.deferred;
        if (late) {
            ++m_window.deferred_late;
            // The engine's next Present came before the deadline: the next
            // deferrals aim earlier. Given back slowly while they are on time.
            m_defer_backoff = (std::min)(m_defer_backoff + kDeferBackoffStepS, 0.050);
        } else {
            m_defer_backoff *= kDeferBackoffDecay;
        }
    }

    // How much earlier than the plain guard deferrals aim right now (seconds).
    double defer_backoff() const { return m_defer_backoff; }

    // Forgets the cadence and the GPU measurements; the present sequence keeps
    // counting (GPU samples of the presents before this are ignored).
    void reset() {
        m_have_last = false;
        m_have_gen = false;
        m_last = Last::NONE;
        m_period = 0.0;
        m_stable = 0;
        m_outliers = 0;
        m_gen_to_real = 0.0;
        m_real_to_gen = 0.0;
        m_lag_valid_from = m_seq + 1;
        m_lag_gen = 0.0;
        m_lag_real = 0.0;
        m_lag_gen_n = 0;
        m_lag_real_n = 0;
        m_gpu_gen_to_real = 0.0;
        m_gpu_real_to_gen = 0.0;
        m_have_gpu_prev = false;
        m_last_planned = false;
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
    // Between the times the presents can reach the display (Present call +
    // GPU lag): generated -> real, real -> generated.
    double gpu_gen_to_real() const { return m_gpu_gen_to_real; }
    double gpu_real_to_gen() const { return m_gpu_real_to_gen; }
    // GPU done after the Present call, per kind (0 also when measured as 0; see lag_ready()).
    double lag_gen() const { return m_lag_gen; }
    double lag_real() const { return m_lag_real; }
    uint32_t stable_pairs() const { return m_stable; }
    // Enough stable pairs for a hold.
    bool ready() const { return m_stable >= kStablePairs && m_period > 0.0; }
    // Both lags have kLagSamples samples: the hold compensates for them.
    bool lag_ready() const { return m_lag_gen_n >= kLagSamples && m_lag_real_n >= kLagSamples; }
    // At least one GPU interval measured since the last reset.
    bool has_gpu() const { return m_gpu_gen_to_real > 0.0 || m_gpu_real_to_gen > 0.0; }
    // The sequence number of the last on_present() (1 = the first; never reset).
    uint64_t last_seq() const { return m_seq; }

private:
    enum class Last : uint8_t { NONE = 0, GENERATED, PRESENT_ONLY };

    // hold_for() / defer_for(): a PRESENT_ONLY present right after a GENERATED
    // one, generating, the option on, enough stable pairs.
    bool eligible(double now, PresentKind kind, bool generating, bool enabled) const {
        if (!enabled || !generating || kind != PresentKind::PRESENT_ONLY) {
            return false;
        }
        if (m_last != Last::GENERATED || !m_have_last || now - m_t_last > kGapS || now < m_t_last) {
            return false;
        }
        return m_stable >= kStablePairs && m_period > 0.0;
    }

    // When the real present should be made: half a pair period after the
    // generated one, plus the lag compensation (see the top).
    double target() const {
        const double half = m_period * 0.5;
        const double comp = lag_ready() ? (std::min)((std::max)(m_lag_gen - m_lag_real, -half), half) : 0.0;
        return m_t_gen + half + comp;
    }

    // on_gpu_done() / on_deferred_shown(): raw = when it can be shown minus
    // its Present call (accepted within +/- kLagMaxS, negative counts as 0).
    // Updates the lag of its kind and the "shown" intervals.
    void sample_shown(uint64_t seq, PresentKind kind, double t_present, double raw) {
        if (!(raw >= -kLagMaxS && raw <= kLagMaxS)) {
            m_have_gpu_prev = false;
            return;
        }
        const double sample = (std::max)(raw, 0.0);
        if (kind == PresentKind::GENERATED) {
            ema_lag(m_lag_gen, m_lag_gen_n, sample);
        } else {
            ema_lag(m_lag_real, m_lag_real_n, sample);
        }

        // When the present can reach the display: the later of its Present call
        // and its GPU completion. Intervals only between consecutive presents.
        const double t_shown = t_present + sample;
        if (m_have_gpu_prev && m_gpu_prev_seq + 1 == seq) {
            const double dt = t_shown - m_gpu_prev_t;
            if (dt > 0.0 && dt < kGapS) {
                if (m_gpu_prev_kind == PresentKind::GENERATED && kind == PresentKind::PRESENT_ONLY) {
                    ema(m_gpu_gen_to_real, dt);
                } else if (m_gpu_prev_kind == PresentKind::PRESENT_ONLY && kind == PresentKind::GENERATED) {
                    ema(m_gpu_real_to_gen, dt);
                }
            }
        }
        m_have_gpu_prev = true;
        m_gpu_prev_seq = seq;
        m_gpu_prev_kind = kind;
        m_gpu_prev_t = t_shown;
    }

    static void ema(double& v, double sample) {
        if (!(sample > 0.0)) {
            return;
        }
        v = v > 0.0 ? v + kAlpha * (sample - v) : sample;
    }

    // ema() for the lags: 0 is a valid sample, so the count says whether a
    // value exists.
    static void ema_lag(double& v, uint32_t& n, double sample) {
        v = n != 0 ? v + kAlpha * (sample - v) : sample;
        if (n < 0xffffffffu) {
            ++n;
        }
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

    bool m_last_planned{false};   // the last present fed was a deferred one (its time is a target)
    double m_defer_backoff{0.0};  // late deferrals: aim this much earlier (kept across resets)
    uint64_t m_seq{0};            // on_present() calls, never reset
    uint64_t m_lag_valid_from{0}; // GPU samples of earlier presents are ignored
    double m_lag_gen{0.0};
    double m_lag_real{0.0};
    uint32_t m_lag_gen_n{0};
    uint32_t m_lag_real_n{0};
    double m_gpu_gen_to_real{0.0};
    double m_gpu_real_to_gen{0.0};
    // The last accepted GPU sample (intervals need seq - 1).
    bool m_have_gpu_prev{false};
    uint64_t m_gpu_prev_seq{0};
    PresentKind m_gpu_prev_kind{PresentKind::REAL};
    double m_gpu_prev_t{0.0};
};

// Present spacing of the cadences where every engine tick draws one eye
// (Alternating, Synchronized Sequential, also under Extreme Compatibility
// Mode): MEASUREMENT ONLY, for the 5 s frame generation log line. Nothing is
// paced there. The two presents of a pair are told apart by their phase
// (Synchronized Sequential: 0 = the pair's first present, 1 = its second;
// Alternating: 0 = the left eye's present, 1 = the right eye's). A present is
// "shown" at the later of its Present call and its GPU completion, as in
// FramePacer. Synchronized Sequential's Skip Tick skips the world tick on the
// second frame of a pair, so its presents need not be evenly spaced.
class PhaseSpacing {
public:
    static constexpr double kAlpha = 0.1;     // EMA weight
    static constexpr double kGapS = 0.250;    // a longer interval is not a cadence
    static constexpr double kLagMaxS = 0.100; // GPU done further than this from the Present call: rejected

    // seq: consecutive per present (FramePacer::last_seq()); fed in present order.
    void on_shown(uint64_t seq, int phase, double t_present, double t_gpu_done) {
        const double raw = t_gpu_done - t_present;
        if (phase < 0 || phase > 1 || !(raw >= -kLagMaxS && raw <= kLagMaxS)) {
            m_have_prev = false;
            return;
        }
        const double lag = (std::max)(raw, 0.0);
        m_lag[phase] = m_lag_n[phase] != 0 ? m_lag[phase] + kAlpha * (lag - m_lag[phase]) : lag;
        if (m_lag_n[phase] < 0xffffffffu) {
            ++m_lag_n[phase];
        }

        const double t_shown = t_present + lag;
        if (m_have_prev && m_prev_seq + 1 == seq && m_prev_phase != phase) {
            const double dt = t_shown - m_prev_t;
            if (dt > 0.0 && dt < kGapS) {
                double& v = m_interval[m_prev_phase];
                v = v > 0.0 ? v + kAlpha * (dt - v) : dt;
                ++m_window_samples;
            }
        }
        m_have_prev = true;
        m_prev_seq = seq;
        m_prev_phase = phase;
        m_prev_t = t_shown;
    }

    void reset() { *this = {}; }

    // Smoothed interval from a present of this phase to the next present
    // (seconds, 0 = not measured).
    double interval(int from_phase) const { return m_interval[from_phase & 1]; }
    // GPU done after the Present call, per phase.
    double lag(int phase) const { return m_lag[phase & 1]; }
    bool has() const { return m_interval[0] > 0.0 && m_interval[1] > 0.0; }
    // Intervals measured since the last call (the log shows n/a for a window without any).
    uint32_t consume_samples() {
        const uint32_t n = m_window_samples;
        m_window_samples = 0;
        return n;
    }

private:
    double m_interval[2]{};
    double m_lag[2]{};
    uint32_t m_lag_n[2]{};
    uint32_t m_window_samples{0};
    bool m_have_prev{false};
    uint64_t m_prev_seq{0};
    int m_prev_phase{0};
    double m_prev_t{0.0};
};

} // namespace vrmod::flat3d::framegen
