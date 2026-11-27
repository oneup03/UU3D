#include <cstdint>
#include <iostream>
#include <string>
#include "mods/vr/flat3d/Flat3DFrameGenScheduler.hpp"

namespace {
namespace fg = vrmod::flat3d::framegen;
using fg::Action;
using fg::Method;

// Drives one Scheduler and checks the per-decision invariants on EVERY step:
// per-eye frame IDs rise by exactly one per dispatch of that eye (0 when not
// dispatched), reset is a subset of dispatch, a generated eye is shown iff the
// action is GENERATE (with a generated index), and a restarted history is
// never shown generated in the same present.
struct Replay {
    fg::Scheduler s;
    int& failures;
    uint64_t last_id[2]{};
    uint32_t dispatched[2]{};

    explicit Replay(int& f, uint32_t factor = 2) : s{factor}, failures{f} {}

    void fail(const std::string& what) {
        ++failures;
        std::cerr << "FAILED: " << what << '\n';
    }

    fg::Decision step(const fg::PresentInput& in, const char* what) {
        const auto d = s.on_present(in);
        for (int eye = 0; eye < 2; ++eye) {
            if ((d.dispatch >> eye) & 1u) {
                if (d.frame_id[eye] != last_id[eye] + 1) {
                    fail(std::string(what) + ": frame id not consecutive for eye " + std::to_string(eye));
                }
                last_id[eye] = d.frame_id[eye];
                ++dispatched[eye];
            } else if (d.frame_id[eye] != 0) {
                fail(std::string(what) + ": frame id set without a dispatch");
            }
        }
        if ((d.reset & ~d.dispatch) != 0) {
            fail(std::string(what) + ": reset outside dispatch");
        }
        const bool gen = d.action == Action::GENERATE;
        if (gen != (d.show_generated != 0) || gen != (d.generated_index != 0)) {
            fail(std::string(what) + ": GENERATE / show_generated / generated_index disagree");
        }
        if (d.generated_index >= s.factor()) {
            fail(std::string(what) + ": generated index beyond the factor");
        }
        if (d.show_generated != 0 && d.reset != 0) {
            fail(std::string(what) + ": shows generated together with a reset");
        }
        return d;
    }
};

// --- input builders --------------------------------------------------------
// Synced Sequential (P3R-class clock: every draw advances the frame number,
// so a pair-first stash sits at f and its pair-second at f + 1). The eye order
// of consecutive pairs swaps (L,R then R,L): the stash eye of the pair whose
// stash present sits at frame f is ((f / 2) & 1), the publish eye the other.
int stash_eye_at(uint32_t frame) {
    return (int)((frame / 2u) & 1u);
}

fg::PresentInput synced_held(uint32_t frame, uint32_t serial = 0) {
    fg::PresentInput in{};
    in.method = Method::SYNCED;
    in.armed = true;
    in.synced_pair = true;
    in.pair_second = false;
    in.record_valid = true;
    in.new_engine_frame = true;
    in.presenting_frame = frame;
    in.drop_serial = serial;
    in.fresh_eye = (uint8_t)stash_eye_at(frame);
    in.refresh_mask = 0;
    return in;
}

// The publish present that completes the stash at frame - 1.
fg::PresentInput synced_pair(uint32_t frame, uint32_t serial = 0) {
    auto in = synced_held(frame, serial);
    in.pair_second = true;
    in.fresh_eye = (uint8_t)(1 - stash_eye_at(frame - 1));
    in.refresh_mask = 0b11;
    return in;
}

// FIFO empty: pair_second defaults to true with no record behind it.
fg::PresentInput synced_naive(uint32_t frame, uint32_t refresh, uint32_t serial = 0) {
    auto in = synced_pair(frame, serial);
    in.record_valid = false;
    in.refresh_mask = refresh;
    return in;
}

// Static camera: every record matches, so every present publishes one eye.
fg::PresentInput synced_single(uint32_t frame, int eye, uint32_t serial = 0) {
    auto in = synced_pair(frame, serial);
    in.fresh_eye = (uint8_t)eye;
    in.refresh_mask = 1u << eye;
    return in;
}

uint8_t bit(int eye) {
    return (uint8_t)(1u << eye);
}

fg::PresentInput afr(uint32_t frame, int eye) {
    fg::PresentInput in{};
    in.method = Method::AFR;
    in.armed = true;
    in.record_valid = true;
    in.new_engine_frame = true;
    in.presenting_frame = frame;
    in.fresh_eye = (uint8_t)eye;
    in.refresh_mask = 1u << eye;
    return in;
}

fg::PresentInput afr_repeat(uint32_t frame, int eye) {
    auto in = afr(frame, eye);
    in.new_engine_frame = false;
    return in;
}

// Native / AFW with the skip cadence running: a fresh present carries an
// engine-frame change, both eyes' draw records and both eyes ingested; a
// present-only frame has none of them.
fg::PresentInput native_fresh(uint32_t frame, Method method = Method::NATIVE, uint32_t serial = 0) {
    fg::PresentInput in{};
    in.method = method;
    in.armed = true;
    in.cadence_on = true;
    in.record_valid = true;
    in.new_engine_frame = true;
    in.presenting_frame = frame;
    in.drop_serial = serial;
    in.refresh_mask = 0b11;
    return in;
}

fg::PresentInput native_po(uint32_t frame, Method method = Method::NATIVE, uint32_t serial = 0) {
    auto in = native_fresh(frame, method, serial);
    in.new_engine_frame = false;
    in.record_valid = false;
    in.refresh_mask = 0;
    return in;
}

// AFW (experimental) with the skip cadence running: a fresh present renders one
// eye (it alternates with the frame) and the warp supplies the other; a
// present-only frame is the Native one.
fg::PresentInput afw_fresh(uint32_t frame, int eye, uint32_t serial = 0) {
    auto in = native_fresh(frame, Method::AFW, serial);
    in.rendered_eye = (int8_t)eye;
    in.fresh_eye = (uint8_t)eye;
    return in;
}

fg::PresentInput afw_po(uint32_t frame, uint32_t serial = 0) {
    return native_po(frame, Method::AFW, serial);
}

// The warp did not produce the other eye: the compositor ingests the rendered
// eye only (plain AFR fallback).
fg::PresentInput afw_miss(uint32_t frame, int eye) {
    auto in = afw_fresh(frame, eye);
    in.warp_missed = true;
    in.refresh_mask = 1u << eye;
    return in;
}

void test_synced(int& failures) {
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };

    // 1. Happy path, one dispatch per present: the stash present dispatches the
    // stashed eye, the publish present the other one. The first proven pair
    // restarts both histories, every later proven pair generates; stash
    // presents show the real pair.
    {
        Replay r{failures};
        auto d = r.step(synced_held(100), "synced happy held 0");
        expect(d.action == Action::RESET && d.dispatch == bit(stash_eye_at(100)) && d.reset == d.dispatch &&
                   !d.chain_break,
               "synced: first stash restarts the stashed eye only");
        d = r.step(synced_pair(101), "synced happy pair 0");
        expect(d.action == Action::RESET && d.dispatch == bit(1 - stash_eye_at(100)) && d.reset == d.dispatch &&
                   !d.chain_break,
               "synced: first proven pair restarts the other eye");
        d = r.step(synced_held(102), "synced happy held 1");
        expect(d.action == Action::SHOW_REAL && d.dispatch == bit(stash_eye_at(102)) && d.reset == 0,
               "synced: stash after a proven pair dispatches its eye, shows real");
        d = r.step(synced_pair(103), "synced happy pair 1");
        expect(d.action == Action::GENERATE && d.show_generated == 0b11 && d.generated_index == 1 &&
                   d.dispatch == bit(1 - stash_eye_at(102)) && d.reset == 0,
               "synced: second proven pair generates both eyes");
        for (uint32_t k = 0; k < 5; ++k) {
            d = r.step(synced_held(104 + 2 * k), "synced happy held n");
            expect(d.action == Action::SHOW_REAL && d.dispatch == bit(stash_eye_at(104 + 2 * k)) && d.reset == 0,
                   "synced: steady stash dispatches one eye, shows real");
            d = r.step(synced_pair(105 + 2 * k), "synced happy pair n");
            expect(d.action == Action::GENERATE && d.reset == 0 && (d.dispatch == 0b01 || d.dispatch == 0b10),
                   "synced: steady pair generates with one dispatch");
        }
        const auto st = r.s.consume_stats();
        expect(st.presents == 14 && st.generated == 6 && st.real == 8 && st.dispatches == 14 && st.resets == 2 &&
                   st.chain_breaks == 0 && st.idle == 0,
               "synced: happy-path stats");
        const auto again = r.s.consume_stats();
        expect(again.presents == 0 && again.dispatches == 0, "stats reset on consume");
    }

    // 1b. Hogwarts-class clock (the forced draw keeps the frame number): stash
    // and publish share the presenting frame; pairs still chain.
    {
        Replay r{failures};
        bool generated = false;
        for (uint32_t k = 0; k < 4; ++k) {
            auto held = synced_held(200 + k);
            held.fresh_eye = (uint8_t)(k & 1u);
            auto pair = held;
            pair.pair_second = true;
            pair.new_engine_frame = false;
            pair.fresh_eye = (uint8_t)(1u - (k & 1u));
            pair.refresh_mask = 0b11;
            auto d = r.step(held, "hogwarts held");
            expect(d.dispatch == bit(held.fresh_eye), "hogwarts: stash dispatches its eye");
            d = r.step(pair, "hogwarts pair");
            expect(d.dispatch == bit(pair.fresh_eye), "hogwarts: publish dispatches the other eye");
            if (k >= 1) {
                expect(d.action == Action::GENERATE, "hogwarts: generates from the second pair on");
            }
            generated |= d.action == Action::GENERATE;
        }
        expect(generated, "hogwarts: generated");
    }

