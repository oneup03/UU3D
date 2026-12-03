// The 3D Display HDR policy (Flat3DHdr.hpp): the engine encoding, the decision
// table, the packed engine state, the config migration, the status lines, the
// compositor encodings and their helpers (Flat3DDxgiFormat.hpp).
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include "mods/vr/flat3d/Flat3DDxgiFormat.hpp"
#include "mods/vr/flat3d/Flat3DHdr.hpp"

namespace {
namespace hdr = vrmod::flat3d::hdr;
using hdr::Encoding;
using hdr::OutputKind;
using hdr::Policy;
using hdr::Reason;
using vrmod::flat3d::Flat3DColorSpace;
using vrmod::flat3d::Flat3DOutputMode;

struct Checker {
    int& failures;
    void expect(bool ok, const std::string& what) {
        if (!ok) {
            ++failures;
            std::cerr << "FAILED: hdr: " << what << '\n';
        }
    }
};

bool ascii_non_empty(const char* s);

hdr::EngineHdr engine(bool enabled, int32_t device, int32_t gamut = 2) {
    hdr::EngineHdr e{};
    e.known = true;
    e.enabled = enabled;
    e.output_device = device;
    e.color_gamut = gamut;
    return e;
}

const hdr::EngineHdr kUnknown{};
const hdr::EngineHdr kOff = engine(false, 0, 0);
const hdr::EngineHdr kPQ = engine(true, 3);
const hdr::EngineHdr kPQ2000 = engine(true, 4);
const hdr::EngineHdr kScRGB = engine(true, 5, 0);
const hdr::EngineHdr kScRGB2000 = engine(true, 6, 0);
const hdr::EngineHdr kLinear = engine(true, 7, 0);

hdr::Inputs inputs(Policy p, const hdr::EngineHdr& e, OutputKind out = OutputKind::PassThroughLayout, bool d3d12 = true,
                   bool ue5 = false) {
    hdr::Inputs in{};
    in.policy = p;
    in.engine = e;
    in.output = out;
    in.d3d12 = d3d12;
    in.ue5 = ue5;
    return in;
}

bool is_sdr_with(const hdr::Decision& d, Reason r, bool force) {
    return d.target == Encoding::SDR && d.reason == r && d.force_engine_sdr == force &&
           d.eye_pixel_format == hdr::kPF_B8G8R8A8 && d.back_buffer_format == hdr::kBackBuffer8Bit;
}

void test_encoding(Checker& c) {
    c.expect(hdr::encoding_of(kUnknown) == Encoding::SDR, "unknown engine is SDR");
    c.expect(hdr::encoding_of(kOff) == Encoding::SDR, "HDR off is SDR");
    c.expect(hdr::encoding_of(engine(false, 3)) == Encoding::SDR, "PQ device with HDR off is SDR");
    for (int32_t dev = 0; dev <= 2; ++dev) {
        c.expect(hdr::encoding_of(engine(true, dev)) == Encoding::SDR, "SDR device " + std::to_string(dev));
        c.expect(hdr::is_sdr_output_device(dev), "is_sdr_output_device " + std::to_string(dev));
    }
    c.expect(hdr::encoding_of(kPQ) == Encoding::PQ, "device 3 is PQ");
    c.expect(hdr::encoding_of(kPQ2000) == Encoding::PQ, "device 4 is PQ");
    c.expect(hdr::encoding_of(kScRGB) == Encoding::SCRGB, "device 5 is scRGB");
    c.expect(hdr::encoding_of(kScRGB2000) == Encoding::SCRGB, "device 6 is scRGB");
    for (int32_t dev : {7, 8, 9, -1}) {
        c.expect(hdr::encoding_of(engine(true, dev)) == Encoding::SDR, "unsupported device " + std::to_string(dev));
        c.expect(!hdr::is_sdr_output_device(dev), "not an SDR device " + std::to_string(dev));
        c.expect(!hdr::is_custom_output_device(dev), "not a custom device " + std::to_string(dev));
    }
    // A game's own device (Hogwarts Legacy reports 10 with the BT.2020 gamut):
    // PQ by its gamut, unsupported with any other.
    for (int32_t dev : {10, 11, 1000}) {
        c.expect(hdr::is_custom_output_device(dev), "custom device " + std::to_string(dev));
        c.expect(hdr::encoding_of(engine(true, dev, 2)) == Encoding::PQ, "custom device, BT.2020 is PQ " + std::to_string(dev));
        c.expect(hdr::encoding_of(engine(true, dev, 0)) == Encoding::SDR, "custom device, BT.709 unsupported " + std::to_string(dev));
        c.expect(hdr::encoding_of(engine(false, dev, 2)) == Encoding::SDR, "custom device with HDR off is SDR " + std::to_string(dev));
        c.expect(!hdr::is_sdr_output_device(dev), "not an SDR device " + std::to_string(dev));
    }
    {
        const auto d = hdr::decide(inputs(Policy::FollowGame, engine(true, 10, 2)));
        c.expect(d.hdr() && d.target == Encoding::PQ && d.eye_pixel_format == hdr::kPF_A2B10G10R10,
                 "Hogwarts' device 10 passes through as HDR10");
    }
    hdr::EngineHdr unknown_but_on = kPQ;
    unknown_but_on.known = false;
    c.expect(hdr::encoding_of(unknown_but_on) == Encoding::SDR, "not known wins over enabled");

    // Color space round trip and the per-encoding formats.
    for (auto e : {Encoding::SDR, Encoding::PQ, Encoding::SCRGB}) {
        c.expect(hdr::encoding_of(hdr::to_color_space(e)) == e, std::string("color space round trip ") + hdr::name(e));
    }
    c.expect(hdr::to_color_space(Encoding::PQ) == Flat3DColorSpace::HDR10_PQ, "PQ -> HDR10_PQ");
    c.expect(hdr::to_color_space(Encoding::SCRGB) == Flat3DColorSpace::SCRGB, "scRGB -> SCRGB");
    c.expect(hdr::eye_pixel_format_for(Encoding::SDR) == 2 && hdr::eye_pixel_format_for(Encoding::PQ) == 18 &&
                 hdr::eye_pixel_format_for(Encoding::SCRGB) == 10,
             "eye pixel formats are the EPixelFormat values");
    c.expect(hdr::back_buffer_format_for(Encoding::SDR) == 0 && hdr::back_buffer_format_for(Encoding::PQ) == 4 &&
                 hdr::back_buffer_format_for(Encoding::SCRGB) == 3,
             "back buffer formats are the r.DefaultBackBufferPixelFormat values");
}

void test_output_kind(Checker& c) {
    using M = Flat3DOutputMode;
    for (auto m : {M::SBS, M::TAB, M::ROW_INTERLACED, M::COL_INTERLACED, M::CHECKERBOARD, M::FRAMEPACKED_720P60,
                   M::FRAMEPACKED_1080P24, M::FRAMEPACKED_1080P60, M::DUAL_DISPLAY, M::DUAL_DISPLAY_FLIP}) {
        c.expect(hdr::output_kind_of(m) == OutputKind::PassThroughLayout,
                 "pass-through layout " + std::to_string((int)m));
    }
    c.expect(hdr::output_kind_of(M::LEIA_SR) == OutputKind::LeiaSR, "LeiaSR");
    c.expect(hdr::output_kind_of(M::KATANGA) == OutputKind::External, "Katanga is external");
    for (int m = (int)M::ANAGLYPH_RC; m <= (int)M::ANAGLYPH_BLUE_AMBER; ++m) {
        c.expect(hdr::output_kind_of((M)m) == OutputKind::Anaglyph, "anaglyph " + std::to_string(m));
    }
}

void test_decision_table(Checker& c) {
    const hdr::EngineHdr engines[]{kUnknown, kOff, engine(true, 0), kPQ, kPQ2000, kScRGB, kScRGB2000, kLinear};
    const OutputKind outputs[]{OutputKind::PassThroughLayout, OutputKind::LeiaSR, OutputKind::Anaglyph,
                               OutputKind::External};

    for (const auto& e : engines) {
        for (auto out : outputs) {
            for (int api = 0; api < 4; ++api) {
                const bool d3d12 = (api & 1) != 0;
                const bool ue5 = (api & 2) != 0;
                const std::string ctx = "engine(known=" + std::to_string(e.known) + " on=" + std::to_string(e.enabled) +
                                        " dev=" + std::to_string(e.output_device) + ") out=" +
                                        std::to_string((int)out) + " d3d12=" + std::to_string(d3d12) +
                                        " ue5=" + std::to_string(ue5);

                // Force SDR: always SDR, always forcing, whatever else holds.
                const auto forced = hdr::decide(inputs(Policy::ForceSDR, e, out, d3d12, ue5));
                c.expect(is_sdr_with(forced, Reason::PolicyForceSDR, true), "Force SDR: " + ctx);

                // Force HDR On has a table of its own (test_force_on_decision).
                for (auto p : {Policy::FollowGame}) {
                    const auto d = hdr::decide(inputs(p, e, out, d3d12, ue5));
                    const std::string pctx = std::string(hdr::tag(p)) + ": " + ctx;
                    const auto enc = hdr::encoding_of(e);

                    if (out == OutputKind::Anaglyph) {
                        c.expect(is_sdr_with(d, Reason::OutputAnaglyph, true), "anaglyph forces SDR: " + pctx);
                    } else if (out == OutputKind::LeiaSR) {
                        // LeiaSR follows HDR Output like a layout, with the weave's reason.
                        auto want = hdr::decide(inputs(p, e, OutputKind::PassThroughLayout, d3d12, ue5));
                        if (want.reason == Reason::PassThrough) {
                            want.reason = Reason::LeiaSRWeave;
                        }
                        c.expect(d == want, "LeiaSR decides like a pass-through layout: " + pctx);
                    } else if (out == OutputKind::External) {
                        c.expect(is_sdr_with(d, Reason::OutputExternal, true), "external forces SDR: " + pctx);
                    } else if (!e.known) {
                        c.expect(is_sdr_with(d, Reason::EngineUnknown, false), "unknown engine: " + pctx);
                    } else if (!e.enabled || hdr::is_sdr_output_device(e.output_device)) {
                        c.expect(is_sdr_with(d, Reason::EngineSDR, false), "game in SDR is left alone: " + pctx);
                    } else if (enc == Encoding::SDR) {
                        c.expect(is_sdr_with(d, Reason::EngineDeviceUnsupported, false), "linear device: " + pctx);
                    } else if (!d3d12 && !ue5) {
                        c.expect(is_sdr_with(d, Reason::ApiUnsupported, true), "UE4 D3D11 forces SDR: " + pctx);
                    } else {
                        c.expect(d.target == enc && d.reason == Reason::PassThrough && !d.force_engine_sdr,
                                 "pass-through: " + pctx);
                        c.expect(d.eye_pixel_format == hdr::eye_pixel_format_for(enc) &&
                                     d.back_buffer_format == hdr::back_buffer_format_for(enc),
                                 "pass-through formats: " + pctx);
                        c.expect(d.hdr(), "pass-through is hdr(): " + pctx);
                    }
                }
            }
        }
    }

    // The fail flags, on an otherwise passing PQ / scRGB input.
    for (const auto& e : {kPQ, kScRGB}) {
        auto in = inputs(Policy::FollowGame, e);
        in.capture_must_stay_8bit = true;
        c.expect(is_sdr_with(hdr::decide(in), Reason::Capture8Bit, true), "8-bit capture forces SDR");
        in.eye_format_failed = true;
        c.expect(is_sdr_with(hdr::decide(in), Reason::Capture8Bit, true), "8-bit capture is named first");
        in.capture_must_stay_8bit = false;
        c.expect(is_sdr_with(hdr::decide(in), Reason::EyeFormatFailed, true), "a failed eye format forces SDR");

        // The flags do not matter where HDR is not wanted anyway.
        auto sdr_game = inputs(Policy::FollowGame, kOff);
        sdr_game.capture_must_stay_8bit = true;
        sdr_game.eye_format_failed = true;
        c.expect(is_sdr_with(hdr::decide(sdr_game), Reason::EngineSDR, false), "flags with the game in SDR");

        // Extreme compatibility: pass-through with no format request.
        auto xc = inputs(Policy::FollowGame, e);
        xc.extreme_compat = true;
        const auto d = hdr::decide(xc);
        c.expect(d.target == hdr::encoding_of(e) && d.reason == Reason::PassThrough && !d.force_engine_sdr,
                 "extreme compatibility passes through");
        c.expect(d.eye_pixel_format == hdr::kPF_Unknown && d.back_buffer_format == hdr::kBackBufferKeep,
                 "extreme compatibility requests no format");
        xc.policy = Policy::ForceSDR;
        c.expect(is_sdr_with(hdr::decide(xc), Reason::PolicyForceSDR, true), "extreme compatibility + Force SDR");

        // D3D11 is fine on UE5; D3D12 on UE4.
        c.expect(hdr::decide(inputs(Policy::FollowGame, e, OutputKind::PassThroughLayout, false, true)).hdr(),
                 "UE5 D3D11 passes through");
        c.expect(hdr::decide(inputs(Policy::FollowGame, e, OutputKind::PassThroughLayout, true, false)).hdr(),
                 "UE4 D3D12 passes through");
    }

    // The default (never evaluated) decision is today's 8-bit SDR without forcing.
    constexpr hdr::Decision none{};
    c.expect(is_sdr_with(none, Reason::EngineUnknown, false), "default decision");
}

// --- Force HDR On ---------------------------------------------------------------

enum class Display { Unknown, Off, On };

const hdr::EngineHdr kForceEngines[]{kUnknown,       kOff,   engine(true, 0), engine(true, 2), kPQ,
                                     kPQ2000,        kScRGB, kScRGB2000,      kLinear,         engine(true, 10, 2),
                                     engine(true, 10, 0)};
const OutputKind kOutputs[]{OutputKind::PassThroughLayout, OutputKind::LeiaSR, OutputKind::Anaglyph,
                            OutputKind::External};

// The Force HDR On rows: each output kind, D3D12 / UE5 / UE4 D3D11, Windows HDR
// on / off / unknown, the engine on / off, in progress / refused, the fail flags.
void test_force_on_decision(Checker& c) {
    for (const auto& e : kForceEngines) {
        for (auto out : kOutputs) {
            for (int api = 0; api < 4; ++api) {
                const bool d3d12 = (api & 1) != 0;
                const bool ue5 = (api & 2) != 0;
                for (auto display : {Display::Unknown, Display::Off, Display::On}) {
                    for (int flags = 0; flags < 8; ++flags) {
                        const bool refused = (flags & 1) != 0;
                        const bool capture8 = (flags & 2) != 0;
                        const bool eye_failed = (flags & 4) != 0;

                        auto in = inputs(Policy::ForceOn, e, out, d3d12, ue5);
                        in.display_hdr_known = display != Display::Unknown;
                        in.display_hdr_on = display == Display::On;
                        in.force_refused = refused;
                        in.capture_must_stay_8bit = capture8;
                        in.eye_format_failed = eye_failed;

                        auto follow = in;
                        follow.policy = Policy::FollowGame;

                        const auto d = hdr::decide(in);
                        const auto f = hdr::decide(follow);
                        const std::string ctx =
                            "force-on: engine(known=" + std::to_string(e.known) + " on=" + std::to_string(e.enabled) +
                            " dev=" + std::to_string(e.output_device) + " gamut=" + std::to_string(e.color_gamut) +
                            ") out=" + std::to_string((int)out) + " d3d12=" + std::to_string(d3d12) +
                            " ue5=" + std::to_string(ue5) + " display=" + std::to_string((int)display) +
                            " flags=" + std::to_string(flags);

                        const bool engine_sdr = e.known && (!e.enabled || hdr::is_sdr_output_device(e.output_device));

                        // Outputs that cannot carry HDR, an unknown engine, and an
                        // engine already in HDR (its own or forced): exactly Follow the Game.
                        const bool carries_hdr = out == OutputKind::PassThroughLayout || out == OutputKind::LeiaSR;
                        if (!carries_hdr || !engine_sdr) {
                            c.expect(d == f, "decides like Follow the Game: " + ctx);
                            continue;
                        }

                        // The game in SDR: the first obstacle, else the attempts
                        // (UE4 on D3D11: its own route, under way; test_d3d11_route_decision).
                        // Nothing is forced off (the game is in SDR already).
                        const bool d3d11_route = !d3d12 && !ue5;
                        Reason want = d3d11_route ? Reason::ForceOnD3D11Switching : Reason::ForceOnSwitching;
                        if (capture8) {
                            want = Reason::Capture8Bit;
                        } else if (eye_failed) {
                            want = Reason::EyeFormatFailed;
                        } else if (display == Display::Unknown) {
                            want = Reason::ForceOnDisplayUnknown;
                        } else if (display == Display::Off) {
                            want = Reason::ForceOnWindowsHdrOff;
                        } else if (refused) {
                            want = Reason::ForceOnRefused;
                        }
                        if (want == Reason::ForceOnD3D11Switching) {
                            c.expect(d.target == Encoding::PQ && d.reason == want && !d.force_engine_sdr &&
                                         d.eye_pixel_format == hdr::kPF_A2B10G10R10 &&
                                         d.back_buffer_format == hdr::kBackBuffer10Bit && d.hdr() && !d.passes_hdr(),
                                     "UE4 D3D11, nothing in the way: the 10-bit formats, the picture still SDR: " + ctx);
                        } else {
                            c.expect(is_sdr_with(d, want, false), "game in SDR: " + ctx);
                        }
                        c.expect(is_sdr_with(f, Reason::EngineSDR, false), "Follow the Game in the same state: " + ctx);
                    }
                }
            }
        }
    }

    // The Force HDR On inputs change nothing under the other policies.
    for (auto p : {Policy::ForceSDR, Policy::FollowGame}) {
        for (const auto& e : kForceEngines) {
            for (auto out : kOutputs) {
                for (int api = 0; api < 4; ++api) {
                    const auto base = hdr::decide(inputs(p, e, out, (api & 1) != 0, (api & 2) != 0));
                    for (int v = 0; v < 64; ++v) {
                        auto in = inputs(p, e, out, (api & 1) != 0, (api & 2) != 0);
                        in.display_hdr_known = (v & 1) != 0;
                        in.display_hdr_on = (v & 2) != 0;
                        in.force_refused = (v & 4) != 0;
                        in.d3d11_blt_model = (v & 8) != 0;
                        in.d3d11_pq_unsupported = (v & 16) != 0;
                        in.d3d11_route_established = (v & 32) != 0;
                        c.expect(hdr::decide(in) == base, std::string("Force HDR On inputs ignored by ") + hdr::tag(p));
                    }
                }
            }
        }
    }

    // A forced HDR10 picture is the plain pass-through (the same formats).
    auto in = inputs(Policy::ForceOn, kPQ);
    in.display_hdr_known = true;
    in.display_hdr_on = true;
    const auto d = hdr::decide(in);
    c.expect(d.hdr() && d.reason == Reason::PassThrough && d.eye_pixel_format == hdr::kPF_A2B10G10R10 &&
                 d.back_buffer_format == hdr::kBackBuffer10Bit && !d.force_engine_sdr,
             "forced HDR10 passes through");
    // Windows HDR switched off with the engine's HDR still on: as Follow the Game.
    in.display_hdr_on = false;
    c.expect(hdr::decide(in).reason == Reason::PassThrough, "engine HDR with Windows HDR off: as Follow the Game");
}

// --- LeiaSR HDR weave (experimental) -----------------------------------------

// With the option on, LeiaSR decides exactly like a pass-through layout (Force
// HDR On's attempts included) - only the HDR reason names the weave. Off (the
// default) and for every other output, the option changes nothing.
void test_leia_hdr(Checker& c) {
    for (auto p : {Policy::ForceSDR, Policy::FollowGame, Policy::ForceOn}) {
        for (const auto& e : kForceEngines) {
            for (int api = 0; api < 4; ++api) {
                for (int v = 0; v < 64; ++v) {
                    auto in = inputs(p, e, OutputKind::LeiaSR, (api & 1) != 0, (api & 2) != 0);
                    in.display_hdr_known = (v & 1) != 0;
                    in.display_hdr_on = (v & 2) != 0;
                    in.force_refused = (v & 4) != 0;
                    in.capture_must_stay_8bit = (v & 8) != 0;
                    in.eye_format_failed = (v & 16) != 0;
                    in.extreme_compat = (v & 32) != 0;
                    const std::string ctx = std::string(hdr::tag(p)) + " dev=" + std::to_string(e.output_device) +
                                            " on=" + std::to_string(e.enabled) + " api=" + std::to_string(api) +
                                            " v=" + std::to_string(v);

                    // The pass-through decision, with the weave's reason.
                    auto on = in;
                    auto layout = in;
                    layout.output = OutputKind::PassThroughLayout;
                    auto want = hdr::decide(layout);
                    if (want.reason == Reason::PassThrough) {
                        want.reason = Reason::LeiaSRWeave;
                    }
                    const auto d = hdr::decide(on);
                    c.expect(d == want, "LeiaSR decides like a pass-through layout: " + ctx);
                    c.expect(d.passes_hdr() == (d.reason == Reason::LeiaSRWeave), "only the weave reason is HDR: " + ctx);

                    // The compositor could not set the weave up: SDR, forced, for the session.
                    on.leia_hdr_failed = true;
                    c.expect(is_sdr_with(hdr::decide(on),
                                         p == Policy::ForceSDR ? Reason::PolicyForceSDR : Reason::LeiaHdrFailed, true),
                             "LeiaSR HDR failed: forced SDR: " + ctx);
                }
            }
        }
    }

    // The failure flag is ignored by every other output.
    for (auto out : {OutputKind::PassThroughLayout, OutputKind::Anaglyph, OutputKind::External}) {
        for (const auto& e : kForceEngines) {
            for (auto p : {Policy::ForceSDR, Policy::FollowGame, Policy::ForceOn}) {
                const auto base = hdr::decide(inputs(p, e, out));
                auto in = inputs(p, e, out);
                in.leia_hdr_failed = true;
                c.expect(hdr::decide(in) == base, "LeiaSR HDR failure ignored by output " + std::to_string((int)out));
            }
        }
    }

    // The game's HDR10 and scRGB through the weave, with their formats.
    for (const auto& e : {kPQ, kScRGB, engine(true, 10, 2)}) {
        auto in = inputs(Policy::FollowGame, e, OutputKind::LeiaSR);
        const auto d = hdr::decide(in);
        const auto enc = hdr::encoding_of(e);
        c.expect(d.hdr() && d.target == enc && d.reason == Reason::LeiaSRWeave && !d.force_engine_sdr &&
                     d.eye_pixel_format == hdr::eye_pixel_format_for(enc) &&
                     d.back_buffer_format == hdr::back_buffer_format_for(enc),
                 "LeiaSR HDR weave passes the engine's encoding");
        c.expect(std::strstr(hdr::status_text(d), "LeiaSR weave (experimental)") != nullptr,
                 "the status line names the weave");
    }
    {
        auto in = inputs(Policy::FollowGame, kPQ, OutputKind::LeiaSR);
        c.expect(std::strcmp(hdr::status_text(hdr::decide(in)), "HDR10 through the LeiaSR weave (experimental)") == 0,
                 "HDR10 status line");
        // The game in SDR: left alone, as with any layout.
        in.engine = kOff;
        c.expect(is_sdr_with(hdr::decide(in), Reason::EngineSDR, false), "game in SDR: nothing forced");
    }

    // The weave level: the display's peak, clamped; 1000 nits when unknown.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    c.expect(hdr::leia_weave_peak_nits(true, 800.0f) == 800.0f, "weave level: the display's peak");
    c.expect(hdr::leia_weave_peak_nits(false, 800.0f) == hdr::kLeiaWeavePeakDefaultNits, "not read: 1000 nits");
    c.expect(hdr::leia_weave_peak_nits(true, 0.0f) == hdr::kLeiaWeavePeakDefaultNits, "not reported: 1000 nits");
    c.expect(hdr::leia_weave_peak_nits(true, -5.0f) == hdr::kLeiaWeavePeakDefaultNits, "negative: 1000 nits");
    c.expect(hdr::leia_weave_peak_nits(true, nan) == hdr::kLeiaWeavePeakDefaultNits, "NaN: 1000 nits");
    c.expect(hdr::leia_weave_peak_nits(true, 50.0f) == hdr::kLeiaWeavePeakMinNits, "clamped up");
    c.expect(hdr::leia_weave_peak_nits(true, 20000.0f) == hdr::kLeiaWeavePeakMaxNits &&
                 hdr::leia_weave_peak_nits(true, inf) == hdr::kLeiaWeavePeakMaxNits,
             "clamped down");
}

hdr::ForceObservation obs(bool switching, const hdr::EngineHdr& e, bool hdr_reached, bool swapchain_hdr, int64_t t) {
    hdr::ForceObservation o{};
    o.switching = switching;
    o.engine = e;
    o.hdr_reached = hdr_reached;
    o.swapchain_hdr = swapchain_hdr;
    o.now_ms = t;
    return o;
}

void test_force_attempts(Checker& c) {
    using A = hdr::ForceAction;
    const auto on_sdr = engine(true, 0, 0);

    // Switched on, the engine's sink leaves an SDR device: one device write in the attempt.
    {
        hdr::ForceAttempts f{};
        c.expect(f.step(obs(false, kOff, false, false, 0)) == A::None && f.attempts() == 0, "not switching: nothing");
        c.expect(f.step(obs(true, kOff, false, false, 1000)) == A::SwitchOn && f.attempts() == 1,
                 "the first attempt at once");
        c.expect(f.step(obs(true, kOff, false, false, 2000)) == A::None, "then it waits");
        c.expect(f.step(obs(true, on_sdr, false, false, 1000 + hdr::kForceSettleMs - 1)) == A::None,
                 "on with an SDR device: the engine's own sink gets the settle time");
        c.expect(f.step(obs(true, on_sdr, false, false, 1000 + hdr::kForceSettleMs)) == A::SetDevice &&
                     f.attempts() == 1,
                 "then the device, in the same attempt");
        c.expect(f.step(obs(true, on_sdr, false, false, 6000)) == A::None, "one device write per attempt");

        // HDR reached with an HDR swapchain; held long enough, the attempts start over.
        const int64_t t0 = 7000;
        c.expect(f.step(obs(false, kPQ, true, true, t0)) == A::None, "HDR reached");
        c.expect(f.step(obs(false, kPQ, true, true, t0 + hdr::kForceHoldMs - 1)) == A::None && f.attempts() == 1,
                 "not held long enough yet");
        c.expect(f.step(obs(false, kPQ, true, true, t0 + hdr::kForceHoldMs)) == A::None && f.attempts() == 0,
                 "held: the attempts start over");
        c.expect(f.step(obs(true, kOff, false, false, 200000)) == A::SwitchOn && f.attempts() == 1,
                 "the game switches it off much later: on again at once");
    }

    // Three attempts an interval apart, then refused until re-armed.
    {
        hdr::ForceAttempts f{};
        const int64_t i = hdr::kForceAttemptIntervalMs;
        c.expect(f.step(obs(true, kOff, false, false, 0)) == A::SwitchOn, "attempt 1");
        c.expect(f.step(obs(true, kOff, false, false, hdr::kForceSettleMs)) == A::None,
                 "still off after the settle: no device write");
        c.expect(f.step(obs(true, kOff, false, false, i - 1)) == A::None, "attempts are an interval apart");
        c.expect(f.step(obs(true, kOff, false, false, i)) == A::SwitchOn && f.attempts() == 2, "attempt 2");
        c.expect(f.step(obs(true, kOff, false, false, 2 * i)) == A::SwitchOn && f.attempts() == 3, "attempt 3");
        c.expect(f.step(obs(true, kOff, false, false, 3 * i - 1)) == A::None, "the last attempt gets its interval");
        c.expect(f.step(obs(true, kOff, false, false, 3 * i)) == A::GiveUp && f.refused(), "refused after three");
        c.expect(f.attempts() == hdr::kForceMaxAttempts, "three attempts made");
        c.expect(f.step(obs(true, kOff, false, false, 100 * i)) == A::None, "refused: nothing more");
        c.expect(f.step(obs(false, kPQ, true, false, 200 * i)) == A::None, "refused: nothing more, HDR or not");
        f.rearm();
        c.expect(!f.refused() && f.attempts() == 0, "re-armed");
        c.expect(f.step(obs(true, kOff, false, false, 300 * i)) == A::SwitchOn, "re-armed: an attempt at once");
    }

    // The engine already on with an SDR device: the device write is the attempt.
    {
        hdr::ForceAttempts f{};
        c.expect(f.step(obs(true, on_sdr, false, false, 0)) == A::SetDevice && f.attempts() == 1,
                 "on with an SDR device: the device is the attempt");
        c.expect(f.step(obs(true, on_sdr, false, false, hdr::kForceSettleMs)) == A::None,
                 "no second device write in that attempt");
        c.expect(f.step(obs(true, on_sdr, false, false, hdr::kForceAttemptIntervalMs)) == A::SetDevice &&
                     f.attempts() == 2,
                 "the next attempt");
    }

    // The engine reports HDR, its swapchain stays SDR: refused after an interval.
    {
        hdr::ForceAttempts f{};
        f.step(obs(true, kOff, false, false, 0));
        c.expect(f.step(obs(false, kPQ, true, false, 1000)) == A::None, "HDR reported, swapchain not yet");
        c.expect(f.step(obs(false, kPQ, true, false, hdr::kForceAttemptIntervalMs - 1)) == A::None,
                 "an interval from the attempt");
        c.expect(f.step(obs(false, kPQ, true, false, hdr::kForceAttemptIntervalMs)) == A::GiveUp && f.refused(),
                 "the swapchain stayed SDR: refused");
    }

    // A short swapchain gap after the force held a while is not a refusal.
    {
        hdr::ForceAttempts f{};
        f.step(obs(true, kOff, false, false, 0));
        f.step(obs(false, kPQ, true, true, 1000));
        c.expect(f.step(obs(false, kPQ, true, false, 30000)) == A::None, "a gap starts");
        c.expect(f.step(obs(false, kPQ, true, false, 30000 + hdr::kForceSettleMs - 1)) == A::None,
                 "shorter than the settle");
        c.expect(f.step(obs(false, kPQ, true, true, 33500)) == A::None && !f.refused(), "the swapchain is back");
    }

    // The game's own HDR, an obstacle or another policy: never an action.
    {
        hdr::ForceAttempts own{};
        hdr::ForceAttempts blocked{};
        for (int64_t t = 0; t < 120000; t += 500) {
            c.expect(own.step(obs(false, kPQ, true, (t / 500) % 2 == 0, t)) == A::None, "the game's own HDR: nothing");
            c.expect(blocked.step(obs(false, kOff, false, false, t)) == A::None, "not switching: nothing");
        }
        c.expect(own.attempts() == 0 && !own.refused() && blocked.attempts() == 0 && !blocked.refused(),
                 "nothing counted");
    }

    for (auto a : {A::None, A::SwitchOn, A::SetDevice, A::GiveUp}) {
        c.expect(hdr::tag(a) != nullptr && *hdr::tag(a) != '\0', "force action tag");
    }
}

// What UU3D forced on is given back, and never taken for the game's own.
void test_forced_state(Checker& c) {
    hdr::ForcedState s{};
    c.expect(!s.active() && !s.owns(kOff, 0), "nothing forced");

    s.take(kOff); // the game in SDR: HDR off, device 0, gamut 0
    c.expect(s.active() && s.owns(kOff, 0), "forced");
    s.take(engine(true, 0, 0)); // a device write later in the same force
    const auto r = s.release(1000);
    c.expect(r == hdr::ForceRestore{true, 0, 0}, "the state before the first write comes back");
    c.expect(!s.active(), "released");
    c.expect(s.owns(kPQ, 2000), "still UU3D's until the engine reports off");
    c.expect(!hdr::remember_as_games_own(true, s.owns(kPQ, 2000)),
             "Force SDR never remembers a forced state for the restore");
    c.expect(!s.owns(kOff, 3000), "the engine reports off: no longer UU3D's");
    c.expect(!s.owns(kPQ, 4000), "a later HDR is the game's own");
    c.expect(hdr::remember_as_games_own(true, s.owns(kPQ, 4000)), "and is remembered");
    c.expect(!hdr::remember_as_games_own(false, false), "nothing to remember in SDR");

    hdr::ForcedState t{};
    t.take(engine(true, 1, 0)); // on with an SDR device before
    const auto r2 = t.release(0);
    c.expect(r2 == hdr::ForceRestore{false, 1, 0}, "the switch stays on, the device and gamut go back");
    c.expect(t.owns(engine(true, 1, 0), hdr::ForcedState::kReleaseLagMs - 1), "within the release lag");
    c.expect(!t.owns(engine(true, 1, 0), hdr::ForcedState::kReleaseLagMs), "after the release lag");

    // Forced again before the engine reported the release: what the engine
    // reports then is UU3D's, the game's state is still the one from before.
    hdr::ForcedState u{};
    u.take(kOff);
    u.release(0);
    c.expect(u.owns(kPQ, 100), "settling");
    u.take(engine(true, 0, 0));
    c.expect(u.active() && u.release(200) == hdr::ForceRestore{true, 0, 0},
             "a force taken while a release settles keeps the game's state");
    // After the engine reported off, a new force records the state it finds.
    c.expect(!u.owns(kOff, 300), "settled");
    u.take(engine(true, 1, 0));
    c.expect(u.release(400) == hdr::ForceRestore{false, 1, 0}, "a later force records the state it finds");
}

void test_force_rearm(Checker& c) {
    hdr::ForceKey a{};
    a.policy = Policy::ForceOn;
    a.output_mode = (int32_t)Flat3DOutputMode::SBS;
    a.rendering_method = 0;
    a.native_stereo_fix = true;
    a.display_hdr_on = true;

    using C = hdr::RetryCause;
    c.expect(hdr::force_rearm_cause(a, a) == C::None, "nothing changed");
    auto b = a;
    b.policy = Policy::FollowGame;
    c.expect(hdr::force_rearm_cause(a, b) == C::Policy, "policy");
    b = a;
    b.output_mode = (int32_t)Flat3DOutputMode::TAB;
    c.expect(hdr::force_rearm_cause(a, b) == C::OutputMode, "output mode");
    b = a;
    b.rendering_method = 2;
    c.expect(hdr::force_rearm_cause(a, b) == C::RenderingMethod, "rendering method");
    b = a;
    b.native_stereo_fix = false;
    c.expect(hdr::force_rearm_cause(a, b) == C::RenderingMethod, "Native Stereo Fix");
    auto off = a;
    off.display_hdr_on = false;
    c.expect(hdr::force_rearm_cause(off, a) == C::DisplayHdrOn, "Windows HDR off -> on");
    c.expect(hdr::force_rearm_cause(a, off) == C::None, "Windows HDR on -> off does not");
    c.expect(ascii_non_empty(hdr::retry_text(C::DisplayHdrOn)), "named");
}

void test_force_device_and_luminance(Checker& c) {
    constexpr int32_t k1000 = (int32_t)hdr::OutputDevice::HDR_ACES_1000nit_ST2084;
    constexpr int32_t k2000 = (int32_t)hdr::OutputDevice::HDR_ACES_2000nit_ST2084;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    c.expect(hdr::forced_output_device(true, true, 1500.0f) == k2000, "1500 nits: the 2000 nit curve");
    c.expect(hdr::forced_output_device(true, true, 4000.0f) == k2000, "4000 nits: the 2000 nit curve");
    c.expect(hdr::forced_output_device(true, true, 1499.0f) == k1000, "1499 nits: the 1000 nit curve");
    c.expect(hdr::forced_output_device(true, true, 600.0f) == k1000, "600 nits: the 1000 nit curve");
    c.expect(hdr::forced_output_device(false, true, 4000.0f) == k1000, "calibration off: 1000 nit");
    c.expect(hdr::forced_output_device(true, false, 4000.0f) == k1000, "no read-out: 1000 nit");
    c.expect(hdr::forced_output_device(true, true, nan) == k1000, "garbage: 1000 nit");

    c.expect(hdr::engine_max_luminance(800.4f) == 800 && hdr::engine_max_luminance(800.6f) == 801, "peak rounds");
    c.expect(hdr::engine_max_luminance(299.0f) == 300 && hdr::engine_max_luminance(0.0f) == 300 &&
                 hdr::engine_max_luminance(-5.0f) == 300 && hdr::engine_max_luminance(nan) == 300,
             "peak clamped up to 300");
    c.expect(hdr::engine_max_luminance(10000.0f) == 10000 && hdr::engine_max_luminance(25000.0f) == 10000 &&
                 hdr::engine_max_luminance(inf) == 10000,
             "peak clamped down to 10000");

    c.expect(hdr::engine_min_luminance_nits(0.05f) == 0.05f, "black kept");
    c.expect(hdr::engine_min_luminance_nits(0.0f) == 0.0001f && hdr::engine_min_luminance_nits(-1.0f) == 0.0001f &&
                 hdr::engine_min_luminance_nits(nan) == 0.0001f,
             "black clamped up to 0.0001 (not reported: the engine's default)");
    c.expect(hdr::engine_min_luminance_nits(5.0f) == 1.0f && hdr::engine_min_luminance_nits(inf) == 1.0f,
             "black clamped down to 1");
    c.expect(std::abs(hdr::engine_min_luminance_log10(0.0f) - (-4.0f)) < 0.001f, "log10: -4 for an unknown black");
    c.expect(std::abs(hdr::engine_min_luminance_log10(0.01f) - (-2.0f)) < 0.001f, "log10: 0.01 nits is -2");
    c.expect(std::abs(hdr::engine_min_luminance_log10(5.0f)) < 0.001f, "log10: clamped to 0");
}

// --- Force HDR On, UE4 on D3D11 (the D3D11 route) ---------------------------------

// What the route leaves the engine at: HDR output off, a stock PQ device, Rec2020.
const hdr::EngineHdr kRouteTonemapper = engine(false, 3, 2);

hdr::Inputs d3d11_route_inputs(const hdr::EngineHdr& e = kOff) {
    auto in = inputs(Policy::ForceOn, e, OutputKind::PassThroughLayout, false, false);
    in.display_hdr_known = true;
    in.display_hdr_on = true;
    return in;
}

void test_d3d11_route_decision(Checker& c) {
    // Under way: the 10-bit formats for PQ, the picture (and the status) still SDR.
    const auto switching = hdr::decide(d3d11_route_inputs());
    c.expect(switching.reason == Reason::ForceOnD3D11Switching && switching.target == Encoding::PQ &&
                 switching.eye_pixel_format == hdr::kPF_A2B10G10R10 &&
                 switching.back_buffer_format == hdr::kBackBuffer10Bit && !switching.force_engine_sdr,
             "D3D11 route under way: the 10-bit formats");
    c.expect(switching.hdr() && !switching.passes_hdr(), "under way: formats for HDR, no HDR on screen yet");
    c.expect(std::strncmp(hdr::status_text(switching), "SDR", 3) == 0, "under way: the status says SDR");
    c.expect(std::strcmp(hdr::status_text(switching), hdr::status_text(hdr::detail::sdr(Reason::ForceOnSwitching,
                                                                                         false))) == 0,
             "under way: the same line as route A's switching");
    // With the route's own tonemapper in the engine but not yet established: still under way.
    c.expect(hdr::decide(d3d11_route_inputs(kRouteTonemapper)) == switching, "the tonemapper alone is not established");

    // Established: HDR10 passes through, as on D3D12.
    auto in = d3d11_route_inputs(kRouteTonemapper);
    in.d3d11_route_established = true;
    const auto established = hdr::decide(in);
    c.expect(established.reason == Reason::PassThrough && established.target == Encoding::PQ &&
                 established.eye_pixel_format == hdr::kPF_A2B10G10R10 &&
                 established.back_buffer_format == hdr::kBackBuffer10Bit && !established.force_engine_sdr &&
                 established.passes_hdr(),
             "D3D11 route established: HDR10 pass-through");
    c.expect(std::strcmp(hdr::status_text(established), "HDR10 pass-through") == 0, "established: the status line");

    // The obstacles, in order; each one SDR with nothing forced off.
    struct Row {
        void (*set)(hdr::Inputs&);
        Reason want;
        const char* what;
    };
    const Row rows[]{
        {[](hdr::Inputs& i) { i.extreme_compat = true; }, Reason::ForceOnApiUnsupported, "extreme compatibility"},
        {[](hdr::Inputs& i) { i.capture_must_stay_8bit = true; }, Reason::Capture8Bit, "8-bit capture"},
        {[](hdr::Inputs& i) { i.eye_format_failed = true; }, Reason::EyeFormatFailed, "failed stereo target"},
        {[](hdr::Inputs& i) { i.display_hdr_known = false; }, Reason::ForceOnDisplayUnknown, "display unknown"},
        {[](hdr::Inputs& i) { i.display_hdr_on = false; }, Reason::ForceOnWindowsHdrOff, "Windows HDR off"},
        {[](hdr::Inputs& i) { i.d3d11_blt_model = true; }, Reason::ForceOnBltModel, "blt-model swap chain"},
        {[](hdr::Inputs& i) { i.d3d11_pq_unsupported = true; }, Reason::ForceOnNoHdr10, "no HDR10 support"},
        {[](hdr::Inputs& i) { i.force_refused = true; }, Reason::ForceOnRefused, "refused"},
    };
    constexpr size_t kRows = sizeof(rows) / sizeof(rows[0]);
    for (size_t first = 0; first < kRows; ++first) {
        for (bool established_flag : {false, true}) {
            auto blocked = d3d11_route_inputs(kRouteTonemapper);
            blocked.d3d11_route_established = established_flag;
            for (size_t i = first; i < kRows; ++i) {
                rows[i].set(blocked);
            }
            c.expect(is_sdr_with(hdr::decide(blocked), rows[first].want, false),
                     std::string("D3D11 route blocked first by ") + rows[first].what);
        }
    }
    c.expect(std::strcmp(hdr::status_text(hdr::detail::sdr(Reason::ForceOnBltModel, false)),
                         "SDR (Force HDR On is not available in this game)") == 0,
             "blt-model: not available in this game");

    // D3D12 and UE5 never read the route's inputs.
    for (int api = 1; api < 4; ++api) {
        for (const auto& e : kForceEngines) {
            auto a = inputs(Policy::ForceOn, e, OutputKind::PassThroughLayout, (api & 1) != 0, (api & 2) != 0);
            a.display_hdr_known = true;
            a.display_hdr_on = true;
            const auto base = hdr::decide(a);
            for (int v = 1; v < 8; ++v) {
                auto b = a;
                b.d3d11_blt_model = (v & 1) != 0;
                b.d3d11_pq_unsupported = (v & 2) != 0;
                b.d3d11_route_established = (v & 4) != 0;
                c.expect(hdr::decide(b) == base, "the D3D11 route's inputs are ignored on api " + std::to_string(api));
            }
        }
    }

    // The route's tonemapper with Follow the Game: the game's SDR, as before.
    c.expect(is_sdr_with(hdr::decide(inputs(Policy::FollowGame, kRouteTonemapper, OutputKind::PassThroughLayout,
                                            false, false)),
                         Reason::EngineSDR, false),
             "HDR output off counts as SDR outside the route");
    // The game's own HDR on UE4 D3D11 is still switched off (then the route can start).
    auto own = d3d11_route_inputs(kPQ);
    c.expect(is_sdr_with(hdr::decide(own), Reason::ApiUnsupported, true), "the game's own D3D11 HDR is switched off");
    // Outputs that cannot carry HDR decide as before.
    for (auto out : {OutputKind::Anaglyph, OutputKind::External}) {
        auto o = d3d11_route_inputs();
        o.output = out;
        o.d3d11_route_established = true;
        c.expect(!hdr::decide(o).hdr() && hdr::decide(o).force_engine_sdr, "an SDR-only output: forced SDR");
    }

    c.expect(hdr::d3d11_route_established(true, true, kRouteTonemapper), "established: color space, held, HDR10");
    c.expect(hdr::d3d11_route_established(true, true, engine(false, 4, 2)), "the 2000 nit device too");
    c.expect(!hdr::d3d11_route_established(false, true, kRouteTonemapper), "not without the color space");
    c.expect(!hdr::d3d11_route_established(true, false, kRouteTonemapper), "not with a tonemapper UU3D does not hold");
    c.expect(!hdr::d3d11_route_established(true, true, engine(false, 3, 0)), "not with the Rec709 gamut");
    c.expect(!hdr::d3d11_route_established(true, true, engine(false, 0, 2)), "not with an SDR device");
    c.expect(!hdr::d3d11_route_established(true, true, engine(false, 10, 2)), "not with a game's own device");
    c.expect(!hdr::d3d11_route_established(true, true, hdr::EngineHdr{}), "not with an unknown engine");

    c.expect(!hdr::is_flip_model_swap_effect(0) && !hdr::is_flip_model_swap_effect(1) &&
                 !hdr::is_flip_model_swap_effect(2),
             "DISCARD / SEQUENTIAL are blt-model");
    c.expect(hdr::is_flip_model_swap_effect(3) && hdr::is_flip_model_swap_effect(4), "FLIP_SEQUENTIAL / FLIP_DISCARD");
}

hdr::D3D11RouteObservation route_obs(bool engaged, bool ten_bit, bool chain_pq, const hdr::EngineHdr& e, int64_t t,
                                     int32_t device = 3) {
    hdr::D3D11RouteObservation o{};
    o.engaged = engaged;
    o.backbuffer_10bit = ten_bit;
    o.chain_pq = chain_pq;
    o.engine = e;
    o.device = device;
    o.now_ms = t;
    return o;
}

void test_d3d11_route(Checker& c) {
    using A = hdr::D3D11RouteAction;
    const int64_t i = hdr::kForceAttemptIntervalMs;
    const auto game_sdr = engine(false, 0, 0);
    const auto ours = kRouteTonemapper;

    // Not engaged: nothing, ever.
    {
        hdr::D3D11Route r{};
        for (int64_t t = 0; t < 200000; t += 1000) {
            c.expect(r.step(route_obs(false, (t / 1000) % 2 == 0, false, game_sdr, t)) == A::None,
                     "not engaged: nothing");
        }
        c.expect(!r.color_space_wanted() && !r.holds() && !r.refused() && r.writes() == 0, "not engaged: no state");
    }

    // The whole way in: 8-bit, then 10-bit, the color space, the tonemapper.
    {
        hdr::D3D11Route r{};
        c.expect(r.step(route_obs(true, false, false, game_sdr, 0)) == A::None && !r.color_space_wanted(),
                 "8-bit chain: no color space");
        c.expect(r.step(route_obs(true, false, false, game_sdr, hdr::D3D11Route::kBackbufferWaitMs - 1)) == A::None,
                 "8-bit chain: waited for");
        c.expect(r.step(route_obs(true, true, false, game_sdr, 31000)) == A::None && r.color_space_wanted(),
                 "10-bit chain: the color space is wanted");
        c.expect(!r.holds() && r.writes() == 0, "no tonemapper before the color space is set");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31100)) == A::SetTonemapper && r.writes() == 1 &&
                     r.holds() && r.device() == 3,
                 "the color space is set: the tonemapper, at once");
        c.expect(r.restore() == hdr::D3D11Restore{0, 0}, "what goes back: the game's device and gamut");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31200)) == A::None, "waits for the poll");
        c.expect(r.step(route_obs(true, true, true, ours, 31300)) == A::None && r.holds(), "established");
        c.expect(r.tonemapper_ours(ours, 31300), "the device is UU3D's");

        // The game resets it: a write an interval after the last, three in all, then refused.
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31100 + i - 1)) == A::None, "an interval apart");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31100 + i)) == A::SetTonemapper && r.writes() == 2,
                 "written again");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31100 + 2 * i)) == A::SetTonemapper && r.writes() == 3,
                 "the third write");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31100 + 3 * i)) == A::GiveUp && r.refused() &&
                     r.give_up_cause() == hdr::D3D11GiveUp::Tonemapper && !r.color_space_wanted(),
                 "refused: the game kept resetting it");
        c.expect(r.restore() == hdr::D3D11Restore{0, 0}, "the state from before the first write");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31100 + 3 * i + 1)) == A::Release && !r.holds(),
                 "refused: the tonemapper goes back on the next step");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31100 + 4 * i)) == A::None, "refused: nothing more");
        r.rearm();
        c.expect(!r.refused() && r.writes() == 0, "re-armed");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 31100 + 5 * i)) == A::SetTonemapper, "and again");
    }

    // The 10-bit swap chain never comes: refused after the wait, nothing was held.
    {
        hdr::D3D11Route r{};
        c.expect(r.step(route_obs(true, false, false, game_sdr, 1000)) == A::None, "waiting");
        c.expect(r.step(route_obs(true, false, false, game_sdr, 1000 + hdr::D3D11Route::kBackbufferWaitMs)) ==
                         A::GiveUp &&
                     r.give_up_cause() == hdr::D3D11GiveUp::Backbuffer,
                 "the swap chain stayed 8-bit: refused");
        c.expect(r.step(route_obs(true, true, true, game_sdr, 500000)) == A::None && !r.color_space_wanted(),
                 "refused: nothing, even with a 10-bit chain later");
        // A wait that is interrupted starts over.
        hdr::D3D11Route s{};
        s.step(route_obs(true, false, false, game_sdr, 0));
        s.step(route_obs(false, false, false, game_sdr, 20000));
        c.expect(s.step(route_obs(true, false, false, game_sdr, 25000)) == A::None &&
                     s.step(route_obs(true, false, false, game_sdr, 25000 + hdr::D3D11Route::kBackbufferWaitMs - 1)) ==
                         A::None,
                 "not engaged in between: the wait starts over");
    }

    // Established, then the chain goes 8-bit (the engine recreated it): no
    // color space at once; refused after the wait; the tonemapper goes back.
    {
        hdr::D3D11Route r{};
        r.step(route_obs(true, true, true, game_sdr, 0));
        r.step(route_obs(true, true, true, ours, 100));
        c.expect(r.step(route_obs(true, false, false, ours, 200)) == A::None && !r.color_space_wanted() && r.holds(),
                 "8-bit again: the color space is not wanted, the tonemapper still held");
        c.expect(r.step(route_obs(true, false, false, ours, 200 + hdr::D3D11Route::kBackbufferWaitMs)) == A::GiveUp,
                 "it stays 8-bit: refused");
        c.expect(r.step(route_obs(true, false, false, ours, 200 + hdr::D3D11Route::kBackbufferWaitMs + 1)) ==
                     A::Release,
                 "the tonemapper goes back");
    }

    // Leaving: the tonemapper goes back; it counts as UU3D's while the poll
    // still shows a PQ device, within the lag.
    {
        hdr::D3D11Route r{};
        r.step(route_obs(true, true, true, game_sdr, 0));
        r.step(route_obs(true, true, true, ours, 100));
        c.expect(r.step(route_obs(false, true, true, ours, 1000)) == A::Release && !r.holds() &&
                     !r.color_space_wanted(),
                 "not engaged any more: released, no color space");
        c.expect(r.step(route_obs(false, true, true, ours, 1100)) == A::None, "released once");
        c.expect(r.tonemapper_ours(ours, 1100), "the poll still shows UU3D's device");
        c.expect(!r.tonemapper_ours(game_sdr, 1200), "the restore landed: the game's");
        c.expect(!r.tonemapper_ours(ours, 1000 + hdr::D3D11Route::kReleaseLagMs), "after the lag: the game's");

        // Taken again while the restore may not show yet: the game's state from
        // before stays the record. A release does not reset the attempts (a
        // flapping input cannot turn into unbounded writes).
        hdr::D3D11Route s{};
        s.step(route_obs(true, true, true, game_sdr, 0));
        s.step(route_obs(false, true, true, ours, 100));
        c.expect(s.step(route_obs(true, true, true, ours, 200, 4)) == A::None && !s.holds(),
                 "engaged again within the interval: no write yet");
        c.expect(s.step(route_obs(true, true, true, ours, i, 4)) == A::SetTonemapper && s.device() == 4 &&
                     s.writes() == 2,
                 "taken again (another device), counted");
        c.expect(s.restore() == hdr::D3D11Restore{0, 0}, "the record from before the first force");
        // After the lag a new force records the state it finds.
        hdr::D3D11Route u{};
        u.step(route_obs(true, true, true, engine(false, 1, 1), 0));
        u.step(route_obs(false, true, true, ours, 100));
        u.step(route_obs(true, true, true, engine(false, 2, 0), 100 + hdr::D3D11Route::kReleaseLagMs));
        c.expect(u.restore() == hdr::D3D11Restore{2, 0}, "a later force records what it finds");
    }

    // UU3D's own device change (calibration toggle, display peak) is no attempt;
    // held long enough, the attempts start over.
    {
        hdr::D3D11Route r{};
        r.step(route_obs(true, true, true, game_sdr, 0));
        r.step(route_obs(true, true, true, ours, 100));
        c.expect(r.step(route_obs(true, true, true, ours, 200, 4)) == A::SetTonemapper && r.writes() == 1 &&
                     r.device() == 4,
                 "a device change of UU3D's own: written at once, not counted");
        c.expect(r.step(route_obs(true, true, true, engine(false, 4, 2), 300, 4)) == A::None, "kept");
        c.expect(r.step(route_obs(true, true, true, engine(false, 4, 2), 300 + hdr::kForceHoldMs, 4)) == A::None &&
                     r.writes() == 0,
                 "held: the attempts start over");
    }

    // A re-arm keeps what is held: the next step gives it back if not engaged.
    {
        hdr::D3D11Route r{};
        r.step(route_obs(true, true, true, game_sdr, 0));
        r.rearm();
        c.expect(r.holds(), "a re-arm keeps the tonemapper held");
        c.expect(r.step(route_obs(false, true, true, ours, 100)) == A::Release, "and it goes back");
    }

    for (auto a : {A::None, A::SetTonemapper, A::Release, A::GiveUp}) {
        c.expect(ascii_non_empty(hdr::tag(a)), "route action tag");
    }
    for (auto g : {hdr::D3D11GiveUp::None, hdr::D3D11GiveUp::Backbuffer, hdr::D3D11GiveUp::Tonemapper}) {
        c.expect(ascii_non_empty(hdr::tag(g)), "give-up cause tag");
    }
}

