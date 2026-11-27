#pragma once

// Per-eye frame generation scheduler (Flat3D). Decides, once per Present,
// which eyes go into the interpolator (and whether an eye's history restarts)
// and whether the present shows a generated eye or only real ones. D3D-free
// and engine-free so tests/Flat3DFrameGenSchedulerTests.cpp can replay it.
//
// Cadence: the engine runs at half the pair rate and every Present carries one
// complete new pair (generation factor 2; the factor is a parameter so a later
// interpolator could raise it, only the Native/AFW cadence supports more).
//
//   Method             Scene-fresh present                     Other present
//   Synced Sequential  pair-second of K: dispatch the fresh    pair-first of K+1 (the
//                      eye, show the GENERATED pair K-1/2      stash present): dispatch the
//                      (its other eye was dispatched on the    stashed eye of K+1, show
//                      stash present)                          REAL K
//   AFR                fresh eye e at present N: dispatch e    every present is fresh
//                      (e(N-2) -> e(N)), show e generated at
//                      N-1 next to the other eye's real N-1
//   Native / AFW       dispatch both eyes, show the GENERATED  present-only frame
//                      pair                                    (skipped tick/draw):
//                                                              show the REAL pair
//
// Synced Sequential runs ONE dispatch per present (two FSR dispatches on one
// present and none on the next is about 13 ms of uneven frame time at 4K): the
// stash present dispatches the stashed eye (its depth is current there), the
// publish present dispatches the other eye. Each eye's history therefore spans
// one pair interval, like the plain both-on-pair-second cadence.
//
// Evidence rule ("never lock without evidence", extended): generate only on a
// proven chain; otherwise show real pairs and restart the histories.
//   Synced: a pair is proven by a pair-first stash (popped record that says
//     pair-first, refresh 0) followed by a popped record that says pair-second,
//     publishing both eyes (refresh 0b11) with the OTHER eye, no record lost in
//     between. Generating needs this pair AND the previous one proven, with no
//     record lost in between (drop serial unchanged) and neither eye restarted.
//     Naive publish (no record), anti-freeze publish, single-eye publish (static
//     camera: every record matches), same-eye pair, FIFO overflow, a failed
//     dispatch or leaving synced = chain broken.
//   AFR: eye e generates at present N only if a measured per-draw eye record
//     exists for N (record_valid, fresh_eye = the record's eye, never frame
//     parity), its history is exactly two frames back (N-2) and the other eye
//     is real at N-1. The shown pair is { e generated at N-1, other eye real at
//     N-1 }: time-coherent, one engine frame late. Any gap, same-eye repeat,
//     eye flip or missing record restarts the eye whose spacing broke and the
//     present shows the real (fresh + stale) pair. A failed dispatch of eye e
//     (no camera record, untrusted depth, backend refusal) discards only e's
//     history (on_dispatch_failed_eye). A draw-less re-present of the same
//     engine frame repeats the previous shown pair without a dispatch.
//   Native / AFW: the engine skips every other tick or viewport draw while the
//     cadence runs (cadence_on; NativeSkipGate below is the game-thread side),
//     so presents alternate between scene-fresh and present-only. A present is
//     scene-fresh only on an engine-frame change (new_engine_frame) and it is
//     proven only by the frame-keyed draw records of BOTH eyes for its frame
//     (record_valid) with both eyes ingested (refresh 0b11); a present-only
//     frame has neither. A fresh frame generates when it follows the previous
//     fresh frame with exactly factor - 1 present-only frames in between, no
//     draw record lost since (drop serial), and the same engine-frame spacing as
//     the fresh pair before it (the spacing is learned: 1 or 2 depending on
//     whether the engine counts the skipped ticks). Otherwise both histories
//     restart and the real pair is shown:
//       - doubled fresh (two fresh frames with no present-only between them),
//       - missed fresh (more present-only frames than the cadence has: a fresh
//         frame never presented), a frame-spacing change, a dropped record,
//       - a fresh frame without its draw records (missing evidence),
//       - the cadence off (no skipping: nothing is dispatched at all).
//     A present-only frame before any fresh frame is shown real and breaks
//     nothing.
//   AFW (experimental, Flat3D_FrameGenAfwExperimental): the Native cadence
//     with one rendered and one warped eye per fresh frame. On top of the
//     Native rules a fresh frame is evidence only when the warp produced its
//     other eye (warp_missed = false: a miss discards both histories and counts
//     in Stats::warp_breaks when a valid history went), and it continues the
//     histories only when its rendered eye differs from the previous fresh
//     frame's (rendered_eye; the same eye twice means nothing new reached the
//     other eye - e.g. a title whose frame number also counts the skipped
//     ticks, so frame parity picks the same eye every time). Consecutive
//     repeats are counted (same_eye_streak()) for the caller's session latch.
//     Each eye's history then alternates rendered and warped frames; each eye
//     is rendered once per four shown pairs.
//
// Per-eye frame IDs rise by exactly one per dispatch of that eye and are never
// reset (the reset flag is what restarts a history).
//
// Also here (D3D-free, replay-tested): NativeSkipGate, the game-thread skip of
// every other engine tick / viewport draw, SkipPresentMonitor, which tells
// from present / draw / skip counts whether a skipped tick still presents, and
// the Native Stereo Fix left-eye depth choice (pick_nsf_left_depth,
// EvaluatePairBook).

