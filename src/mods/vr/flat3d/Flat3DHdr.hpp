#pragma once

// HDR policy of the 3D Display runtime: which encoding the stereo picture is
// carried in from the engine to the output, and whether the engine's own HDR
// output has to be switched off; the compositors' eye / output encodings. D3D-free
// and Windows-free, so the whole decision table is unit-tested
// (tests/Flat3DHdrTests.cpp).
//
// VR (VR_Flat3D.cpp) feeds it: the "HDR Output" option, the engine's HDR
// console variables (polled on the game thread), the API, the output mode.
// It re-decides every present and publishes the Decision; the render target
// hooks and the compositors read the published copy. Nothing is decided once
// at injection: the game's HDR setting, the option and the output mode can all
// change while the game runs.

#include <cstdint>
#include <optional>

#include "Flat3DShaders.hpp" // Flat3DColorSpace, Flat3DOutputMode

namespace vrmod::flat3d::hdr {

// The "HDR Output" option (Flat3D_HDROutput); the values are the config values.
enum class Policy : int32_t {
    ForceSDR = 0,   // switch the engine's HDR output off (the default, and the behaviour before this option)
    FollowGame = 1, // pass the game's own HDR through where the output can carry it
    ForceOn = 2,    // switch Unreal's HDR on: not implemented yet, resolves like FollowGame (the menu does not offer it)
};

// How the picture's values are encoded (the engine's tonemapper output).
enum class Encoding : uint8_t {
    SDR,   // sRGB / gamma 2.2, 0..1
    PQ,    // HDR10: SMPTE ST 2084, Rec. 2020
    SCRGB, // linear Rec. 709, 1.0 = 80 nits, beyond 0..1
};

// --- Unreal values ------------------------------------------------------------

// EPixelFormat (the stereo render target, the eye pixel format).
constexpr uint8_t kPF_Unknown = 0; // "no request": leave the engine's own format
constexpr uint8_t kPF_B8G8R8A8 = 2;
constexpr uint8_t kPF_FloatRGBA = 10;
constexpr uint8_t kPF_A2B10G10R10 = 18;

// r.DefaultBackBufferPixelFormat.
constexpr int32_t kBackBufferKeep = -1; // not a cvar value: leave the engine's own value
constexpr int32_t kBackBuffer8Bit = 0;  // PF_B8G8R8A8
constexpr int32_t kBackBufferFloatRGBA = 3;
constexpr int32_t kBackBuffer10Bit = 4; // PF_A2B10G10R10

// r.HDR.Display.OutputDevice (EDisplayOutputFormat).
enum class OutputDevice : int32_t {
    SDR_sRGB = 0,
    SDR_Rec709 = 1,
    SDR_ExplicitGamma = 2,
    HDR_ACES_1000nit_ST2084 = 3,
    HDR_ACES_2000nit_ST2084 = 4,
    HDR_ACES_1000nit_ScRGB = 5,
    HDR_ACES_2000nit_ScRGB = 6,
    HDR_LinearEXR = 7,
    HDR_LinearNoToneCurve = 8,
    HDR_LinearWithToneCurve = 9,
};

// r.HDR.Display.ColorGamut (EDisplayColorGamut), for the log.
enum class ColorGamut : int32_t {
    Rec709 = 0,
    DCI_P3 = 1,
    Rec2020 = 2,
    ACES_AP0 = 3,
    ACES_AP1 = 4,
};

// --- The engine's HDR state -----------------------------------------------------

// From the engine's console variables. A game that switched HDR on before UU3D
// was injected never shows the swapchain hook a color space, and D3D11 tracks
// none at all; the cvars cover both.
struct EngineHdr {
    bool known{false};        // r.HDR.EnableHDROutput was found and read
    bool enabled{false};      // r.HDR.EnableHDROutput != 0
    int32_t output_device{0}; // r.HDR.Display.OutputDevice (OutputDevice)
    int32_t color_gamut{0};   // r.HDR.Display.ColorGamut (ColorGamut)
    int32_t max_nits{0};      // r.HDR.Display.MaxLuminance (UE5.1+); 0 = absent or the engine's default

