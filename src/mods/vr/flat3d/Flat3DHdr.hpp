#pragma once

// HDR policy of the 3D Display runtime: which encoding the stereo picture is
// carried in from the engine to the output, and whether the engine's own HDR
// output has to be switched off (or, under Force HDR On, on); the compositors'
// eye / output encodings. D3D-free
// and Windows-free, so the whole decision table is unit-tested
// (tests/Flat3DHdrTests.cpp).
//
// VR (VR_Flat3D.cpp) feeds it: the "HDR Output" option, the engine's HDR
// console variables (polled on the game thread), the API, the output mode.
// It re-decides every present and publishes the Decision; the render target
// hooks and the compositors read the published copy. Nothing is decided once
// at injection: the game's HDR setting, the option and the output mode can all
// change while the game runs.

#include <cmath>
#include <cstdint>
#include <optional>

#include "Flat3DShaders.hpp" // Flat3DColorSpace, Flat3DOutputMode

namespace vrmod::flat3d::hdr {

// The "HDR Output" option (Flat3D_HDROutput); the values are the config values.
enum class Policy : int32_t {
    ForceSDR = 0,   // switch the engine's HDR output off (the default, and the behaviour before this option)
    FollowGame = 1, // pass the game's own HDR through where the output can carry it
    ForceOn = 2,    // FollowGame, and switch Unreal's own HDR output on where the game left it off
                    // (D3D12, and UE5 on D3D11; ForceAttempts, ForcedState)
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
    LeiaSR,            // SDR, unless the experimental HDR weave is on (Inputs::leia_hdr)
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
    // LeiaSR only (the other outputs never read these): the experimental HDR
    // weave (Flat3D_LeiaSRHDR) makes LeiaSR decide like a pass-through layout;
    // leia_hdr_failed = the compositor could not set it up (sticky for the session).
    bool leia_hdr{false};
    bool leia_hdr_failed{false};
    // Force HDR On only (the other policies never read these):
    bool display_hdr_known{false}; // the game window's display was read (Flat3DDisplayHdr)
    bool display_hdr_on{false};    // Windows HDR is on for that display
    bool force_refused{false};     // ForceAttempts gave up on this setup
};

// Why the target is what it is. Every value has a status line (status_text).
enum class Reason : uint8_t {
    PassThrough,             // HDR: the engine's encoding goes through untouched
    PolicyForceSDR,          // the option says Force SDR
    EngineUnknown,           // the engine's HDR cvars were not read (yet)
    EngineSDR,               // the game is not outputting HDR
    EngineDeviceUnsupported, // HDR on, but an output device we cannot carry (linear / capture outputs)
    OutputAnaglyph,
    OutputLeiaSR,
    OutputExternal,
    ApiUnsupported,          // D3D11 before UE5: the engine's HDR needs exclusive fullscreen there
    Capture8Bit,
    EyeFormatFailed,
    // Force HDR On with the game in SDR:
    ForceOnSwitching,        // nothing in the way: UU3D is switching the engine's HDR on (ForceAttempts)
    ForceOnRefused,          // ForceAttempts gave up: the engine stayed SDR
    ForceOnWindowsHdrOff,    // Windows HDR is off for the game window's display
    ForceOnDisplayUnknown,   // the display has not been read yet
    ForceOnApiUnsupported,   // D3D11 before UE5 (its HDR needs exclusive fullscreen; a later route)
    // LeiaSR with the experimental HDR weave (Inputs::leia_hdr):
    LeiaSRWeave,             // HDR: the engine's encoding through the weave (scaled down, woven, scaled back up)
    LeiaHdrFailed,           // the compositor could not set the HDR weave up: SDR for the session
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

// Force HDR On with the game in SDR: the first thing in the way of switching
// the engine's HDR on, else the state of the attempts. The game is in SDR, so
// nothing is forced off; and nothing is forced on where FollowGame would not
// carry the result (the API, an 8-bit-only capture, a failed HDR stereo target)
// or where the engine cannot engage (Windows HDR off for the display).
constexpr Decision force_on_while_sdr(const Inputs& in) {
    if (!in.d3d12 && !in.ue5) {
        return sdr(Reason::ForceOnApiUnsupported, false);
    }
    if (in.capture_must_stay_8bit) {
        return sdr(Reason::Capture8Bit, false);
    }
    if (in.eye_format_failed) {
        return sdr(Reason::EyeFormatFailed, false);
    }
    if (!in.display_hdr_known) {
        return sdr(Reason::ForceOnDisplayUnknown, false);
    }
    if (!in.display_hdr_on) {
        return sdr(Reason::ForceOnWindowsHdrOff, false);
    }
    return sdr(in.force_refused ? Reason::ForceOnRefused : Reason::ForceOnSwitching, false);
}
} // namespace detail

// HDR only when the option allows it, the engine outputs an encoding we carry,
// the API can present it, the output shows the eyes as they are, and the stereo
// targets can hold it. Checked in that order: the first failing check names the
// status line. Output kinds come before the engine state so that Katanga /
// anaglyph keep forcing SDR (as Katanga always did) even while the engine state
// is unknown and only the swapchain says HDR.
// Force HDR On differs from Follow the Game only while the game is in SDR
// (force_on_while_sdr); once the engine reports HDR - its own or switched on by
// UU3D - the two decide alike.
constexpr Decision decide(const Inputs& in) {
    using detail::sdr;

    if (in.policy == Policy::ForceSDR) {
        return sdr(Reason::PolicyForceSDR, true);
    }

    switch (in.output) {
    case OutputKind::Anaglyph: return sdr(Reason::OutputAnaglyph, true);
    case OutputKind::LeiaSR:
        // The experimental HDR weave (Flat3D_LeiaSRHDR): from here on LeiaSR
        // decides like a pass-through layout - the compositors bring the picture
        // into 0..1 for the weaver and back up after it. Off, or failed: SDR.
        if (!in.leia_hdr) {
            return sdr(Reason::OutputLeiaSR, true);
        }
        if (in.leia_hdr_failed) {
            return sdr(Reason::LeiaHdrFailed, true);
        }
        break;
    case OutputKind::External: return sdr(Reason::OutputExternal, true);
    default: break;
    }

    // The game itself is in SDR: nothing to force, and nothing to pass through.
    if (!in.engine.known) {
        return sdr(Reason::EngineUnknown, false);
    }
    if (!in.engine.enabled || is_sdr_output_device(in.engine.output_device)) {
        return in.policy == Policy::ForceOn ? detail::force_on_while_sdr(in) : sdr(Reason::EngineSDR, false);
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
    d.reason = in.output == OutputKind::LeiaSR ? Reason::LeiaSRWeave : Reason::PassThrough;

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

// The LeiaSR HDR weave's level (Flat3D_LeiaSRHDR): the picture is woven in
// linear light divided by this and capped at 1.0 - the range the weaver is
// built for - and multiplied by it again after the weave. The display's peak
// (Windows HDR Calibration included): the display cannot show more, so the cap
// loses nothing it would show. Not reported: 1000 nits. A garbage value takes
// the nearer bound.
constexpr float kLeiaWeavePeakDefaultNits = 1000.0f;
constexpr float kLeiaWeavePeakMinNits = 100.0f;
constexpr float kLeiaWeavePeakMaxNits = 10000.0f;

constexpr float leia_weave_peak_nits(bool display_valid, float display_max_nits) {
    if (!display_valid || !(display_max_nits > 0.0f)) {
        return kLeiaWeavePeakDefaultNits; // NaN included
    }
    return display_max_nits < kLeiaWeavePeakMinNits   ? kLeiaWeavePeakMinNits
           : display_max_nits > kLeiaWeavePeakMaxNits ? kLeiaWeavePeakMaxNits
                                                      : display_max_nits;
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

enum class RetryCause : uint8_t { None, Policy, OutputMode, RenderingMethod, EngineHdrOn, DisplayHdrOn };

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
    case RetryCause::DisplayHdrOn: return "Windows HDR was switched on";
    default: return "";
    }
}

// --- Force HDR On -------------------------------------------------------------------
// Policy::ForceOn switches Unreal's own HDR output on where the game left it off:
// r.HDR.EnableHDROutput 1 (the engine then recreates its swapchain as HDR10 on
// D3D12, and on UE5 D3D11), and the output device / gamut where the engine's own
// sink does not set them. The present thread decides (VR::update_flat3d_params),
// the game thread writes the console variables.

constexpr uint32_t kForceMaxAttempts = 3;
constexpr int64_t kForceAttemptIntervalMs = 10000; // attempts at least this far apart
constexpr int64_t kForceSettleMs = 3000;           // the engine's own sink may set the device first
constexpr int64_t kForceHoldMs = 60000;            // a force that held this long: a later loss starts over
constexpr float kForce2000NitFromNits = 1500.0f;   // display peak from which the 2000 nit curve is nearer

enum class ForceAction : uint8_t {
    None,
    SwitchOn,  // r.HDR.EnableHDROutput 1 (an attempt)
    SetDevice, // r.HDR.Display.OutputDevice forced_output_device() + ColorGamut Rec2020: on, but an SDR device
    GiveUp,    // the game refused: give back what was forced; refused until re-armed
};

struct ForceObservation {
    bool switching{false};     // the decision is Reason::ForceOnSwitching (and no restore of the game's own HDR is pending)
    EngineHdr engine{};
    bool hdr_reached{false};   // the decision passes HDR through
    bool swapchain_hdr{false}; // the game's backbuffer is 10-bit or FP16
    int64_t now_ms{0};
};

// The attempts. Once per present under Force HDR On:
// - switching: an attempt at once, then at most one every kForceAttemptIntervalMs,
//   kForceMaxAttempts in all. An attempt is SwitchOn (engine off) or SetDevice
//   (engine on with an SDR device). After a SwitchOn the engine gets
//   kForceSettleMs; on, but still on an SDR device: one SetDevice in the same
//   attempt. Still SDR one interval after the last attempt: GiveUp.
// - the engine reports HDR after an attempt but the swapchain stays 8-bit (HDR
//   compiled out, the RHI says the display cannot): GiveUp once that has lasted
//   kForceSettleMs and the attempt is an interval old.
// - HDR held for kForceHoldMs: the attempts start over, so a game that switches
//   its HDR off much later (a settings apply) gets switched on again.
// Refused stays until rearm() (VR: the policy, output mode or rendering method
// changes, or Windows HDR for the display goes from off to on).
class ForceAttempts {
public:
    constexpr ForceAction step(const ForceObservation& o) {
        if (m_refused) {
            return ForceAction::None;
        }

        if (o.hdr_reached) {
            if (m_attempts == 0) {
                m_held_since_ms = -1;
                m_mismatch_since_ms = -1;
                return ForceAction::None; // the game's own HDR, or a force that held
            }
            if (o.swapchain_hdr) {
                m_mismatch_since_ms = -1;
                if (m_held_since_ms < 0) {
                    m_held_since_ms = o.now_ms;
                } else if (o.now_ms - m_held_since_ms >= kForceHoldMs) {
                    m_attempts = 0;
                    m_held_since_ms = -1;
                }
                return ForceAction::None;
            }
            m_held_since_ms = -1;
            if (m_mismatch_since_ms < 0) {
                m_mismatch_since_ms = o.now_ms;
            }
            if (o.now_ms - m_mismatch_since_ms >= kForceSettleMs &&
                o.now_ms - m_last_attempt_ms >= kForceAttemptIntervalMs) {
                m_refused = true;
                return ForceAction::GiveUp;
            }
            return ForceAction::None;
        }

        m_held_since_ms = -1;
        m_mismatch_since_ms = -1;

        if (!o.switching) {
            return ForceAction::None;
        }

        const bool first = m_attempts == 0;
        const int64_t since = o.now_ms - m_last_attempt_ms;

        if (!first && !m_device_sent && o.engine.enabled && is_sdr_output_device(o.engine.output_device) &&
            since >= kForceSettleMs) {
            m_device_sent = true;
            return ForceAction::SetDevice;
        }
        if (!first && since < kForceAttemptIntervalMs) {
            return ForceAction::None;
        }
        if (m_attempts >= kForceMaxAttempts) {
            m_refused = true;
            return ForceAction::GiveUp;
        }

        ++m_attempts;
        m_last_attempt_ms = o.now_ms;
        m_device_sent = o.engine.enabled;
        return o.engine.enabled ? ForceAction::SetDevice : ForceAction::SwitchOn;
    }

    constexpr void rearm() { *this = ForceAttempts{}; }
    constexpr bool refused() const { return m_refused; }
    constexpr uint32_t attempts() const { return m_attempts; }

private:
    uint32_t m_attempts{0};
    int64_t m_last_attempt_ms{0};
    bool m_device_sent{false};
    bool m_refused{false};
    int64_t m_held_since_ms{-1};     // HDR with an HDR swapchain since (after an attempt)
    int64_t m_mismatch_since_ms{-1}; // engine HDR with an SDR swapchain since (after an attempt)
};

// The engine state UU3D changed when it switched the engine's HDR on, to give
// it back - and the rule that a state UU3D forced on is never taken for the
// game's own: the Force SDR restore (VR) puts the game's own HDR back on after
// Force SDR switched it off, and must never "restore" a forced state.
struct ForceRestore {
    bool switch_off{false}; // r.HDR.EnableHDROutput was 0 before UU3D switched it on
    int32_t output_device{0};
    int32_t color_gamut{0};

    constexpr bool operator==(const ForceRestore&) const = default;
};

class ForcedState {
public:
    // After a release the engine's HDR counts as UU3D's until the poll reports
    // it off (it lags by up to a second) or this long has passed.
    static constexpr int64_t kReleaseLagMs = 15000;

    // UU3D is about to write the engine's HDR console variables. The state
    // before is recorded on the first write only - and a force taken again
    // while a release is still settling keeps the state from before the
    // earlier force (what the engine reports then is UU3D's, not the game's).
    constexpr void take(const EngineHdr& before) {
        if (!m_active) {
            m_active = true;
            m_restore = m_releasing ? m_released : ForceRestore{!before.enabled, before.output_device, before.color_gamut};
        }
        m_releasing = false;
    }

    // Give the engine's HDR state back: what to write.
    constexpr ForceRestore release(int64_t now_ms) {
        const auto r = m_restore;
        m_active = false;
        m_restore = ForceRestore{};
        m_released = r;
        m_releasing = true;
        m_released_ms = now_ms;
        return r;
    }

    // Once per present: whether the engine's HDR state is UU3D's.
    constexpr bool owns(const EngineHdr& e, int64_t now_ms) {
        if (m_releasing && ((e.known && !e.enabled) || now_ms - m_released_ms >= kReleaseLagMs)) {
            m_releasing = false;
        }
        return m_active || m_releasing;
    }

    constexpr bool active() const { return m_active; }

private:
    bool m_active{false};
    ForceRestore m_restore{};
    ForceRestore m_released{}; // the last release's record (while it settles)
    bool m_releasing{false};
    int64_t m_released_ms{0};
};

// Force SDR switched the engine's HDR off: remember it as the game's own (to put
// it back later) only when UU3D did not switch it on itself.
constexpr bool remember_as_games_own(bool engine_hdr, bool owned_by_uu3d) {
    return engine_hdr && !owned_by_uu3d;
}

// What re-arms Force HDR On after the game refused. Windows HDR only counts when
// it goes from off to on for the game window's display.
struct ForceKey {
    Policy policy{Policy::ForceSDR};
    int32_t output_mode{0};
    int32_t rendering_method{0};
    bool native_stereo_fix{false};
    bool display_hdr_on{false};

    constexpr bool operator==(const ForceKey&) const = default;
};

constexpr RetryCause force_rearm_cause(const ForceKey& before, const ForceKey& now) {
    if (now.policy != before.policy) {
        return RetryCause::Policy;
    }
    if (now.output_mode != before.output_mode) {
        return RetryCause::OutputMode;
    }
    if (now.rendering_method != before.rendering_method || now.native_stereo_fix != before.native_stereo_fix) {
        return RetryCause::RenderingMethod;
    }
    if (now.display_hdr_on && !before.display_hdr_on) {
        return RetryCause::DisplayHdrOn;
    }
    return RetryCause::None;
}

// The PQ output device UU3D sets: UE4 has two fixed tone curves (1000 and 2000
// nit), so with "Use Windows HDR calibration" the display's (calibrated) peak
// picks the nearer one; without it, or without a read-out, 1000 nit.
constexpr int32_t forced_output_device(bool use_windows_calibration, bool display_valid, float display_max_nits) {
    return use_windows_calibration && display_valid && display_max_nits >= kForce2000NitFromNits
               ? (int32_t)OutputDevice::HDR_ACES_2000nit_ST2084
               : (int32_t)OutputDevice::HDR_ACES_1000nit_ST2084;
}

// UE5.1+: the display's (calibrated) range for r.HDR.Display.MaxLuminance /
// r.HDR.Display.MinLuminanceLog10, clamped to what a tone curve can sensibly
// target. A missing or garbage value takes the nearer bound.
constexpr int32_t kEngineMaxLuminanceMin = 300;
constexpr int32_t kEngineMaxLuminanceMax = 10000;
constexpr float kEngineMinLuminanceMin = 0.0001f; // log10 = -4, the engine's default
constexpr float kEngineMinLuminanceMax = 1.0f;

constexpr int32_t engine_max_luminance(float display_max_nits) {
    if (!(display_max_nits >= (float)kEngineMaxLuminanceMin)) {
        return kEngineMaxLuminanceMin; // NaN included
    }
    if (display_max_nits >= (float)kEngineMaxLuminanceMax) {
        return kEngineMaxLuminanceMax;
    }
    return (int32_t)(display_max_nits + 0.5f);
}

constexpr float engine_min_luminance_nits(float display_min_nits) {
    if (!(display_min_nits >= kEngineMinLuminanceMin)) {
        return kEngineMinLuminanceMin; // 0 = not reported, NaN included
    }
    return display_min_nits > kEngineMinLuminanceMax ? kEngineMinLuminanceMax : display_min_nits;
}

inline float engine_min_luminance_log10(float display_min_nits) {
    return std::log10(engine_min_luminance_nits(display_min_nits));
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
    case Reason::OutputAnaglyph: return "anaglyph";
    case Reason::OutputLeiaSR: return "leiasr";
    case Reason::OutputExternal: return "external-output";
    case Reason::ApiUnsupported: return "api";
    case Reason::Capture8Bit: return "capture-8bit";
    case Reason::EyeFormatFailed: return "eye-format-failed";
    case Reason::ForceOnSwitching: return "force-on-switching";
    case Reason::ForceOnRefused: return "force-on-refused";
    case Reason::ForceOnWindowsHdrOff: return "windows-hdr-off";
    case Reason::ForceOnDisplayUnknown: return "display-unknown";
    case Reason::ForceOnApiUnsupported: return "force-on-api";
    case Reason::LeiaSRWeave: return "leiasr-weave";
    case Reason::LeiaHdrFailed: return "leiasr-hdr-failed";
    default: return "?";
    }
}

constexpr const char* tag(ForceAction a) {
    switch (a) {
    case ForceAction::SwitchOn: return "switch-on";
    case ForceAction::SetDevice: return "set-device";
    case ForceAction::GiveUp: return "give-up";
    default: return "none";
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
    case Reason::OutputAnaglyph: return "SDR (HDR is not available with Anaglyph)";
    case Reason::OutputLeiaSR: return "SDR (LeiaSR HDR is off)";
    case Reason::OutputExternal: return "SDR (HDR is not available with this output)";
    case Reason::ApiUnsupported: return "SDR (HDR needs DX12 in this engine version)";
    case Reason::Capture8Bit: return "SDR (this game's stereo capture is 8-bit only)";
    case Reason::EyeFormatFailed: return "SDR (the HDR render target could not be created)";
    case Reason::ForceOnSwitching: return "SDR (switching the game's HDR on...)";
    case Reason::ForceOnRefused: return "SDR (the game refused HDR)";
    case Reason::ForceOnWindowsHdrOff: return "SDR (Windows HDR is off for this display)";
    case Reason::ForceOnDisplayUnknown: return "SDR (the display's HDR state is not known yet)";
    case Reason::ForceOnApiUnsupported: return "SDR (Force HDR On needs DX12 in this engine version)";
    case Reason::LeiaSRWeave:
        return d.target == Encoding::PQ      ? "HDR10 through the LeiaSR weave (experimental)"
               : d.target == Encoding::SCRGB ? "scRGB through the LeiaSR weave (experimental)"
                                             : "SDR";
    case Reason::LeiaHdrFailed: return "SDR (the LeiaSR HDR weave could not be set up)";
    default: return "SDR";
    }
}

} // namespace vrmod::flat3d::hdr