#include <cstdint>

namespace vrmod::flat3d::framegen {

enum class Method : uint8_t { NATIVE, SYNCED, AFR, AFW };

enum class Action : uint8_t {
    SHOW_REAL, // show the real pair (dispatches may still run to build history)
    GENERATE,  // show_generated eyes come from the interpolated texture
    RESET,     // show the real pair; a history was restarted or discarded
};

struct PresentInput {
    Method method{Method::NATIVE};
    bool armed{false};            // frame generation armed and healthy
    bool synced_pair{false};      // Flat3DFrameParams::afr_synced_pair
    bool pair_second{false};      // Flat3DFrameParams::afr_pair_second
    // Synced: afr_pair_record_valid. AFR: the per-draw eye record for this
    // present. Native / AFW: the frame-keyed draw records of BOTH eyes for this
    // present's frame.
    bool record_valid{false};
    bool new_engine_frame{false}; // false = re-present / present-only frame
    // Native / AFW: the engine is skipping every other tick or draw (the
    // present-only cadence runs). Off: nothing is dispatched.
    bool cadence_on{false};
    uint32_t presenting_frame{0};
    uint32_t drop_serial{0};      // Flat3DFrameParams::afr_pair_drop_serial
    // The eye this present's draw rendered (0 = left). AFR: the refreshed eye.
    // Synced: the stashed eye on a stash present, the fresh eye on a publish.
    uint8_t fresh_eye{0};
    uint32_t refresh_mask{0};     // the compositor ingest's eye_refresh_mask
    // AFW, fresh presents: the eye the engine rendered (the other one is warped
    // from it); -1 = not checked. Consecutive fresh frames must alternate.
    int8_t rendered_eye{-1};
    // AFW, fresh presents: the warp did not produce the other eye (plugin or
    // its depth missing): no pair, both histories go.
    bool warp_missed{false};
};

struct Decision {
    Action action{Action::SHOW_REAL};
    uint8_t dispatch{0};        // bit N = dispatch eye N this present
    uint8_t reset{0};           // of those, eyes whose history restarts
    uint8_t show_generated{0};  // bit N = eye N shown from the generated texture
    uint8_t generated_index{0}; // which generated frame (1..factor-1), 0 = none
    uint64_t frame_id[2]{};     // per-eye dispatch frame ID, 0 = not dispatched
    bool chain_break{false};    // a valid history was discarded or restarted
};

struct Stats {
    uint32_t presents{0};
    uint32_t generated{0};    // presents showing a generated eye
    uint32_t real{0};         // presents showing only real eyes (SHOW_REAL / RESET)
    uint32_t dispatches{0};   // per-eye dispatches
    uint32_t resets{0};       // per-eye history restarts
    uint32_t chain_breaks{0}; // presents with chain_break (+ breaks from on_dispatch_failed)
    uint32_t idle{0};         // presents with no dispatch and nothing generated
    uint32_t failed{0};       // on_dispatch_failed calls
    uint32_t warp_breaks{0};  // AFW: warp misses that discarded a valid history
    uint32_t same_eye{0};     // AFW: fresh frames that rendered the previous fresh frame's eye again
};

class Scheduler {
public:
    explicit Scheduler(uint32_t factor = 2) : m_factor{factor < 2 ? 2u : factor} {}

    uint32_t factor() const { return m_factor; }

    // Restart both histories at the next present (method / eye-slot flip,
    // camera cut, separation or convergence step, context recreate, ...).
    void request_reset() { m_reset_requested = true; }