    // 2. Static camera: single-eye publishes break the chain once, then idle
    // with no dispatch; motion onset re-proves (restart, then generate).
    {
        Replay r{failures};
        r.step(synced_held(10), "static h0");
        r.step(synced_pair(11), "static p0");
        r.step(synced_held(12), "static h1");
        auto d = r.step(synced_pair(13), "static p1");
        expect(d.action == Action::GENERATE, "static: generating before the camera stops");
        d = r.step(synced_single(14, 0), "static s0");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "static: first single-eye publish breaks");
        d = r.step(synced_single(15, 1), "static s1");
        expect(d.action == Action::SHOW_REAL && !d.chain_break && d.dispatch == 0, "static: then idles");
        d = r.step(synced_single(16, 0), "static s2");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "static: keeps idling");
        d = r.step(synced_held(17), "static motion h");
        expect(d.action == Action::RESET && d.dispatch == bit(stash_eye_at(17)) && d.reset == d.dispatch,
               "static: motion onset restarts the stashed eye");
        d = r.step(synced_pair(18), "static motion p");
        expect(d.action == Action::RESET && d.dispatch == bit(1 - stash_eye_at(17)) && d.reset == d.dispatch,
               "static: motion onset restarts the other eye");
        r.step(synced_held(19), "static motion h2");
        d = r.step(synced_pair(20), "static motion p2");
        expect(d.action == Action::GENERATE, "static: generates again after re-proof");
    }

    // 3. FIFO overflow: the serial moves and the presents lose their records.
    {
        Replay r{failures};
        r.step(synced_held(10), "overflow h0");
        r.step(synced_pair(11), "overflow p0");
        r.step(synced_held(12), "overflow h1");
        r.step(synced_pair(13), "overflow p1");
        auto d = r.step(synced_naive(14, 0b11, 1), "overflow naive pair");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "overflow: naive publish breaks");
        d = r.step(synced_naive(15, 0b01, 1), "overflow naive single");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "overflow: no dispatch without records");
        d = r.step(synced_held(16, 1), "overflow reproof h0");
        expect(d.action == Action::RESET && d.reset == d.dispatch && d.dispatch != 0, "overflow: re-proof restarts the stash eye");
        d = r.step(synced_pair(17, 1), "overflow reproof p0");
        expect(d.action == Action::RESET && d.reset == d.dispatch && d.dispatch != 0, "overflow: re-proof restarts");
        r.step(synced_held(18, 1), "overflow reproof h1");
        d = r.step(synced_pair(19, 1), "overflow reproof p1");
        expect(d.action == Action::GENERATE, "overflow: generates under the new serial");
    }

    // 4. Dropped records (serial moves, records keep coming): the next pair
    // dispatches with a restart and shows real, the one after generates.
    {
        Replay r{failures};
        r.step(synced_held(10), "drop h0");
        r.step(synced_pair(11), "drop p0");
        r.step(synced_held(12), "drop h1");
        r.step(synced_pair(13), "drop p1");
        auto d = r.step(synced_held(14, 3), "drop h2");
        expect(d.action == Action::RESET && d.dispatch == bit(stash_eye_at(14)) && d.reset == d.dispatch &&
                   d.chain_break,
               "drop: serial change restarts the stashed eye");
        d = r.step(synced_pair(15, 3), "drop p2");
        expect(d.action == Action::RESET && d.dispatch == bit(1 - stash_eye_at(14)) && d.reset == d.dispatch &&
                   d.show_generated == 0 && d.chain_break,
               "drop: serial change restarts the other eye, real pair shown");
        r.step(synced_held(16, 3), "drop h3");
        d = r.step(synced_pair(17, 3), "drop p3");
        expect(d.action == Action::GENERATE && d.reset == 0, "drop: next pair generates");
    }

    // 5. Anti-freeze: a stash already held when another pair-first record
    // arrives publishes both eyes without pair evidence.
    {
        Replay r{failures};
        r.step(synced_held(10), "antifreeze h0");
        r.step(synced_pair(11), "antifreeze p0");
        r.step(synced_held(12), "antifreeze h1");
        r.step(synced_pair(13), "antifreeze p1");
        r.step(synced_held(14), "antifreeze h2");
        auto in = synced_held(15);
        in.refresh_mask = 0b11; // record says pair-first, compositor published anyway
        auto d = r.step(in, "antifreeze publish");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "antifreeze: publish breaks the chain");
        d = r.step(synced_single(16, 1), "antifreeze single pair-second");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "antifreeze: single-eye pair-second stays real");
        r.step(synced_held(17), "antifreeze h3");
        d = r.step(synced_pair(18), "antifreeze p3");
        expect(d.action == Action::RESET && d.reset == d.dispatch && d.dispatch != 0, "antifreeze: re-proof restarts");
        r.step(synced_held(19), "antifreeze h4");
        d = r.step(synced_pair(20), "antifreeze p4");
        expect(d.action == Action::GENERATE, "antifreeze: generates after re-proof");
    }

    // 7c. Synced re-present evidence: a record-less publish breaks, a
    // record-less refresh-0 present is neutral.
    {
        Replay r{failures};
        r.step(synced_held(10), "synced rp h0");
        r.step(synced_pair(11), "synced rp p0");
        r.step(synced_held(12), "synced rp h1");
        r.step(synced_pair(13), "synced rp p1");
        r.step(synced_held(14), "synced rp h2");
        auto neutral = synced_held(14);
        neutral.record_valid = false;
        auto d = r.step(neutral, "synced rp neutral");
        expect(d.action == Action::SHOW_REAL && !d.chain_break && d.dispatch == 0, "synced: record-less refresh 0 is neutral");
        d = r.step(synced_pair(15), "synced rp p2");
        expect(d.action == Action::GENERATE, "synced: chain survives a neutral present");
        d = r.step(synced_naive(16, 0b01), "synced rp naive");
        expect(d.action == Action::RESET && d.chain_break, "synced: record-less publish breaks");
    }

    // 9c. Loss of evidence (synced): naive pair publish mid-chain.
    {
        Replay r{failures};
        r.step(synced_held(10), "synced loss h0");
        r.step(synced_pair(11), "synced loss p0");
        r.step(synced_held(12), "synced loss h1");
        r.step(synced_pair(13), "synced loss p1");
        r.step(synced_held(14), "synced loss h2");
        auto d = r.step(synced_naive(15, 0b11), "synced loss naive");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "synced: naive publish breaks");
        r.step(synced_held(16), "synced loss h3");
        d = r.step(synced_pair(17), "synced loss p3");
        expect(d.action == Action::RESET && d.reset == d.dispatch && d.dispatch != 0, "synced: resume needs re-proof");
    }

    // A pair-second record without the stash present in front of it is no
    // pair: no dispatch, no generation.
    {
        Replay r{failures};
        r.step(synced_held(10), "synced nohold h0");
        r.step(synced_pair(11), "synced nohold p0");
        const auto d = r.step(synced_pair(12), "synced nohold p1");
        expect(d.action != Action::GENERATE && d.dispatch == 0 && d.chain_break,
               "synced: back-to-back pairs never generate");
    }

    // Same-eye pair (both draws rendered one eye): broken, never generated.
    {
        Replay r{failures};
        r.step(synced_held(10), "same-eye h0");
        r.step(synced_pair(11), "same-eye p0");
        r.step(synced_held(12), "same-eye h1");
        auto in = synced_pair(13);
        in.fresh_eye = (uint8_t)stash_eye_at(12); // the stashed eye again
        const auto d = r.step(in, "same-eye p1");
        expect(d.action == Action::RESET && d.dispatch == 0 && d.chain_break, "synced: same-eye pair breaks");
    }

    // A failed dispatch (no depth / camera / backend refused) discards both
    // histories; the pair it belonged to does not generate.
    {
        Replay r{failures};
        r.step(synced_held(10), "fail h0");
        r.step(synced_pair(11), "fail p0");
        r.step(synced_held(12), "fail h1");
        r.step(synced_pair(13), "fail p1");
        auto d = r.step(synced_held(14), "fail h2");
        expect(d.dispatch != 0, "fail: stash dispatch requested");
        r.s.on_dispatch_failed();
        d = r.step(synced_pair(15), "fail p2");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0 && !d.chain_break,
               "fail: the pair of a failed stash is not proven, nothing dispatched");
        d = r.step(synced_held(16), "fail h3");
        expect(d.action == Action::RESET && d.reset == d.dispatch && d.dispatch != 0, "fail: next stash restarts");
        r.step(synced_pair(17), "fail p3");
        r.step(synced_held(18), "fail h4");
        d = r.step(synced_pair(19), "fail p4");
        expect(d.action == Action::GENERATE, "fail: generates after re-proof");
        const auto st = r.s.consume_stats();
        expect(st.failed == 1 && st.chain_breaks == 1, "fail: counted once, one chain break");
    }

    // The interpolator restarted the stashed eye on its own (camera jump):
    // that pair shows real, the next one generates.
    {
        Replay r{failures};
        r.step(synced_held(10), "jump h0");
        r.step(synced_pair(11), "jump p0");
        r.step(synced_held(12), "jump h1");
        r.step(synced_pair(13), "jump p1");
        r.step(synced_held(14), "jump h2");
        r.s.on_history_restarted(stash_eye_at(14));
        auto d = r.step(synced_pair(15), "jump p2");
        expect(d.action == Action::SHOW_REAL && d.dispatch != 0 && d.reset == 0,
               "jump: pair with a restarted stash eye dispatches, shows real");
        r.step(synced_held(16), "jump h3");
        d = r.step(synced_pair(17), "jump p3");
        expect(d.action == Action::GENERATE, "jump: next pair generates");
    }

    // Records lost between the stash and its publish: not a pair.
    {
        Replay r{failures};
        r.step(synced_held(10), "split drop h0");
        r.step(synced_pair(11), "split drop p0");
        r.step(synced_held(12), "split drop h1");
        const auto d = r.step(synced_pair(13, 1), "split drop p1");
        expect(d.action == Action::RESET && d.dispatch == 0 && d.chain_break, "synced: serial moved inside the pair");
    }
}

