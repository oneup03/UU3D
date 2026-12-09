// Even Frame Pacing (Flat3DFramePacer.hpp): the Native cadence's real present
// held to half a pair period after the generated one. Replays synthetic
// cadences: a steady one where the hold does not move the pair period (not GPU
// bound), one where every held millisecond lengthens it (GPU bound), the caps,
// and every case that must not hold.
#include <algorithm>
#include <cmath>
#include <cstdint>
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
// present, on_present() with the time after the hold.
struct Sim {
    FramePacer p{};
    bool enabled{true};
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

    // One pair: the generated present at t, the present-only present g2r_ms
    // later (held by the pacer), the next generated present r2g_ms after the
    // natural present-only time; gpu_bound: later by the hold too (every held
    // millisecond lengthens the pair period by the same amount).
    void pair(double g2r_ms, double r2g_ms, bool gpu_bound) {
        const double tg = t;
        if (p.hold_for(tg, PresentKind::GENERATED, true, enabled) != 0.0) {
            ++generated_holds;
        }
        p.on_present(tg, PresentKind::GENERATED, true, 0.0);
        if (last_po >= 0.0) {
            r2g = tg - last_po;
        }

        const double natural = tg + g2r_ms / 1000.0;
        const double period_before = p.period();
        const double h = p.hold_for(natural, PresentKind::PRESENT_ONLY, true, enabled);
        const double tp = natural + h;
        p.on_present(tp, PresentKind::PRESENT_ONLY, true, h);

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
        t = natural + r2g_ms / 1000.0 + (gpu_bound ? h : 0.0);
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
    c.expect(s.max_hold <= FramePacer::kMaxHoldS + 1e-12, "gpu bound: never over 10 ms");
    c.expect(s.max_hold_frac <= FramePacer::kMaxHoldFrac + 1e-9, "gpu bound: never over 0.4 P");

    // Very uneven (generated -> real 4 ms of a 32 ms pair): balancing would
    // need a 24 ms hold (P 56 ms). The cap holds it at 10 ms, P at 42 ms.
    Sim u{};
    u.run(600, 4.0, 28.0, true);
    c.expect(near(u.hold, FramePacer::kMaxHoldS, 1e-9), "gpu bound, uneven: at the 10 ms cap (" + ms(u.hold) + ")");
    c.expect(u.max_hold <= FramePacer::kMaxHoldS + 1e-12, "gpu bound, uneven: never over the cap");
    c.expect(u.p.period() <= 0.042 + 0.0005, "gpu bound, uneven: P bounded at 42 ms (" + ms(u.p.period()) + ")");
    c.expect(near(u.g2r, 0.014, 0.0005) && near(u.r2g, 0.028, 0.0005),
             "gpu bound, uneven: 14 / 28 ms at the cap (" + ms(u.g2r) + " / " + ms(u.r2g) + ")");
}

void test_caps(Checker& c) {
    // 0.4 P: a 16 ms pair, generated -> real 1 ms: 7 ms wanted, 6.4 ms allowed.
    Sim s{};
    s.run(100, 1.0, 15.0, false);
    c.expect(near(s.hold, 0.4 * 0.016, 1e-9), "cap: 0.4 P (" + ms(s.hold) + ")");

    // 10 ms: a 64 ms pair, generated -> real 4 ms: 28 ms wanted.
    Sim l{};
    l.run(100, 4.0, 60.0, false);
    c.expect(near(l.hold, FramePacer::kMaxHoldS, 1e-9), "cap: 10 ms (" + ms(l.hold) + ")");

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

} // namespace

int test_flat3d_frame_pacer() {
    int failures{};
    Checker c{failures};
    test_steady(c);
    test_gpu_bound(c);
    test_caps(c);
    test_no_hold(c);
    test_period_band(c);
    return failures;
}