    constexpr bool operator==(const EngineHdr&) const = default;
};

constexpr bool is_sdr_output_device(int32_t device) {
    return device >= (int32_t)OutputDevice::SDR_sRGB && device <= (int32_t)OutputDevice::SDR_ExplicitGamma;
}

// A device number past the stock list is a game's own tonemapper output
// (Hogwarts Legacy: 10, its HDR10 path with the in-game calibration).
constexpr bool is_custom_output_device(int32_t device) {
    return device > (int32_t)OutputDevice::HDR_LinearWithToneCurve;
}

// The encoding of the engine's tonemapper output. The linear devices (7..9) are
// capture / virtual production outputs no display path of ours understands.
// A game's own device does not say what it encodes, but its gamut does: BT.2020
// is the HDR10 gamut and HDR10 is ST 2084, so that is PQ (the stock PQ devices
// set the same gamut). A custom device with any other gamut stays unsupported.
constexpr Encoding encoding_of(const EngineHdr& e) {
    if (!e.known || !e.enabled) {
        return Encoding::SDR;
    }
    switch ((OutputDevice)e.output_device) {
    case OutputDevice::HDR_ACES_1000nit_ST2084:
    case OutputDevice::HDR_ACES_2000nit_ST2084:
        return Encoding::PQ;
    case OutputDevice::HDR_ACES_1000nit_ScRGB:
    case OutputDevice::HDR_ACES_2000nit_ScRGB:
        return Encoding::SCRGB;
    default:
        return is_custom_output_device(e.output_device) && e.color_gamut == (int32_t)ColorGamut::Rec2020
                   ? Encoding::PQ
                   : Encoding::SDR;
    }
}

// EngineHdr in one lock-free 64-bit word (written on the game thread, read on
// the present thread). The ints saturate to 16 bits: the real values are tiny,
// and a saturated garbage value still decodes to "not an HDR device".
namespace detail {
constexpr uint16_t to_u16_saturated(int32_t v, int32_t lo, int32_t hi) {
    return (uint16_t)(v < lo ? lo : v > hi ? hi : v);
}
} // namespace detail

constexpr uint64_t pack(const EngineHdr& e) {
    return (uint64_t)(e.known ? 1u : 0u) | ((uint64_t)(e.enabled ? 1u : 0u) << 1) |
           ((uint64_t)detail::to_u16_saturated(e.output_device, INT16_MIN, INT16_MAX) << 16) |
           ((uint64_t)detail::to_u16_saturated(e.color_gamut, INT16_MIN, INT16_MAX) << 32) |
           ((uint64_t)detail::to_u16_saturated(e.max_nits, 0, UINT16_MAX) << 48);
}

constexpr EngineHdr unpack_engine_hdr(uint64_t v) {
    EngineHdr e{};
    e.known = (v & 1u) != 0;
    e.enabled = (v & 2u) != 0;
    e.output_device = (int16_t)(uint16_t)(v >> 16);
    e.color_gamut = (int16_t)(uint16_t)(v >> 32);
    e.max_nits = (int32_t)(uint16_t)(v >> 48);
    return e;
}

// --- Output ---------------------------------------------------------------------

enum class OutputKind : uint8_t {
    PassThroughLayout, // SbS, TaB, interlaced, checkerboard, dual display, frame packed: the eyes reach the screen as they are
    LeiaSR,            // the weaver is SDR-only until its HDR phase
    Anaglyph,          // color matrices defined on SDR values
    External,          // Katanga and any plugin-owned output: an 8-bit consumer outside our swapchain
};

constexpr OutputKind output_kind_of(Flat3DOutputMode m) {
    switch (m) {
    case Flat3DOutputMode::LEIA_SR:
        return OutputKind::LeiaSR;
    case Flat3DOutputMode::KATANGA:
        return OutputKind::External;
    case Flat3DOutputMode::ANAGLYPH_RC:
    case Flat3DOutputMode::ANAGLYPH_RC_DUBOIS:
    case Flat3DOutputMode::ANAGLYPH_RC_DEGHOSTED:
    case Flat3DOutputMode::ANAGLYPH_RC_COMPROMISE:
    case Flat3DOutputMode::ANAGLYPH_GM:
    case Flat3DOutputMode::ANAGLYPH_GM_DUBOIS:
    case Flat3DOutputMode::ANAGLYPH_GM_DEGHOSTED:
    case Flat3DOutputMode::ANAGLYPH_BLUE_AMBER:
        return OutputKind::Anaglyph;
    default:
        return OutputKind::PassThroughLayout;
    }
}

constexpr Flat3DColorSpace to_color_space(Encoding e) {
    switch (e) {
    case Encoding::PQ: return Flat3DColorSpace::HDR10_PQ;
    case Encoding::SCRGB: return Flat3DColorSpace::SCRGB;
    default: return Flat3DColorSpace::SDR;
    }
}

constexpr Encoding encoding_of(Flat3DColorSpace cs) {
    switch (cs) {
    case Flat3DColorSpace::HDR10_PQ: return Encoding::PQ;
    case Flat3DColorSpace::SCRGB: return Encoding::SCRGB;
    default: return Encoding::SDR;
    }
}

// The eye (stereo render target) format that holds an encoding without loss:
// PQ is defined on 10 bits, scRGB goes beyond 0..1 and needs float.
constexpr uint8_t eye_pixel_format_for(Encoding e) {
    switch (e) {
    case Encoding::PQ: return kPF_A2B10G10R10;
    case Encoding::SCRGB: return kPF_FloatRGBA;
    default: return kPF_B8G8R8A8;
    }
}

constexpr int32_t back_buffer_format_for(Encoding e) {
    switch (e) {
    case Encoding::PQ: return kBackBuffer10Bit;
    case Encoding::SCRGB: return kBackBufferFloatRGBA;
    default: return kBackBuffer8Bit;
    }
}

// --- The decision ---------------------------------------------------------------

struct Inputs {
    Policy policy{Policy::ForceSDR};
    EngineHdr engine{};
    bool d3d12{false};
    bool ue5{false};
    OutputKind output{OutputKind::PassThroughLayout};
    bool extreme_compat{false};         // the eyes are the real backbuffer (no stereo target of ours)
    bool capture_must_stay_8bit{false}; // a title whose stereo capture target is BGRA8-only
    bool eye_format_failed{false};      // the HDR stereo target could not be created (set by the allocation hooks)
};

// Why the target is what it is. Every value has a status line (status_text).
enum class Reason : uint8_t {
    PassThrough,             // HDR: the engine's encoding goes through untouched
    PolicyForceSDR,          // the option says Force SDR
    EngineUnknown,           // the engine's HDR cvars were not read (yet)
    EngineSDR,               // the game is not outputting HDR
    EngineDeviceUnsupported, // HDR on, but an output device we cannot carry (linear / capture outputs)
    ForceOnNotImplemented,   // Force HDR On with the game in SDR
    OutputAnaglyph,
    OutputLeiaSR,
    OutputExternal,
    ApiUnsupported,          // D3D11 before UE5: the engine's HDR needs exclusive fullscreen there
    Capture8Bit,
    EyeFormatFailed,
    Count,
};

struct Decision {
    Encoding target{Encoding::SDR};
    // Switch the engine's HDR output off while the swapchain or the engine is
    // HDR (VR::update_flat3d_params). Set whenever an HDR-encoded picture would
    // be wrong for the output; never just because the game is in SDR.
    bool force_engine_sdr{false};
    uint8_t eye_pixel_format{kPF_B8G8R8A8};    // kPF_*: the stereo render target (kPF_Unknown = no request)
    Reason reason{Reason::EngineUnknown};
    int32_t back_buffer_format{kBackBuffer8Bit}; // kBackBuffer*: r.DefaultBackBufferPixelFormat