void test_afr(int& failures) {
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };

    // 6. AFR with a frame gap.
    {
        Replay r{failures};
        auto d = r.step(afr(10, 0), "afr 10");
        expect(d.action == Action::RESET && d.dispatch == 0b01 && d.reset == 0b01, "afr: first left eye restarts");
        d = r.step(afr(11, 1), "afr 11");
        expect(d.action == Action::RESET && d.dispatch == 0b10 && d.reset == 0b10, "afr: first right eye restarts");
        d = r.step(afr(12, 0), "afr 12");
        expect(d.action == Action::GENERATE && d.show_generated == 0b01 && d.dispatch == 0b01 && d.reset == 0,
               "afr: left generated at 11 beside real right 11");
        d = r.step(afr(13, 1), "afr 13");
        expect(d.action == Action::GENERATE && d.show_generated == 0b10, "afr: right generated at 12 beside real left 12");
        // frame 14 never presents
        d = r.step(afr(15, 1), "afr 15");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0b10 && d.reset == 0 && !d.chain_break,
               "afr: right history still spaced, other eye stale -> real, no reset");
        d = r.step(afr(16, 0), "afr 16");
        expect(d.action == Action::RESET && d.reset == 0b01 && d.chain_break, "afr: left history broken by the gap");
        d = r.step(afr(17, 1), "afr 17");
        expect(d.action == Action::GENERATE && d.show_generated == 0b10, "afr: generates again after the gap");
    }

    // 7a. AFR re-present repeats the shown pair without dispatching.
    {
        Replay r{failures};
        r.step(afr(10, 0), "afr rp 10");
        r.step(afr(11, 1), "afr rp 11");
        auto d = r.step(afr(12, 0), "afr rp 12");
        expect(d.action == Action::GENERATE && d.show_generated == 0b01, "afr rp: generating");
        d = r.step(afr_repeat(12, 0), "afr rp 12 again");
        expect(d.action == Action::GENERATE && d.show_generated == 0b01 && d.dispatch == 0,
               "afr rp: re-present repeats the shown mask, no dispatch");
        d = r.step(afr(13, 1), "afr rp 13");
        expect(d.action == Action::GENERATE && d.show_generated == 0b10 && d.reset == 0,
               "afr rp: chain intact after a re-present");
    }

    // 9b. AFR loses its eye record.
    {
        Replay r{failures};
        r.step(afr(10, 0), "afr loss 10");
        r.step(afr(11, 1), "afr loss 11");
        r.step(afr(12, 0), "afr loss 12");
        auto in = afr(13, 1);
        in.record_valid = false;
        auto d = r.step(in, "afr loss 13");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "afr: no record breaks, no dispatch");
        d = r.step(afr(14, 0), "afr loss 14");
        expect(d.action == Action::RESET && d.reset == 0b01, "afr: resume restarts left");
        d = r.step(afr(15, 1), "afr loss 15");
        expect(d.action == Action::RESET && d.reset == 0b10, "afr: resume restarts right");
        d = r.step(afr(16, 0), "afr loss 16");
        expect(d.action == Action::GENERATE, "afr: generates after re-proof");
    }

    // A refresh mask that is not the fresh eye's (compositor did something
    // else) is no evidence.
    {
        Replay r{failures};
        r.step(afr(10, 0), "afr mask 10");
        r.step(afr(11, 1), "afr mask 11");
        auto in = afr(12, 0);
        in.refresh_mask = 0b11;
        const auto d = r.step(in, "afr mask 12");
        expect(d.action == Action::RESET && d.dispatch == 0, "afr: unexpected refresh mask breaks");
    }

    // AFR happy path over a long run: exactly one dispatch per present (the
    // fresh eye), every present from the third on generates the fresh eye
    // beside the other eye's real frame, nothing restarts after the first two.
    {
        Replay r{failures};
        uint32_t generated = 0;
        for (uint32_t n = 100; n < 140; ++n) {
            const int eye = (int)(n & 1u);
            const auto d = r.step(afr(n, eye), "afr long happy");
            expect(d.dispatch == bit(eye), "afr happy: one dispatch per present, the fresh eye");
            if (n >= 102) {
                expect(d.action == Action::GENERATE && d.show_generated == bit(eye) && d.reset == 0 && !d.chain_break,
                       "afr happy: the fresh eye generated beside the real other eye");
                ++generated;
            }
        }
        const auto st = r.s.consume_stats();
        expect(st.presents == 40 && st.generated == 38 && st.dispatches == 40 && st.resets == 2 &&
                   st.chain_breaks == 0 && st.idle == 0 && generated == 38,
               "afr happy: stats");
        expect(r.dispatched[0] == 20 && r.dispatched[1] == 20 && r.last_id[0] == 20 && r.last_id[1] == 20,
               "afr happy: per-eye frame IDs rise by one per dispatch of that eye");
    }

    // Same-eye repeat (the measured eye of N+1 equals N's): the repeated eye
    // restarts, nothing is generated until both eyes are spaced again.
    {
        Replay r{failures};
        r.step(afr(10, 0), "afr same 10");
        r.step(afr(11, 1), "afr same 11");
        auto d = r.step(afr(12, 0), "afr same 12");
        expect(d.action == Action::GENERATE, "afr same: generating before the repeat");
        d = r.step(afr(13, 0), "afr same 13 (left again)");
        expect(d.action == Action::RESET && d.dispatch == 0b01 && d.reset == 0b01 && d.show_generated == 0 &&
                   d.chain_break,
               "afr same: the repeated eye restarts, real pair shown");
        d = r.step(afr(14, 1), "afr same 14");
        expect(d.action == Action::RESET && d.reset == 0b10 && d.show_generated == 0,
               "afr same: the other eye lost its spacing too");
        d = r.step(afr(15, 0), "afr same 15");
        expect(d.action == Action::GENERATE && d.show_generated == 0b01 && d.reset == 0,
               "afr same: generates once both eyes are spaced again");
    }

    // Eye flip (the alternation phase shifts by one: L R R L R ...).
    {
        Replay r{failures};
        r.step(afr(20, 0), "afr flip 20");
        r.step(afr(21, 1), "afr flip 21");
        auto d = r.step(afr(22, 0), "afr flip 22");
        expect(d.action == Action::GENERATE, "afr flip: generating before the flip");
        d = r.step(afr(23, 0), "afr flip 23");
        expect(d.action == Action::RESET && d.reset == 0b01, "afr flip: the flipped eye restarts");
        d = r.step(afr(24, 1), "afr flip 24");
        expect(d.action == Action::RESET && d.reset == 0b10 && d.show_generated == 0, "afr flip: then the other eye");
        d = r.step(afr(25, 0), "afr flip 25");
        expect(d.action == Action::GENERATE && d.show_generated == 0b01, "afr flip: generates on the new phase");
        d = r.step(afr(26, 1), "afr flip 26");
        expect(d.action == Action::GENERATE && d.show_generated == 0b10, "afr flip: both eyes on the new phase");
    }

    // A failed dispatch of one eye (no camera record / untrusted depth) under
    // AFR discards only that eye's history: the other eye keeps its spacing.
    {
        Replay r{failures};
        r.step(afr(30, 0), "afr fail 30");
        r.step(afr(31, 1), "afr fail 31");
        r.step(afr(32, 0), "afr fail 32");
        r.step(afr(33, 1), "afr fail 33");
        auto d = r.step(afr(34, 0), "afr fail 34");
        expect(d.action == Action::GENERATE && d.dispatch == 0b01, "afr fail: dispatch requested");
        r.s.on_dispatch_failed_eye(0); // caller shows the real pair for 34
        d = r.step(afr_repeat(34, 0), "afr fail 34 re-present");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "afr fail: a re-present does not repeat the failed show");
        d = r.step(afr(35, 1), "afr fail 35");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0b10 && d.reset == 0 && !d.chain_break,
               "afr fail: right keeps its history, no generation without a real left at 34");
        d = r.step(afr(36, 0), "afr fail 36");
        expect(d.action == Action::RESET && d.reset == 0b01 && !d.chain_break, "afr fail: left restarts");
        d = r.step(afr(37, 1), "afr fail 37");
        expect(d.action == Action::GENERATE && d.show_generated == 0b10, "afr fail: right generates again");
        const auto st = r.s.consume_stats();
        expect(st.failed == 1 && st.chain_breaks == 1, "afr fail: one failure, one chain break");
    }

    // Interpolator restart (camera jump / tier change) or a cancelled show on
    // the present itself: a re-present of that frame must not show generated.
    {
        Replay r{failures};
        r.step(afr(40, 0), "afr cancel 40");
        r.step(afr(41, 1), "afr cancel 41");
        auto d = r.step(afr(42, 0), "afr cancel 42");
        expect(d.action == Action::GENERATE, "afr cancel: generating");
        r.s.on_history_restarted(0);
        d = r.step(afr_repeat(42, 0), "afr cancel 42 re-present");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "afr cancel: restart clears the repeated show");
        d = r.step(afr(43, 1), "afr cancel 43");
        expect(d.action == Action::GENERATE && d.show_generated == 0b10, "afr cancel: other eye unaffected");
        r.s.on_show_cancelled();
        d = r.step(afr_repeat(43, 1), "afr cancel 43 re-present");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "afr cancel: a cancelled show is not repeated");
        d = r.step(afr(44, 0), "afr cancel 44");
        expect(d.action == Action::GENERATE && d.show_generated == 0b01, "afr cancel: chain intact");
    }

    // Records missing for a stretch (menu, loading): nothing dispatches, then
    // both eyes re-prove; a re-present before any fresh frame shows nothing
    // generated.
    {
        Replay r{failures};
        auto d = r.step(afr_repeat(50, 0), "afr cold re-present");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "afr: a re-present before any frame is real");
        r.step(afr(51, 1), "afr menu 51");
        r.step(afr(52, 0), "afr menu 52");
        r.step(afr(53, 1), "afr menu 53");
        for (uint32_t n = 54; n < 60; ++n) {
            auto in = afr(n, (int)(n & 1u));
            in.record_valid = false;
            d = r.step(in, "afr menu no record");
            expect(d.dispatch == 0 && d.show_generated == 0, "afr menu: no record, no dispatch");
        }
        d = r.step(afr(60, 0), "afr menu 60");
        expect(d.action == Action::RESET && d.reset == 0b01, "afr menu: left re-proves");
        d = r.step(afr(61, 1), "afr menu 61");
        expect(d.action == Action::RESET && d.reset == 0b10, "afr menu: right re-proves");
        d = r.step(afr(62, 0), "afr menu 62");
        expect(d.action == Action::GENERATE, "afr menu: generates after re-proof");
    }

    // Leaving AFR for Synced and back: chain breaks at each switch.
    {
        Replay r{failures};
        r.step(afr(70, 0), "afr switch 70");
        r.step(afr(71, 1), "afr switch 71");
        r.step(afr(72, 0), "afr switch 72");
        auto d = r.step(synced_held(73), "afr switch synced");
        expect(d.chain_break && d.show_generated == 0, "afr switch: leaving AFR breaks the chain");
        d = r.step(afr(74, 0), "afr switch back 74");
        expect(d.action == Action::RESET && d.reset == 0b01, "afr switch: back in AFR restarts");
    }
}