hdr::D3D11BounceObservation bounce_obs(bool wanted, bool taken, int64_t t) {
    hdr::D3D11BounceObservation o{};
    o.wanted = wanted;
    o.step_taken = taken;
    o.now_ms = t;
    return o;
}

void test_d3d11_resize_bounce(Checker& c) {
    using A = hdr::D3D11BounceAction;
    using B = hdr::D3D11ResizeBounce;

    // Not wanted: nothing, ever.
    {
        B b{};
        for (int64_t t = 0; t < 120000; t += 250) {
            c.expect(b.step(bounce_obs(false, (t / 250) % 2 == 0, t)) == A::None, "bounce: not wanted, nothing");
        }
        c.expect(b.bounces() == 0 && !b.restore_pending(), "bounce: not wanted, no state");
    }

    // The engine a moment first, then a bounce; its restore once the engine took
    // the step; the next bounce an interval later, restored at the latest
    // kRestoreAfterMs; then the budget is spent.
    {
        B b{};
        c.expect(b.step(bounce_obs(true, false, 1000)) == A::None, "bounce: wanted, settling");
        c.expect(b.step(bounce_obs(true, false, 1000 + B::kSettleMs - 1)) == A::None, "bounce: still settling");
        c.expect(b.step(bounce_obs(true, false, 1000 + B::kSettleMs)) == A::Shrink && b.bounces() == 1 &&
                     b.restore_pending(),
                 "bounce: settled, the first shrink");
        const int64_t s1 = 1000 + B::kSettleMs;
        c.expect(b.step(bounce_obs(true, false, s1 + 16)) == A::None && b.restore_pending(),
                 "bounce: the step not taken yet, waiting");
        c.expect(b.step(bounce_obs(true, true, s1 + 33)) == A::Restore && !b.restore_pending(),
                 "bounce: the engine took the step, restore at once");
        const int64_t r1 = s1 + 33;
        c.expect(b.step(bounce_obs(true, false, r1 + 1)) == A::None, "bounce: one restore per shrink");
        c.expect(b.step(bounce_obs(true, false, r1 + B::kIntervalMs - 1)) == A::None, "bounce: the interval");
        c.expect(b.step(bounce_obs(true, false, r1 + B::kIntervalMs)) == A::Shrink && b.bounces() == 2,
                 "bounce: the second shrink");
        const int64_t s2 = r1 + B::kIntervalMs;
        c.expect(b.step(bounce_obs(true, false, s2 + B::kRestoreAfterMs - 1)) == A::None, "bounce: restore not due");
        c.expect(b.step(bounce_obs(true, false, s2 + B::kRestoreAfterMs)) == A::Restore,
                 "bounce: the step never shown, restored anyway");
        // The rest of the budget, each shrink with its restore; then nothing more.
        uint32_t shrinks = 2;
        uint32_t restores = 2;
        for (int64_t t = s2 + B::kRestoreAfterMs + 1; t < s2 + 200000; t += 500) {
            const auto a = b.step(bounce_obs(true, false, t));
            shrinks += a == A::Shrink ? 1 : 0;
            restores += a == A::Restore ? 1 : 0;
        }
        c.expect(shrinks == B::kMaxBounces && restores == shrinks, "bounce: the budget is spent");
        c.expect(b.bounces() == B::kMaxBounces && !b.restore_pending(), "bounce: kMaxBounces in all");

        // A re-arm (with the route) starts the budget and the settle over.
        b.rearm();
        const int64_t t0 = s2 + 300000;
        c.expect(b.step(bounce_obs(true, false, t0)) == A::None &&
                     b.step(bounce_obs(true, false, t0 + B::kSettleMs - 1)) == A::None,
                 "bounce: re-armed, settling again");
        c.expect(b.step(bounce_obs(true, false, t0 + B::kSettleMs)) == A::Shrink && b.bounces() == 1,
                 "bounce: re-armed, a new budget");
    }

    // A shrink is always restored - not wanted any more, re-armed, whatever -
    // and nothing new starts before it is.
    {
        B b{};
        b.step(bounce_obs(true, false, 0));
        c.expect(b.step(bounce_obs(true, false, B::kSettleMs)) == A::Shrink, "bounce: shrink");
        c.expect(b.step(bounce_obs(false, false, B::kSettleMs + 10)) == A::None && b.restore_pending(),
                 "bounce: not wanted any more, the restore still pending");
        b.rearm();
        c.expect(b.restore_pending(), "bounce: a re-arm keeps the pending restore");
        c.expect(b.step(bounce_obs(true, false, B::kSettleMs + 20)) == A::None, "bounce: no new shrink before it");
        const int64_t r = B::kSettleMs + B::kRestoreAfterMs;
        c.expect(b.step(bounce_obs(false, false, r)) == A::Restore, "bounce: restored though nothing wants it");
        c.expect(b.step(bounce_obs(true, false, r + 1)) == A::None &&
                     b.step(bounce_obs(true, false, r + 1 + B::kSettleMs)) == A::None,
                 "bounce: settled, but the interval holds across a re-arm");
        c.expect(b.step(bounce_obs(true, false, r + B::kIntervalMs)) == A::Shrink && b.bounces() == 1,
                 "bounce: after the interval, from the re-armed budget");
    }

    // An interrupted wish settles again; the step taken (the chain went 10-bit)
    // ends the bounce and nothing more is wanted.
    {
        B b{};
        b.step(bounce_obs(true, false, 0));
        b.step(bounce_obs(false, false, B::kSettleMs - 100));
        c.expect(b.step(bounce_obs(true, false, B::kSettleMs)) == A::None &&
                     b.step(bounce_obs(true, false, 2 * B::kSettleMs - 1)) == A::None,
                 "bounce: interrupted, settles again");
        c.expect(b.step(bounce_obs(true, false, 2 * B::kSettleMs)) == A::Shrink, "bounce: then shrinks");
        c.expect(b.step(bounce_obs(false, true, 2 * B::kSettleMs + 40)) == A::Restore, "bounce: 10-bit, restored");
        for (int64_t t = 2 * B::kSettleMs + 41; t < 100000; t += 100) {
            c.expect(b.step(bounce_obs(false, true, t)) == A::None, "bounce: 10-bit, nothing more");
        }
        c.expect(b.bounces() == 1, "bounce: one was enough");
    }

    // Every shrink gets exactly one restore, and the budget holds, under any
    // sequence of wishes, re-arms and evidence.
    {
        B b{};
        uint32_t shrinks = 0;
        uint32_t restores = 0;
        uint32_t since_rearm = 0;
        uint32_t lcg = 12345;
        bool budget_ok = true;
        bool paired = true;
        for (int64_t t = 0; t < 600000; t += 37) {
            lcg = lcg * 1103515245u + 12345u;
            const bool wanted = ((lcg >> 16) & 7u) != 0;
            const bool taken = ((lcg >> 20) & 3u) == 0;
            if (((lcg >> 8) & 1023u) == 0) {
                b.rearm();
                since_rearm = 0;
            }
            switch (b.step(bounce_obs(wanted, taken, t))) {
            case A::Shrink:
                paired = paired && shrinks == restores;
                ++shrinks;
                ++since_rearm;
                break;
            case A::Restore:
                ++restores;
                paired = paired && shrinks == restores;
                break;
            default:
                break;
            }
            budget_ok = budget_ok && since_rearm <= B::kMaxBounces;
        }
        c.expect(paired && (shrinks == restores || shrinks == restores + 1), "bounce: shrinks and restores pair up");
        c.expect(budget_ok, "bounce: never more than kMaxBounces per re-arm");
        c.expect(shrinks > 0, "bounce: the random walk bounced at all");
    }

    // Both bounces fit in the route's wait for the 10-bit chain.
    c.expect(B::kSettleMs + B::kMaxBounces * (B::kRestoreAfterMs + B::kIntervalMs) < hdr::D3D11Route::kBackbufferWaitMs,
             "bounce: fits in the route's wait");
    c.expect(B::kStepWindowMs > B::kRestoreAfterMs && B::kStepRows > 0 && B::kStepRows % 2 == 0,
             "bounce: the hooks' window outlasts the restore, the step keeps sizes even");

    for (auto a : {A::None, A::Shrink, A::Restore}) {
        c.expect(ascii_non_empty(hdr::tag(a)), "bounce action tag");
    }
}