    constexpr bool hdr() const { return target != Encoding::SDR; }
    constexpr bool operator==(const Decision&) const = default;
};
// Published through std::atomic<Decision>: keep it one lock-free word.
static_assert(sizeof(Decision) == 8);

namespace detail {
constexpr Decision sdr(Reason reason, bool force_engine_sdr) {
    Decision d{};
    d.reason = reason;
    d.force_engine_sdr = force_engine_sdr;
    return d;
}
} // namespace detail

// HDR only when the option allows it, the engine outputs an encoding we carry,
// the API can present it, the output shows the eyes as they are, and the stereo
// targets can hold it. Checked in that order: the first failing check names the
// status line. Output kinds come before the engine state so that Katanga /
// anaglyph keep forcing SDR (as Katanga always did) even while the engine state
// is unknown and only the swapchain says HDR.
constexpr Decision decide(const Inputs& in) {
    using detail::sdr;

    if (in.policy == Policy::ForceSDR) {
        return sdr(Reason::PolicyForceSDR, true);
    }

    switch (in.output) {
    case OutputKind::Anaglyph: return sdr(Reason::OutputAnaglyph, true);
    case OutputKind::LeiaSR: return sdr(Reason::OutputLeiaSR, true);
    case OutputKind::External: return sdr(Reason::OutputExternal, true);
    default: break;
    }

    // The game itself is in SDR: nothing to force, and nothing to pass through.
    if (!in.engine.known) {
        return sdr(Reason::EngineUnknown, false);
    }
    if (!in.engine.enabled || is_sdr_output_device(in.engine.output_device)) {
        return sdr(in.policy == Policy::ForceOn ? Reason::ForceOnNotImplemented : Reason::EngineSDR, false);
    }

    const auto encoding = encoding_of(in.engine);

    // Left alone, as before: a linear output is a deliberate developer setting,
    // and the compositor already treats an FP16 swapchain as scRGB.
    if (encoding == Encoding::SDR) {
        return sdr(Reason::EngineDeviceUnsupported, false);
    }

    // From here on the engine tone-maps for HDR whatever the target holds (UE4
    // picks the tonemapper output from r.HDR.Display.OutputDevice alone), so
    // every SDR result has to switch the engine's HDR off or the picture is
    // a washed-out PQ / scRGB image on an SDR path.
    if (!in.d3d12 && !in.ue5) {
        return sdr(Reason::ApiUnsupported, true);
    }
    if (in.capture_must_stay_8bit) {
        return sdr(Reason::Capture8Bit, true);
    }
    if (in.eye_format_failed) {
        return sdr(Reason::EyeFormatFailed, true);
    }

    Decision d{};
    d.target = encoding;
    d.force_engine_sdr = false;
    d.reason = Reason::PassThrough;

    // Extreme compatibility: the eye source is the engine's real backbuffer,
    // which the engine itself creates in its HDR format. There is no stereo
    // target of ours to request a format for, and overriding
    // r.DefaultBackBufferPixelFormat would fight the engine's own HDR
    // backbuffer choice - so no format request at all.
    if (in.extreme_compat) {
        d.eye_pixel_format = kPF_Unknown;
        d.back_buffer_format = kBackBufferKeep;
    } else {
        d.eye_pixel_format = eye_pixel_format_for(encoding);
        d.back_buffer_format = back_buffer_format_for(encoding);
    }

    return d;
}

// --- Compositor encodings ---------------------------------------------------------
// The compositors are told two encodings: the EYES' (what the engine wrote into
// the stereo target) and the OUTPUT's (the backbuffer the repack writes). Their
// pair decides every conversion; neither is inferred from a texture format.

// The swapchain's backbuffer format, as far as its encoding goes. The DXGI
// mapping is flat3d::backbuffer_kind_of (Flat3DDxgiFormat.hpp).
enum class BackBufferKind : uint8_t {
    Other,   // 8-bit and everything else: SDR
    TenBit,  // R10G10B10A2: HDR10 with a PQ color space, plain gamma 2.2 SDR otherwise
    Float16, // R16G16B16A16_FLOAT: scRGB
};

// FP16 is scRGB. 10-bit is PQ only when the D3D12 swapchain hook saw the game set
// a PQ color space, or the engine reports PQ output (D3D11 tracks no color space,
// and a color space set before injection is never seen): SDR titles commonly
// run R10G10B10A2 swapchains with plain gamma 2.2. Anything else is SDR.
constexpr Encoding output_encoding(BackBufferKind backbuffer, bool swapchain_pq, const EngineHdr& engine) {
    switch (backbuffer) {
    case BackBufferKind::Float16:
        return Encoding::SCRGB;
    case BackBufferKind::TenBit:
        return swapchain_pq || encoding_of(engine) == Encoding::PQ ? Encoding::PQ : Encoding::SDR;
    default:
        return Encoding::SDR;
    }
}

// The engine's tonemapper writes its HDR encoding into the stereo target
// whatever that target's format is - an 8-bit target included, for the moments
// before it is reallocated - so the eyes carry the engine's encoding whenever
// its HDR output is on. Extreme compatibility reads the eyes from the real
// backbuffer, which holds the output's encoding by construction.
constexpr Encoding eye_encoding(const EngineHdr& engine, bool eyes_are_backbuffer, Encoding output) {
    return eyes_are_backbuffer ? output : encoding_of(engine);
}

// The one conversion the compositors had before the eye encoding was explicit:
// SDR (sRGB) eyes shown in an HDR backbuffer, encoded at paper white.
constexpr bool sdr_eyes_into_hdr_output(Encoding eye, Encoding output) {
    return eye == Encoding::SDR && output != Encoding::SDR;
}

// SDR white inside an HDR picture (the HUD, the UU3D menu and the cursor drawn
// into HDR eyes, SDR eyes shown in an HDR backbuffer, HDR normalised to SDR).
// Auto: the Windows "SDR content brightness" when it could be read; otherwise,
// and with Auto off, the HDR Paper White slider.
constexpr float kPaperWhiteMinNits = 80.0f;
constexpr float kPaperWhiteMaxNits = 480.0f; // the top of the Windows slider
constexpr float paper_white_nits(bool auto_on, float windows_sdr_white_nits, float manual_nits) {
    if (auto_on && windows_sdr_white_nits >= kPaperWhiteMinNits * 0.5f && windows_sdr_white_nits <= 10000.0f) {
        return windows_sdr_white_nits < kPaperWhiteMinNits   ? kPaperWhiteMinNits
               : windows_sdr_white_nits > kPaperWhiteMaxNits ? kPaperWhiteMaxNits
                                                             : windows_sdr_white_nits;
    }
    return manual_nits;
}

// The luminance range frame generation decodes HDR eyes with: the engine's own
// peak (r.HDR.Display.MaxLuminance) when it sets one, else the display's
// (IDXGIOutput6, Windows HDR Calibration included); max_nits == 0 = neither is
// known (FSR's default stays). min_nits: the display's black, 0 = unknown.
struct LuminanceRange {
    float min_nits{0.0f};
    float max_nits{0.0f};
    const char* source{"default"}; // log token
};

constexpr LuminanceRange luminance_range(const EngineHdr& engine, bool display_valid, float display_min_nits,
                                         float display_max_nits) {
    LuminanceRange r{};
    if (engine.known && engine.max_nits > 0) {
        r.max_nits = (float)engine.max_nits;
        r.source = "engine";
    } else if (display_valid && display_max_nits > 0.0f) {
        r.max_nits = display_max_nits;
        r.source = "display";
    }
    if (display_valid && display_min_nits > 0.0f && (r.max_nits == 0.0f || display_min_nits < r.max_nits)) {
        r.min_nits = display_min_nits;
    }
    return r;
}

// --- Second-eye copies ----------------------------------------------------------
// Native Stereo Fix (and AFW) bring the second eye in a texture of its own that
// is copied into the stereo pair. A copy between two format families is invalid
// and is never issued; the eye then keeps its last image. A mismatch that
// outlasts a reallocation (the capture is recreated right after the stereo
// target) means the two will not agree, and the HDR decision falls back to SDR.
class SecondEyeFormatStreak {
public:
    static constexpr uint32_t kFailAfter = 60; // consecutive presents with a skipped copy