void test_native(int& failures) {
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };

    // 8. Fresh / present-only alternation, Native and AFW alike.
    for (const auto method : {Method::NATIVE, Method::AFW}) {
        Replay r{failures};
        auto d = r.step(native_fresh(100, method), "native 100");
        expect(d.action == Action::RESET && d.dispatch == 0b11 && d.reset == 0b11, "native: first fresh restarts");
        d = r.step(native_po(100, method), "native po 100");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "native: present-only shows real");
        d = r.step(native_fresh(101, method), "native 101");
        expect(d.action == Action::GENERATE && d.show_generated == 0b11 && d.generated_index == 1 && d.reset == 0,
               "native: fresh after a present-only generates");
        d = r.step(native_po(101, method), "native po 101");
        expect(d.action == Action::SHOW_REAL, "native: present-only shows the real pair");
        d = r.step(native_fresh(102, method), "native 102");
        expect(d.action == Action::GENERATE, "native: steady alternation generates");
        d = r.step(native_fresh(103, method), "native 103 (no present-only)");
        expect(d.action == Action::RESET && d.dispatch == 0b11 && d.reset == 0b11 && d.show_generated == 0 &&
                   d.chain_break,
               "native: doubled fresh (no present-only between) restarts both eyes, shows real");
        r.step(native_po(103, method), "native po 103");
        d = r.step(native_fresh(104, method), "native 104");
        expect(d.action == Action::GENERATE, "native: back to generating");
        r.step(native_po(104, method), "native po 104");
        d = r.step(native_fresh(106, method), "native 106 (gap)");
        expect(d.action == Action::RESET && d.reset == 0b11 && d.chain_break, "native: frame gap restarts");
    }

    // 7b. Two present-only frames in a row at factor 2: both show the real pair,
    // the second one is a missed fresh frame (the chain breaks there) and the
    // next fresh frame restarts instead of generating.
    {
        Replay r{failures};
        r.step(native_fresh(100), "native rp 100");
        r.step(native_po(100), "native rp po");
        r.step(native_fresh(101), "native rp 101");
        auto d = r.step(native_po(101), "native rp po a");
        expect(d.action == Action::SHOW_REAL, "native rp: first present-only real");
        d = r.step(native_po(101), "native rp po b");
        expect(d.action == Action::RESET && d.show_generated == 0 && d.chain_break,
               "native rp: second present-only real, chain broken");
        d = r.step(native_fresh(102), "native rp 102");
        expect(d.action == Action::RESET && d.reset == 0b11, "native rp: next fresh restarts");
    }

    // 9a. Native fresh frame without its draw record.
    {
        Replay r{failures};
        r.step(native_fresh(100), "native loss 100");
        r.step(native_po(100), "native loss po0");
        r.step(native_fresh(101), "native loss 101");
        r.step(native_po(101), "native loss po1");
        auto in = native_fresh(102);
        in.record_valid = false;
        auto d = r.step(in, "native loss 102");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "native: no record breaks, no dispatch");
        r.step(native_po(102), "native loss po2");
        d = r.step(native_fresh(103), "native loss 103");
        expect(d.action == Action::RESET && d.reset == 0b11, "native: resume needs a restart");
        r.step(native_po(103), "native loss po3");
        d = r.step(native_fresh(104), "native loss 104");
        expect(d.action == Action::GENERATE, "native: generates after re-proof");
    }
}