    // A dispatch the last Decision asked for did not run (inputs missing,
    // backend refused). Its history no longer matches: discard both histories
    // now. The caller shows the real pair for this present.
    void on_dispatch_failed() {
        ++m_stats.failed;
        if (invalidate()) {
            ++m_stats.chain_breaks;
        }
    }

    // Per-eye variant for the AFR cadence, where the two histories are
    // independent: only eye's history is discarded (its next dispatch
    // restarts), the other eye keeps generating. Other methods discard both
    // (on_dispatch_failed).
    void on_dispatch_failed_eye(int eye) {
        if (!m_have_method || m_method != Method::AFR) {
            on_dispatch_failed();
            return;
        }
        ++m_stats.failed;
        auto& e = m_eyes[eye & 1];
        if (e.valid) {
            e.valid = false;
            ++m_stats.chain_breaks;
        }
        m_last_shown = 0;
    }

    // The interpolator restarted eye's history on its own (camera jump hint,
    // motion vector tier change) on a dispatch the Decision did not mark as a
    // reset. Synced: a stash-eye restart means this pair cannot generate. AFR:
    // a re-present must not repeat the cancelled show. The caller cancels a
    // generated show on the present where it happened.
    void on_history_restarted(int eye) {
        ++m_stats.resets;
        if (m_stash.pending && m_stash.eye == (uint8_t)(eye & 1)) {
            m_stash.restarted = true;
        }
        m_last_shown &= (uint8_t)~(1u << (eye & 1));
    }

    // The caller did not show what the last Decision asked for (a cross-check
    // failed): a re-present of this engine frame must not show it either.
    void on_show_cancelled() { m_last_shown = 0; }

    Decision on_present(const PresentInput& in) {
        Decision d{};

        if (m_reset_requested) {
            m_reset_requested = false;
            d.chain_break |= invalidate();
        }

        if (m_have_method && in.method != m_method) {
            d.chain_break |= invalidate();
        }
        m_method = in.method;
        m_have_method = true;

        if (!in.armed) {
            d.chain_break |= invalidate();
            return finish(d);
        }

        switch (in.method) {
        case Method::SYNCED:
            on_synced(in, d);
            break;
        case Method::AFR:
            on_afr(in, d);
            break;
        case Method::NATIVE:
            on_native(in, d);
            break;
        case Method::AFW:
            on_afw(in, d);
            break;
        }

        return finish(d);
    }

    Stats consume_stats() {
        const Stats s = m_stats;
        m_stats = {};
        return s;
    }

    // AFW: consecutive fresh frames that rendered the previous fresh frame's
    // eye again (0 = alternating). Reset with the histories.
    uint32_t same_eye_streak() const { return m_same_eye_streak; }

private:
    struct Eye {
        bool valid{false};
        uint32_t frame{0};
        uint64_t next_frame_id{1};
    };

    // Wrap-aware frame ordering (presenting frames are 32-bit engine counters).
    static bool newer(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }

    // Discards both histories and the cadence state. Returns whether a valid
    // history existed (= a chain break).
    bool invalidate() {
        const bool was_valid = m_eyes[0].valid || m_eyes[1].valid;
        m_eyes[0].valid = false;
        m_eyes[1].valid = false;
        m_stash = {};
        m_pair_proven = false;
        m_present_only = 0;
        m_fresh_generated = false;
        m_fresh_seen = false;
        m_spacing = 0;
        m_spacing_candidate = 0;
        m_last_shown = 0;
        m_last_rendered_eye = -1;
        m_same_eye_streak = 0;
        return was_valid;
    }

    // One dispatch of eye `eye` with the scene of `frame`.
    void feed(Decision& d, int eye, uint32_t frame, bool restart) {
        auto& e = m_eyes[eye];
        d.dispatch |= (uint8_t)(1u << eye);
        if (restart || !e.valid) {
            d.reset |= (uint8_t)(1u << eye);
            d.chain_break |= e.valid;
        }
        d.frame_id[eye] = e.next_frame_id++;
        e.valid = true;
        e.frame = frame;
    }