void test_chain_color_space(Checker& c) {
    using A = hdr::ChainAction;
    const hdr::ChainKey k10{0x1000, 0x2000, 28 /* R10G10B10A2_UNORM */, 3840, 2160, 0};

    // Nothing wanted: nothing.
    {
        hdr::ChainColorSpace s{};
        c.expect(s.step(k10, true, false, 0) == A::None && !s.pq() && !s.set_on_chain(), "nothing wanted");
        c.expect(s.step(k10, false, true, 0) == A::None, "wanted on a chain that cannot: nothing");
    }

    // Set, kept, put back.
    {
        hdr::ChainColorSpace s{};
        c.expect(s.step(k10, true, true, 0) == A::SetPQ, "wanted: set");
        s.on_set_pq(true);
        c.expect(s.pq() && s.set_on_chain(), "set");
        c.expect(s.step(k10, true, true, 0) == A::None, "not every present");
        c.expect(s.step(k10, true, false, 0) == A::SetSDR, "not wanted any more: put back");
        s.on_set_sdr();
        c.expect(!s.pq() && !s.set_on_chain() && s.step(k10, true, false, 0) == A::None, "put back once");
    }

    // New buffers on the same swap chain: set again; gone 8-bit: put back.
    {
        hdr::ChainColorSpace s{};
        s.step(k10, true, true, 0);
        s.on_set_pq(true);
        auto resized = k10;
        resized.buffers_generation = 1; // ResizeBuffers, same size and buffer address
        c.expect(s.step(resized, true, true, 0) == A::SetPQ && !s.pq(), "new buffers: set again");
        s.on_set_pq(true);
        auto eight = resized;
        eight.format = 87; // B8G8R8A8_UNORM
        eight.buffers_generation = 2;
        c.expect(s.step(eight, false, true, 0) == A::SetSDR, "the same chain gone 8-bit: SDR back, never HDR10 there");
        s.on_set_sdr();
        c.expect(s.step(eight, false, true, 0) == A::None, "and nothing more");
    }

    // A new swap chain: UU3D's color space was on the old one only.
    {
        hdr::ChainColorSpace s{};
        s.step(k10, true, true, 0);
        s.on_set_pq(true);
        auto other = k10;
        other.swapchain = 0x5000;
        c.expect(s.step(other, true, false, 0) == A::None && !s.set_on_chain(), "a new swap chain: nothing to put back");
    }

    // Cannot: not retried every present; another chain or a re-arm tries again.
    {
        hdr::ChainColorSpace s{};
        c.expect(s.step(k10, true, true, 0) == A::SetPQ, "first try");
        s.on_set_pq(false);
        c.expect(s.unsupported() && !s.pq() && !s.set_on_chain(), "cannot");
        c.expect(s.step(k10, true, true, 0) == A::None && s.unsupported(), "not retried");
        c.expect(s.step(k10, true, false, 0) == A::None && s.unsupported(), "the verdict stays while not wanted");
        c.expect(s.step(k10, true, true, 1) == A::SetPQ && !s.unsupported(), "a re-arm tries again");
        s.on_set_pq(false);
        auto resized = k10;
        resized.width = 2560;
        c.expect(s.step(resized, true, true, 1) == A::SetPQ, "another chain tries again");
    }

    // The present path's words.
    for (bool want : {false, true}) {
        for (uint32_t rearm : {0u, 1u, 7u, 0x3FFFFFFFu}) {
            const auto v = hdr::pack_chain_request(want, rearm);
            c.expect(hdr::chain_request_wants_pq(v) == want && hdr::chain_request_rearm(v) == rearm,
                     "chain request round trip");
        }
        for (bool unsupported : {false, true}) {
            const auto r = hdr::pack_chain_report(want, unsupported);
            c.expect(hdr::chain_report_pq(r) == want && hdr::chain_report_unsupported(r) == unsupported,
                     "chain report round trip");
        }
    }
    c.expect(hdr::pack_chain_request(false, 0) == 0 && hdr::pack_chain_report(false, false) == 0,
             "the atomics' initial values are nothing asked, nothing found");
}

