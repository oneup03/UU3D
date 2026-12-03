#pragma once

#include <chrono>
#include <cstdint>
#include <string>

#include <d3d11.h>
#include <wrl.h>

#include "Flat3DShaders.hpp"
#include "Flat3DHdr.hpp"

// LeiaSR is optional, and reached through SR-lib's SR.hpp facade rather than
// the SR SDK directly — SR-lib owns the context lifetime, the DLL preflight and
// the initialize() ordering. Keying the probe on SR.hpp (not an SDK header) is
// what makes this track whether uevr actually links SRLib::SR.
#if defined(__has_include)
#if __has_include("SR.hpp")
#define UEVR_FLAT3D_HAS_LEIASR 1
#endif
#endif

#ifdef UEVR_FLAT3D_HAS_LEIASR
#include "Flat3DLeiaSRRuntime.hpp"

namespace SimulatedReality {
class SRInterfaceDX11;
}
#endif

namespace vrmod::flat3d {

// Weaves the engine's stereo pair into the game's REAL backbuffer in the
// selected 3D output format (the game then presents normally). Keeps two
// persistent per-eye textures so AFR frames (only one fresh eye) still
// composite a full pair; the game UI layer and crosshair are drawn into the
// per-eye textures (with per-eye parallax) before the repack.
class Flat3DCompositorD3D11 {
public:
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    // (Re)creates eye textures + pipelines. Safe to call every frame; no-ops
    // when nothing changed. hwnd is used by the (optional) LeiaSR weaver.
    // eye_encoding: what the engine wrote into the eyes (hdr::eye_encoding);
    // output_encoding: the backbuffer's (hdr::output_encoding). Every pass
    // converts from the one to the other; equal = untouched. A change of only
    // the encodings re-points those conversions without a rebuild.
    bool setup(ID3D11Device* device, uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT eye_format,
               DXGI_FORMAT backbuffer_format, hdr::Encoding eye_encoding, hdr::Encoding output_encoding,
               HWND hwnd);

    // Full frame: refresh eye cache from the double-wide, draw UI/crosshair
    // overlays into each eye, then repack into the backbuffer RTV (or weave
    // via LeiaSR). ui_srv may be null (no redirected UI this frame).
    // right_eye_src: scene-capture render target holding the RIGHT eye under
    // native-stereo-fix titles (null otherwise). menu_tex: the Framework's
    // IMGUI render target (UEVR menu), composited into the eyes at menu
    // depth (null = draw it flat on the backbuffer as before).
    bool composite(ID3D11DeviceContext* context,
                   ID3D11Texture2D* double_wide,
                   ID3D11Texture2D* right_eye_src,
                   ID3D11ShaderResourceView* ui_srv,
                   ID3D11Texture2D* menu_tex,
                   ID3D11Texture2D* scene_depth,
                   ID3D11RenderTargetView* backbuffer_rtv,
                   uint32_t out_w, uint32_t out_h,
                   const Flat3DFrameParams& params,
                   float* out_ui_coverage = nullptr);

    // Reads center (aim) + nearest scene depth from SceneDepthZ without
    // stalling (staging ring; results are ~ring-depth frames old). Outputs
    // are in UE units, < 0 when no valid sample. EMA-smoothed internally.
    void sample_depth(ID3D11DeviceContext* context, ID3D11Texture2D* scene_depth,
                      float nearz_uu, const Flat3DFrameParams& params,
                      float* out_center_uu, float* out_nearest_uu);

    void reset();

    bool ready() const { return m_ready; }
    uint32_t eye_width() const { return m_eye_w; }
    uint32_t eye_height() const { return m_eye_h; }
    DXGI_FORMAT eye_format() const { return m_eye_format; }
    Flat3DColorSpace colorspace() const { return m_colorspace; }
    Flat3DColorSpace eye_colorspace() const { return m_eye_colorspace; }