// Phase 4: the Native present-only cadence end to end (scheduler + the
// game-thread skip gate + the skipped-frame present monitor).
void test_native_cadence(int& failures) {
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };

    // Long alternation where the engine counts the skipped ticks too (fresh
    // frames 2 apart): one dispatch pair per fresh present, none on a
    // present-only one; generated on every fresh present from the second on,
    // real on every present-only one.
    {
        Replay r{failures};
        uint32_t generated = 0;
        for (uint32_t k = 0; k < 20; ++k) {
            const uint32_t f = 200 + 2 * k;
            auto d = r.step(native_fresh(f), "native long fresh");
            expect(d.dispatch == 0b11, "native long: both eyes dispatched on every fresh present");
            if (k == 0) {
                expect(d.action == Action::RESET && d.reset == 0b11 && !d.chain_break, "native long: first fresh restarts");
            } else {
                expect(d.action == Action::GENERATE && d.show_generated == 0b11 && d.reset == 0 && !d.chain_break,
                       "native long: fresh presents generate (spacing 2 learned)");
                ++generated;
            }
            d = r.step(native_po(f), "native long po");
            expect(d.action == Action::SHOW_REAL && d.dispatch == 0 && !d.chain_break,
                   "native long: present-only shows the real pair, no dispatch");
        }
        const auto st = r.s.consume_stats();
        expect(st.presents == 40 && st.generated == 19 && st.real == 21 && st.dispatches == 40 && st.resets == 2 &&
                   st.chain_breaks == 0 && st.idle == 20 && generated == 19,
               "native long: stats");
        expect(r.dispatched[0] == 20 && r.dispatched[1] == 20 && r.last_id[0] == 20 && r.last_id[1] == 20,
               "native long: per-eye frame IDs rise by one per fresh frame");
    }

    // Present-only frames before any fresh frame: real, nothing dispatched or
    // broken; the first fresh frame then restarts, the second generates.
    {
        Replay r{failures};
        auto d = r.step(native_po(50), "native cold po a");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0 && !d.chain_break, "native cold: present-only is real");
        d = r.step(native_po(50), "native cold po b");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0 && !d.chain_break, "native cold: still real");
        d = r.step(native_fresh(51), "native cold 51");
        expect(d.action == Action::RESET && d.reset == 0b11 && !d.chain_break, "native cold: first fresh restarts");
        r.step(native_po(51), "native cold po c");
        d = r.step(native_fresh(52), "native cold 52");
        expect(d.action == Action::GENERATE, "native cold: then generates");
    }

    // Missed fresh: a second present-only frame in a row (the fresh frame in
    // between never presented) breaks the chain right there; the next fresh
    // frame restarts and the one after generates.
    {
        Replay r{failures};
        r.step(native_fresh(100), "native missed 100");
        r.step(native_po(100), "native missed po0");
        auto d = r.step(native_fresh(101), "native missed 101");
        expect(d.action == Action::GENERATE, "native missed: generating");
        d = r.step(native_po(101), "native missed po1");
        expect(d.action == Action::SHOW_REAL && !d.chain_break, "native missed: first present-only real");
        d = r.step(native_po(101), "native missed po2 (extra)");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0,
               "native missed: an extra present-only frame breaks the chain");
        d = r.step(native_po(101), "native missed po3 (extra)");
        expect(d.action == Action::SHOW_REAL && !d.chain_break && d.dispatch == 0, "native missed: then just real");
        d = r.step(native_fresh(102), "native missed 102");
        expect(d.action == Action::RESET && d.reset == 0b11 && d.show_generated == 0,
               "native missed: next fresh restarts, shows real");
        r.step(native_po(102), "native missed po4");
        d = r.step(native_fresh(103), "native missed 103");
        expect(d.action == Action::GENERATE, "native missed: generates again");
    }

    // Doubled fresh in steady state (the skip did not produce a present-only
    // frame once): restart + real, then back to generating.
    {
        Replay r{failures};
        r.step(native_fresh(10), "native doubled 10");
        r.step(native_po(10), "native doubled po0");
        r.step(native_fresh(11), "native doubled 11");
        r.step(native_po(11), "native doubled po1");
        auto d = r.step(native_fresh(12), "native doubled 12");
        expect(d.action == Action::GENERATE, "native doubled: generating");
        d = r.step(native_fresh(13), "native doubled 13");
        expect(d.action == Action::RESET && d.reset == 0b11 && d.chain_break && d.show_generated == 0,
               "native doubled: fresh right after fresh restarts and shows real");
        r.step(native_po(13), "native doubled po2");
        d = r.step(native_fresh(14), "native doubled 14");
        expect(d.action == Action::GENERATE, "native doubled: generates after one clean cadence");
    }

    // One frame gap (a drawn frame never presented, spacing 1 -> 2 once):
    // that fresh frame restarts, the next one (spacing 1 again) generates. A
    // real spacing change (2 twice in a row) is adopted after one more restart.
    {
        Replay r{failures};
        r.step(native_fresh(100), "native gap 100");
        r.step(native_po(100), "native gap po0");
        r.step(native_fresh(101), "native gap 101");
        r.step(native_po(101), "native gap po1");
        auto d = r.step(native_fresh(103), "native gap 103");
        expect(d.action == Action::RESET && d.reset == 0b11, "native gap: an unexpected spacing restarts");
        r.step(native_po(103), "native gap po2");
        d = r.step(native_fresh(104), "native gap 104");
        expect(d.action == Action::GENERATE, "native gap: the learned spacing is kept over one glitch");
        r.step(native_po(104), "native gap po3");
        d = r.step(native_fresh(106), "native gap 106");
        expect(d.action == Action::RESET, "native gap: spacing 2 once restarts");
        r.step(native_po(106), "native gap po4");
        d = r.step(native_fresh(108), "native gap 108");
        expect(d.action == Action::RESET, "native gap: spacing 2 twice is adopted, this frame still restarts");
        r.step(native_po(108), "native gap po5");
        d = r.step(native_fresh(110), "native gap 110");
        expect(d.action == Action::GENERATE, "native gap: generates on the adopted spacing");
    }

    // A dropped draw record between two fresh frames (drop serial moved).
    {
        Replay r{failures};
        r.step(native_fresh(100, Method::NATIVE, 0), "native drop 100");
        r.step(native_po(100, Method::NATIVE, 0), "native drop po0");
        auto d = r.step(native_fresh(101, Method::NATIVE, 0), "native drop 101");
        expect(d.action == Action::GENERATE, "native drop: generating");
        r.step(native_po(101, Method::NATIVE, 0), "native drop po1");
        d = r.step(native_fresh(102, Method::NATIVE, 4), "native drop 102");
        expect(d.action == Action::RESET && d.reset == 0b11 && d.chain_break, "native drop: serial change restarts");
        r.step(native_po(102, Method::NATIVE, 4), "native drop po2");
        d = r.step(native_fresh(103, Method::NATIVE, 4), "native drop 103");
        expect(d.action == Action::GENERATE, "native drop: generates under the new serial");
    }

    // A fresh frame with only one eye ingested is no evidence either.
    {
        Replay r{failures};
        r.step(native_fresh(100), "native half 100");
        r.step(native_po(100), "native half po0");
        auto in = native_fresh(101);
        in.refresh_mask = 0b01;
        const auto d = r.step(in, "native half 101");
        expect(d.action == Action::RESET && d.dispatch == 0 && d.chain_break, "native: half-ingested fresh breaks");
    }

    // Cadence off (the engine is not skipping, e.g. inputs not ready yet):
    // full-rate real pairs, nothing dispatched; on again = restart.
    {
        Replay r{failures};
        for (uint32_t f = 300; f < 306; ++f) {
            auto in = native_fresh(f);
            in.cadence_on = false;
            const auto d = r.step(in, "native cadence off");
            expect(d.action == Action::SHOW_REAL && d.dispatch == 0 && !d.chain_break,
                   "native cadence off: real, no dispatch");
        }
        auto d = r.step(native_fresh(306), "native cadence on 306");
        expect(d.action == Action::RESET && d.reset == 0b11, "native cadence on: restart");
        r.step(native_po(306), "native cadence on po");
        d = r.step(native_fresh(307), "native cadence on 307");
        expect(d.action == Action::GENERATE, "native cadence on: generates");
        auto off = native_po(307);
        off.cadence_on = false;
        d = r.step(off, "native cadence off again");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "native cadence off: breaks once");
    }

    // A game that does NOT present on a skipped tick: every present is fresh
    // (no present-only frame ever arrives), so nothing is ever generated, and
    // the monitor latches NO_PRESENT from the counters (presents == draws).
    {
        Replay r{failures};
        bool generated = false;
        for (uint32_t f = 400; f < 460; ++f) {
            generated |= r.step(native_fresh(f), "native no-present").action == Action::GENERATE;
        }
        expect(!generated, "native no-present: never generates without present-only frames");

        fg::SkipPresentMonitor m{};
        // 2 s at a 60 Hz pair rate: 60 draws, 60 skips armed and executed,
        // and only the drawn frames presented.
        expect(m.on_window(60, 60, 60) == fg::SkipVerdict::MEASURING && m.strikes() == 1,
               "monitor: first window without skip presents is one strike");
        expect(m.on_window(61, 60, 60) == fg::SkipVerdict::NO_PRESENT, "monitor: second strike latches NO_PRESENT");
        expect(m.on_window(120, 60, 60) == fg::SkipVerdict::NO_PRESENT, "monitor: NO_PRESENT stays latched");
    }

    // The monitor on a game that presents on skipped ticks, and its edge cases.
    {
        fg::SkipPresentMonitor m{};
        expect(m.on_window(10, 10, 10) == fg::SkipVerdict::MEASURING && m.strikes() == 0,
               "monitor: too few skips are not judged");
        expect(m.on_window(120, 60, 60) == fg::SkipVerdict::PRESENTS, "monitor: presents ~= draws + skips");
        expect(m.on_window(90, 60, 60) == fg::SkipVerdict::PRESENTS && m.strikes() == 0,
               "monitor: an in-between window keeps the verdict, no strike");
        expect(m.on_window(60, 60, 60) == fg::SkipVerdict::PRESENTS && m.strikes() == 1, "monitor: one strike");
        expect(m.on_window(118, 59, 60) == fg::SkipVerdict::PRESENTS && m.strikes() == 0,
               "monitor: a presenting window clears the strike");
        m.on_window(60, 60, 60);
        m.interrupt();
        expect(m.on_window(60, 60, 60) != fg::SkipVerdict::NO_PRESENT && m.strikes() == 1,
               "monitor: strikes do not carry over an interruption");
        expect(m.on_window(0, 0, 60) != fg::SkipVerdict::NO_PRESENT, "monitor: a window with no draws is not judged");
    }

    // The skip's health gate: ready only after a streak of fresh presents with
    // every input, dropped on missing inputs or when nothing ever generates,
    // with a doubling streak requirement after each drop.
    {
        fg::NativeHealth h{};
        for (uint32_t i = 0; i < fg::NativeHealth::kNeedStart - 1; ++i) {
            expect(!h.on_fresh(true, false, false), "health: not ready before the streak");
        }
        h.on_fresh(false, false, false);
        for (uint32_t i = 0; i < fg::NativeHealth::kNeedStart - 1; ++i) {
            h.on_fresh(true, false, false);
        }
        expect(!h.ready(), "health: a missing input restarts the streak");
        expect(h.on_fresh(true, false, false), "health: ready after the full streak");
        for (uint32_t i = 0; i < 50; ++i) {
            expect(h.on_fresh(false, false, false), "health: nothing judged before the cadence engages");
        }
        for (uint32_t i = 0; i < 40; ++i) {
            h.on_fresh(true, (i % 2) == 0, true);
        }
        expect(h.ready(), "health: generating with every input stays ready");
        for (uint32_t i = 0; i < fg::NativeHealth::kMissLimit - 1; ++i) {
            h.on_fresh(false, false, true);
        }
        expect(h.ready(), "health: a short input dropout is tolerated");
        h.on_fresh(true, true, true);
        for (uint32_t i = 0; i < fg::NativeHealth::kMissLimit; ++i) {
            h.on_fresh(false, false, true);
        }
        expect(!h.ready() && !h.last_drop_idle() && h.need() == fg::NativeHealth::kNeedStart * 2,
               "health: a long input dropout stops the skip and doubles the streak");
        for (uint32_t i = 0; i < fg::NativeHealth::kNeedStart * 2; ++i) {
            h.on_fresh(true, false, false);
        }
        expect(h.ready(), "health: ready again after the doubled streak");
        for (uint32_t i = 0; i < fg::NativeHealth::kIdleLimit; ++i) {
            h.on_fresh(true, false, true);
        }
        expect(!h.ready() && h.last_drop_idle() && h.need() == fg::NativeHealth::kNeedStart * 4,
               "health: never generating stops the skip");
        h.reset();
        expect(!h.ready() && h.need() == fg::NativeHealth::kNeedStart && h.transitions() == 0, "health: reset");
    }

    // The game-thread skip gate: one skip per normal draw, of the configured
    // kind only; a pending skip is dropped when frame generation disarms
    // before it runs, and the scheduler sees the disarm at the next present.
    {
        fg::NativeSkipGate gate{};
        Replay r{failures};

        expect(gate.after_draw(true, fg::SkipKind::TICK) == fg::SkipKind::TICK, "gate: draw arms a tick skip");
        r.step(native_fresh(100), "gate 100");
        expect(!gate.consume(fg::SkipKind::DRAW, true) && gate.pending() == fg::SkipKind::TICK,
               "gate: a draw site does not consume a tick skip");
        expect(gate.consume(fg::SkipKind::TICK, true) && gate.pending() == fg::SkipKind::NONE,
               "gate: the next tick is skipped");
        expect(!gate.consume(fg::SkipKind::TICK, true), "gate: one skip per draw");
        r.step(native_po(100), "gate po 100");

        gate.after_draw(true, fg::SkipKind::TICK);
        auto d = r.step(native_fresh(101), "gate 101");
        expect(d.action == Action::GENERATE, "gate: generating");

        // Disarm with the skip of the next tick pending: the tick runs.
        expect(!gate.consume(fg::SkipKind::TICK, false) && gate.cancelled() == 1,
               "gate: disarm while a skip is pending drops the skip");
        auto off = native_fresh(102);
        off.armed = false;
        off.cadence_on = false;
        d = r.step(off, "gate disarmed 102");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "gate: the disarm resets at the next present");
        expect(gate.after_draw(false, fg::SkipKind::TICK) == fg::SkipKind::NONE && !gate.consume(fg::SkipKind::TICK, false),
               "gate: nothing arms while disarmed");
        off = native_fresh(103);
        off.armed = false;
        off.cadence_on = false;
        d = r.step(off, "gate disarmed 103");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "gate: full-rate real pairs while disarmed");

        // Re-arm on the skip-draw variant.
        expect(gate.after_draw(true, fg::SkipKind::DRAW) == fg::SkipKind::DRAW, "gate: draw arms a draw skip");
        d = r.step(native_fresh(104), "gate 104");
        expect(d.action == Action::RESET && d.reset == 0b11, "gate: re-armed, restart");
        expect(!gate.consume(fg::SkipKind::TICK, true) && gate.consume(fg::SkipKind::DRAW, true),
               "gate: the viewport draw is skipped, the tick is not");
        r.step(native_po(104), "gate po 104");
        gate.after_draw(true, fg::SkipKind::DRAW);
        d = r.step(native_fresh(105), "gate 105");
        expect(d.action == Action::GENERATE, "gate: generates on the draw-skip cadence");

        // The skip already ran when the disarm reached the present thread: the
        // present-only frame arrives unarmed and breaks the chain once.
        expect(gate.consume(fg::SkipKind::DRAW, true), "gate: skip executed before the disarm");
        auto po = native_po(105);
        po.armed = false;
        d = r.step(po, "gate disarmed po");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "gate: unarmed present-only breaks once");
        gate.cancel();
        expect(gate.pending() == fg::SkipKind::NONE && gate.skipped() == 3, "gate: counts");
    }
}