void test_pack(Checker& c) {
    for (const auto& e : {kUnknown, kOff, kPQ, kPQ2000, kScRGB, kScRGB2000, kLinear}) {
        c.expect(hdr::unpack_engine_hdr(hdr::pack(e)) == e, "pack round trip dev=" + std::to_string(e.output_device));
    }
    auto e = kPQ;
    e.max_nits = 1000;
    e.color_gamut = 4;
    c.expect(hdr::unpack_engine_hdr(hdr::pack(e)) == e, "pack round trip with max nits");
    e.output_device = -5;
    c.expect(hdr::unpack_engine_hdr(hdr::pack(e)).output_device == -5, "negative device survives");
    e.output_device = 1 << 20;
    e.max_nits = 1 << 20;
    const auto sat = hdr::unpack_engine_hdr(hdr::pack(e));
    c.expect(sat.output_device == INT16_MAX && sat.max_nits == UINT16_MAX, "out of range values saturate");
    c.expect(hdr::encoding_of(sat) == Encoding::SDR, "a saturated device is not an HDR device");
    e.max_nits = -3;
    c.expect(hdr::unpack_engine_hdr(hdr::pack(e)).max_nits == 0, "negative max nits clamp to 0");
    c.expect(hdr::pack(kUnknown) == 0, "unknown packs to 0 (the atomic's initial value)");
}