    // Once per present that copied (or skipped) the second eye. True on every
    // kFailAfter-th consecutive skip: the caller fails the HDR stereo target
    // (sticky until a retry clears it; a mismatch that persists fails it again).
    constexpr bool on_copy(bool skipped) {
        if (!skipped) {
            m_run = 0;
            return false;
        }
        if (++m_run >= kFailAfter) {
            m_run = 0;
            return true;
        }
        return false;
    }

    constexpr uint32_t run() const { return m_run; }

private:
    uint32_t m_run{0};
};

// --- Another attempt after a failed HDR stereo target ----------------------------
// The "HDR render target could not be created" flag is sticky (the decision
// stays SDR). A change the user or the game makes clears it once, so fixing the
// cause gets another attempt without a retry loop on an unchanged setup.
struct RetryKey {
    Policy policy{Policy::ForceSDR};
    int32_t output_mode{0};
    int32_t rendering_method{0};
    bool native_stereo_fix{false};
    bool engine_hdr{false}; // encoding_of(engine) != SDR

    constexpr bool operator==(const RetryKey&) const = default;
};

enum class RetryCause : uint8_t { None, Policy, OutputMode, RenderingMethod, EngineHdrOn };

// Why `now` deserves another attempt after `before`. The engine's HDR only
// counts when it goes from off to on. EngineHdrOn is the one cause the game
// can produce by itself (re-applying its HDR setting after the failure's Force
// SDR switched it off), so the caller rate-limits it (kEngineRetryMinIntervalS).
constexpr RetryCause retry_cause(const RetryKey& before, const RetryKey& now) {
    if (now.policy != before.policy) {
        return RetryCause::Policy;
    }
    if (now.output_mode != before.output_mode) {
        return RetryCause::OutputMode;
    }
    if (now.rendering_method != before.rendering_method || now.native_stereo_fix != before.native_stereo_fix) {
        return RetryCause::RenderingMethod;
    }
    if (now.engine_hdr && !before.engine_hdr) {
        return RetryCause::EngineHdrOn;
    }
    return RetryCause::None;
}

constexpr int32_t kEngineRetryMinIntervalS = 30;

constexpr const char* retry_text(RetryCause c) {
    switch (c) {
    case RetryCause::Policy: return "HDR Output changed";
    case RetryCause::OutputMode: return "output mode changed";
    case RetryCause::RenderingMethod: return "rendering method changed";
    case RetryCause::EngineHdrOn: return "the game's HDR was switched on";
    default: return "";
    }
}

// --- Config migration -------------------------------------------------------------

constexpr Policy policy_from_value(int32_t v) {
    switch (v) {
    case (int32_t)Policy::FollowGame: return Policy::FollowGame;
    case (int32_t)Policy::ForceOn: return Policy::ForceOn;
    default: return Policy::ForceSDR; // includes garbage: the safe default
    }
}

// Before the combo, Flat3D_ForceSDR (default true) was the option. A config
// written before the combo existed has no Flat3D_HDROutput entry: there an old
// Flat3D_ForceSDR=false keeps meaning "let the game's HDR through". Once the
// config has a Flat3D_HDROutput entry (written on the first save after the
// user's pick, or after this migration), only the combo counts.
// saved_combo: the Flat3D_HDROutput entry of the loaded config, if any.
constexpr Policy migrate_policy(std::optional<int32_t> saved_combo, bool legacy_force_sdr) {
    if (saved_combo.has_value()) {
        return policy_from_value(*saved_combo);
    }
    return legacy_force_sdr ? Policy::ForceSDR : Policy::FollowGame;
}

// --- Names ------------------------------------------------------------------------

constexpr const char* name(Encoding e) {
    switch (e) {
    case Encoding::PQ: return "PQ";
    case Encoding::SCRGB: return "scRGB";
    default: return "SDR";
    }
}

// Log tokens.
constexpr const char* tag(Policy p) {
    switch (p) {
    case Policy::FollowGame: return "follow-game";
    case Policy::ForceOn: return "force-on";
    default: return "force-sdr";
    }
}

constexpr const char* tag(Reason r) {
    switch (r) {
    case Reason::PassThrough: return "pass-through";
    case Reason::PolicyForceSDR: return "force-sdr";
    case Reason::EngineUnknown: return "engine-unknown";
    case Reason::EngineSDR: return "engine-sdr";
    case Reason::EngineDeviceUnsupported: return "engine-device-unsupported";
    case Reason::ForceOnNotImplemented: return "force-on-not-implemented";
    case Reason::OutputAnaglyph: return "anaglyph";
    case Reason::OutputLeiaSR: return "leiasr";
    case Reason::OutputExternal: return "external-output";
    case Reason::ApiUnsupported: return "api";
    case Reason::Capture8Bit: return "capture-8bit";
    case Reason::EyeFormatFailed: return "eye-format-failed";
    default: return "?";
    }
}

constexpr const char* pixel_format_name(uint8_t pf) {
    switch (pf) {
    case kPF_Unknown: return "engine";
    case kPF_B8G8R8A8: return "B8G8R8A8";
    case kPF_FloatRGBA: return "FloatRGBA";
    case kPF_A2B10G10R10: return "A2B10G10R10";
    default: return "?";
    }
}

// One short line for the 3D Display page.
constexpr const char* status_text(const Decision& d) {
    switch (d.reason) {
    case Reason::PassThrough:
        return d.target == Encoding::PQ      ? "HDR10 pass-through"
               : d.target == Encoding::SCRGB ? "scRGB pass-through"
                                             : "SDR";
    case Reason::PolicyForceSDR: return "SDR (Force SDR)";
    case Reason::EngineUnknown: return "SDR (the game's HDR setting is not known yet)";
    case Reason::EngineSDR: return "SDR (the game is not outputting HDR)";
    case Reason::EngineDeviceUnsupported: return "SDR (the game's HDR output type is not supported)";
    case Reason::ForceOnNotImplemented: return "SDR (Force HDR On is not implemented yet)";
    case Reason::OutputAnaglyph: return "SDR (HDR is not available with Anaglyph)";
    case Reason::OutputLeiaSR: return "SDR (HDR is not available with LeiaSR yet)";
    case Reason::OutputExternal: return "SDR (HDR is not available with this output)";
    case Reason::ApiUnsupported: return "SDR (HDR needs DX12 in this engine version)";
    case Reason::Capture8Bit: return "SDR (this game's stereo capture is 8-bit only)";
    case Reason::EyeFormatFailed: return "SDR (the HDR render target could not be created)";
    default: return "SDR";
    }
}

} // namespace vrmod::flat3d::hdr