    void on_synced(const PresentInput& in, Decision& d) {
        if (m_factor != 2 || !in.synced_pair) {
            d.chain_break |= invalidate();
            return;
        }

        const int e = in.fresh_eye & 1;
        const uint32_t f = in.presenting_frame;

        if (in.refresh_mask == 0) {
            // Pair-first: the compositor stashed eye e and re-shows the last
            // pair. Only a popped record that says pair-first proves the stash;
            // anything else recorded nothing and is neutral.
            if (!in.record_valid || in.pair_second) {
                return;
            }
            if (m_stash.pending) {
                // A second stash: the first one never published.
                d.chain_break |= invalidate();
            }
            // Dispatch the stashed eye now (its depth is this present's). It
            // continues its history only behind a proven pair with no record
            // lost since.
            const bool ok = m_pair_proven && m_eyes[e].valid && in.drop_serial == m_serial && newer(f, m_eyes[e].frame);
            feed(d, e, f, !ok);
            m_stash.pending = true;
            m_stash.eye = (uint8_t)e;
            m_stash.restarted = !ok;
            m_stash.serial = in.drop_serial;
            return;
        }

        // Publish: proven only as the second half of the stash right before it
        // (the other eye, no record lost in between).
        const bool proven = in.refresh_mask == 0b11u && in.pair_second && in.record_valid && m_stash.pending &&
                            m_stash.eye != (uint8_t)e && in.drop_serial == m_stash.serial;

        if (!proven) {
            // Naive / anti-freeze / single-eye (static camera) / same-eye publish.
            d.chain_break |= invalidate();
            return;
        }

        const bool ok = m_pair_proven && m_eyes[e].valid && in.drop_serial == m_serial && newer(f, m_eyes[e].frame);
        feed(d, e, f, !ok);

        if (ok && !m_stash.restarted) {
            d.show_generated = 0b11;
            d.generated_index = 1;
        }

        m_serial = in.drop_serial;
        m_pair_proven = true;
        m_stash = {};
    }

    void on_afr(const PresentInput& in, Decision& d) {
        if (m_factor != 2) {
            d.chain_break |= invalidate();
            return;
        }

        if (!in.new_engine_frame) {
            // Re-present of the same engine frame: show the same pair again.
            if (m_last_shown != 0) {
                d.show_generated = m_last_shown;
                d.generated_index = 1;
            }
            return;
        }

        const int e = in.fresh_eye & 1;
        const int o = 1 - e;

        // No measured eye record for this engine frame (or the compositor did
        // not refresh exactly that eye): no evidence, both histories go.
        if (!in.record_valid || in.refresh_mask != (1u << e)) {
            d.chain_break |= invalidate();
            return;
        }

        const uint32_t n = in.presenting_frame;
        const bool e_spaced = m_eyes[e].valid && m_eyes[e].frame == n - 2;
        const bool o_real = m_eyes[o].valid && m_eyes[o].frame == n - 1;

        feed(d, e, n, !e_spaced);

        m_last_shown = 0;
        if (e_spaced && o_real) {
            d.show_generated = (uint8_t)(1u << e);
            d.generated_index = 1;
            m_last_shown = d.show_generated;
        }
    }

    void on_native(const PresentInput& in, Decision& d) {
        if (!in.cadence_on) {
            // The engine is not skipping: every present is a full-rate real pair
            // and there is no present-only frame to show the real pair on.
            d.chain_break |= invalidate();
            return;
        }

        if (!in.new_engine_frame) {
            native_present_only(d);
            return;
        }

        native_fresh(in, d, true);
    }

    // AFW: the Native cadence (cadence off and present-only frames follow its
    // rules unchanged) plus the warp and the rendered-eye alternation on fresh
    // frames.
    void on_afw(const PresentInput& in, Decision& d) {
        if (!in.cadence_on || !in.new_engine_frame) {
            on_native(in, d);
            return;
        }

        if (in.warp_missed) {
            // No warped eye: this fresh frame has no pair. Plain AFW shows the
            // rendered eye next to the stale other one; the histories go.
            if (invalidate()) {
                d.chain_break = true;
                ++m_stats.warp_breaks;
            }
            return;
        }

        bool alternated = true;
        if (in.rendered_eye >= 0) {
            const bool same = m_last_rendered_eye >= 0 && in.rendered_eye == m_last_rendered_eye;
            alternated = m_last_rendered_eye >= 0 && !same;
            if (same) {
                ++m_same_eye_streak;
                ++m_stats.same_eye;
            } else {
                m_same_eye_streak = 0;
            }
            m_last_rendered_eye = (int8_t)(in.rendered_eye & 1);
        }

        native_fresh(in, d, alternated);
    }