void test_migration(Checker& c) {
    // A config from before the combo: the old toggle decides.
    c.expect(hdr::migrate_policy(std::nullopt, true) == Policy::ForceSDR, "old Force SDR on");
    c.expect(hdr::migrate_policy(std::nullopt, false) == Policy::FollowGame, "old Force SDR off -> Follow the Game");
    // Once the combo is saved the old toggle no longer counts.
    c.expect(hdr::migrate_policy(0, false) == Policy::ForceSDR, "saved Force SDR beats the old key");
    c.expect(hdr::migrate_policy(1, true) == Policy::FollowGame, "saved Follow the Game beats the old key");
    c.expect(hdr::migrate_policy(2, true) == Policy::ForceOn, "saved Force HDR On");
    c.expect(hdr::migrate_policy(7, false) == Policy::ForceSDR, "garbage falls back to Force SDR");
    c.expect(hdr::migrate_policy(-1, false) == Policy::ForceSDR, "negative falls back to Force SDR");
    c.expect(hdr::policy_from_value(1) == Policy::FollowGame, "policy_from_value");
}

void test_compositor_encodings(Checker& c) {
    using K = hdr::BackBufferKind;

    // Output: FP16 is scRGB whatever else holds; 8-bit is SDR whatever else holds.
    for (const auto& e : {kUnknown, kOff, kPQ, kScRGB}) {
        for (bool pq : {false, true}) {
            c.expect(hdr::output_encoding(K::Float16, pq, e) == Encoding::SCRGB, "FP16 backbuffer is scRGB");
            c.expect(hdr::output_encoding(K::Other, pq, e) == Encoding::SDR, "8-bit backbuffer is SDR");
        }
    }
    // 10-bit: PQ from the tracked color space OR the engine's PQ report; else SDR (gamma 2.2).
    c.expect(hdr::output_encoding(K::TenBit, false, kUnknown) == Encoding::SDR, "10-bit, nothing known: SDR");
    c.expect(hdr::output_encoding(K::TenBit, false, kOff) == Encoding::SDR, "10-bit, engine SDR: SDR");
    c.expect(hdr::output_encoding(K::TenBit, true, kOff) == Encoding::PQ, "10-bit, tracked PQ: PQ");
    c.expect(hdr::output_encoding(K::TenBit, false, kPQ) == Encoding::PQ, "10-bit, engine PQ: PQ (D3D11)");
    c.expect(hdr::output_encoding(K::TenBit, false, kPQ2000) == Encoding::PQ, "10-bit, engine PQ 2000: PQ");
    c.expect(hdr::output_encoding(K::TenBit, false, kScRGB) == Encoding::SDR, "10-bit, engine scRGB: not PQ");
    c.expect(hdr::output_encoding(K::TenBit, false, kLinear) == Encoding::SDR, "10-bit, engine linear: SDR");

    // Eyes: the engine's encoding, or the output's when the eyes are the backbuffer.
    for (auto out : {Encoding::SDR, Encoding::PQ, Encoding::SCRGB}) {
        c.expect(hdr::eye_encoding(kUnknown, false, out) == Encoding::SDR, "eyes: unknown engine is SDR");
        c.expect(hdr::eye_encoding(kOff, false, out) == Encoding::SDR, "eyes: engine SDR is SDR");
        c.expect(hdr::eye_encoding(kPQ, false, out) == Encoding::PQ, "eyes: engine PQ is PQ (8-bit target too)");
        c.expect(hdr::eye_encoding(kScRGB, false, out) == Encoding::SCRGB, "eyes: engine scRGB");
        c.expect(hdr::eye_encoding(kLinear, false, out) == Encoding::SDR, "eyes: linear device is SDR");
        c.expect(hdr::eye_encoding(kPQ, true, out) == out, "eyes are the backbuffer: the output's encoding");

        // Force HDR On's D3D11 route: HDR output off, the tonemapper's device set
        // by UU3D - what the device encodes. Without the flag, as before.
        c.expect(hdr::eye_encoding(engine(false, 3, 2), false, out) == Encoding::SDR, "device 3, HDR off: SDR");
        c.expect(hdr::eye_encoding(engine(false, 3, 2), false, out, true) == Encoding::PQ, "route device 3: PQ");
        c.expect(hdr::eye_encoding(engine(false, 4, 2), false, out, true) == Encoding::PQ, "route device 4: PQ");
        c.expect(hdr::eye_encoding(engine(false, 3, 0), false, out, true) == Encoding::PQ,
                 "route: PQ is the device's, whatever the gamut");
        c.expect(hdr::eye_encoding(engine(false, 0, 0), false, out, true) == Encoding::SDR, "route, SDR device: SDR");
        c.expect(hdr::eye_encoding(engine(false, 10, 2), false, out, true) == Encoding::SDR,
                 "route: a game's own device with HDR off is not taken for PQ");
        c.expect(hdr::eye_encoding(hdr::EngineHdr{}, false, out, true) == Encoding::SDR, "route, unknown engine: SDR");
        c.expect(hdr::eye_encoding(engine(false, 3, 2), true, out, true) == out, "route, eyes are the backbuffer");
        c.expect(hdr::eye_encoding(kScRGB, false, out, true) == Encoding::SCRGB, "route flag, the engine's own HDR");
    }
    // The route's output: a 10-bit chain with UU3D's HDR10 color space is PQ.
    c.expect(hdr::output_encoding(K::TenBit, true, engine(false, 3, 2)) == Encoding::PQ, "route output: PQ");
    c.expect(hdr::output_encoding(K::TenBit, false, engine(false, 3, 2)) == Encoding::SDR,
             "route output before the color space: SDR");
    c.expect(hdr::output_encoding(K::Other, true, engine(false, 3, 2)) == Encoding::SDR, "never PQ on 8 bits");

    // The default: SDR eyes and an 8-bit backbuffer convert nothing.
    const auto out_default = hdr::output_encoding(K::Other, false, kOff);
    const auto eye_default = hdr::eye_encoding(kOff, false, out_default);
    c.expect(out_default == Encoding::SDR && eye_default == Encoding::SDR, "default encodings are SDR / SDR");
    c.expect(!hdr::sdr_eyes_into_hdr_output(eye_default, out_default), "default: no sRGB encode");
    // An SDR game in an HDR backbuffer keeps the sRGB encode it always had.
    c.expect(hdr::sdr_eyes_into_hdr_output(hdr::eye_encoding(kOff, false, Encoding::SCRGB), Encoding::SCRGB),
             "SDR game in an scRGB backbuffer is encoded");
    c.expect(hdr::sdr_eyes_into_hdr_output(Encoding::SDR, Encoding::PQ), "SDR eyes into PQ are encoded");
    c.expect(!hdr::sdr_eyes_into_hdr_output(Encoding::PQ, Encoding::PQ), "PQ eyes into PQ pass through");
    c.expect(!hdr::sdr_eyes_into_hdr_output(Encoding::PQ, Encoding::SDR), "PQ eyes into SDR are normalised, not encoded");
}

