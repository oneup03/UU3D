// The 3D Display HDR policy (Flat3DHdr.hpp): the engine encoding, the decision
// table, the packed engine state, the config migration, the status lines, the
// compositor encodings and their helpers (Flat3DDxgiFormat.hpp).
#include <cstdint>
#include <cstring>
#include <iostream>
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
    }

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
    for (auto cause : {C::Policy, C::OutputMode, C::RenderingMethod, C::EngineHdrOn}) {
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
    test_compositor_encodings(c);
    test_paper_white(c);
    test_luminance_range(c);
    test_second_eye_streak(c);
    test_retry(c);
    test_dxgi_formats(c);
    return failures;
}
