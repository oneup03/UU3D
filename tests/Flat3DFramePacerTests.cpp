// Even Frame Pacing (Flat3DFramePacer.hpp): the Native cadence's real present
// held to half a pair period after the generated one. Replays synthetic
// cadences: a steady one where the hold does not move the pair period (not GPU
// bound), one where every held millisecond lengthens it (GPU bound), the caps,
// every case that must not hold, and the GPU lag compensation (when the GPU
// finishes each present, fed a few presents late by sequence number). Then the
// deferred Present: defer_for() and on_deferred_shown().
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <iostream>
#include <string>
#include "mods/vr/flat3d/Flat3DFramePacer.hpp"

namespace {
namespace fg = vrmod::flat3d::framegen;
using fg::FramePacer;
using fg::PresentKind;

struct Checker {
    int& failures;
    void expect(bool ok, const std::string& what) {
        if (!ok) {
            ++failures;
            std::cerr << "FAILED: frame pacer: " << what << '\n';
        }
    }
};

std::string ms(double s) {
    return std::to_string(s * 1000.0) + " ms";
}

// Drives a pacer the way the D3D12 component does: hold_for() before each
// present, on_present() with the time after the hold. defer: defer_for()
// instead (the deferred Present): the real present is made at its target from
// another thread, so nothing waits and the next generated present does not
// move (also when gpu_bound); it is shown at max(its call, gpu_free) and that
// is fed by on_deferred_shown() instead of on_gpu_done().
struct Sim {
    FramePacer p{};
    bool enabled{true};
    bool defer{false};
    double t{100.0};      // the next generated present (s)
    double last_po{-1.0}; // the last present-only present
    // The last pair.
    double hold{0.0};
    double g2r{0.0};
    double r2g{0.0};
    // Over the whole run.
    double max_hold{0.0};
    double max_hold_frac{0.0}; // hold / P
    int pairs{0};
    int first_held_pair{-1};
    int generated_holds{0}; // a non-zero hold asked for a GENERATED present
    // GPU completion: when gpu, the generated pair finishes on the GPU
    // lag_gen_ms after its Present call (the scene's command lists are ahead
    // of it); the real pair's command list is submitted BEFORE its hold and
    // takes lag_real_ms once the GPU is free of the generated pair, so a held
    // real present is usually done on the GPU before its Present call.
    // on_gpu_done() learns each completion gpu_delay presents later.
    bool gpu{false};
    double lag_gen_ms{0.0};
    double lag_real_ms{0.0};
    double gpu_free{0.0}; // when the GPU finished the last generated pair
    size_t gpu_delay{3};
    struct Pending {
        uint64_t seq;
        PresentKind kind;
        double t_present;
        double t_gpu;
        bool deferred;
    };
    std::deque<Pending> pending{};
    int deferred_presents{0};

    // tp: the Present call (after the hold, or the deferral's target); submit:
    // when the command list went to the GPU (before the hold / deferral).
    void present(double tp, PresentKind kind, double held, double submit, bool deferred = false) {
        p.on_present(tp, kind, true, held);
        if (deferred) {
            ++deferred_presents;
        }
        if (!gpu) {
            return;
        }
        double t_gpu = 0.0;
        if (kind == PresentKind::GENERATED) {
            t_gpu = submit + lag_gen_ms / 1000.0;
            gpu_free = t_gpu;
        } else if (deferred) {
            t_gpu = std::max(tp, gpu_free);
        } else {
            t_gpu = std::max(submit, gpu_free) + lag_real_ms / 1000.0;
        }
        pending.push_back({p.last_seq(), kind, tp, t_gpu, deferred});
        while (pending.size() > gpu_delay) {
            const auto s = pending.front();
            pending.pop_front();
            if (s.deferred) {
                p.on_deferred_shown(s.seq, s.t_present, s.t_gpu);
            } else {
                p.on_gpu_done(s.seq, s.kind, true, s.t_present, s.t_gpu);
            }
        }
    }

    // One pair: the generated present at t, the present-only present g2r_ms
    // later (held by the pacer), the next generated present r2g_ms after the
    // natural present-only time; gpu_bound: later by the hold too (every held
    // millisecond lengthens the pair period by the same amount).
    void pair(double g2r_ms, double r2g_ms, bool gpu_bound) {
        const double tg = t;
        if (p.hold_for(tg, PresentKind::GENERATED, true, enabled) != 0.0 ||
            p.defer_for(tg, PresentKind::GENERATED, true, enabled) != 0.0) {
            ++generated_holds;
        }
        present(tg, PresentKind::GENERATED, 0.0, tg);
        if (last_po >= 0.0) {
            r2g = tg - last_po;
        }

        const double natural = tg + g2r_ms / 1000.0;
        const double period_before = p.period();
        const double h = defer ? p.defer_for(natural, PresentKind::PRESENT_ONLY, true, enabled)
                               : p.hold_for(natural, PresentKind::PRESENT_ONLY, true, enabled);
        const double tp = natural + h;
        present(tp, PresentKind::PRESENT_ONLY, h, natural, defer && h > 0.0);

        hold = h;
        g2r = tp - tg;
        last_po = tp;
        max_hold = std::max(max_hold, h);
        if (h > 0.0 && period_before > 0.0) {
            max_hold_frac = std::max(max_hold_frac, h / period_before);
        }
        if (h > 0.0 && first_held_pair < 0) {
            first_held_pair = pairs;
        }
        ++pairs;
        t = natural + r2g_ms / 1000.0 + (gpu_bound && !defer ? h : 0.0);
    }