void test_paper_white(Checker& c) {
    c.expect(hdr::paper_white_nits(false, 240.0f, 200.0f) == 200.0f, "Auto off: the slider");
    c.expect(hdr::paper_white_nits(true, 240.0f, 200.0f) == 240.0f, "Auto: the Windows SDR brightness");
    c.expect(hdr::paper_white_nits(true, 0.0f, 150.0f) == 150.0f, "Auto, not readable: the slider");
    c.expect(hdr::paper_white_nits(true, 80.0f, 150.0f) == 80.0f, "Auto: 80 nits (the Windows minimum)");
    c.expect(hdr::paper_white_nits(true, 60.0f, 150.0f) == hdr::kPaperWhiteMinNits, "Auto: clamped up to 80");
    c.expect(hdr::paper_white_nits(true, 600.0f, 150.0f) == hdr::kPaperWhiteMaxNits, "Auto: clamped down to 480");
    c.expect(hdr::paper_white_nits(true, 5.0f, 150.0f) == 150.0f, "Auto: a garbage value falls back to the slider");
    c.expect(hdr::paper_white_nits(true, -1.0f, 150.0f) == 150.0f, "Auto: negative falls back to the slider");
}

void test_luminance_range(Checker& c) {
    auto e = kPQ;
    e.max_nits = 1000;
    auto r = hdr::luminance_range(e, true, 0.05f, 800.0f);
    c.expect(r.max_nits == 1000.0f && r.min_nits == 0.05f && std::strcmp(r.source, "engine") == 0,
             "the engine's peak wins, the display's black");
    r = hdr::luminance_range(kPQ, true, 0.05f, 800.0f);
    c.expect(r.max_nits == 800.0f && std::strcmp(r.source, "display") == 0, "no engine peak: the display's");
    r = hdr::luminance_range(kPQ, false, 0.05f, 800.0f);
    c.expect(r.max_nits == 0.0f && r.min_nits == 0.0f && std::strcmp(r.source, "default") == 0,
             "nothing known: FSR's default");
    r = hdr::luminance_range(kUnknown, true, 0.0f, 600.0f);
    c.expect(r.max_nits == 600.0f && r.min_nits == 0.0f, "unknown engine, display peak only");
    r = hdr::luminance_range(e, true, 2000.0f, 0.0f);
    c.expect(r.max_nits == 1000.0f && r.min_nits == 0.0f, "a black above the peak is dropped");
}

