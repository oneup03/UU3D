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
//   Native / AFW: a fresh scene (new engine frame, backed by a frame-keyed
//     draw record) following the previous fresh frame (F-1) with the expected
//     present-only frames in between.
//
// Per-eye frame IDs rise by exactly one per dispatch of that eye and are never
// reset (the reset flag is what restarts a history).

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
    // present. Native / AFW: the frame-keyed draw record of a fresh frame.
    bool record_valid{false};
    bool new_engine_frame{false}; // false = re-present / present-only frame
    uint32_t presenting_frame{0};
    uint32_t drop_serial{0};      // Flat3DFrameParams::afr_pair_drop_serial
    // The eye this present's draw rendered (0 = left). AFR: the refreshed eye.
    // Synced: the stashed eye on a stash present, the fresh eye on a publish.
    uint8_t fresh_eye{0};
    uint32_t refresh_mask{0};     // the compositor ingest's eye_refresh_mask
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
        case Method::AFW:
            on_native(in, d);
            break;
        }

        return finish(d);
    }

    Stats consume_stats() {
        const Stats s = m_stats;
        m_stats = {};
        return s;
    }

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
        m_last_shown = 0;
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
        if (!in.new_engine_frame) {
            // Present-only frame (skipped tick/draw). Factor 2 shows the real
            // pair here; a higher factor shows the remaining generated frames.
            ++m_present_only;
            if (m_fresh_generated && m_present_only < m_factor - 1) {
                d.show_generated = 0b11;
                d.generated_index = (uint8_t)(m_present_only + 1);
            }
            return;
        }

        if (!in.record_valid || in.refresh_mask != 0b11u) {
            d.chain_break |= invalidate();
            return;
        }

        const uint32_t f = in.presenting_frame;
        const bool consecutive = m_eyes[0].valid && m_eyes[1].valid && m_eyes[0].frame == f - 1 &&
                                 m_eyes[1].frame == f - 1;
        const bool chain = consecutive && m_present_only >= m_factor - 1;

        feed(d, 0, f, !consecutive);
        feed(d, 1, f, !consecutive);

        if (chain) {
            d.show_generated = 0b11;
            d.generated_index = 1;
        }

        m_fresh_generated = chain;
        m_present_only = 0;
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
    // Native / AFW: present-only frames since the last fresh one, and whether
    // that fresh present generated (factor > 2 shows the rest on those frames).
    uint32_t m_present_only{0};
    bool m_fresh_generated{false};
    // AFR: the generated-eye mask the last fresh present showed (re-presents
    // repeat it).
    uint8_t m_last_shown{0};
    Stats m_stats{};
};

} // namespace vrmod::flat3d::framegen