    // The Native Stereo Fix capture and the pair were of different format
    // families on hdr::SecondEyeFormatStreak::kFailAfter presents in a row:
    // that copy is never issued (the eye keeps its last image). Returns true
    // once per such run, with the two formats; the caller fails the HDR stereo
    // target.
    struct SecondEyeMismatch {
        DXGI_FORMAT src{DXGI_FORMAT_UNKNOWN};
        DXGI_FORMAT pair{DXGI_FORMAT_UNKNOWN};
    };
    bool take_second_eye_format_failure(SecondEyeMismatch& out) {
        if (!m_second_eye_failed) {
            return false;
        }
        m_second_eye_failed = false;
        out = m_second_eye_mismatch;
        return true;
    }

    bool leiasr_available() const;
    // True while the LeiaSR weaver is weaving and its runtime accepts the
    // anti-crosstalk settings - the UI shows the weaver controls only then.
    bool leiasr_crosstalk_controls() const;

    // The LeiaSR HDR weave (Flat3D_LeiaSRHDR) failed - its textures or
    // shaders could not be created, or the weaver threw on it - and this
    // compositor weaves SDR from now on. True once; the caller tells the
    // decision (VR::set_flat3d_leia_hdr_failed).
    bool take_leia_hdr_failure() {
        const bool pending = m_leia_hdr_failure_pending;
        m_leia_hdr_failure_pending = false;
        return pending;
    }

    // Composited per-eye textures (index 0 = left), valid after composite().
    // Used by the Katanga handoff to build the shared SbS frame.
    ID3D11Texture2D* eye_texture(int i) const { return (i >= 0 && i < 2) ? m_eye_tex[i].Get() : nullptr; }

    // Saves a 3D screenshot of the last composited frame: renders the two
    // composited eye textures into an SbS image via the repack shader (HDR eyes
    // normalised to SDR, whatever the output), then encodes JPGs - a
    // parallel-view (left|right) and a cross-view (right|left, for cross-eyed
    // free-viewing). Either path may be
    // empty to skip that variant. Call after composite() on the immediate
    // context. Returns true only if every requested variant was written.
    bool save_screenshot(ID3D11DeviceContext* context, const Flat3DFrameParams& params,
                         const std::wstring& parallel_path, const std::wstring& crossview_path);

    // 3D screenshot capture control. begin_screenshot() starts a short capture
    // during which composite() hides the UEVR menu — keeping the game HUD,
    // crosshair and stereo cursor — and waits for BOTH eyes to be refreshed
    // that way (AFR-correct). Once screenshot_capture_complete() returns true
    // the caller saves via save_screenshot (the eye cache now holds the
    // menu-free pair) and calls end_screenshot().
    void begin_screenshot() { m_ss_active = true; m_ss_captured_mask = 0; m_ss_frames = 0; }
    bool screenshot_active() const { return m_ss_active; }
    bool screenshot_capture_complete() const {
        return m_ss_active && (m_ss_captured_mask == 0b11u || m_ss_frames >= kScreenshotMaxFrames);
    }
    void end_screenshot() { m_ss_active = false; }