void test_second_eye_streak(Checker& c) {
    hdr::SecondEyeFormatStreak s{};
    const auto k = hdr::SecondEyeFormatStreak::kFailAfter;
    for (uint32_t i = 1; i < k; ++i) {
        c.expect(!s.on_copy(true), "no failure before kFailAfter skips");
    }
    c.expect(s.on_copy(true), "failure on the kFailAfter-th skip");
    for (uint32_t i = 1; i < k; ++i) {
        c.expect(!s.on_copy(true), "quiet after a failure");
    }
    c.expect(s.on_copy(true), "a persisting mismatch fails again");

    hdr::SecondEyeFormatStreak t{};
    for (uint32_t i = 1; i < k; ++i) {
        t.on_copy(true);
    }
    c.expect(!t.on_copy(false) && t.run() == 0, "a matching copy ends the run");
    c.expect(!t.on_copy(true) && t.run() == 1, "and a new run starts from one");
}

void test_retry(Checker& c) {
    hdr::RetryKey a{};
    a.policy = Policy::FollowGame;
    a.output_mode = (int32_t)Flat3DOutputMode::SBS;
    a.rendering_method = 0;
    a.native_stereo_fix = true;
    a.engine_hdr = true;

    using C = hdr::RetryCause;
    c.expect(hdr::retry_cause(a, a) == C::None, "nothing changed: no retry");

    auto b = a;
    b.policy = Policy::ForceSDR;
    c.expect(hdr::retry_cause(a, b) == C::Policy, "policy change retries");
    b = a;
    b.output_mode = (int32_t)Flat3DOutputMode::ROW_INTERLACED;
    c.expect(hdr::retry_cause(a, b) == C::OutputMode, "output mode change retries");
    b = a;
    b.rendering_method = 1;
    c.expect(hdr::retry_cause(a, b) == C::RenderingMethod, "rendering method change retries");
    b = a;
    b.native_stereo_fix = false;
    c.expect(hdr::retry_cause(a, b) == C::RenderingMethod, "Native Stereo Fix toggle retries");

    auto off = a;
    off.engine_hdr = false;
    c.expect(hdr::retry_cause(off, a) == C::EngineHdrOn, "the game's HDR off -> on retries");
    c.expect(hdr::retry_cause(a, off) == C::None, "the game's HDR on -> off does not");

    // A user change is named before the engine's own.
    auto both = a;
    both.policy = Policy::ForceSDR;
    c.expect(hdr::retry_cause(off, both) == C::Policy, "a user change wins over the engine");

    c.expect(hdr::kEngineRetryMinIntervalS > 0, "the engine-caused retry is rate-limited");
    for (auto cause : {C::Policy, C::OutputMode, C::RenderingMethod, C::EngineHdrOn, C::DisplayHdrOn}) {
        const char* text = hdr::retry_text(cause);
        c.expect(text != nullptr && *text != '\0', "retry causes are named");
        for (const char* p = text; p != nullptr && *p != '\0'; ++p) {
            c.expect((unsigned char)*p >= 0x20 && (unsigned char)*p < 0x80, "retry causes are ASCII");
        }
    }
}