    void native_present_only(Decision& d) {
        // Present-only frame (skipped tick/draw). Before any fresh frame it is
        // just the real pair. Factor 2 shows the real pair here; a higher
        // factor shows the remaining generated frames. One more present-only
        // frame than the cadence has = a fresh frame was missed.
        if (!m_fresh_seen) {
            return;
        }
        ++m_present_only;
        if (m_present_only > m_factor - 1) {
            d.chain_break |= invalidate();
            return;
        }
        if (m_fresh_generated && m_present_only < m_factor - 1) {
            d.show_generated = 0b11;
            d.generated_index = (uint8_t)(m_present_only + 1);
        }
    }

    // A scene-fresh present of the Native / AFW cadence. extra_ok: the method's
    // own continuation condition (AFW: the rendered eye alternated); false
    // restarts both histories like a broken cadence.
    void native_fresh(const PresentInput& in, Decision& d, bool extra_ok) {
        // An engine-frame change without both eyes' draw records (or without both
        // eyes ingested) is no evidence of a fresh scene.
        if (!in.record_valid || in.refresh_mask != 0b11u) {
            d.chain_break |= invalidate();
            return;
        }

        const uint32_t f = in.presenting_frame;
        const bool have = m_eyes[0].valid && m_eyes[1].valid && m_eyes[0].frame == m_eyes[1].frame &&
                          newer(f, m_eyes[0].frame);
        const uint32_t gap = have ? f - m_eyes[0].frame : 0;
        // Exactly the expected present-only frames since the previous fresh one:
        // 0 = doubled fresh, more = already broken at the extra present-only one.
        const bool cadence_ok = have && m_present_only == m_factor - 1;
        const bool serial_ok = have && in.drop_serial == m_serial;
        const bool spacing_ok = have && (m_spacing == 0 || gap == m_spacing);
        const bool history_ok = cadence_ok && serial_ok && spacing_ok && extra_ok;

        feed(d, 0, f, !history_ok);
        feed(d, 1, f, !history_ok);

        if (history_ok) {
            d.show_generated = 0b11;
            d.generated_index = 1;
        }

        // The spacing is learned from well-cadenced pairs of fresh frames only (a
        // doubled or late fresh frame says nothing about it). A different gap is
        // a glitch (a drawn frame never presented) the first time and adopted
        // only when the next pair repeats it (the counter regime changed).
        if (cadence_ok && serial_ok) {
            if (m_spacing == 0 || gap == m_spacing || gap == m_spacing_candidate) {
                m_spacing = gap;
                m_spacing_candidate = 0;
            } else {
                m_spacing_candidate = gap;
            }
        }

        m_fresh_generated = history_ok;
        m_fresh_seen = true;
        m_present_only = 0;
        m_serial = in.drop_serial;
    }

    Decision finish(Decision& d) {
        if (d.show_generated != 0) {
            d.action = Action::GENERATE;
        } else if (d.reset != 0 || d.chain_break) {
            d.action = Action::RESET;
        } else {
            d.action = Action::SHOW_REAL;
        }

        if (d.show_generated == 0) {
            d.generated_index = 0;
        }

        ++m_stats.presents;
        if (d.action == Action::GENERATE) {
            ++m_stats.generated;
        } else {
            ++m_stats.real;
        }
        m_stats.dispatches += (d.dispatch & 1u) + ((d.dispatch >> 1) & 1u);
        m_stats.resets += (d.reset & 1u) + ((d.reset >> 1) & 1u);
        if (d.chain_break) {
            ++m_stats.chain_breaks;
        }
        if (d.dispatch == 0 && d.show_generated == 0) {
            ++m_stats.idle;
        }

        return d;
    }