// Phase 5 (experimental): frame generation on top of AFW. The Native
// present-only cadence where each fresh frame renders one eye and warps the
// other; the warp, the rendered-eye alternation, AFW's warmup windows and the
// skip gate / health around a warp miss.
void test_afw_cadence(int& failures) {
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };

    // Fresh / present-only alternation with the warp: both eyes dispatched on
    // every fresh present (one rendered, one warped), the generated pair shown
    // there from the second fresh frame on, the real (rendered + warped) pair on
    // every present-only one.
    {
        Replay r{failures};
        for (uint32_t k = 0; k < 16; ++k) {
            const uint32_t f = 500 + k;
            auto d = r.step(afw_fresh(f, (int)(f & 1u)), "afw long fresh");
            expect(d.dispatch == 0b11, "afw long: both eyes dispatched on every fresh present");
            if (k == 0) {
                expect(d.action == Action::RESET && d.reset == 0b11 && !d.chain_break, "afw long: first fresh restarts");
            } else {
                expect(d.action == Action::GENERATE && d.show_generated == 0b11 && d.generated_index == 1 && d.reset == 0 &&
                           !d.chain_break,
                       "afw long: fresh presents generate");
            }
            d = r.step(afw_po(f), "afw long po");
            expect(d.action == Action::SHOW_REAL && d.dispatch == 0 && !d.chain_break,
                   "afw long: present-only shows the real (rendered + warped) pair");
        }
        const auto st = r.s.consume_stats();
        expect(st.presents == 32 && st.generated == 15 && st.real == 17 && st.dispatches == 32 && st.resets == 2 &&
                   st.chain_breaks == 0 && st.warp_breaks == 0 && st.same_eye == 0,
               "afw long: stats");
        expect(r.last_id[0] == 16 && r.last_id[1] == 16 && r.s.same_eye_streak() == 0,
               "afw long: per-eye frame IDs rise by one per fresh frame");
    }

    // A warp miss mid-chain: no pair for that fresh frame, both histories go and
    // the miss is counted as a chain break; a miss with nothing valid left is
    // not counted again. The next warped fresh frame restarts, the one after
    // generates.
    {
        Replay r{failures};
        r.step(afw_fresh(600, 0), "afw miss 600");
        r.step(afw_po(600), "afw miss po0");
        auto d = r.step(afw_fresh(601, 1), "afw miss 601");
        expect(d.action == Action::GENERATE, "afw miss: generating");
        r.step(afw_po(601), "afw miss po1");
        d = r.step(afw_miss(602, 0), "afw miss 602 (warp missed)");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0 && d.show_generated == 0,
               "afw miss: a warp miss breaks the chain, nothing dispatched");
        d = r.step(afw_po(602), "afw miss po2");
        expect(d.action == Action::SHOW_REAL && !d.chain_break && d.dispatch == 0,
               "afw miss: the present-only frame after it is just real");
        d = r.step(afw_miss(603, 1), "afw miss 603 (missed again)");
        expect(d.action == Action::SHOW_REAL && !d.chain_break && d.dispatch == 0,
               "afw miss: a second miss with no history left breaks nothing");
        auto st = r.s.consume_stats();
        expect(st.warp_breaks == 1 && st.chain_breaks == 1, "afw miss: one warp break counted");
        d = r.step(afw_fresh(604, 0), "afw miss 604");
        expect(d.action == Action::RESET && d.reset == 0b11 && !d.chain_break, "afw miss: next warped fresh restarts");
        r.step(afw_po(604), "afw miss po4");
        d = r.step(afw_fresh(605, 1), "afw miss 605");
        expect(d.action == Action::GENERATE, "afw miss: generates again");
        st = r.s.consume_stats();
        expect(st.warp_breaks == 0, "afw miss: no further warp breaks");
    }

    // The same eye on every fresh frame (a frame number that also counts the
    // skipped ticks: parity picks the same eye every time, nothing reaches the
    // other eye but warps of it): never generates, the streak grows for the
    // session latch; alternation again generates and clears the streak.
    {
        Replay r{failures};
        bool generated = false;
        for (uint32_t k = 0; k < 10; ++k) {
            const uint32_t f = 700 + 2 * k;
            generated |= r.step(afw_fresh(f, 0), "afw same eye fresh").action == Action::GENERATE;
            r.step(afw_po(f), "afw same eye po");
        }
        expect(!generated && r.s.same_eye_streak() == 9, "afw same eye: never generates, streak counts the repeats");
        const auto st = r.s.consume_stats();
        expect(st.same_eye == 9 && st.dispatches == 20, "afw same eye: stats");
        auto d = r.step(afw_fresh(720, 1), "afw same eye 720 (other eye)");
        expect(d.action == Action::GENERATE && r.s.same_eye_streak() == 0,
               "afw same eye: an alternating fresh frame generates and clears the streak");
    }

    // One repeated eye mid-chain (a stalled frame number): that fresh frame
    // restarts both eyes, the next alternating one generates.
    {
        Replay r{failures};
        r.step(afw_fresh(800, 0), "afw repeat 800");
        r.step(afw_po(800), "afw repeat po0");
        auto d = r.step(afw_fresh(801, 1), "afw repeat 801");
        expect(d.action == Action::GENERATE, "afw repeat: generating");
        r.step(afw_po(801), "afw repeat po1");
        d = r.step(afw_fresh(802, 1), "afw repeat 802 (same eye)");
        expect(d.action == Action::RESET && d.reset == 0b11 && d.chain_break && d.show_generated == 0 &&
                   r.s.same_eye_streak() == 1,
               "afw repeat: the same eye twice restarts and shows real");
        r.step(afw_po(802), "afw repeat po2");
        d = r.step(afw_fresh(803, 0), "afw repeat 803");
        expect(d.action == Action::GENERATE && r.s.same_eye_streak() == 0, "afw repeat: alternation generates again");
    }

    // AFW re-enters its warmup window (resolution change / method switch: the
    // engine runs synchronized AFR, frame generation is disarmed), then
    // engages again: one break at the disarm, real full-rate pairs while
    // disarmed and while the health measures (cadence off), a restart when the
    // skip runs again, then generation.
    {
        Replay r{failures};
        fg::NativeHealth h{};
        for (uint32_t i = 0; i < fg::NativeHealth::kNeedStart; ++i) {
            h.on_fresh(true, false, false);
        }
        expect(h.ready(), "afw warmup: ready before");
        r.step(afw_fresh(900, 0), "afw warmup 900");
        r.step(afw_po(900), "afw warmup po0");
        auto d = r.step(afw_fresh(901, 1), "afw warmup 901");
        expect(d.action == Action::GENERATE, "afw warmup: generating");
        // Warmup window: disarmed (the compositor's plain path also resets the health).
        bool any_dispatch = false;
        bool breaks_after_first = false;
        for (uint32_t k = 0; k < 6; ++k) {
            auto off = afw_fresh(902 + k, (int)((902 + k) & 1u));
            off.armed = false;
            off.cadence_on = false;
            d = r.step(off, "afw warmup disarmed");
            any_dispatch |= d.dispatch != 0;
            if (k == 0) {
                expect(d.action == Action::RESET && d.chain_break, "afw warmup: the disarm breaks once");
            } else {
                breaks_after_first |= d.chain_break;
            }
        }
        h.reset();
        expect(!any_dispatch && !breaks_after_first, "afw warmup: nothing dispatched or broken while disarmed");
        // Engaged again, the skip not running yet: the health measures at full rate.
        uint32_t f = 908;
        while (!h.ready()) {
            auto in = afw_fresh(f, (int)(f & 1u));
            in.cadence_on = false;
            d = r.step(in, "afw warmup measuring");
            expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "afw warmup: full rate while measuring");
            h.on_fresh(true, false, false);
            ++f;
        }
        expect(f == 908 + fg::NativeHealth::kNeedStart, "afw warmup: the health needs its streak again");
        d = r.step(afw_fresh(f, (int)(f & 1u)), "afw warmup cadence on");
        expect(d.action == Action::RESET && d.reset == 0b11, "afw warmup: the skip runs again, restart");
        r.step(afw_po(f), "afw warmup po");
        ++f;
        d = r.step(afw_fresh(f, (int)(f & 1u)), "afw warmup generates");
        expect(d.action == Action::GENERATE, "afw warmup: generates after re-engaging");
    }

    // Disarm while a skip is pending: the warp misses on a fresh frame while the
    // skip runs. The present thread drops the health at once (back to full-rate
    // plain AFW), so the skip already armed for the next tick is dropped by the
    // game thread instead of executed; the scheduler breaks the chain on the
    // miss and shows real pairs until the warp engages and the health is ready
    // again (a doubled streak).
    {
        Replay r{failures};
        fg::NativeSkipGate gate{};
        fg::NativeHealth h{};
        for (uint32_t i = 0; i < fg::NativeHealth::kNeedStart; ++i) {
            h.on_fresh(true, false, false);
        }
        expect(gate.after_draw(h.ready(), fg::SkipKind::TICK) == fg::SkipKind::TICK, "afw gate: a draw arms the skip");
        auto d = r.step(afw_fresh(1000, 0), "afw gate 1000");
        h.on_fresh(true, false, true);
        expect(gate.consume(fg::SkipKind::TICK, h.ready()), "afw gate: the tick after the draw is skipped");
        r.step(afw_po(1000), "afw gate po0");
        gate.after_draw(h.ready(), fg::SkipKind::TICK);
        d = r.step(afw_fresh(1001, 1), "afw gate 1001");
        expect(d.action == Action::GENERATE, "afw gate: generating");
        h.on_fresh(true, true, true);
        expect(gate.consume(fg::SkipKind::TICK, h.ready()), "afw gate: skipped");
        r.step(afw_po(1001), "afw gate po1");
        expect(gate.after_draw(h.ready(), fg::SkipKind::TICK) == fg::SkipKind::TICK, "afw gate: next skip pending");

        // The next fresh frame's warp misses.
        d = r.step(afw_miss(1002, 0), "afw gate 1002 (warp missed)");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "afw gate: the miss breaks the chain");
        h.on_hard_miss();
        expect(!h.ready() && h.need() == fg::NativeHealth::kNeedStart * 2 && !h.last_drop_idle(),
               "afw gate: a warp miss stops the skip at once and doubles the streak");
        expect(!gate.consume(fg::SkipKind::TICK, h.ready()) && gate.cancelled() == 1 && gate.skipped() == 2,
               "afw gate: the pending skip is dropped, the tick runs");
        expect(gate.after_draw(h.ready(), fg::SkipKind::TICK) == fg::SkipKind::NONE, "afw gate: nothing arms meanwhile");

        // Plain AFW until the warp engages again (disarmed), then measuring.
        auto off = afw_fresh(1003, 1);
        off.armed = false;
        off.cadence_on = false;
        d = r.step(off, "afw gate disarmed 1003");
        expect(d.action == Action::SHOW_REAL && !d.chain_break && d.dispatch == 0,
               "afw gate: disarmed after the miss, nothing left to break");
        uint32_t f = 1004;
        for (uint32_t i = 0; i < fg::NativeHealth::kNeedStart * 2; ++i, ++f) {
            auto in = afw_fresh(f, (int)(f & 1u));
            in.cadence_on = false;
            r.step(in, "afw gate measuring");
            h.on_fresh(true, false, false);
        }
        expect(h.ready(), "afw gate: ready after the doubled streak");
        d = r.step(afw_fresh(f, (int)(f & 1u)), "afw gate cadence on");
        expect(d.action == Action::RESET && d.reset == 0b11, "afw gate: restart");
        r.step(afw_po(f), "afw gate po2");
        ++f;
        d = r.step(afw_fresh(f, (int)(f & 1u)), "afw gate generates");
        expect(d.action == Action::GENERATE, "afw gate: generates again");
        const auto st = r.s.consume_stats();
        expect(st.warp_breaks == 1, "afw gate: one warp break");

        // on_hard_miss while not ready only restarts the streak.
        fg::NativeHealth h2{};
        h2.on_fresh(true, false, false);
        h2.on_hard_miss();
        for (uint32_t i = 0; i < fg::NativeHealth::kNeedStart - 1; ++i) {
            h2.on_fresh(true, false, false);
        }
        expect(!h2.ready() && h2.need() == fg::NativeHealth::kNeedStart && h2.transitions() == 0,
               "afw health: a miss before ready restarts the streak only");
        h2.on_fresh(true, false, false);
        expect(h2.ready(), "afw health: ready after a full streak");
    }

    // The method stays AFW but a fresh frame without its rendered eye's record
    // (or with the warp ingested but no record) is no evidence either.
    {
        Replay r{failures};
        r.step(afw_fresh(1100, 0), "afw norec 1100");
        r.step(afw_po(1100), "afw norec po0");
        r.step(afw_fresh(1101, 1), "afw norec 1101");
        r.step(afw_po(1101), "afw norec po1");
        auto in = afw_fresh(1102, 0);
        in.record_valid = false;
        auto d = r.step(in, "afw norec 1102");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "afw norec: no record breaks");
        const auto st = r.s.consume_stats();
        expect(st.warp_breaks == 0, "afw norec: not a warp break");
    }
}