void test_dxgi_formats(Checker& c) {
    using vrmod::flat3d::backbuffer_kind_of;
    using vrmod::flat3d::copy_families_differ;
    using vrmod::flat3d::view_format_for;
    using K = hdr::BackBufferKind;

    // Within a family (typeless / typed / sRGB) the copy stays as it was.
    c.expect(!copy_families_differ(DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM), "BGRA8 typeless / unorm");
    c.expect(!copy_families_differ(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM), "BGRA8 srgb / unorm");
    c.expect(!copy_families_differ(DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM), "10-bit family");
    c.expect(!copy_families_differ(DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT), "FP16 family");
    // The 8-bit layouts are one family: what the stereo path always copied is left alone.
    c.expect(!copy_families_differ(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM), "RGBA8 / BGRA8 kept");
    // Across the known families: invalid, never issued.
    c.expect(copy_families_differ(DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM), "8-bit / 10-bit");
    c.expect(copy_families_differ(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_B8G8R8A8_TYPELESS), "10-bit / 8-bit");
    c.expect(copy_families_differ(DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT), "8-bit / FP16");
    c.expect(copy_families_differ(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM), "FP16 / 10-bit");
    // Formats outside the families are never called a mismatch.
    c.expect(!copy_families_differ(DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM), "other / 8-bit");
    c.expect(!copy_families_differ(DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R10G10B10A2_UNORM), "unknown / 10-bit");

    c.expect(backbuffer_kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT) == K::Float16, "FP16 backbuffer kind");
    c.expect(backbuffer_kind_of(DXGI_FORMAT_R10G10B10A2_UNORM) == K::TenBit, "10-bit backbuffer kind");
    c.expect(backbuffer_kind_of(DXGI_FORMAT_B8G8R8A8_UNORM) == K::Other, "8-bit backbuffer kind");
    c.expect(backbuffer_kind_of(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) == K::Other, "8-bit sRGB backbuffer kind");

    c.expect(view_format_for(DXGI_FORMAT_R10G10B10A2_TYPELESS) == DXGI_FORMAT_R10G10B10A2_UNORM, "10-bit view");
    c.expect(view_format_for(DXGI_FORMAT_R16G16B16A16_TYPELESS) == DXGI_FORMAT_R16G16B16A16_FLOAT, "FP16 view");
    c.expect(view_format_for(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, "typed stays");
}

bool ascii_non_empty(const char* s) {
    if (s == nullptr || *s == '\0') {
        return false;
    }
    for (; *s != '\0'; ++s) {
        if ((unsigned char)*s >= 0x80 || (unsigned char)*s < 0x20) {
            return false;
        }
    }
    return true;
}

void test_names(Checker& c) {
    for (int r = 0; r < (int)Reason::Count; ++r) {
        hdr::Decision d{};
        d.reason = (Reason)r;
        if (d.reason == Reason::PassThrough || d.reason == Reason::LeiaSRWeave) {
            const char* says = d.reason == Reason::PassThrough ? "pass-through" : "LeiaSR weave";
            for (auto e : {Encoding::PQ, Encoding::SCRGB}) {
                d.target = e;
                c.expect(ascii_non_empty(hdr::status_text(d)), "HDR status line");
                c.expect(std::strstr(hdr::status_text(d), says) != nullptr, std::string("HDR status says ") + says);
            }
        } else {
            c.expect(ascii_non_empty(hdr::status_text(d)), "status line for reason " + std::to_string(r));
            c.expect(std::strncmp(hdr::status_text(d), "SDR", 3) == 0, "SDR status starts with SDR " + std::to_string(r));
        }
        c.expect(ascii_non_empty(hdr::tag(d.reason)) && std::strcmp(hdr::tag(d.reason), "?") != 0,
                 "log tag for reason " + std::to_string(r));
    }
    for (auto p : {Policy::ForceSDR, Policy::FollowGame, Policy::ForceOn}) {
        c.expect(ascii_non_empty(hdr::tag(p)), "policy tag");
    }
    for (auto e : {Encoding::SDR, Encoding::PQ, Encoding::SCRGB}) {
        c.expect(ascii_non_empty(hdr::name(e)), "encoding name");
    }
    for (uint8_t pf : {hdr::kPF_Unknown, hdr::kPF_B8G8R8A8, hdr::kPF_A2B10G10R10, hdr::kPF_FloatRGBA}) {
        c.expect(ascii_non_empty(hdr::pixel_format_name(pf)) && std::strcmp(hdr::pixel_format_name(pf), "?") != 0,
                 "pixel format name " + std::to_string(pf));
    }
}
} // namespace

int test_flat3d_hdr() {
    int failures{};
    Checker c{failures};
    test_encoding(c);
    test_output_kind(c);
    test_decision_table(c);
    test_force_on_decision(c);
    test_leia_hdr(c);
    test_force_attempts(c);
    test_forced_state(c);
    test_force_rearm(c);
    test_force_device_and_luminance(c);
    test_d3d11_route_decision(c);
    test_d3d11_route(c);
    test_d3d11_resize_bounce(c);
    test_chain_color_space(c);
    test_pack(c);
    test_migration(c);
    test_names(c);
    test_compositor_encodings(c);
    test_paper_white(c);
    test_luminance_range(c);
    test_second_eye_streak(c);
    test_retry(c);
    test_dxgi_formats(c);
    return failures;
}