    // Debug (Save Raw Eye Textures): the two eyes exactly as ingested - before
    // overlays and any repack, in their own format - and the Native Stereo Fix
    // capture texture, saved as DDS to inspect the encoding offline.
    // begin_raw_eye_dump() arms it; composite() copies each eye on the first
    // present that refreshes it (AFR takes two). Once raw_eye_dump_complete(),
    // the caller saves with save_raw_eye_dump() after composite() (blocking:
    // one-shot debug only).
    void begin_raw_eye_dump();
    bool raw_eye_dump_complete() const {
        return m_raw_dump_active && (m_raw_dump_mask == 0b11u || m_raw_dump_frames >= kScreenshotMaxFrames);
    }
    // Writes eye_L_<stamp>.dds, eye_R_<stamp>.dds and eye_R_capture_<stamp>.dds
    // into dir and logs each file's format and size. Ends the dump.
    bool save_raw_eye_dump(ID3D11DeviceContext* context, const std::wstring& dir, const std::wstring& stamp);

private:
    bool create_pipeline(ID3D11Device* device);
    // m_eye_encoding / m_output_encoding and the color spaces derived from them.
    void set_encodings(hdr::Encoding eye, hdr::Encoding output);
    // composite() stage of the raw eye dump, right after the eyes are ingested.
    void record_raw_eye_dump(ID3D11DeviceContext* context, ID3D11Texture2D* right_eye_src,
                             const Flat3DFrameParams& params, uint32_t eye_refresh_mask);
    // Renders the two composited eye textures into m_sbs_tex (created/resized on
    // demand) as a display-res side-by-side image via the repack shader in SBS
    // mode — honoring params.eye_swap, applying the ghost reduction, HDR eyes
    // normalised to the SDR the weaver takes. The LeiaSR weaver input. Returns
    // false only if the SbS texture could not be (re)created.
    bool build_sbs(ID3D11DeviceContext* context, const Flat3DFrameParams& params,
                   uint32_t out_w, uint32_t out_h);
    // eye_refresh_mask: bit N set = eye N's scene content was refreshed this
    // present; overlays bake only into refreshed eyes (persistent caches —
    // re-baking translucent UI onto an unrefreshed eye ratchets its opacity).
    void draw_overlays(ID3D11DeviceContext* context, ID3D11ShaderResourceView* ui_srv,
                       ID3D11ShaderResourceView* menu_srv, const Flat3DFrameParams& params,
                       uint32_t eye_refresh_mask);
    // hdr: the experimental HDR weave - input m_leia_hdr_in (build_sbs_hdr),
    // woven into m_leia_hdr_out, then restore_leia_hdr into the backbuffer.
    // Otherwise the SDR weave: input m_sbs_tex (build_sbs), woven straight
    // into the backbuffer. A failure of the HDR weave fails it for the session
    // (fail_leia_hdr); the caller then weaves SDR.
    bool weave_leiasr(ID3D11DeviceContext* context, ID3D11RenderTargetView* backbuffer_rtv,
                      uint32_t out_w, uint32_t out_h, const Flat3DFrameParams& params, bool hdr);

    // --- LeiaSR HDR weave (Flat3D_LeiaSRHDR, experimental) ------------------
    // Wanted: the option, HDR eyes, an HDR backbuffer, and no earlier failure.
    bool leia_hdr_wanted(const Flat3DFrameParams& params) const;
    // Creates (once) the restore shader and (per output size) the FP16 input
    // and intermediate. Any failure: fail_leia_hdr, false.
    bool ensure_leia_hdr(ID3D11DeviceContext* context, uint32_t out_w, uint32_t out_h);
    // The pair into m_leia_hdr_in (2W x H): linear light / the weave level,
    // capped at 1.0 (kRepackWeaveLinear), with the repack shader.
    void build_sbs_hdr(ID3D11DeviceContext* context, const Flat3DFrameParams& params);
    // m_leia_hdr_out times the weave level, encoded 1:1 into the backbuffer.
    void restore_leia_hdr(ID3D11DeviceContext* context, ID3D11RenderTargetView* backbuffer_rtv, uint32_t out_w,
                          uint32_t out_h, const Flat3DFrameParams& params);
    void fail_leia_hdr(const char* why);
    // Take/release the display's switchable lens. Driven per-frame off whether
    // a weave actually happened, so leaving LeiaSR — by mode switch or by
    // weaver failure — hands the lens back instead of leaving the panel lensed
    // under every other output mode. Idempotent in SR-lib, and a no-op on a
    // display with no switchable lens.
    void set_leiasr_lens(bool enabled);
    void destroy_leiasr();

    bool m_ready{false};

    // 3D screenshot capture state (see begin_screenshot). While active, composite
    // hides the UEVR menu and accumulates which eyes have been refreshed that
    // way; the capture completes once both have (or after the frame budget — a
    // backstop for a stuck pair-lock that never republishes).
    static constexpr int kScreenshotMaxFrames = 16;
    bool m_ss_active{false};
    uint32_t m_ss_captured_mask{0};
    int m_ss_frames{0};

    // Raw eye dump (see begin_raw_eye_dump), same budget as the screenshot capture.
    bool m_raw_dump_active{false};
    uint32_t m_raw_dump_mask{0};
    int m_raw_dump_frames{0};
    ComPtr<ID3D11Texture2D> m_raw_dump_eye[2]{};
    ComPtr<ID3D11Texture2D> m_raw_dump_capture{};