    void run(int n, double g2r_ms, double r2g_ms, bool gpu_bound) {
        for (int i = 0; i < n; ++i) {
            pair(g2r_ms, r2g_ms, gpu_bound);
        }
    }
};

bool near(double a, double b, double tol) {
    return std::abs(a - b) <= tol;
}

// n GPU samples of each kind with constant lags (seconds), attributed to the
// latest present (accepted: not from before a reset).
void feed_lags(FramePacer& p, double lag_gen, double lag_real, uint32_t n = FramePacer::kLagSamples) {
    for (uint32_t i = 0; i < n; ++i) {
        p.on_gpu_done(p.last_seq(), PresentKind::GENERATED, true, 1.0, 1.0 + lag_gen);
        p.on_gpu_done(p.last_seq(), PresentKind::PRESENT_ONLY, true, 1.0, 1.0 + lag_real);
    }
}

// A pacer that has learned cadence g2r_ms / r2g_ms (not GPU bound) and just
// took a generated present at *t_gen.
Sim learned(double g2r_ms, double r2g_ms, double* t_gen) {
    Sim s{};
    s.run(100, g2r_ms, r2g_ms, false);
    s.p.on_present(s.t, PresentKind::GENERATED, true);
    *t_gen = s.t;
    return s;
}

// The measured Jedi Survivor cadence (generated -> real 12 ms, real ->
// generated 20 ms), the period not reacting to the hold: a 4 ms hold makes
// both intervals 16 ms.
void test_steady(Checker& c) {
    Sim s{};
    s.run(300, 12.0, 20.0, false);
    c.expect(near(s.g2r, s.r2g, 0.0005), "steady: intervals equal within 0.5 ms (" + ms(s.g2r) + " / " + ms(s.r2g) + ")");
    c.expect(near(s.hold, 0.004, 0.0002), "steady: the hold is 4 ms (" + ms(s.hold) + ")");
    c.expect(near(s.p.period(), 0.032, 0.0002), "steady: P is 32 ms (" + ms(s.p.period()) + ")");
    c.expect(s.first_held_pair >= (int)FramePacer::kStablePairs,
             "steady: no hold before 8 stable pairs (first held pair " + std::to_string(s.first_held_pair) + ")");
    c.expect(s.first_held_pair >= 0 && s.first_held_pair <= (int)FramePacer::kStablePairs + 1,
             "steady: holds as soon as 8 pairs are stable");
    c.expect(s.generated_holds == 0, "steady: never a hold for a generated present");
    c.expect(near(s.p.gen_to_real(), 0.016, 0.0005) && near(s.p.real_to_gen(), 0.016, 0.0005),
             "steady: the smoothed intervals follow the held cadence");

    // The window: the average hold per real present.
    Sim w{};
    w.run(50, 12.0, 20.0, false);
    w.p.consume_window();
    w.run(100, 12.0, 20.0, false);
    const auto win = w.p.consume_window();
    c.expect(win.eligible == 100 && win.held == 100, "window: every real present counted and held");
    c.expect(near(win.avg_hold_s(), 0.004, 0.0002), "window: average hold 4 ms (" + ms(win.avg_hold_s()) + ")");
    c.expect(w.p.consume_window().eligible == 0, "window: consumed");
}

// GPU bound: every held millisecond lengthens the pair period by as much. The
// hold settles where both intervals are equal (12 + h = 20 -> h = 8 ms, P =
// 40 ms) and stays under the caps on the way.
void test_gpu_bound(Checker& c) {
    Sim s{};
    s.run(600, 12.0, 20.0, true);
    c.expect(near(s.g2r, s.r2g, 0.0005), "gpu bound: balanced (" + ms(s.g2r) + " / " + ms(s.r2g) + ")");
    c.expect(near(s.hold, 0.008, 0.0003), "gpu bound: settles at an 8 ms hold (" + ms(s.hold) + ")");
    c.expect(near(s.p.period(), 0.040, 0.0005), "gpu bound: P settles at 40 ms (" + ms(s.p.period()) + ")");
    c.expect(s.max_hold <= FramePacer::kMaxHoldS + 1e-12, "gpu bound: never over 25 ms");
    c.expect(s.max_hold_frac <= FramePacer::kMaxHoldFrac + 1e-9, "gpu bound: never over 0.6 P");

    // Uneven (generated -> real 4 ms of a 32 ms pair): balancing needs a 24 ms
    // hold (P 56 ms), within the caps.
    Sim u{};
    u.run(600, 4.0, 28.0, true);
    c.expect(near(u.hold, 0.024, 0.0005), "gpu bound, uneven: settles at a 24 ms hold (" + ms(u.hold) + ")");
    c.expect(near(u.g2r, u.r2g, 0.0005), "gpu bound, uneven: balanced (" + ms(u.g2r) + " / " + ms(u.r2g) + ")");

    // Very uneven (2 ms of a 52 ms pair): balancing would need a 48 ms hold
    // (P 100 ms). The cap holds it at 25 ms, P at 77 ms.
    Sim v{};
    v.run(600, 2.0, 50.0, true);
    c.expect(near(v.hold, FramePacer::kMaxHoldS, 1e-9), "gpu bound, very uneven: at the 25 ms cap (" + ms(v.hold) + ")");
    c.expect(v.max_hold <= FramePacer::kMaxHoldS + 1e-12, "gpu bound, very uneven: never over the cap");
    c.expect(v.max_hold_frac <= FramePacer::kMaxHoldFrac + 1e-9, "gpu bound, very uneven: never over 0.6 P");
    c.expect(v.p.period() <= 0.077 + 0.0005, "gpu bound, very uneven: P bounded at 77 ms (" + ms(v.p.period()) + ")");
    c.expect(near(v.g2r, 0.027, 0.0005) && near(v.r2g, 0.050, 0.0005),
             "gpu bound, very uneven: 27 / 50 ms at the cap (" + ms(v.g2r) + " / " + ms(v.r2g) + ")");
}

void test_caps(Checker& c) {
    // Without a lag compensation the wanted hold stays below P / 2, so only the
    // absolute cap can bind. 25 ms: a 64 ms pair, generated -> real 4 ms: 28 ms wanted.
    Sim l{};
    l.run(100, 4.0, 60.0, false);
    c.expect(near(l.hold, FramePacer::kMaxHoldS, 1e-9), "cap: 25 ms (" + ms(l.hold) + ")");
    c.expect(near(l.hold, (std::min)(FramePacer::kMaxHoldS, FramePacer::kMaxHoldFrac * l.p.period()), 1e-9),
             "cap: 25 ms is below 0.6 P here");

    // 0.6 P: a 16 ms pair, generated -> real 1 ms, the generated pair 5 ms later
    // on the GPU than the real one: 7 + 5 = 12 ms wanted, 9.6 ms allowed.
    {
        double tg = 0.0;
        Sim s = learned(1.0, 15.0, &tg);
        feed_lags(s.p, 0.006, 0.001);
        const double h = s.p.hold_for(tg + 0.001, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(h, 0.6 * s.p.period(), 1e-9), "cap: 0.6 P (" + ms(h) + ")");
    }

    // 25 ms with a compensation: a 64 ms pair, 4 ms, +10 ms lag difference: 38 ms wanted.
    {
        double tg = 0.0;
        Sim s = learned(4.0, 60.0, &tg);
        feed_lags(s.p, 0.012, 0.002);
        const double h = s.p.hold_for(tg + 0.004, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(h, FramePacer::kMaxHoldS, 1e-9), "cap: 25 ms with the lag compensation (" + ms(h) + ")");
    }

    // Already even: nothing under 0.3 ms is held.
    Sim e{};
    e.run(100, 16.0, 16.0, false);
    c.expect(e.max_hold == 0.0, "even cadence: no hold");
    Sim n{};
    n.run(100, 15.8, 16.2, false);
    c.expect(n.max_hold == 0.0, "0.2 ms off: below the minimum, no hold");
    Sim m{};
    m.run(100, 15.5, 16.5, false);
    c.expect(near(m.hold, 0.0005, 1e-6), "0.5 ms off: held (" + ms(m.hold) + ")");
}

void test_no_hold(Checker& c) {
    // The option off: never a hold, the intervals are measured all the same.
    {
        Sim s{};
        s.enabled = false;
        s.run(100, 12.0, 20.0, false);
        c.expect(s.max_hold == 0.0, "off: no hold");
        c.expect(near(s.p.gen_to_real(), 0.012, 1e-6) && near(s.p.real_to_gen(), 0.020, 1e-6),
                 "off: intervals measured (" + ms(s.p.gen_to_real()) + " / " + ms(s.p.real_to_gen()) + ")");
        c.expect(s.p.ready(), "off: the cadence is still learned");
        const auto w = s.p.consume_window();
        c.expect(w.eligible == 100 && w.held == 0 && w.avg_hold_s() == 0.0, "off: window counts, no hold");
    }

    // Before 8 stable pairs.
    {
        Sim s{};
        s.run((int)FramePacer::kStablePairs, 12.0, 20.0, false);
        c.expect(s.max_hold == 0.0 && !s.p.ready(), "fewer than 8 stable pairs: no hold");
    }

    // A 300 ms gap: everything starts over.
    {
        Sim s{};
        s.run(50, 12.0, 20.0, false);
        c.expect(s.hold > 0.0, "gap: holding before it");
        s.t = s.last_po + 0.300;
        s.pair(12.0, 20.0, false);
        c.expect(s.hold == 0.0 && !s.p.ready(), "gap: no hold after a 300 ms gap");
        s.run(5, 12.0, 20.0, false);
        c.expect(s.hold == 0.0, "gap: still learning");
        s.run(20, 12.0, 20.0, false);
        c.expect(s.hold > 0.0, "gap: holding again once stable");

        // The real present itself 300 ms after the generated one.
        Sim g{};
        g.run(50, 12.0, 20.0, false);
        g.p.on_present(g.t, PresentKind::GENERATED, true);
        c.expect(g.p.hold_for(g.t + 0.300, PresentKind::PRESENT_ONLY, true, true) == 0.0,
                 "gap: no hold for a real present 300 ms late");
    }

    // A REAL present (a fresh frame shown real): the cadence broke.
    {
        Sim s{};
        s.run(50, 12.0, 20.0, false);
        s.p.on_present(s.t, PresentKind::REAL, true);
        s.t += 0.016;
        s.pair(12.0, 20.0, false);
        c.expect(s.hold == 0.0 && !s.p.ready(), "after a REAL present: no hold");

        // A REAL present right after the generated one is never held either.
        Sim r{};
        r.run(50, 12.0, 20.0, false);
        r.p.on_present(r.t, PresentKind::GENERATED, true);
        c.expect(r.p.hold_for(r.t + 0.012, PresentKind::REAL, true, true) == 0.0, "a REAL present is not held");
    }

    // A GENERATED present is never held (also checked on every pair above).
    {
        Sim s{};
        s.run(50, 12.0, 20.0, false);
        c.expect(s.generated_holds == 0, "generated presents: no hold");
        c.expect(s.p.hold_for(s.t, PresentKind::GENERATED, true, true) == 0.0, "generated present: no hold");
    }

    // Generation not active: no hold, and the state is gone.
    {
        Sim s{};
        s.run(50, 12.0, 20.0, false);
        s.p.on_present(s.t, PresentKind::GENERATED, true);
        c.expect(s.p.hold_for(s.t + 0.012, PresentKind::PRESENT_ONLY, false, true) == 0.0, "not generating: no hold");
        s.p.on_present(s.t + 0.012, PresentKind::PRESENT_ONLY, false);
        c.expect(!s.p.ready() && s.p.period() == 0.0, "not generating: reset");
    }

    // The cadence broken: two generated presents in a row, two present-only.
    {
        Sim s{};
        s.run(50, 12.0, 20.0, false);
        s.p.on_present(s.t, PresentKind::GENERATED, true);
        s.p.on_present(s.t + 0.016, PresentKind::GENERATED, true);
        c.expect(!s.p.ready(), "doubled generated present: reset");
        Sim d{};
        d.run(50, 12.0, 20.0, false);
        d.p.on_present(d.t, PresentKind::PRESENT_ONLY, true);
        c.expect(!d.p.ready(), "doubled present-only present: reset");
    }
}

// An outlier is ignored; a frame rate that changes for good (more than 2x) is
// learned again from the new pairs.
void test_period_band(Checker& c) {
    Sim s{};
    s.run(50, 12.0, 20.0, false);
    // One long pair (100 ms) inside the gap limit: ignored, P stays.
    s.pair(12.0, 88.0, false);
    s.pair(12.0, 20.0, false); // the 100 ms sample arrives with this generated present
    c.expect(near(s.p.period(), 0.032, 0.0002), "outlier: P unchanged (" + ms(s.p.period()) + ")");
    c.expect(s.hold == 0.0, "outlier: no hold right after it");
    s.run(20, 12.0, 20.0, false);
    c.expect(s.hold > 0.0, "outlier: holding again");

    // The frame rate drops to an 80 ms pair for good.
    s.run(200, 12.0, 68.0, false);
    c.expect(near(s.p.period(), 0.080, 0.0005), "new frame rate: P learned again (" + ms(s.p.period()) + ")");
    c.expect(near(s.hold, FramePacer::kMaxHoldS, 1e-9), "new frame rate: holding (at the cap)");
}

// The hold moves by lag_generated - lag_real once both lags have 8 samples.
void test_lag_compensation(Checker& c) {
    // Fed by hand: 12 / 20 ms (4 ms hold), the generated pair 5 ms after its
    // Present on the GPU, the real one 1 ms: 4 + 4 = 8 ms.
    {
        double tg = 0.0;
        Sim s = learned(12.0, 20.0, &tg);
        const auto hold = [&] { return s.p.hold_for(tg + 0.012, PresentKind::PRESENT_ONLY, true, true); };
        c.expect(near(hold(), 0.004, 1e-9), "lag: 4 ms before any GPU sample (" + ms(hold()) + ")");
        feed_lags(s.p, 0.005, 0.001, FramePacer::kLagSamples - 1);
        c.expect(!s.p.lag_ready() && near(hold(), 0.004, 1e-9),
                 "lag: no compensation with 7 samples (" + ms(hold()) + ")");
        feed_lags(s.p, 0.005, 0.001, 1);
        c.expect(s.p.lag_ready(), "lag: ready with 8 samples of each");
        c.expect(near(s.p.lag_gen(), 0.005, 1e-9) && near(s.p.lag_real(), 0.001, 1e-9), "lag: both lags measured");
        c.expect(near(hold(), 0.008, 1e-9), "lag: hold shifted by 4 ms (" + ms(hold()) + ")");
    }

    // 8 generated samples alone are not enough.
    {
        double tg = 0.0;
        Sim s = learned(12.0, 20.0, &tg);
        for (uint32_t i = 0; i < 20; ++i) {
            s.p.on_gpu_done(s.p.last_seq(), PresentKind::GENERATED, true, 1.0, 1.005);
        }
        c.expect(!s.p.lag_ready() &&
                     near(s.p.hold_for(tg + 0.012, PresentKind::PRESENT_ONLY, true, true), 0.004, 1e-9),
                 "lag: one kind alone does not compensate");
    }

    // Replayed (samples three presents late): the generated pair is done on
    // the GPU 5 ms after its Present call, the real pair's 1 ms of work is
    // submitted before the hold and so is done before its Present call (lag 0).
    // The real present is held until 16 ms after the generated pair is SHOWN:
    // presents 21 / 11 ms, shown 16 / 16 ms.
    {
        Sim s{};
        s.gpu = true;
        s.lag_gen_ms = 5.0;
        s.lag_real_ms = 1.0;
        s.run(300, 12.0, 20.0, false);
        c.expect(near(s.hold, 0.009, 0.0002), "lag replay: a 9 ms hold (" + ms(s.hold) + ")");
        c.expect(near(s.g2r, 0.021, 0.0002) && near(s.r2g, 0.011, 0.0002),
                 "lag replay: presents 21 / 11 ms (" + ms(s.g2r) + " / " + ms(s.r2g) + ")");
        c.expect(near(s.p.lag_gen(), 0.005, 0.0001) && near(s.p.lag_real(), 0.0, 0.0001),
                 "lag replay: lags 5 / 0 ms (" + ms(s.p.lag_gen()) + " / " + ms(s.p.lag_real()) + ")");
        c.expect(s.p.has_gpu(), "lag replay: GPU intervals measured");
        c.expect(near(s.p.gpu_gen_to_real(), 0.016, 0.0003) && near(s.p.gpu_real_to_gen(), 0.016, 0.0003),
                 "lag replay: shown 16 / 16 ms (" + ms(s.p.gpu_gen_to_real()) + " / " +
                     ms(s.p.gpu_real_to_gen()) + ")");
    }

    // The same with the option off: nothing is held, and the log shows what the
    // display gets. The real pair's Present call comes 12 ms after the generated
    // one but is shown only 7 ms after it (5 ms lag against 0): 7 / 25 ms.
    {
        Sim s{};
        s.enabled = false;
        s.gpu = true;
        s.lag_gen_ms = 5.0;
        s.lag_real_ms = 0.0;
        s.run(300, 12.0, 20.0, false);
        c.expect(s.max_hold == 0.0, "lag replay (off): never held");
        c.expect(near(s.p.gpu_gen_to_real(), 0.007, 0.0003) && near(s.p.gpu_real_to_gen(), 0.025, 0.0003),
                 "lag replay (off): shown 7 / 25 ms (" + ms(s.p.gpu_gen_to_real()) + " / " +
                     ms(s.p.gpu_real_to_gen()) + ")");
    }

    // The GPU is still on the generated pair when the real one is submitted
    // (done 15 ms after its Present call, the real present comes at 12 ms):
    // unheld, the real pair is shown right behind it. Held 19 ms (below the
    // 0.6 P = 19.2 ms cap) it is shown 16 ms after the generated pair.
    {
        Sim s{};
        s.gpu = true;
        s.lag_gen_ms = 15.0;
        s.lag_real_ms = 1.0;
        s.run(400, 12.0, 20.0, false);
        c.expect(near(s.hold, 0.019, 0.0003), "lag replay (busy GPU): a 19 ms hold (" + ms(s.hold) + ")");
        c.expect(near(s.p.gpu_gen_to_real(), 0.016, 0.0004) && near(s.p.gpu_real_to_gen(), 0.016, 0.0004),
                 "lag replay (busy GPU): shown 16 / 16 ms (" + ms(s.p.gpu_gen_to_real()) + " / " +
                     ms(s.p.gpu_real_to_gen()) + ")");
    }

    // A negative difference (the real pair later on the GPU) shortens the hold.
    {
        double tg = 0.0;
        Sim s = learned(12.0, 20.0, &tg);
        feed_lags(s.p, 0.0, 0.002);
        const double h = s.p.hold_for(tg + 0.012, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(h, 0.002, 1e-9), "lag: a later real pair shortens the hold (" + ms(h) + ")");
    }

    // The compensation is clamped to +P / 2: 16 / 16 ms (P 32 ms, no hold), a
    // 30 ms lag difference counts as 16 ms (a 16 ms hold, below 0.6 P = 19.2 ms).
    {
        double tg = 0.0;
        Sim s = learned(16.0, 16.0, &tg);
        feed_lags(s.p, 0.032, 0.002);
        const double h = s.p.hold_for(tg + 0.016, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(h, 0.016, 1e-9), "lag: compensation clamped to P / 2 (" + ms(h) + ")");
        // (The -P / 2 clamp cannot show in a hold: P / 2 - P / 2 - (now - t_generated) <= 0.)
    }
}

// Which GPU samples count.
void test_gpu_samples(Checker& c) {
    // A sample of a present from before a reset is ignored; one after is not.
    {
        Sim s{};
        s.run(20, 12.0, 20.0, false);
        const uint64_t before = s.p.last_seq();
        s.p.reset();
        s.p.on_gpu_done(before, PresentKind::GENERATED, true, 1.0, 1.005);
        c.expect(s.p.lag_gen() == 0.0, "gpu: a sample from before the reset is ignored");
        s.p.on_present(s.t, PresentKind::GENERATED, true);
        s.p.on_gpu_done(s.p.last_seq(), PresentKind::GENERATED, true, 1.0, 1.005);
        c.expect(near(s.p.lag_gen(), 0.005, 1e-12), "gpu: a sample after the reset counts");
        // A reset inside on_present (a REAL present) also voids the earlier ones.
        const uint64_t earlier = s.p.last_seq();
        s.p.on_present(s.t + 0.016, PresentKind::REAL, true);
        s.p.on_gpu_done(earlier, PresentKind::GENERATED, true, 1.0, 1.005);
        c.expect(s.p.lag_gen() == 0.0, "gpu: a sample from before a REAL present is ignored");
    }

    // Not generating, or a REAL present: ignored.
    {
        FramePacer p{};
        p.on_gpu_done(1, PresentKind::GENERATED, false, 1.0, 1.005);
        p.on_gpu_done(2, PresentKind::REAL, true, 1.0, 1.005);
        c.expect(p.lag_gen() == 0.0 && p.lag_real() == 0.0, "gpu: not generating / REAL ignored");
    }

    // Intervals only between consecutive sequence numbers, in the right order.
    {
        FramePacer p{};
        const auto feed = [&](uint64_t seq, PresentKind kind, double t_gpu) {
            p.on_gpu_done(seq, kind, true, t_gpu - 0.001, t_gpu);
        };
        c.expect(!p.has_gpu(), "gpu intervals: none at first");
        feed(1, PresentKind::GENERATED, 1.000);
        feed(2, PresentKind::PRESENT_ONLY, 1.010);
        c.expect(near(p.gpu_gen_to_real(), 0.010, 1e-9) && p.has_gpu(), "gpu intervals: generated -> real");
        feed(3, PresentKind::GENERATED, 1.030);
        c.expect(near(p.gpu_real_to_gen(), 0.020, 1e-9), "gpu intervals: real -> generated");
        feed(5, PresentKind::PRESENT_ONLY, 1.040); // seq 4 missing
        c.expect(near(p.gpu_gen_to_real(), 0.010, 1e-9), "gpu intervals: not across a missing present");
        feed(6, PresentKind::PRESENT_ONLY, 1.050); // real -> real
        c.expect(near(p.gpu_gen_to_real(), 0.010, 1e-9) && near(p.gpu_real_to_gen(), 0.020, 1e-9),
                 "gpu intervals: not between two real presents");
        feed(7, PresentKind::GENERATED, 1.060);
        c.expect(near(p.gpu_real_to_gen(), 0.019, 1e-9), "gpu intervals: EMA of real -> generated");
        p.on_gpu_done(8, PresentKind::REAL, true, 1.069, 1.070);
        feed(9, PresentKind::PRESENT_ONLY, 1.080);
        c.expect(near(p.gpu_gen_to_real(), 0.010, 1e-9), "gpu intervals: not across a REAL present");
        feed(10, PresentKind::GENERATED, 1.090);
        feed(11, PresentKind::PRESENT_ONLY, 1.090 - 0.001); // negative interval
        c.expect(near(p.gpu_gen_to_real(), 0.010, 1e-9), "gpu intervals: a negative interval is ignored");
        p.reset();
        c.expect(!p.has_gpu() && p.gpu_gen_to_real() == 0.0 && p.gpu_real_to_gen() == 0.0,
                 "gpu intervals: cleared by a reset");
    }

    // A held present whose command list the GPU finished before its Present
    // call is shown at the Present call, not at the GPU completion.
    {
        FramePacer p{};
        p.on_gpu_done(1, PresentKind::GENERATED, true, 1.000, 1.005);    // shown 1.005
        p.on_gpu_done(2, PresentKind::PRESENT_ONLY, true, 1.021, 1.013); // done 8 ms before its Present
        c.expect(near(p.gpu_gen_to_real(), 0.016, 1e-9) && p.lag_real() == 0.0,
                 "gpu intervals: a held present is shown at its Present call (" + ms(p.gpu_gen_to_real()) + ")");
    }

    // Lag range: GPU done before the Present call counts as a lag of 0 (a held
    // present); more than 100 ms either way is rejected.
    {
        FramePacer p{};
        p.on_gpu_done(1, PresentKind::GENERATED, true, 1.0, 1.004);
        c.expect(near(p.lag_gen(), 0.004, 1e-12), "lag range: first sample");
        p.on_gpu_done(2, PresentKind::GENERATED, true, 1.0, 1.0 - 0.003);
        c.expect(near(p.lag_gen(), 0.0036, 1e-12), "lag range: -3 ms counts as 0 (" + ms(p.lag_gen()) + ")");
        p.on_gpu_done(3, PresentKind::GENERATED, true, 1.0, 1.101);
        c.expect(near(p.lag_gen(), 0.0036, 1e-12), "lag range: 101 ms rejected");
        p.on_gpu_done(4, PresentKind::GENERATED, true, 1.0, 1.0 - 0.101);
        c.expect(near(p.lag_gen(), 0.0036, 1e-12), "lag range: -101 ms rejected");
        // 2 generated samples counted so far: 6 more, then 8 real ones.
        for (uint64_t i = 0; i < 6; ++i) {
            p.on_gpu_done(10 + i, PresentKind::GENERATED, true, 1.0, 1.0 - 0.0015);
        }
        for (uint64_t i = 0; i < FramePacer::kLagSamples - 1; ++i) {
            p.on_gpu_done(20 + i, PresentKind::PRESENT_ONLY, true, 1.0, 1.0 - 0.001);
        }
        p.on_gpu_done(30, PresentKind::PRESENT_ONLY, true, 1.0, 1.2); // rejected, not counted
        c.expect(!p.lag_ready(), "lag range: a rejected sample is not counted");
        p.on_gpu_done(31, PresentKind::PRESENT_ONLY, true, 1.0, 1.0 - 0.020); // held 20 ms: accepted as 0
        c.expect(p.lag_ready() && p.lag_real() == 0.0, "lag range: a held present's sample is counted");
        p.reset();
        c.expect(!p.lag_ready() && p.lag_gen() == 0.0 && p.lag_real() == 0.0, "lag range: cleared by a reset");
    }
}

// defer_for(): the hold's target and eligibility, clamped to the guard before
// the next generated present, not limited by the hold's caps, only by 50 ms.
void test_defer(Checker& c) {
    // The hold's target: 12 / 20 ms -> 4 ms.
    {
        double tg = 0.0;
        Sim s = learned(12.0, 20.0, &tg);
        const double d = s.p.defer_for(tg + 0.012, PresentKind::PRESENT_ONLY, true, true);
        const double h = s.p.hold_for(tg + 0.012, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(d, 0.004, 1e-9) && near(d, h, 1e-12), "defer: the hold's target (" + ms(d) + ")");
    }

    // Not limited by the hold's caps: a 64 ms pair, generated -> real 4 ms: 28 ms
    // (the hold stops at 25 ms); with a +10 ms lag compensation 38 ms (under the
    // 54.4 ms guard and the 50 ms cap).
    {
        double tg = 0.0;
        Sim s = learned(4.0, 60.0, &tg);
        const double d = s.p.defer_for(tg + 0.004, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(d, 0.028, 1e-9), "defer: not capped at 25 ms (" + ms(d) + ")");
        c.expect(near(s.p.hold_for(tg + 0.004, PresentKind::PRESENT_ONLY, true, true), FramePacer::kMaxHoldS, 1e-9),
                 "defer: the hold stops at 25 ms there");
        feed_lags(s.p, 0.012, 0.002);
        const double dc = s.p.defer_for(tg + 0.004, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(dc, 0.038, 1e-9), "defer: with the lag compensation (" + ms(dc) + ")");
    }

    // The guard: 16 / 16 ms (P 32 ms), a 30 ms lag difference counts as P / 2,
    // target t_generated + 32 ms, clamped to t_generated + 0.85 P = 27.2 ms: 11.2 ms
    // from the real present at 16 ms (the hold would wait 16 ms).
    {
        double tg = 0.0;
        Sim s = learned(16.0, 16.0, &tg);
        feed_lags(s.p, 0.032, 0.002);
        const double d = s.p.defer_for(tg + 0.016, PresentKind::PRESENT_ONLY, true, true);
        const double guard = (1.0 - FramePacer::kDeferGuardFrac) * s.p.period();
        c.expect(near(d, guard - 0.016, 1e-9) && near(d, 0.0112, 1e-6), "defer: clamped to 0.85 P (" + ms(d) + ")");
        c.expect(near(s.p.hold_for(tg + 0.016, PresentKind::PRESENT_ONLY, true, true), 0.016, 1e-9),
                 "defer: the hold is not clamped by the guard");
    }

    // The 50 ms sanity cap: a 120 ms pair, generated -> real 2 ms: 58 ms wanted.
    {
        double tg = 0.0;
        Sim s = learned(2.0, 118.0, &tg);
        const double d = s.p.defer_for(tg + 0.002, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(d, FramePacer::kMaxDeferS, 1e-12), "defer: 50 ms cap (" + ms(d) + ")");
    }

    // Already even: nothing.
    {
        double tg = 0.0;
        Sim s = learned(16.0, 16.0, &tg);
        c.expect(s.p.defer_for(tg + 0.016, PresentKind::PRESENT_ONLY, true, true) == 0.0, "defer: even cadence, none");
    }

    // Same eligibility as hold_for().
    {
        double tg = 0.0;
        Sim s = learned(12.0, 20.0, &tg);
        const double now = tg + 0.012;
        c.expect(s.p.defer_for(now, PresentKind::PRESENT_ONLY, true, false) == 0.0, "defer: option off");
        c.expect(s.p.defer_for(now, PresentKind::PRESENT_ONLY, false, true) == 0.0, "defer: not generating");
        c.expect(s.p.defer_for(now, PresentKind::GENERATED, true, true) == 0.0, "defer: a generated present");
        c.expect(s.p.defer_for(now, PresentKind::REAL, true, true) == 0.0, "defer: a REAL present");
        c.expect(s.p.defer_for(tg + 0.300, PresentKind::PRESENT_ONLY, true, true) == 0.0, "defer: 300 ms late");
        s.p.on_present(now, PresentKind::PRESENT_ONLY, true);
        c.expect(s.p.defer_for(now + 0.001, PresentKind::PRESENT_ONLY, true, true) == 0.0,
                 "defer: not right after a generated present");

        Sim f{};
        f.run((int)FramePacer::kStablePairs - 1, 12.0, 20.0, false);
        f.p.on_present(f.t, PresentKind::GENERATED, true);
        c.expect(!f.p.ready() && f.p.defer_for(f.t + 0.012, PresentKind::PRESENT_ONLY, true, true) == 0.0,
                 "defer: fewer than 8 stable pairs");
    }

    // Replayed: nothing waits, so the pair period stays where it is even when
    // the GPU is the limit (a hold would stretch it to 40 ms, see test_gpu_bound).
    {
        Sim s{};
        s.defer = true;
        s.run(300, 12.0, 20.0, true);
        c.expect(near(s.hold, 0.004, 0.0002), "defer replay: 4 ms (" + ms(s.hold) + ")");
        c.expect(near(s.p.period(), 0.032, 0.0002), "defer replay: P stays 32 ms (" + ms(s.p.period()) + ")");
        c.expect(near(s.g2r, s.r2g, 0.0005), "defer replay: balanced (" + ms(s.g2r) + " / " + ms(s.r2g) + ")");
        c.expect(s.generated_holds == 0 && s.deferred_presents > 0, "defer replay: only real presents deferred");
    }

    // Replayed with GPU timing: the generated pair is shown 5 ms after its
    // Present call; the deferred real pair at its call (the GPU is free by
    // then), measured by on_deferred_shown(): called 21 ms after the generated
    // one, both shown 16 ms apart.
    {
        Sim s{};
        s.defer = true;
        s.gpu = true;
        s.lag_gen_ms = 5.0;
        s.run(300, 12.0, 20.0, false);
        c.expect(near(s.hold, 0.009, 0.0002), "defer lag replay: 9 ms (" + ms(s.hold) + ")");
        c.expect(near(s.g2r, 0.021, 0.0002) && near(s.r2g, 0.011, 0.0002),
                 "defer lag replay: presents 21 / 11 ms (" + ms(s.g2r) + " / " + ms(s.r2g) + ")");
        c.expect(near(s.p.lag_gen(), 0.005, 0.0001) && near(s.p.lag_real(), 0.0, 0.0001),
                 "defer lag replay: lags 5 / 0 ms (" + ms(s.p.lag_gen()) + " / " + ms(s.p.lag_real()) + ")");
        c.expect(near(s.p.gpu_gen_to_real(), 0.016, 0.0003) && near(s.p.gpu_real_to_gen(), 0.016, 0.0003),
                 "defer lag replay: shown 16 / 16 ms (" + ms(s.p.gpu_gen_to_real()) + " / " +
                     ms(s.p.gpu_real_to_gen()) + ")");
    }

    // Busy GPU: the generated pair is shown 15 ms after its call, so the target
    // (31 ms after it) is past the guard: called at 0.85 P = 27.2 ms, shown
    // 12.2 / 19.8 ms apart - as even as the guard allows.
    {
        Sim s{};
        s.defer = true;
        s.gpu = true;
        s.lag_gen_ms = 15.0;
        s.run(400, 12.0, 20.0, false);
        c.expect(near(s.g2r, 0.0272, 0.0003), "defer busy GPU: called at the guard (" + ms(s.g2r) + ")");
        c.expect(near(s.p.gpu_gen_to_real(), 0.0122, 0.0004) && near(s.p.gpu_real_to_gen(), 0.0198, 0.0004),
                 "defer busy GPU: shown 12.2 / 19.8 ms (" + ms(s.p.gpu_gen_to_real()) + " / " +
                     ms(s.p.gpu_real_to_gen()) + ")");
    }
}

// The guard has a floor, a late deferral widens it and does not reset the cadence.
void test_defer_guard(Checker& c) {
    // A fast game: 3 / 17 ms (P 20 ms), the generated pair 12 ms late on the
    // GPU. Target t_generated + 22 ms; 0.15 P is 3 ms, the floor is 4 ms:
    // called at t_generated + 16 ms.
    {
        double tg = 0.0;
        Sim s = learned(3.0, 17.0, &tg);
        feed_lags(s.p, 0.012, 0.0);
        const double d = s.p.defer_for(tg + 0.003, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(d, 0.020 - FramePacer::kDeferGuardMinS - 0.003, 1e-6), "guard: at least 4 ms (" + ms(d) + ")");

        // Late twice: 4 ms earlier. On time 200 times: nearly all of it back.
        s.p.on_deferred_done(true);
        s.p.on_deferred_done(true);
        c.expect(near(s.p.defer_backoff(), 2.0 * FramePacer::kDeferBackoffStepS, 1e-12), "guard: backoff after 2 late");
        const double d2 = s.p.defer_for(tg + 0.003, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(d - d2, 0.004, 1e-6), "guard: 2 late deferrals aim 4 ms earlier (" + ms(d2) + ")");
        for (int i = 0; i < 200; ++i) {
            s.p.on_deferred_done(false);
        }
        c.expect(s.p.defer_backoff() < 0.0001, "guard: given back while on time (" + ms(s.p.defer_backoff()) + ")");

        // Never more than 0.35 P earlier, however many are late.
        for (int i = 0; i < 100; ++i) {
            s.p.on_deferred_done(true);
        }
        const double d3 = s.p.defer_for(tg + 0.003, PresentKind::PRESENT_ONLY, true, true);
        c.expect(near(d - d3, FramePacer::kDeferBackoffMaxFrac * s.p.period(), 1e-6),
                 "guard: backoff capped at 0.35 P (" + ms(d3) + ")");
        // A reset keeps the backoff (the game did not change).
        s.p.reset();
        c.expect(s.p.defer_backoff() > 0.0, "guard: the backoff survives a reset");
    }

    // A deferred present planned for later than the next present: that present
    // flushed it. The cadence is kept (still ready, P unchanged).
    {
        double tg = 0.0;
        Sim s = learned(12.0, 20.0, &tg);
        const double p0 = s.p.period();
        // The real present deferred to t_generated + 28 ms; the next generated
        // present arrives at t_generated + 25 ms already.
        s.p.on_present(tg + 0.028, PresentKind::PRESENT_ONLY, true, 0.016, true);
        s.p.on_present(tg + 0.025, PresentKind::GENERATED, true);
        c.expect(s.p.ready(), "late: the cadence is not reset");
        c.expect(std::abs(s.p.period() - p0) < 0.002, "late: P barely moves (" + ms(s.p.period()) + ")");
        // The same times without the planned flag are a clock going backwards: reset.
        double tg2 = 0.0;
        Sim s2 = learned(12.0, 20.0, &tg2);
        s2.p.on_present(tg2 + 0.028, PresentKind::PRESENT_ONLY, true, 0.016, false);
        s2.p.on_present(tg2 + 0.025, PresentKind::GENERATED, true);
        c.expect(!s2.p.ready(), "late: an unplanned time going backwards still resets");
    }
}

// on_deferred_shown(): a deferred real present's measured lag, in the same
// "shown" intervals as on_gpu_done(); on_deferred_done(): the window counts.
void test_deferred_shown(Checker& c) {
    // The real lag is shown - call; the same range rule.
    {
        FramePacer p{};
        p.on_deferred_shown(1, 1.000, 1.003);
        c.expect(near(p.lag_real(), 0.003, 1e-12) && p.lag_gen() == 0.0, "deferred: real lag = shown - call");
        p.on_deferred_shown(2, 1.000, 1.200);
        c.expect(near(p.lag_real(), 0.003, 1e-12), "deferred: 200 ms rejected");
    }

    // generated (on_gpu_done) -> deferred real (on_deferred_shown) -> generated,
    // in sequence order.
    {
        FramePacer p{};
        p.on_gpu_done(1, PresentKind::GENERATED, true, 1.000, 1.005); // shown 1.005
        p.on_deferred_shown(2, 1.016, 1.021);                         // shown 1.021
        c.expect(near(p.gpu_gen_to_real(), 0.016, 1e-9) && near(p.lag_real(), 0.005, 1e-12),
                 "deferred: generated -> deferred real (" + ms(p.gpu_gen_to_real()) + ")");
        p.on_gpu_done(3, PresentKind::GENERATED, true, 1.032, 1.037); // shown 1.037
        c.expect(near(p.gpu_real_to_gen(), 0.016, 1e-9),
                 "deferred: deferred real -> generated (" + ms(p.gpu_real_to_gen()) + ")");
        p.on_deferred_shown(5, 1.048, 1.050); // seq 4 lost
        c.expect(near(p.gpu_gen_to_real(), 0.016, 1e-9), "deferred: not across a lost present");
    }

    // Ignored before a reset.
    {
        Sim s{};
        s.run(20, 12.0, 20.0, false);
        const uint64_t before = s.p.last_seq();
        s.p.reset();
        s.p.on_deferred_shown(before, 1.0, 1.004);
        c.expect(s.p.lag_real() == 0.0, "deferred: a sample from before the reset is ignored");
        s.p.on_present(s.t, PresentKind::GENERATED, true);
        s.p.on_deferred_shown(s.p.last_seq(), 1.0, 1.004);
        c.expect(near(s.p.lag_real(), 0.004, 1e-12), "deferred: a sample after the reset counts");
    }

    // The window.
    {
        FramePacer p{};
        p.on_deferred_done(false);
        p.on_deferred_done(true);
        p.on_deferred_done(false);
        const auto w = p.consume_window();
        c.expect(w.deferred == 3 && w.deferred_late == 1, "deferred: window counts 3, 1 late");
        c.expect(p.consume_window().deferred == 0, "deferred: window consumed");
    }
}

// PhaseSpacing: the measurement of the one-eye-per-tick cadences.
void test_phase_spacing(Checker& c) {
    using vrmod::flat3d::framegen::PhaseSpacing;
    PhaseSpacing p{};
    c.expect(!p.has() && p.consume_samples() == 0, "phase: nothing at first");
    // Skip Tick shape: first -> second 22 ms, second -> first 12 ms; the GPU
    // finishes each present 5 ms after its Present call.
    double t = 10.0;
    uint64_t seq = 0;
    for (int i = 0; i < 100; ++i) {
        p.on_shown(++seq, 0, t, t + 0.005);
        t += 0.022;
        p.on_shown(++seq, 1, t, t + 0.005);
        t += 0.012;
    }
    c.expect(p.has() && near(p.interval(0), 0.022, 1e-6) && near(p.interval(1), 0.012, 1e-6),
             "phase: 22 / 12 ms (" + ms(p.interval(0)) + " / " + ms(p.interval(1)) + ")");
    c.expect(near(p.lag(0), 0.005, 1e-9) && near(p.lag(1), 0.005, 1e-9), "phase: lags 5 / 5 ms");
    c.expect(p.consume_samples() == 199 && p.consume_samples() == 0, "phase: window samples consumed once");
    // A missing present, the same phase twice, a gap and a bad timestamp add nothing.
    const double i0 = p.interval(0);
    const double i1 = p.interval(1);
    p.on_shown(seq + 2, 0, t, t);         // seq gap
    p.on_shown(seq + 3, 0, t + 0.01, t + 0.01); // same phase again
    p.on_shown(seq + 4, 1, t + 1.0, t + 1.0);   // 1 s later
    p.on_shown(seq + 5, 0, t + 1.01, t + 2.0);  // GPU "done" a second later: rejected
    p.on_shown(seq + 6, 1, t + 1.02, t + 1.02); // nothing to pair with
    c.expect(p.interval(0) == i0 && p.interval(1) == i1 && p.consume_samples() == 0, "phase: bad samples ignored");
    // A present held past its GPU completion is shown at its Present call.
    PhaseSpacing q{};
    q.on_shown(1, 0, 1.000, 1.005);
    q.on_shown(2, 1, 1.021, 1.013);
    c.expect(near(q.interval(0), 0.016, 1e-9), "phase: shown = the later of Present and GPU done");
    q.reset();
    c.expect(!q.has() && q.interval(0) == 0.0, "phase: reset");
}

// The present sequence counts every on_present() and survives a reset.
void test_seq(Checker& c) {
    FramePacer p{};
    c.expect(p.last_seq() == 0, "seq: 0 before any present");
    p.on_present(1.000, PresentKind::GENERATED, true);
    p.on_present(1.012, PresentKind::PRESENT_ONLY, true);
    p.on_present(1.032, PresentKind::GENERATED, true);
    c.expect(p.last_seq() == 3, "seq: one per present");
    p.reset();
    c.expect(p.last_seq() == 3, "seq: kept by reset()");
    p.on_present(1.044, PresentKind::PRESENT_ONLY, false); // ends in a reset
    p.on_present(1.050, PresentKind::REAL, true);          // ends in a reset
    c.expect(p.last_seq() == 5, "seq: counted also when the present resets");
}

} // namespace

int test_flat3d_frame_pacer() {
    int failures{};
    Checker c{failures};
    test_steady(c);
    test_gpu_bound(c);
    test_caps(c);
    test_no_hold(c);
    test_period_band(c);
    test_lag_compensation(c);
    test_gpu_samples(c);
    test_defer(c);
    test_defer_guard(c);
    test_deferred_shown(c);
    test_phase_spacing(c);
    test_seq(c);
    return failures;
}