void test_resets(int& failures) {
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };

    // 10a. request_reset under AFR: each eye's next dispatch restarts once.
    {
        Replay r{failures};
        r.step(afr(10, 0), "afr reset 10");
        r.step(afr(11, 1), "afr reset 11");
        r.step(afr(12, 0), "afr reset 12");
        r.step(afr(13, 1), "afr reset 13");
        r.s.request_reset();
        auto d = r.step(afr(14, 0), "afr reset 14");
        expect(d.action == Action::RESET && d.reset == 0b01 && d.chain_break, "afr reset: left restarts");
        d = r.step(afr(15, 1), "afr reset 15");
        expect(d.action == Action::RESET && d.reset == 0b10, "afr reset: right restarts");
        d = r.step(afr(16, 0), "afr reset 16");
        expect(d.action == Action::GENERATE && d.reset == 0, "afr reset: then generates");
        d = r.step(afr(17, 1), "afr reset 17");
        expect(d.action == Action::GENERATE && d.reset == 0, "afr reset: both eyes generate again");
    }

    // 10b. request_reset under Native.
    {
        Replay r{failures};
        r.step(native_fresh(100), "native reset 100");
        r.step(native_po(100), "native reset po0");
        r.step(native_fresh(101), "native reset 101");
        r.s.request_reset();
        auto d = r.step(native_po(101), "native reset po1");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "native reset: discarded at the next present");
        d = r.step(native_fresh(102), "native reset 102");
        expect(d.action == Action::RESET && d.reset == 0b11 && !d.chain_break, "native reset: next fresh restarts");
        r.step(native_po(102), "native reset po2");
        d = r.step(native_fresh(103), "native reset 103");
        expect(d.action == Action::GENERATE, "native reset: then generates");
    }

    // 10c. Method switch Synced -> Native.
    {
        Replay r{failures};
        r.step(synced_held(10), "switch h0");
        r.step(synced_pair(11), "switch p0");
        r.step(synced_held(12), "switch h1");
        r.step(synced_pair(13), "switch p1");
        auto d = r.step(native_fresh(14), "switch native 14");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0b11 && d.reset == 0b11,
               "switch: chain break + restarted dispatch");
        r.step(native_po(14), "switch po");
        d = r.step(native_fresh(15), "switch native 15");
        expect(d.action == Action::GENERATE, "switch: native generates after its own proof");
    }

    // 10d. Disarm and re-arm.
    {
        Replay r{failures};
        r.step(native_fresh(100), "disarm 100");
        r.step(native_po(100), "disarm po0");
        r.step(native_fresh(101), "disarm 101");
        auto off = native_po(101);
        off.armed = false;
        auto d = r.step(off, "disarm off 1");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "disarm: one RESET");
        off = native_fresh(102);
        off.armed = false;
        d = r.step(off, "disarm off 2");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "disarm: then real, no dispatch");
        d = r.step(native_fresh(103), "rearm 103");
        expect(d.action == Action::RESET && d.reset == 0b11, "rearm: restart dispatch");
    }

    // 10e. Leaving synced (the method stays, the pair lock goes).
    {
        Replay r{failures};
        r.step(synced_held(10), "leave h0");
        r.step(synced_pair(11), "leave p0");
        r.step(synced_held(12), "leave h1");
        r.step(synced_pair(13), "leave p1");
        auto in = synced_pair(14);
        in.synced_pair = false;
        auto d = r.step(in, "leave unsynced 1");
        expect(d.action == Action::RESET && d.chain_break && d.dispatch == 0, "leave: chain break");
        d = r.step(in, "leave unsynced 2");
        expect(d.action == Action::SHOW_REAL && d.dispatch == 0, "leave: then real");
    }
}