    uint32_t m_eye_w{0};
    uint32_t m_eye_h{0};
    DXGI_FORMAT m_eye_format{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT m_backbuffer_format{DXGI_FORMAT_UNKNOWN};
    hdr::Encoding m_eye_encoding{hdr::Encoding::SDR};
    hdr::Encoding m_output_encoding{hdr::Encoding::SDR};
    Flat3DColorSpace m_colorspace{Flat3DColorSpace::SDR};     // the OUTPUT (backbuffer) space
    Flat3DColorSpace m_eye_colorspace{Flat3DColorSpace::SDR}; // the EYE space (the engine's encoding)
    bool m_src_srgb{false}; // hdr::sdr_eyes_into_hdr_output: SDR eyes encoded for an HDR backbuffer
    HWND m_hwnd{nullptr};

    // Native Stereo Fix capture copies across format families
    // (take_second_eye_format_failure).
    hdr::SecondEyeFormatStreak m_second_eye_streak{};
    bool m_second_eye_failed{false};
    SecondEyeMismatch m_second_eye_mismatch{};

    // Persistent per-eye cache (index 0 = left).
    ComPtr<ID3D11Texture2D> m_eye_tex[2]{};
    ComPtr<ID3D11ShaderResourceView> m_eye_srv[2]{};
    ComPtr<ID3D11RenderTargetView> m_eye_rtv[2]{};

    // Synced-sequential pair lock: mid-pair stash of the first eye so only
    // matched (same game-state) stereo pairs are ever displayed.
    ComPtr<ID3D11Texture2D> m_pair_pending{};
    bool m_pair_pending_valid{false};
    int m_pair_pending_eye{0}; // which eye slot the stash belongs to

    // Cached SRV over the Framework's IMGUI RT (recreated when the texture
    // pointer changes, e.g. after a device reset).
    ComPtr<ID3D11ShaderResourceView> m_menu_srv{};
    ID3D11Texture2D* m_menu_src{nullptr}; // not owned; identity key only

    // Depth-adaptive HUD: cached SRV over SceneDepthZ + anchor constants (b1).
    ComPtr<ID3D11ShaderResourceView> m_hud_depth_srv{};
    ID3D11Texture2D* m_hud_depth_src{nullptr}; // not owned; identity key only
    float m_hud_depth_uscale{1.0f};
    // Which eye the bound scene-depth buffer belongs to, in the COMPOSITOR's
    // per-eye convention (+1 = left). Shared by every consumer that samples it
    // (aim readback, geometry cursor, HUD tile-depth pre-pass) so they cannot
    // disagree. NOT the same as the drawing eye's dir - the overlay pass runs
    // once per eye against this single buffer.
    float m_depth_sampled_dir{1.0f};
    ComPtr<ID3D11Buffer> m_anchor_cb{};
    int32_t m_hud_mode_effective{0};

    // HUD world/static classification: tiny R8 mask ping-pong + a copy of
    // last frame's UI texture (see g_flat3d_hudclass_hlsl).
    ComPtr<ID3D11VertexShader> m_classify_vs{};
    ComPtr<ID3D11PixelShader> m_classify_ps{};
    ComPtr<ID3D11Buffer> m_classify_cb{};
    ComPtr<ID3D11Texture2D> m_hud_mask_tex[2]{};
    ComPtr<ID3D11RenderTargetView> m_hud_mask_rtv[2]{};
    ComPtr<ID3D11ShaderResourceView> m_hud_mask_srv[2]{};
    ComPtr<ID3D11Texture2D> m_hud_prev_ui{};
    ComPtr<ID3D11ShaderResourceView> m_hud_prev_srv{};
    uint32_t m_hud_prev_w{0};
    uint32_t m_hud_prev_h{0};
    DXGI_FORMAT m_hud_prev_fmt{DXGI_FORMAT_UNKNOWN};
    int m_mask_idx{0};
    bool m_hud_prev_valid{false};

    // Per-tile HUD depth pre-pass (mode 1): resolve + min-z-flood one nearest
    // surface depth per world tile into a tiny 64x36 R32F ping-pong (see
    // g_flat3d_huddepth_hlsl). Sampled by the overlay shader at t4.
    ComPtr<ID3D11VertexShader> m_huddepth_vs{};
    ComPtr<ID3D11PixelShader> m_huddepth_ps{};
    ComPtr<ID3D11Buffer> m_huddepth_cb{};
    ComPtr<ID3D11Texture2D> m_huddepth_tex[2]{};
    ComPtr<ID3D11RenderTargetView> m_huddepth_rtv[2]{};
    ComPtr<ID3D11ShaderResourceView> m_huddepth_srv[2]{};
    int m_huddepth_idx{0};
    // Which eye's depth buffer resolves the tile depth while the buffer
    // alternates eyes (AFR, Synced Sequential); see HudDepthEyeAnchor.
    HudDepthEyeAnchor m_huddepth_anchor{};
    uint32_t m_hud_classify_serial{0}; // one per composite

    // Repack pipeline.
    ComPtr<ID3D11VertexShader> m_vs{};
    ComPtr<ID3D11PixelShader> m_ps{};
    ComPtr<ID3D11Buffer> m_cb{};
    ComPtr<ID3D11SamplerState> m_sampler{};
    ComPtr<ID3D11RasterizerState> m_rasterizer{};
    ComPtr<ID3D11BlendState> m_blend{};
    ComPtr<ID3D11DepthStencilState> m_depth{};

    // Overlay pipeline (UI / crosshair region / laser dot).
    ComPtr<ID3D11VertexShader> m_overlay_vs{};
    ComPtr<ID3D11PixelShader> m_overlay_ps{};
    ComPtr<ID3D11Buffer> m_overlay_cb{};
    ComPtr<ID3D11BlendState> m_overlay_blend{}; // premultiplied alpha

    // Depth readback (staging ring, non-blocking).
    static constexpr uint32_t kDepthRing = 3;
    static constexpr uint32_t kDepthStripes = 9;
    static constexpr uint32_t kStripeRows = 2;
    ComPtr<ID3D11Texture2D> m_depth_staging[kDepthRing]{};
    // Depth stripe extraction pass (g_flat3d_depthextract_hlsl): the stripes
    // are read through an SRV over the game's depth into an R32_FLOAT target
    // and THAT is copied into the staging ring. D3D11 refuses boxed copies out
    // of depth-stencil resources and any copy out of a multisampled one, and
    // a refused copy leaves the staging zero-filled - silently.
    ComPtr<ID3D11VertexShader> m_depthx_vs{};
    ComPtr<ID3D11PixelShader> m_depthx_ps{};
    ComPtr<ID3D11Buffer> m_depthx_cb{};
    ComPtr<ID3D11Texture2D> m_depthx_tex{};
    ComPtr<ID3D11RenderTargetView> m_depthx_rtv{};
    ComPtr<ID3D11ShaderResourceView> m_depthx_src_srv{}; // over the game's depth; keyed on the resource
    ID3D11Texture2D* m_depthx_src{nullptr};               // identity key only (not held)
    bool m_depthx_src_msaa{false};
    void* m_depth_logged_src{nullptr};                    // last resource the [depth-src] line described
    // Stereo state each slot's stripes were captured under - the readback is a
    // few frames old, so the live convergence is the wrong one to correct the
    // sample position with.
    Flat3DDepthAim m_depth_aim[kDepthRing]{};
    DXGI_FORMAT m_depth_format{DXGI_FORMAT_UNKNOWN};
    uint32_t m_depth_roi_w{0};
    uint64_t m_depth_frame{0};
    float m_center_ema_uu{-1.0f};
    bool m_depth_format_warned{false};
    std::chrono::steady_clock::time_point m_last_depth_stats{};

    // Full-screen-GUI coverage: a 1x1 alpha reduction of the UI + a small
    // staging ring for non-blocking readback. EMA-smoothed and handed to the
    // runtime for the cursor-independent menu detector.
    ComPtr<ID3D11VertexShader> m_coverage_vs{};
    ComPtr<ID3D11PixelShader> m_coverage_ps{};
    ComPtr<ID3D11Buffer> m_coverage_cb{};                 // b0: ui_invert_alpha
    ComPtr<ID3D11Texture2D> m_coverage_rt{};              // 1x1 R32_FLOAT
    ComPtr<ID3D11RenderTargetView> m_coverage_rtv{};
    ComPtr<ID3D11Texture2D> m_coverage_staging[kDepthRing]{};
    uint64_t m_coverage_frame{0};
    float m_coverage_ema{0.0f};

    // Screenshot SbS target: an 8-bit RTV mirroring the backbuffer's sRGB-ness
    // (see screenshot_8bit_format), rendered with the display repack config so
    // the saved pair matches on-screen color but stays 8-bit for the saved JPG —
    // separate from the LeiaSR eye-format m_sbs_tex.
    ComPtr<ID3D11Texture2D> m_screenshot_tex{};
    ComPtr<ID3D11RenderTargetView> m_screenshot_rtv{};
    uint32_t m_screenshot_w{0};
    uint32_t m_screenshot_h{0};
    DXGI_FORMAT m_screenshot_fmt{DXGI_FORMAT_UNKNOWN};

    // LeiaSR weaver (optional). Own SbS texture because the weaver takes one
    // side-by-side input.
    ComPtr<ID3D11Texture2D> m_sbs_tex{};
    ComPtr<ID3D11ShaderResourceView> m_sbs_srv{};
    ComPtr<ID3D11RenderTargetView> m_sbs_rtv{}; // repack-shader SbS build (eye swap + color correction)
    uint32_t m_sbs_w{0}; // display-res SbS (per-eye) dimensions
    uint32_t m_sbs_h{0};

    // LeiaSR HDR weave (Flat3D_LeiaSRHDR, experimental). Nothing here exists
    // until it is first wanted (leia_hdr_wanted); released with the weaver in
    // destroy_leiasr. Both textures R16G16B16A16_FLOAT: m_leia_hdr_in the
    // weaver input (2W x H), m_leia_hdr_out the weave's target (the
    // backbuffer's size), read 1:1 by the restore pass.
    ComPtr<ID3D11Texture2D> m_leia_hdr_in{};
    ComPtr<ID3D11ShaderResourceView> m_leia_hdr_in_srv{};
    ComPtr<ID3D11RenderTargetView> m_leia_hdr_in_rtv{};
    ComPtr<ID3D11Texture2D> m_leia_hdr_out{};
    ComPtr<ID3D11ShaderResourceView> m_leia_hdr_out_srv{};
    ComPtr<ID3D11RenderTargetView> m_leia_hdr_out_rtv{};
    ComPtr<ID3D11VertexShader> m_leia_hdr_vs{}; // g_flat3d_leia_hdr_restore_hlsl
    ComPtr<ID3D11PixelShader> m_leia_hdr_ps{};
    ComPtr<ID3D11Buffer> m_leia_hdr_cb{};       // LeiaHdrRestoreConstants
    uint32_t m_leia_hdr_w{0};
    uint32_t m_leia_hdr_h{0};
    // Sticky for the session (not cleared by reset()): the SDR weave from now on.
    bool m_leia_hdr_failed{false};
    bool m_leia_hdr_failure_pending{false}; // take_leia_hdr_failure
#ifdef UEVR_FLAT3D_HAS_LEIASR
    // SR-lib owns the SRContext and the IDX11Weaver1 behind this handle,
    // including the create/deleteSRContext pairing and destroying the weaver
    // before the context. Released with Delete(), not delete.
    SimulatedReality::SRInterfaceDX11* m_sr{nullptr};
    bool m_sr_attempted{false};
    bool m_sr_input_bound{false};
    // Last weaver anti-crosstalk pushed to THIS interface; reset whenever it
    // is created or deleted so a new weaver gets the settings re-applied.
    leiasr::CrosstalkTracker m_sr_crosstalk{};
    // Whether the last composite actually wove (tracked in set_leiasr_lens).
    bool m_sr_woven{false};
    // The weave THIS interface is set up for: false = SDR (sRGB conversion on
    // read and write, m_sbs_srv in - how it is created), true = HDR (no
    // conversion, m_leia_hdr_in_srv in). A switch re-applies the conversions
    // and rebinds (m_sr_input_bound).
    bool m_sr_hdr{false};
#endif
};

} // namespace vrmod::flat3d