    uint32_t m_factor{2};
    Eye m_eyes[2]{};
    Method m_method{Method::NATIVE};
    bool m_have_method{false};
    bool m_reset_requested{false};
    // Synced: drop serial at the last proven pair, whether that pair was proven
    // (both eyes dispatched, so the next pair may generate), and the stash
    // present of the pair in progress (which eye it dispatched, whether that
    // eye's history restarted there, the serial it saw).
    uint32_t m_serial{0};
    bool m_pair_proven{false};
    struct Stash {
        bool pending{false};
        uint8_t eye{0};
        bool restarted{false};
        uint32_t serial{0};
    };
    Stash m_stash{};
    // Native / AFW: present-only frames since the last fresh one, whether that
    // fresh present generated (factor > 2 shows the rest on those frames),
    // whether a fresh frame was seen since the last invalidate, and the learned
    // engine-frame spacing of consecutive fresh frames (0 = not learned yet).
    uint32_t m_present_only{0};
    bool m_fresh_generated{false};
    bool m_fresh_seen{false};
    uint32_t m_spacing{0};
    uint32_t m_spacing_candidate{0};
    // AFR: the generated-eye mask the last fresh present showed (re-presents
    // repeat it).
    uint8_t m_last_shown{0};
    // AFW: the rendered eye of the last fresh frame (-1 = none since the last
    // invalidate) and how many fresh frames in a row repeated it.
    int8_t m_last_rendered_eye{-1};
    uint32_t m_same_eye_streak{0};
    Stats m_stats{};
};

// --- Native / AFW cadence, game-thread side ------------------------------------------
// After every normal engine draw the next engine tick (or viewport draw, per the
// Synced Sequential Method setting) is skipped, with no forced draw: the engine
// runs at half the present rate and every other present is present-only. The
// skip is armed only while frame generation is armed and healthy, and a skip
// still pending when that ends is dropped, so the frame rate is never halved
// for nothing. Game thread only (the tick hook, FViewport::Draw and
// UGameViewportClient::Draw all run there).
enum class SkipKind : uint8_t { NONE = 0, TICK, DRAW };

class NativeSkipGate {
public:
    // After a normal (not skipped) draw: arm one skip of the next tick / draw of
    // `kind` while wanted. Returns what is pending now.
    SkipKind after_draw(bool wanted, SkipKind kind) {
        m_pending = wanted ? kind : SkipKind::NONE;
        if (m_pending != SkipKind::NONE) {
            ++m_armed;
        }
        return m_pending;
    }

    // At the next engine tick (TICK) or viewport draw (DRAW): whether to skip
    // it. Consumes a matching pending skip; one armed while frame generation was
    // wanted but no longer is (disarm while pending) is dropped, not executed.
    bool consume(SkipKind at, bool wanted) {
        if (at == SkipKind::NONE || m_pending != at) {
            return false;
        }
        m_pending = SkipKind::NONE;
        if (!wanted) {
            ++m_cancelled;
            return false;
        }
        ++m_skipped;
        return true;
    }

    // Drops a pending skip (the cadence was switched off between draws).
    void cancel() {
        if (m_pending != SkipKind::NONE) {
            m_pending = SkipKind::NONE;
            ++m_cancelled;
        }
    }

    SkipKind pending() const { return m_pending; }
    uint32_t armed() const { return m_armed; }
    uint32_t skipped() const { return m_skipped; }
    uint32_t cancelled() const { return m_cancelled; }

private:
    SkipKind m_pending{SkipKind::NONE};
    uint32_t m_armed{0};
    uint32_t m_skipped{0};
    uint32_t m_cancelled{0};
};

// --- Native: may the skip run? (present-thread side) --------------------------------------
// The skip halves the engine rate, so it runs only while frame generation can
// actually use it. Fed every scene-fresh present while Native frame generation
// is armed: whether every input of both eyes was there (both draw records,
// trusted depth, camera records), whether the present showed a generated pair,
// and whether the skip cadence was on. Not ready -> ready after `need`
// consecutive fresh presents with all inputs (measured at the full rate, the
// skip off). Ready -> not ready after kMissLimit consecutive fresh presents
// missing an input, or kIdleLimit fresh presents in a row without a generated
// pair (the evidence never chains in this title); each such drop doubles
// `need` (up to kNeedMax) so a title that cannot sustain it stops toggling the
// frame rate.
class NativeHealth {
public:
    static constexpr uint32_t kNeedStart = 8;
    static constexpr uint32_t kNeedMax = 512;
    static constexpr uint32_t kMissLimit = 8;
    static constexpr uint32_t kIdleLimit = 120;

    bool on_fresh(bool inputs_ok, bool generated, bool cadence_on) {
        if (!m_ready) {
            m_streak = inputs_ok ? m_streak + 1 : 0;
            if (m_streak >= m_need) {
                m_ready = true;
                m_misses = 0;
                m_idle = 0;
                ++m_transitions;
            }
            return m_ready;
        }
        if (!cadence_on) {
            return m_ready; // the skip has not engaged yet: nothing to judge
        }
        m_misses = inputs_ok ? 0 : m_misses + 1;
        m_idle = generated ? 0 : m_idle + 1;
        if (m_misses >= kMissLimit || m_idle >= kIdleLimit) {
            m_last_drop_idle = m_idle >= kIdleLimit;
            m_ready = false;
            m_streak = 0;
            m_need = m_need * 2 > kNeedMax ? kNeedMax : m_need * 2;
            ++m_transitions;
        }
        return m_ready;
    }

