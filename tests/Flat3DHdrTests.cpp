// The 3D Display HDR policy (Flat3DHdr.hpp): the engine encoding, the decision
// table, the packed engine state, the config migration and the status lines.
#include <cstdint>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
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
    for (int32_t dev : {7, 8, 9, 10, -1, 1000}) {
        c.expect(hdr::encoding_of(engine(true, dev)) == Encoding::SDR, "unsupported device " + std::to_string(dev));
        c.expect(!hdr::is_sdr_output_device(dev), "not an SDR device " + std::to_string(dev));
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

                for (auto p : {Policy::FollowGame, Policy::ForceOn}) {
                    const auto d = hdr::decide(inputs(p, e, out, d3d12, ue5));
                    const std::string pctx = std::string(hdr::tag(p)) + ": " + ctx;
                    const auto enc = hdr::encoding_of(e);

                    if (out == OutputKind::Anaglyph) {
                        c.expect(is_sdr_with(d, Reason::OutputAnaglyph, true), "anaglyph forces SDR: " + pctx);
                    } else if (out == OutputKind::LeiaSR) {
                        c.expect(is_sdr_with(d, Reason::OutputLeiaSR, true), "LeiaSR forces SDR: " + pctx);
                    } else if (out == OutputKind::External) {
                        c.expect(is_sdr_with(d, Reason::OutputExternal, true), "external forces SDR: " + pctx);
                    } else if (!e.known) {
                        c.expect(is_sdr_with(d, Reason::EngineUnknown, false), "unknown engine: " + pctx);
                    } else if (!e.enabled || hdr::is_sdr_output_device(e.output_device)) {
                        const auto r = p == Policy::ForceOn ? Reason::ForceOnNotImplemented : Reason::EngineSDR;
                        c.expect(is_sdr_with(d, r, false), "game in SDR is left alone: " + pctx);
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
        if (d.reason == Reason::PassThrough) {
            for (auto e : {Encoding::PQ, Encoding::SCRGB}) {
                d.target = e;
                c.expect(ascii_non_empty(hdr::status_text(d)), "pass-through status line");
                c.expect(std::strstr(hdr::status_text(d), "pass-through") != nullptr, "pass-through says so");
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
    test_pack(c);
    test_migration(c);
    test_names(c);
    return failures;
}