void test_monotonic_and_factor(int& failures) {
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };

    // 11. One long replay across everything: the Replay invariants enforce
    // consecutive per-eye IDs through resets, disarm and method switches.
    {
        Replay r{failures};
        uint32_t f = 1000;
        for (int k = 0; k < 4; ++k) {
            r.step(synced_held(f++), "long synced h");
            r.step(synced_pair(f++), "long synced p");
        }
        r.step(synced_single(f++, 0), "long static");
        r.step(synced_naive(f++, 0b11, 7), "long overflow");
        for (int k = 0; k < 6; ++k) {
            r.step(afr(f, (int)(f & 1u)), "long afr");
            ++f;
        }
        r.s.request_reset();
        for (int k = 0; k < 4; ++k) {
            r.step(afr(f, (int)(f & 1u)), "long afr after reset");
            ++f;
        }
        for (int k = 0; k < 4; ++k) {
            r.step(native_fresh(f), "long native");
            r.step(native_po(f++), "long native po");
        }
        auto off = native_fresh(f++);
        off.armed = false;
        r.step(off, "long disarm");
        for (int k = 0; k < 3; ++k) {
            r.step(native_fresh(f, Method::AFW), "long afw");
            r.step(native_po(f++, Method::AFW), "long afw po");
        }
        for (int k = 0; k < 3; ++k) {
            r.step(synced_held(f++, 7), "long synced again h");
            r.step(synced_pair(f++, 7), "long synced again p");
        }

        // synced 4 pairs (8 eye dispatches) + afr 6 + 4 (5 each eye) +
        // native 4 fresh (8) + afw 3 fresh (6) + synced 3 pairs (6).
        expect(r.dispatched[0] == 4 + 5 + 4 + 3 + 3 && r.dispatched[1] == 4 + 5 + 4 + 3 + 3,
               "long: per-eye dispatch counts");
        expect(r.last_id[0] == r.dispatched[0] && r.last_id[1] == r.dispatched[1],
               "long: frame IDs never reset (one per dispatch, from 1)");
        const auto st = r.s.consume_stats();
        expect(st.dispatches == r.dispatched[0] + r.dispatched[1], "long: stats count every eye dispatch");
        expect(st.generated + st.real == st.presents, "long: every present is generated or real");
    }

    // 12. Generation factor as a parameter: Native at 3x shows both generated
    // frames; Synced and AFR (whose cadence is fixed at 2x) never generate.
    {
        Replay r{failures, 3};
        auto d = r.step(native_fresh(100), "x3 100");
        expect(d.action == Action::RESET, "x3: first fresh restarts");
        expect(r.step(native_po(100), "x3 po a").action == Action::SHOW_REAL, "x3: present-only before proof real");
        expect(r.step(native_po(100), "x3 po b").action == Action::SHOW_REAL, "x3: second present-only real");
        d = r.step(native_fresh(101), "x3 101");
        expect(d.action == Action::GENERATE && d.generated_index == 1 && d.dispatch == 0b11,
               "x3: fresh shows generated frame 1");
        d = r.step(native_po(101), "x3 po c");
        expect(d.action == Action::GENERATE && d.generated_index == 2 && d.dispatch == 0,
               "x3: present-only shows generated frame 2, no dispatch");
        d = r.step(native_po(101), "x3 po d");
        expect(d.action == Action::SHOW_REAL, "x3: last present-only shows real");
        d = r.step(native_fresh(102), "x3 102");
        expect(d.action == Action::GENERATE && d.generated_index == 1, "x3: steady");
    }
    {
        Replay r{failures, 3};
        bool generated = false;
        uint32_t dispatches = 0;
        for (uint32_t k = 0; k < 4; ++k) {
            generated |= r.step(synced_held(10 + 2 * k), "x3 synced h").action == Action::GENERATE;
            const auto d = r.step(synced_pair(11 + 2 * k), "x3 synced p");
            generated |= d.action == Action::GENERATE;
            dispatches += d.dispatch;
        }
        for (uint32_t n = 20; n < 28; ++n) {
            const auto d = r.step(afr(n, (int)(n & 1u)), "x3 afr");
            generated |= d.action == Action::GENERATE;
            dispatches += d.dispatch;
        }
        expect(!generated && dispatches == 0, "x3: synced and AFR never generate or dispatch");
    }
}
// Native Stereo Fix: the left eye's depth choice and the per-frame numbering of
// the DLSS evaluates that feeds its DLSS_PAIR source.
void test_nsf_left_depth(int& failures) {
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };
    using fg::NsfLeftDepth;

    // 13. Order: DSV split > DLSS pair > reprojection; nothing without the right
    // eye's depth (every source holds it at Present - no right eye, no left eye).
    {
        fg::NsfLeftDepthInput in{};
        in.right_ok = true;
        in.dsv_split_ok = true;
        in.dlss_pair_ok = true;
        in.reproject_ok = true;
        expect(fg::pick_nsf_left_depth(in) == NsfLeftDepth::DSV_SPLIT, "nsf: the DSV split wins");
        in.dsv_split_ok = false;
        expect(fg::pick_nsf_left_depth(in) == NsfLeftDepth::DLSS_PAIR, "nsf: then the DLSS pair");
        in.dlss_pair_ok = false;
        expect(fg::pick_nsf_left_depth(in) == NsfLeftDepth::REPROJECTED, "nsf: then the reprojection");
        in.reproject_ok = false;
        expect(fg::pick_nsf_left_depth(in) == NsfLeftDepth::NONE, "nsf: no copy, no reprojection pass = none");
        in.dlss_pair_ok = true;
        expect(fg::pick_nsf_left_depth(in) == NsfLeftDepth::DLSS_PAIR,
               "nsf: an exact copy needs no reprojection pass");
        in = fg::NsfLeftDepthInput{};
        in.dsv_split_ok = true;
        in.dlss_pair_ok = true;
        in.reproject_ok = true;
        expect(fg::pick_nsf_left_depth(in) == NsfLeftDepth::NONE, "nsf: no right eye depth = none, copies or not");
    }

    const auto evaluate = [](fg::EvaluatePairBook& b, uint32_t frame, bool copied = true) {
        const auto t = b.on_evaluate(frame);
        b.on_copied(t, copied);
        return t;
    };

    // 14. Exactly two evaluates in a frame: ordinals 0 (primary pass, left eye)
    // and 1 (capture pass, right eye) in one slot, both copied = a pair.
    {
        fg::EvaluatePairBook b{};
        expect(b.pair_slot(10) < 0 && b.count(10) == 0, "pairs: nothing recorded yet");
        const auto a = evaluate(b, 10);
        expect(a.ordinal == 0 && a.copy(), "pairs: first evaluate is ordinal 0 and copied");
        expect(b.pair_slot(10) < 0 && b.count(10) == 1, "pairs: one evaluate is no pair (yet)");
        const auto c = evaluate(b, 10);
        expect(c.ordinal == 1 && c.copy() && c.slot == a.slot, "pairs: second evaluate, same slot, copied");
        expect(b.pair_slot(10) == a.slot && b.count(10) == 2, "pairs: two evaluates = a pair");

        // A third evaluate of the same frame voids it (which one is which eye is
        // unknown) and is not copied.
        const auto x = evaluate(b, 10);
        expect(x.ordinal == 2 && !x.copy(), "pairs: a third evaluate is not copied");
        expect(b.pair_slot(10) < 0 && b.count(10) == 3, "pairs: three evaluates = no pair");
    }

    // 15. One evaluate per frame (only one pass uses DLSS) never pairs, and a
    // failed copy voids the frame.
    {
        fg::EvaluatePairBook b{};
        for (uint32_t f = 20; f < 26; ++f) {
            evaluate(b, f);
            expect(b.pair_slot(f) < 0 && b.count(f) == 1, "pairs: one evaluate per frame is never a pair");
        }
        evaluate(b, 30);
        evaluate(b, 30, false);
        expect(b.pair_slot(30) < 0 && b.count(30) == 2, "pairs: a failed second copy voids the pair");
        evaluate(b, 31, false);
        evaluate(b, 31);
        expect(b.pair_slot(31) < 0, "pairs: a failed first copy voids the pair");
    }

    // 16. Records rotate through kSlots frames (oldest reused): a frame stays
    // findable for kSlots - 1 newer frames, and a late evaluate of an older frame
    // that still has its record counts there (a third one voids it).
    {
        fg::EvaluatePairBook b{};
        for (uint32_t f = 100; f < 100 + fg::EvaluatePairBook::kSlots; ++f) {
            evaluate(b, f);
            evaluate(b, f);
        }
        bool all = true;
        for (uint32_t f = 100; f < 100 + fg::EvaluatePairBook::kSlots; ++f) {
            all = all && b.pair_slot(f) >= 0;
        }
        expect(all, "pairs: kSlots frames are all findable");
        evaluate(b, 200);
        expect(b.pair_slot(100) < 0 && b.count(100) == 0, "pairs: the oldest frame's record was reused");
        expect(b.pair_slot(101) >= 0, "pairs: the next one is still there");
        evaluate(b, 200);
        expect(b.pair_slot(200) >= 0, "pairs: the new frame pairs in the reused slot");
        evaluate(b, 101);
        expect(b.pair_slot(101) < 0 && b.count(101) == 3, "pairs: a late third evaluate voids an older frame");
        b.clear();
        expect(b.pair_slot(200) < 0 && b.count(200) == 0, "pairs: clear forgets everything");
    }

    // 17. Interleaved frames (an evaluate of the next frame before the second of
    // this one) keep separate records.
    {
        fg::EvaluatePairBook b{};
        const auto a0 = evaluate(b, 50);
        const auto b0 = evaluate(b, 51);
        const auto a1 = evaluate(b, 50);
        const auto b1 = evaluate(b, 51);
        expect(a0.slot == a1.slot && b0.slot == b1.slot && a0.slot != b0.slot, "pairs: one record per frame");
        expect(a1.ordinal == 1 && b1.ordinal == 1, "pairs: ordinals counted per frame");
        expect(b.pair_slot(50) >= 0 && b.pair_slot(51) >= 0, "pairs: both interleaved frames pair");
    }
}
} // namespace

int test_flat3d_framegen_scheduler() {
    int failures{};
    test_synced(failures);
    test_afr(failures);
    test_native(failures);
    test_native_cadence(failures);
    test_afw_cadence(failures);
    test_resets(failures);
    test_monotonic_and_factor(failures);
    test_nsf_left_depth(failures);
    return failures;
}