    // AFW: the warp missed a fresh frame while the skip ran. Back to full rate
    // at once (plain AFW takes over) instead of after kMissLimit frames, and
    // the next attempt needs a doubled streak. Not ready: the streak restarts.
    void on_hard_miss() {
        m_streak = 0;
        if (!m_ready) {
            return;
        }
        m_ready = false;
        m_last_drop_idle = false;
        m_need = m_need * 2 > kNeedMax ? kNeedMax : m_need * 2;
        ++m_transitions;
    }

    // Disarm / method switch: back to the initial state.
    void reset() { *this = NativeHealth{}; }

    bool ready() const { return m_ready; }
    uint32_t need() const { return m_need; }
    uint32_t transitions() const { return m_transitions; }
    bool last_drop_idle() const { return m_last_drop_idle; }

private:
    bool m_ready{false};
    uint32_t m_need{kNeedStart};
    uint32_t m_streak{0};
    uint32_t m_misses{0};
    uint32_t m_idle{0};
    uint32_t m_transitions{0};
    bool m_last_drop_idle{false};
};

// --- Does a skipped tick / draw still present? -----------------------------------------
// The Native present-only frame exists only if the game presents on a skipped
// tick or draw (Slate keeps presenting in most titles; unknown until a game runs
// it). Fed one evaluation window at a time while the skip was active for the
// whole window: presents that reached the hook, normal draws, and skips executed.
// A skip that presents adds one present, so presents ~= draws + skips; without,
// presents ~= draws. NO_PRESENT when fewer than a quarter of the skips presented
// (which covers "presents do not exceed the drawn frames") in kStrikes
// consecutive windows; it is latched for the session (the caller disarms Native
// frame generation and stops skipping). PRESENTS once at least three quarters of
// them did; anything in between keeps measuring. Windows with fewer than
// kMinSkips skips are not judged.
enum class SkipVerdict : uint8_t { MEASURING = 0, PRESENTS, NO_PRESENT };

class SkipPresentMonitor {
public:
    static constexpr uint32_t kMinSkips = 30;
    static constexpr uint32_t kStrikes = 2;

    SkipVerdict on_window(uint32_t presents, uint32_t draws, uint32_t skips) {
        if (m_verdict == SkipVerdict::NO_PRESENT) {
            return m_verdict;
        }
        if (skips < kMinSkips || draws == 0) {
            return m_verdict;
        }
        const uint64_t p4 = (uint64_t)presents * 4u;
        const uint64_t d4 = (uint64_t)draws * 4u;
        if (p4 < d4 + skips) {
            if (++m_strikes >= kStrikes) {
                m_verdict = SkipVerdict::NO_PRESENT;
            }
        } else if (p4 >= d4 + (uint64_t)skips * 3u) {
            m_strikes = 0;
            m_verdict = SkipVerdict::PRESENTS;
        }
        return m_verdict;
    }

    // The skip stopped (a window could not be completed): strikes do not carry
    // over a gap. The NO_PRESENT latch stays.
    void interrupt() { m_strikes = 0; }

    SkipVerdict verdict() const { return m_verdict; }
    uint32_t strikes() const { return m_strikes; }

private:
    SkipVerdict m_verdict{SkipVerdict::MEASURING};
    uint32_t m_strikes{0};
};

// --- Native Stereo Fix: where the left eye's depth comes from -------------------------
// The Native Stereo Fix renders a pair as two full scene passes per engine frame:
// the primary pass (left eye) first, then the scene-capture pass (right eye),
// both on the same pooled scene depth. Every depth source therefore holds the
// RIGHT eye's depth at Present. The left eye's depth, best first:
//   DSV_SPLIT    the DSV Observer's copy of the first pass (Depth Source = DSV
//                Observer, the frame's depth windows split evenly between passes),
//   DLSS_PAIR    the first of exactly two DLSS evaluates of the frame (Depth
//                Source = DLSS Depth, per-evaluate copies, EvaluatePairBook),
//   REPROJECTED  the right eye's depth reprojected into the left eye's view (any
//                source: both eyes' camera records of the frame + the
//                reprojection pass).
// NONE: no left-eye depth - always when the right eye's depth is missing.
enum class NsfLeftDepth : uint8_t { NONE = 0, DSV_SPLIT, DLSS_PAIR, REPROJECTED };

struct NsfLeftDepthInput {
    bool right_ok{false};     // the right eye's depth is this frame's and trusted
    bool dsv_split_ok{false}; // a verified first-pass DSV copy of this frame
    bool dlss_pair_ok{false}; // this frame had exactly two DLSS evaluates, both copied
    bool reproject_ok{false}; // the reprojection pass is ready (camera records checked by the caller)
};

constexpr NsfLeftDepth pick_nsf_left_depth(const NsfLeftDepthInput& in) {
    if (!in.right_ok) {
        return NsfLeftDepth::NONE;
    }
    if (in.dsv_split_ok) {
        return NsfLeftDepth::DSV_SPLIT;
    }
    if (in.dlss_pair_ok) {
        return NsfLeftDepth::DLSS_PAIR;
    }
    return in.reproject_ok ? NsfLeftDepth::REPROJECTED : NsfLeftDepth::NONE;
}

// --- Native Stereo Fix: the DLSS evaluates of each engine frame (NGX hook side) -------
// Numbers the DLSS evaluates of each engine frame in call order and keeps one
// record per frame in kSlots records (a new frame takes the oldest one). A
// frame is a usable pair when it had EXACTLY two evaluates and both depth
// copies were recorded: the first evaluate is the primary pass (left eye), the
// second the capture pass (right eye). One evaluate (only one pass uses DLSS)
// or a third one (something else evaluates DLSS too) leaves the eyes unknown:
// no pair for that frame. The caller copies the depth of ordinals 0 and 1 into
// the ticket's slot (Ticket::copy()) and reports the outcome (on_copied). Not
// thread-safe: the caller holds its own lock.
class EvaluatePairBook {
public:
    static constexpr uint32_t kSlots = 3;

    struct Ticket {
        int slot{-1};
        uint32_t ordinal{0}; // 0 = the frame's first evaluate
        bool copy() const { return slot >= 0 && ordinal < 2; }
    };

    Ticket on_evaluate(uint32_t frame) {
        Rec* r = nullptr;
        for (auto& s : m_recs) {
            if (s.used && s.frame == frame) {
                r = &s;
                break;
            }
        }
        if (r == nullptr) {
            r = &m_recs[0];
            for (auto& s : m_recs) {
                if (!s.used) {
                    r = &s;
                    break;
                }
                if (s.seq < r->seq) {
                    r = &s;
                }
            }
            *r = Rec{};
            r->used = true;
            r->frame = frame;
            r->seq = ++m_seq;
        }
        Ticket t{};
        t.slot = (int)(r - m_recs);
        t.ordinal = r->count;
        if (r->count < 0xffffffffu) {
            ++r->count;
        }
        return t;
    }

    // The copy a ticket asked for was recorded (ok) or not (the pair is void).
    void on_copied(const Ticket& t, bool ok) {
        if (!t.copy()) {
            return;
        }
        auto& r = m_recs[t.slot];
        if (ok) {
            r.copied |= (uint8_t)(1u << t.ordinal);
        } else {
            r.failed = true;
        }
    }

    // The slot of frame's record when it is a usable pair, -1 otherwise.
    int pair_slot(uint32_t frame) const {
        for (int i = 0; i < (int)kSlots; ++i) {
            const auto& r = m_recs[i];
            if (r.used && r.frame == frame) {
                return (r.count == 2 && r.copied == 0b11u && !r.failed) ? i : -1;
            }
        }
        return -1;
    }

    // Evaluates recorded for frame so far (0 = no record of it).
    uint32_t count(uint32_t frame) const {
        for (const auto& r : m_recs) {
            if (r.used && r.frame == frame) {
                return r.count;
            }
        }
        return 0;
    }

    void clear() { *this = EvaluatePairBook{}; }

private:
    struct Rec {
        bool used{false};
        uint32_t frame{0};
        uint32_t count{0};
        uint8_t copied{0}; // bit N = the copy of ordinal N was recorded
        bool failed{false};
        uint64_t seq{0};
    };
    Rec m_recs[kSlots]{};
    uint64_t m_seq{0};
};

} // namespace vrmod::flat3d::framegen
