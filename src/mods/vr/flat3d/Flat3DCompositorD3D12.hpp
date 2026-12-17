#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include <d3d12.h>
#include <wrl.h>

#include "../d3d12/CommandContext.hpp"

#include "Flat3DShaders.hpp"
#include "Flat3DHdr.hpp"
#include "Flat3DFrameGenScheduler.hpp" // D3D-free: framegen::NsfLeftDepth
#include "Flat3DFramePacer.hpp"       // D3D-free: framegen::PresentKind, framegen::FramePacer

namespace vrmod::flat3d::framegen {
class Backend;
class InputResolver;
class Scheduler;
} // namespace vrmod::flat3d::framegen

// LeiaSR is optional, and reached through SR-lib's SR.hpp facade rather than
// the SR SDK directly — SR-lib owns the context lifetime, the DLL preflight and
// the initialize() ordering. Keying the probe on SR.hpp (not an SDK header) is
// what makes this track whether uevr actually links SRLib::SR.
#if defined(__has_include)
#if __has_include("SR.hpp")
#define UEVR_FLAT3D_HAS_LEIASR_DX12 1
#endif
#endif

#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
#include "Flat3DLeiaSRRuntime.hpp"

namespace SimulatedReality {
class SRInterfaceDX12;
}
#endif

namespace vrmod::flat3d {

// D3D12 counterpart of Flat3DCompositorD3D11: weaves the engine's stereo
// pair into the game's REAL backbuffer in the selected 3D output format.
// Same architecture — persistent per-eye cache (AFR-capable), UI/crosshair
// overlay passes into the eyes, repack pass into the backbuffer — built on
// a small self-contained root signature (root constants + one SRV table)
// and a 3-deep command ring. LeiaSR weaving uses the SR SDK's DX12 weaver.
class Flat3DCompositorD3D12 {
public:
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    // Which pair a present shows. Only REAL occurs while frame generation is off;
    // GENERATED = the interpolated pair in m_gen_tex; PRESENT_ONLY = Native
    // Stereo's skipped tick/draw: the real pair from the scene cache with the UI
    // copy held from the last scene-fresh present (canvas / AHUD UI is not
    // redrawn on a skipped tick or draw), HUD classification and coverage skipped.
    // (Defined D3D-free in Flat3DFramePacer.hpp, which paces on it.)
    using PresentKind = framegen::PresentKind;

    Flat3DCompositorD3D12();
    ~Flat3DCompositorD3D12();
    Flat3DCompositorD3D12(const Flat3DCompositorD3D12&) = delete;
    Flat3DCompositorD3D12& operator=(const Flat3DCompositorD3D12&) = delete;

    // --- Per-eye frame generation (AMD FSR 3.1: Synced Sequential, AFR, Native) ---
    // Everything below is idle (nothing loaded, allocated or recorded) until
    // composite() is handed a FrameGenInput with armed = true.
    enum class FrameGenBackend : uint8_t { UNTRIED = 0, READY, FAILED };

    struct FrameGenInput {
        bool armed{false};       // VR::is_flat3d_framegen_armed() for this present
        // Cadence: true = plain AFR (one eye per present, each eye's history two
        // engine frames old), false = Synced Sequential.
        bool afr{false};
        // Native Stereo cadence (both eyes every engine frame): scene-fresh
        // presents dispatch both eyes and show the generated pair, present-only
        // presents (the engine skipped that tick / draw) show the real pair with
        // a held UI copy. cadence_on = the skip runs now
        // (VR::flat3d_framegen_native_skip_wanted); off, nothing is dispatched
        // and the inputs are only checked (framegen_native_ready()).
        bool native{false};
        bool cadence_on{false};
        // Even Frame Pacing (Flat3D_FrameGenEvenPacing): the Native cadence's
        // real present is deferred to half a pair period after the generated
        // one (framegen_pacing_defer). The intervals are measured either way.
        bool even_pacing{false};
        // Native Stereo Fix layout: the right eye comes from the scene-capture
        // target (right_eye_src) and `depth` holds the RIGHT eye's single-width
        // depth (every depth source's depth at Present; its view rectangle in
        // depth_rect_eye[1] when known). The left eye's depth, best first
        // (framegen::pick_nsf_left_depth): an exact copy of the primary pass
        // offered in depth_left (nsf_left_offer = DSV_SPLIT: the DSV Observer's
        // first-pass copy; DLSS_PAIR: the first of the frame's two DLSS
        // evaluates, view rectangle depth_left_rect), else the right eye's
        // resolved depth reprojected into the left eye's view (REPROJECTED,
        // framegen::DepthReprojector). nsf_left_why: why no exact copy was
        // offered (static string), nsf_dlss_evaluates / nsf_dsv_windows: the
        // counts behind it (log).
        bool nsf{false};
        framegen::NsfLeftDepth nsf_left_offer{framegen::NsfLeftDepth::NONE};
        ID3D12Resource* depth_left{nullptr};
        D3D12_RESOURCE_STATES depth_left_state{D3D12_RESOURCE_STATE_COMMON};
        uint32_t depth_left_rect[4]{};
        const char* nsf_left_why{""};
        uint32_t nsf_dlss_evaluates{0};
        uint32_t nsf_dsv_windows{0};
        // Native: each view's sub-rectangle of `depth` (DLSS input depth per
        // view; w == 0: the eye's half of a double-wide depth, or the whole of a
        // single-width one).
        uint32_t depth_rect_eye[2][4]{};
        uint8_t debug_show{0};   // 0 = normal, 1 = generated frames only, 2 = real frames only
        bool debug_view{false};  // FSR debug view in the generated output
        // The Flat3D depth source of THIS present (the draw this present shows)
        // and the state it rests in. depth_trusted = known to belong to this
        // draw; anything else and frame generation does not dispatch.
        ID3D12Resource* depth{nullptr};
        D3D12_RESOURCE_STATES depth_state{D3D12_RESOURCE_STATE_COMMON};
        bool depth_trusted{false};
        // The view's sub-rectangle of depth when the source reports one (DLSS
        // input depth: input subrect base + render size; w == 0: derive it from
        // the texture's shape).
        uint32_t depth_rect[4]{};
        const char* depth_name{"none"};   // UI text (static string), includes why it is not trusted
        const char* depth_tag{"none"};    // one-word log token (static string)
        const char* method{"none"};       // one-word rendering method token for the log (static string)
        uint64_t timestamp_hz{0};         // command queue timestamp frequency (0 = no GPU timing)
        // The queue the compositor's command lists execute on (D3D12Hook's, the
        // one d3d12::CommandContext::execute uses). Even Frame Pacing calibrates
        // its GPU timestamps against it. Null = no GPU completion times.
        ID3D12CommandQueue* queue{nullptr};
        // Motion vector tiers 1 / 2 (the game's DLSS vectors, UE's velocity) are
        // usable: the engine keeps one view history per eye (ghosting fix
        // active). Otherwise UE's motion of an eye references the OTHER eye's
        // previous frame and only the camera tier is used; why_not says so.
        bool mv_tiers_allowed{false};
        const char* mv_tiers_why_not{""}; // static string
        // HDR eyes: the luminance range FSR decodes them with (nits,
        // hdr::luminance_range); 0 = FSR's default. source: log token.
        float hdr_min_nits{0.0f};
        float hdr_max_nits{0.0f};
        const char* hdr_range_source{"default"}; // static string
    };

    // Loads the FSR provider DLL from dll_dir (the backend DLL's directory) once.
    // Present thread. Afterwards framegen_backend() is READY or FAILED.
    void framegen_load(const wchar_t* dll_dir);
    // Cheap, any thread: the arming predicate reads this.
    FrameGenBackend framegen_backend() const { return (FrameGenBackend)m_fg_backend.load(std::memory_order_acquire); }
    // Native: every input of both eyes has been there long enough for the skip
    // to run (framegen::NativeHealth). Cheap, any thread (the game thread's skip
    // gate reads it).
    bool framegen_native_ready() const { return m_fg_native_ready.load(std::memory_order_acquire); }

    // Snapshot for the 3D Display page (any thread).
    struct FrameGenStatus {
        std::string backend{};        // Backend::status() or why the backend failed
        std::string provider{};       // "3.1.6", empty before the first context
        std::string state{};          // "generating", "waiting for ...", ... (the log's wording)
        std::string label{};          // the same state in a few words, for the menu
        std::string depth{};          // depth source name (+ trust)
        std::string mv{};             // motion vector tier of each eye's last dispatch ("L: ..., R: ...")
        std::string mv_note{};        // why a higher tier was not used (empty when both eyes use DLSS)
        std::string vram{};           // video memory budget / use of the adapter (empty: not queried yet)
        bool vram_warn{false};        // over budget, or not enough headroom for the contexts
        std::string pace{};           // Native cadence: the frame pacing numbers of the last 5 s window (empty otherwise)
        uint32_t generated{0};        // last 5 s window
        uint32_t real{0};
        uint64_t memory_per_eye{0};   // FFX context memory of one eye, bytes
        bool active{false};           // armed and running this window
    };
    FrameGenStatus framegen_status() const;

    // Even Frame Pacing (framegen::FramePacer). Present thread, after
    // composite() and everything else this present submits, right before the
    // original Present: how long from now_s to defer this present's Present
    // call to the hook's worker (seconds, 0 = present now; nothing waits on
    // this thread). Non-zero only for a Native cadence present-only present
    // (the real pair) right after a generated one, with frame generation
    // generating and the option on; zero on every other path (composite() not
    // completed included).
    double framegen_pacing_defer(double now_s) const;
    // What the present composite() just recorded is, for the caller's own
    // pacing decisions (valid until framegen_pacing_presented()): the pair it
    // shows, and whether frame generation is generating on the Native cadence.
    PresentKind framegen_pace_kind() const { return m_pace.kind; }
    bool framegen_pace_generating() const { return m_pace.generating; }
    // Alternating / Synchronized Sequential frame generation present: 0 or 1
    // (which of the pair's two presents), -1 otherwise.
    int framegen_pace_phase() const { return m_pace.phase; }
    // Then, once per present composite() was called for: the present happens
    // at now_s (a deferred one: the deferral's target), held_s = the deferral
    // applied. Feeds the pacer. Returns the present's sequence
    // number (FramePacer::last_seq()), the id a deferred present's result
    // comes back with.
    uint64_t framegen_pacing_presented(double now_s, double held_s, bool deferred = false);
    // A deferred present's measurements (DeferredPresent::Result, id = the seq
    // framegen_pacing_presented returned), whenever they come back. Kept until
    // the GPU timestamp ring reaches that present, then fed to the pacer in
    // present order (FramePacer::on_deferred_shown) instead of its timestamp.
    // flushed_by: DeferredPresent::FlushBy of a flushed (late) one.
    void framegen_pacing_deferred_result(uint64_t seq, double t_call_s, double t_return_s, double t_queue_idle_s,
                                         bool flushed, uint8_t flushed_by);
    // The hook can defer presents right now (false for 5 s after it refused
    // one): the status word.
    void framegen_pacing_set_available(bool available) { m_pace_available = available; }

    // eye_encoding: what the engine wrote into the eyes (hdr::eye_encoding);
    // output_encoding: the backbuffer's (hdr::output_encoding). Every pass
    // converts from the one to the other; equal = untouched. A change of only
    // the encodings re-points those conversions without a rebuild (nothing
    // created depends on them).
    bool setup(ID3D12Device* device, uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT eye_format,
               DXGI_FORMAT backbuffer_format, hdr::Encoding eye_encoding, hdr::Encoding output_encoding);

    // Records + executes one frame: eye-cache refresh, overlays, repack into
    // the current backbuffer. Also performs the (optional) SceneDepthZ
    // stripe readback in the same command list when scene_depth != null and
    // params.want_depth. Depth results (UE units, < 0 = invalid) are
    // returned from a ring slot ~3 frames old.
    // right_eye_src: scene-capture render target holding the RIGHT eye under
    // native-stereo-fix titles (null otherwise). menu_tex: the Framework's
    // IMGUI render target (UEVR menu), composited into the eyes at menu
    // depth (null = draw it flat on the backbuffer as before).
    // scene_depth_state: resource state scene_depth sits in outside our copies.
    // Defaults to the state UE leaves pooled SceneDepthZ in; the DSV-observer
    // snapshot (a plain copy without DEPTH_READ capability) passes PSR|NPSR.
    bool composite(ID3D12Resource* double_wide,
                   ID3D12Resource* right_eye_src,
                   ID3D12Resource* ui_tex,
                   ID3D12Resource* menu_tex,
                   ID3D12Resource* backbuffer,
                   uint32_t out_w, uint32_t out_h,
                   const Flat3DFrameParams& params,
                   ID3D12Resource* scene_depth, float nearz_uu,
                   float* out_center_uu, float* out_nearest_uu,
                   float* out_ui_coverage,
                   HWND hwnd = nullptr,
                   D3D12_RESOURCE_STATES scene_depth_state =
                       D3D12_RESOURCE_STATE_DEPTH_READ |
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   const FrameGenInput* framegen = nullptr);

    void reset();

    bool ready() const { return m_ready; }
    // True while the LeiaSR weaver is weaving and its runtime accepts the
    // anti-crosstalk settings - the UI shows the weaver controls only then.
    bool leiasr_crosstalk_controls() const;
    Flat3DColorSpace colorspace() const { return m_colorspace; }
    Flat3DColorSpace eye_colorspace() const { return m_eye_colorspace; }

    // The second eye's own texture (Native Stereo Fix capture, AFW warped eye)
    // and the pair were of different format families on
    // hdr::SecondEyeFormatStreak::kFailAfter presents in a row: that copy is
    // never issued (the eye keeps its last image). Returns true once per such
    // run, with the two formats; the caller fails the HDR stereo target.
    struct SecondEyeMismatch {
        DXGI_FORMAT src{DXGI_FORMAT_UNKNOWN};
        DXGI_FORMAT pair{DXGI_FORMAT_UNKNOWN};
        bool warp{false}; // the source was the AFW warped eye
    };
    bool take_second_eye_format_failure(SecondEyeMismatch& out) {
        if (!m_second_eye_failed) {
            return false;
        }
        m_second_eye_failed = false;
        out = m_second_eye_mismatch;
        return true;
    }

    // The LeiaSR HDR weave failed - its textures or
    // pipelines could not be created, or the weaver threw on it - and this
    // compositor weaves SDR from now on. True once; the caller tells the
    // decision (VR::set_flat3d_leia_hdr_failed).
    bool take_leia_hdr_failure() {
        const bool pending = m_leia_hdr_failure_pending;
        m_leia_hdr_failure_pending = false;
        return pending;
    }

    // Composited per-eye textures (index 0 = left), valid after composite().
    // Used by the DX12 Katanga handoff (via D3D11On12).
    ID3D12Resource* eye_texture(int i) const { return (i >= 0 && i < 2) ? m_eye_tex[i].Get() : nullptr; }
    uint32_t eye_width() const { return m_eye_w; }
    uint32_t eye_height() const { return m_eye_h; }
    DXGI_FORMAT eye_format() const { return m_eye_format; }

    // Saves a 3D screenshot of the last composited frame: renders the two
    // composited eye textures into an SbS image via the repack shader (HDR eyes
    // normalised to SDR, whatever the output), then encodes JPGs - a
    // parallel-view (left|right) and a cross-view (right|left, for cross-eyed
    // free-viewing). Either path may be
    // empty to skip that variant. Must be called after composite() on the same
    // command queue. Returns true only if every requested variant was written.
    bool save_screenshot(ID3D12CommandQueue* queue, const Flat3DFrameParams& params,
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
    // the caller saves with save_raw_eye_dump() after composite() on the same
    // queue (blocking: one-shot debug only).
    // TEMPORARY (brightness flicker hunt): the dump also takes a burst of
    // kRawBurstPresents consecutive presents, starting with the one it begins
    // on - the final backbuffer after the compose and both eye caches as shown
    // (overlays baked) - and is complete only once that burst is in too (the
    // frame budget still bounds it).
    void begin_raw_eye_dump();
    bool raw_eye_dump_complete() const {
        return m_raw_dump_active && ((m_raw_dump_mask == 0b11u && m_raw_burst_n >= kRawBurstPresents) ||
                                     m_raw_dump_frames >= kScreenshotMaxFrames);
    }
    // Writes eye_L_<stamp>.dds, eye_R_<stamp>.dds and eye_R_capture_<stamp>.dds
    // into dir and logs each file's format and size, then the burst as
    // out_NN_<stamp>.dds, seqL_NN_<stamp>.dds and seqR_NN_<stamp>.dds. Ends the dump.
    bool save_raw_eye_dump(ID3D12CommandQueue* queue, const std::wstring& dir, const std::wstring& stamp);
    // TEMPORARY: the burst entry the last composite() recorded (-1 = none). The
    // caller logs a second [Flat3D][burst] line for it with the Even Frame
    // Pacing deferral this present was given.
    int raw_burst_index_this_present() const { return m_raw_burst_this_present; }

private:
    bool create_pipelines(ID3D12Device* device);
    // m_eye_encoding / m_output_encoding and the color spaces derived from them.
    void set_encodings(hdr::Encoding eye, hdr::Encoding output);
    // composite() stage of the raw eye dump, right after the eyes are ingested.
    void record_raw_eye_dump(ID3D12GraphicsCommandList* cmd, ID3D12Resource* right_eye_src,
                             const Flat3DFrameParams& params, uint32_t eye_refresh_mask, bool framegen_ran);
    // TEMPORARY: one burst entry, after output_pair() (backbuffer in PRESENT,
    // eyes in PIXEL_SHADER_RESOURCE); logs a [Flat3D][burst] line.
    void record_raw_eye_burst(ID3D12GraphicsCommandList* cmd, ID3D12Resource* backbuffer,
                              const Flat3DFrameParams& params, uint32_t eye_refresh_mask, bool framegen_ran,
                              uint32_t framegen_gen_mask, PresentKind kind, bool have_ui, bool have_menu,
                              bool ui_held);
    void release_raw_eye_burst();
    // eye_refresh_mask: bit N set = eye N's scene content was refreshed this
    // present; overlays bake only into refreshed eyes (persistent caches —
    // re-baking translucent UI onto an unrefreshed eye ratchets its opacity).
    void record_overlays(ID3D12GraphicsCommandList* cmd, bool have_ui, bool have_menu, const Flat3DFrameParams& params,
                         uint32_t eye_refresh_mask);

    // composite() stages, in recording order.
    // Copies the engine's eye view(s) into targets (index 0 = left), including
    // the Synced Sequential pair lock stash/publish. targets enter in
    // PIXEL_SHADER_RESOURCE and leave in target_state. Returns eye_refresh_mask
    // (see record_overlays); an eye whose second-eye copy was skipped (format
    // families differ, take_second_eye_format_failure) is not in it. The plain
    // and the frame generation paths both ingest through here.
    uint32_t ingest_scene(ID3D12GraphicsCommandList* cmd, ID3D12Resource* double_wide, ID3D12Resource* right_eye_src,
                          const Flat3DFrameParams& params, ID3D12Resource* const (&targets)[2],
                          D3D12_RESOURCE_STATES target_state);
    struct UiInputs {
        bool have_ui{false};
        bool have_menu{false};
    };
    // Writes the per-frame SRVs (UI slot 2, scene depth slot 4, menu slot 3)
    // and binds the HUD anchor constants for the overlay pass.
    UiInputs bind_ui_inputs(ID3D12GraphicsCommandList* cmd, uint32_t slot, ID3D12Resource* ui_tex,
                            ID3D12Resource* menu_tex, ID3D12Resource* scene_depth, const Flat3DFrameParams& params);
    // HUD world/static classification + per-tile depth pre-pass (mode 1); sets
    // m_hud_mode_effective.
    void classify_hud(ID3D12GraphicsCommandList* cmd, ID3D12Resource* ui_tex, ID3D12Resource* scene_depth,
                      const Flat3DFrameParams& params);
    // Full-screen-GUI coverage reduction into this ring slot's readback.
    void coverage(ID3D12GraphicsCommandList* cmd, uint32_t slot, ID3D12Resource* ui_tex,
                  const Flat3DFrameParams& params);
    // Post-consume clear of the redirected UI target.
    void clear_ui(ID3D12GraphicsCommandList* cmd, ID3D12Resource* ui_tex, const Flat3DFrameParams& params);
    // Eyes back to PSR, then LeiaSR weave or repack into the backbuffer.
    void output_pair(ID3D12GraphicsCommandList* cmd, ID3D12Resource* backbuffer, uint32_t out_w, uint32_t out_h,
                     HWND hwnd, const Flat3DFrameParams& params);

    // Frame generation pair textures (see m_scene_tex). Not called while frame
    // generation is off, so nothing is allocated or recorded.
    bool ensure_framegen_targets();
    void release_framegen_targets();
    // Copies the pair to show (src, index 0 = left, PSR) into m_eye_tex, leaving
    // the eyes in RENDER_TARGET for the overlay pass. A null src, or one that
    // already is the eye texture, only transitions. Returns the overlay mask.
    uint32_t assemble_present_pair(ID3D12GraphicsCommandList* cmd, ID3D12Resource* const (&src)[2]);

    // Frame generation, present-thread side (Flat3DCompositorD3D12.cpp).
    struct FrameGen;
    // Waits for every frame of the command ring (GPU idle for everything this
    // compositor submitted: FFX contexts, resolver outputs, pair textures).
    void wait_ring_idle();
    // Per-present gate. Not armed: transition bookkeeping only (and, after a
    // while disarmed, the GPU-idle release of the FG resources); records
    // nothing. Armed: lazily creates / recreates targets, contexts and the
    // resolver. Returns whether this present runs the frame generation path.
    bool framegen_begin(const FrameGenInput* in, uint32_t slot);
    // Armed present: ingest into the HUD-less scene pair, schedule, resolve +
    // dispatch, assemble the shown pair into m_eye_tex (RENDER_TARGET). Returns
    // the overlay mask. Leaves heaps / root signatures / PSO changed.
    uint32_t framegen_present(ID3D12GraphicsCommandList* cmd, uint32_t slot, ID3D12Resource* double_wide,
                              ID3D12Resource* right_eye_src, const Flat3DFrameParams& params,
                              const FrameGenInput& in, uint32_t& alpha_fix_mask, PresentKind& kind);
    // The Native cadence of framegen_present (both eyes per fresh present,
    // present-only presents show the real pair; kind says which).
    uint32_t framegen_present_native(ID3D12GraphicsCommandList* cmd, uint32_t slot, ID3D12Resource* double_wide,
                                     ID3D12Resource* right_eye_src, const Flat3DFrameParams& params,
                                     const FrameGenInput& in, uint32_t& alpha_fix_mask, PresentKind& kind);
    // Copies the redirected UI (pre-clear) into m_hud_prev_ui, the same copy the
    // HUD classification keeps as its previous-frame reference. Native frame
    // generation binds it on present-only presents (canvas / AHUD UI is not
    // redrawn on a skipped tick or draw). Returns false when no copy could be made.
    bool snapshot_ui(ID3D12GraphicsCommandList* cmd, ID3D12Resource* ui_tex);
    // Writes alpha = 1 into the eyes of mask (generated eyes: FFX output alpha
    // is garbage). Graphics root signature must be bound.
    void framegen_force_alpha(ID3D12GraphicsCommandList* cmd, uint32_t mask);
    void framegen_release(); // GPU idle required
    void framegen_harvest_timestamps(uint32_t slot);
    void framegen_publish(const FrameGenInput& in);

    // Even Frame Pacing, GPU side (see m_pace_gpu). pace_gpu_record: right
    // before the command list of a Native frame generation present closes, a
    // timestamp into this slot (creates the query heap on first use, refreshes
    // the clock calibration). pace_gpu_harvest: after the slot's fence wait,
    // reads it back and feeds m_pacer.on_gpu_done() (a deferred present: its
    // m_pace_deferred result to on_deferred_shown()). pace_gpu_release: reset().
    void pace_gpu_record(ID3D12GraphicsCommandList* cmd, uint32_t slot, ID3D12CommandQueue* queue);
    void pace_gpu_harvest(uint32_t slot);
    void pace_gpu_release();

    void read_depth_slot(uint32_t slot, float nearz_uu, float* out_center_uu, float* out_nearest_uu);
    // Builds the SbS resource (LeiaSR input) at DISPLAY resolution from the
    // two eye textures via the repack shader (upscale + eye swap + ghost
    // reduction; HDR eyes normalised to the SDR the weaver takes); records into
    // cmd, leaving m_sbs_tex in PSR state.
    void build_sbs(ID3D12GraphicsCommandList* cmd, const Flat3DFrameParams& params,
                   uint32_t out_w, uint32_t out_h);
    // hdr: the experimental HDR weave - input m_leia_hdr_in (build_sbs_hdr),
    // woven into m_leia_hdr_out, then restore_leia_hdr into the backbuffer.
    // Otherwise the SDR weave: input m_sbs_tex (build_sbs), woven straight
    // into the backbuffer. A failure of the HDR weave fails it for the session
    // (fail_leia_hdr); the caller then weaves SDR.
    bool weave_leiasr(ID3D12GraphicsCommandList* cmd, ID3D12Resource* backbuffer,
                      uint32_t out_w, uint32_t out_h, HWND hwnd, const Flat3DFrameParams& params, bool hdr);

    // --- LeiaSR HDR weave (experimental) ------------------
    // Wanted: HDR eyes, an HDR backbuffer, and no earlier failure.
    bool leia_hdr_wanted() const;
    // Creates (once) the two pipelines and (per output size) the FP16 input and
    // intermediate. Any failure: fail_leia_hdr, false.
    bool ensure_leia_hdr(uint32_t out_w, uint32_t out_h);
    // The pair into m_leia_hdr_in (2W x H): linear light / the weave level,
    // capped at 1.0 (kRepackWeaveLinear). Leaves it in PSR.
    void build_sbs_hdr(ID3D12GraphicsCommandList* cmd, const Flat3DFrameParams& params);
    // m_leia_hdr_out (PSR) times the weave level, encoded 1:1 into the backbuffer.
    void restore_leia_hdr(ID3D12GraphicsCommandList* cmd, ID3D12Resource* backbuffer, uint32_t out_w, uint32_t out_h,
                          const Flat3DFrameParams& params);
    void fail_leia_hdr(const char* why);
    // Take/release the display's switchable lens. Driven per-frame off whether
    // a weave actually happened, so leaving LeiaSR — by mode switch or by
    // weaver failure — hands the lens back instead of leaving the panel lensed
    // under every other output mode. Idempotent in SR-lib, and a no-op on a
    // display with no switchable lens.
    void set_leiasr_lens(bool enabled);
    void destroy_leiasr();

    // Frame generation state (FFX backend, input resolver, scheduler, stats).
    // Declared before the command ring so it is destroyed AFTER the ring's
    // contexts have waited for their submitted work (FFX contexts must be
    // destroyed GPU idle). Null until frame generation first arms.
    std::unique_ptr<FrameGen> m_fg{};
    std::atomic<uint8_t> m_fg_backend{0}; // FrameGenBackend
    std::atomic<bool> m_fg_native_ready{false};
    // Native: the held UI copy (m_hud_prev_ui) holds the last scene-fresh
    // present's UI and may be bound on a present-only present.
    bool m_ui_hold_valid{false};
    mutable std::mutex m_fg_status_mtx{};
    FrameGenStatus m_fg_status{};
    // Even Frame Pacing (present thread only). m_pace: what the last
    // composite() decided for its present (reset at the start of every
    // composite(), so a composite that did not complete never holds).
    framegen::FramePacer m_pacer{};
    struct PaceInfo {
        PresentKind kind{PresentKind::REAL};
        bool generating{false}; // frame generation generating on the Native cadence
        bool enabled{false};    // FrameGenInput::even_pacing
        // Alternating / Synchronized Sequential frame generation present: which
        // of the pair's two presents (framegen::PhaseSpacing), -1 otherwise.
        int8_t phase{-1};
    };
    PaceInfo m_pace{};
    framegen::PhaseSpacing m_phase_spacing{}; // measurement only (the 5 s log line)
    bool m_pace_available{true};     // the hook can defer presents (framegen_pacing_set_available)
    uint32_t m_pace_late_by[5]{};    // late deferred presents of the 5 s window by DeferredPresent::FlushBy
    int m_raw_burst_this_present{-1};

    bool m_ready{false};
    ID3D12Device* m_device{nullptr}; // not owned
    uint32_t m_eye_w{0};
    uint32_t m_eye_h{0};
    DXGI_FORMAT m_eye_format{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT m_backbuffer_format{DXGI_FORMAT_UNKNOWN};
    hdr::Encoding m_eye_encoding{hdr::Encoding::SDR};
    hdr::Encoding m_output_encoding{hdr::Encoding::SDR};
    Flat3DColorSpace m_colorspace{Flat3DColorSpace::SDR};     // the OUTPUT (backbuffer) space
    Flat3DColorSpace m_eye_colorspace{Flat3DColorSpace::SDR}; // the EYE space (the engine's encoding)
    bool m_src_srgb{false}; // hdr::sdr_eyes_into_hdr_output: SDR eyes encoded for an HDR backbuffer

    // Second-eye copies across format families (take_second_eye_format_failure).
    hdr::SecondEyeFormatStreak m_second_eye_streak{};
    bool m_second_eye_failed{false};
    SecondEyeMismatch m_second_eye_mismatch{};

    // Per-eye cache (index 0 = left), persistent PIXEL_SHADER_RESOURCE state
    // between frames.
    ComPtr<ID3D12Resource> m_eye_tex[2]{};

    // Frame generation pair textures (index 0 = left), lazily created by
    // ensure_framegen_targets() and released in setup()/reset(); none exist while
    // frame generation is off. m_scene_tex = the HUD-less real scene (the ingest
    // target once armed), m_gen_tex = the interpolated eye, m_scene_frame = the
    // engine frame each m_scene_tex eye holds (-1 = none). PSR at rest.
    ComPtr<ID3D12Resource> m_scene_tex[2]{};
    ComPtr<ID3D12Resource> m_gen_tex[2]{};
    int64_t m_scene_frame[2]{-1, -1};

    // Descriptors: shader-visible SRV heap [eye0, eye1, ui, menu], RTV heap
    // [eye0, eye1, backbuffer(slot rewritten per frame)].
    ComPtr<ID3D12DescriptorHeap> m_srv_heap{};
    ComPtr<ID3D12DescriptorHeap> m_rtv_heap{};
    uint32_t m_srv_stride{0};
    uint32_t m_rtv_stride{0};

    ComPtr<ID3D12RootSignature> m_root_sig{};
    ComPtr<ID3D12PipelineState> m_repack_pso{};
    ComPtr<ID3D12PipelineState> m_sbs_pso{}; // repack shader targeting the eye format (LeiaSR input)
    ComPtr<ID3D12PipelineState> m_screenshot_pso{}; // repack shader targeting an 8-bit RTV (3D screenshot)
    ComPtr<ID3D12PipelineState> m_overlay_pso{};

    // Command ring: slot = frame % kRing. Waiting on a slot's fence before
    // reuse also guarantees its depth-readback buffer is safe to map.
    static constexpr uint32_t kRing = 3;
    d3d12::CommandContext m_cmds[kRing]{};

    // Dedicated (lazily created) command context for the rare, synchronous
    // screenshot SbS build — kept off the frame ring so it can't disturb the
    // depth/coverage readback slot bookkeeping.
    d3d12::CommandContext m_screenshot_ctx{};

    // Screenshot SbS target rendered by m_screenshot_pso: an 8-bit RTV mirroring
    // the backbuffer's sRGB-ness (see screenshot_8bit_format) — the display's
    // color pipeline, but always 8-bit so ScreenGrab doesn't wash 10-bit titles
    // out in a WIC conversion. Separate from the LeiaSR eye-format m_sbs_tex;
    // kept in RENDER_TARGET at rest.
    ComPtr<ID3D12Resource> m_screenshot_tex{};
    ComPtr<ID3D12DescriptorHeap> m_screenshot_rtv_heap{};
    uint32_t m_screenshot_w{0};
    uint32_t m_screenshot_h{0};
    DXGI_FORMAT m_screenshot_fmt{DXGI_FORMAT_UNKNOWN};

    // 3D screenshot capture state (see begin_screenshot). While active, composite
    // hides the UEVR menu and accumulates which eyes have been refreshed that
    // way; the capture completes once both have (or after the frame budget — a
    // backstop for a stuck pair-lock that never republishes).
    static constexpr int kScreenshotMaxFrames = 16;
    bool m_ss_active{false};
    uint32_t m_ss_captured_mask{0};
    int m_ss_frames{0};

    // Raw eye dump (see begin_raw_eye_dump): copies in COPY_DEST, same budget
    // as the screenshot capture.
    bool m_raw_dump_active{false};
    uint32_t m_raw_dump_mask{0};
    int m_raw_dump_frames{0};
    bool m_raw_dump_framegen{false}; // frame generation ran on a present the dump took an eye from
    ComPtr<ID3D12Resource> m_raw_dump_eye[2]{};
    ComPtr<ID3D12Resource> m_raw_dump_capture{};
    // Frame generation's resolved inputs per eye (debug): depth and motion vectors.
    ComPtr<ID3D12Resource> m_raw_dump_fg_depth[2]{};
    ComPtr<ID3D12Resource> m_raw_dump_fg_motion[2]{};
    // TEMPORARY burst (see begin_raw_eye_dump): copies in COPY_DEST, allocated on
    // the burst's first present, released after saving and in reset().
    static constexpr int kRawBurstPresents = 8;
    int m_raw_burst_n{0};
    bool m_raw_burst_alloc_tried{false};
    ComPtr<ID3D12Resource> m_raw_burst_out[kRawBurstPresents]{};
    ComPtr<ID3D12Resource> m_raw_burst_eye[kRawBurstPresents][2]{};
    uint8_t m_raw_burst_copied[kRawBurstPresents]{}; // bit 0 = out, 1 = left, 2 = right

    // HUD anchor constants (b1): per-ring-slot upload buffers, persistently
    // mapped. Depth-adaptive HUD state is refreshed per composite.
    ComPtr<ID3D12Resource> m_anchor_cb[3]{};
    uint8_t* m_anchor_cb_ptr[3]{};
    bool m_have_depth_srv{false};
    float m_hud_depth_uscale{1.0f};
    int32_t m_hud_mode_effective{0};
    // Which eye the bound scene-depth buffer belongs to, in the COMPOSITOR's
    // per-eye convention (+1 = left). Shared by every consumer that samples it
    // (aim readback, geometry cursor, HUD tile-depth pre-pass) so they cannot
    // disagree. NOT the same as the drawing eye's dir - the overlay pass runs
    // once per eye against this single buffer.
    float m_depth_sampled_dir{1.0f};

    // HUD world/static classification: tiny R8 mask ping-pong + a copy of
    // last frame's UI texture (see g_flat3d_hudclass_hlsl).
    ComPtr<ID3D12PipelineState> m_classify_pso{};
    ComPtr<ID3D12Resource> m_hud_mask[2]{};
    ComPtr<ID3D12DescriptorHeap> m_hud_mask_rtv_heap{};
    ComPtr<ID3D12Resource> m_hud_prev_ui{};
    uint64_t m_hud_prev_w{0};
    uint32_t m_hud_prev_h{0};
    DXGI_FORMAT m_hud_prev_fmt{DXGI_FORMAT_UNKNOWN};
    int m_mask_idx{0};
    bool m_hud_prev_valid{false};

    // HUD per-tile depth pre-pass (mode 1): resolve + min-z-flood one nearest-
    // surface inv-z per world tile into a 64x36 R32F ping-pong (see
    // g_flat3d_huddepth_hlsl); the final texture feeds the overlay PS at t4.
    ComPtr<ID3D12PipelineState> m_huddepth_pso{};
    ComPtr<ID3D12Resource> m_huddepth_tex[2]{};
    ComPtr<ID3D12DescriptorHeap> m_huddepth_rtv_heap{};
    bool m_huddepth_srv_made{false}; // whether the persistent td SRVs were created
    // Which eye's depth buffer resolves the tile depth while the buffer
    // alternates eyes (AFR, Synced Sequential); see HudDepthEyeAnchor.
    HudDepthEyeAnchor m_huddepth_anchor{};
    uint32_t m_hud_classify_serial{0}; // one per classify_hud call

    // Synced-sequential pair lock: mid-pair stash of the first eye so only
    // matched (same game-state) stereo pairs are ever displayed. Kept in
    // COPY_DEST at rest.
    ComPtr<ID3D12Resource> m_pair_pending{};
    bool m_pair_pending_valid{false};
    int m_pair_pending_eye{0}; // which eye slot the stash belongs to

    // Depth readback (one buffer per ring slot).
    static constexpr uint32_t kDepthStripes = 9;
    static constexpr uint32_t kStripeRows = 2;
    ComPtr<ID3D12Resource> m_depth_readback[kRing]{};
    bool m_depth_copied[kRing]{};
    // Stereo state each slot's stripes were captured under - the readback is
    // ~kRing frames old, so the live convergence is the wrong one to correct
    // the sample position with.
    Flat3DDepthAim m_depth_aim[kRing]{};
    DXGI_FORMAT m_depth_format{DXGI_FORMAT_UNKNOWN};
    uint32_t m_depth_roi_w{0};
    uint32_t m_depth_row_pitch{0};
    uint64_t m_frame{0};
    bool m_depth_disabled{false}; // set when a depth copy invalidates the command list
    float m_center_ema_uu{-1.0f};
    bool m_depth_format_warned{false};
    std::chrono::steady_clock::time_point m_last_depth_stats{};

    // Full-screen-GUI coverage: a 1x1 alpha reduction of the UI, read back one
    // buffer per ring slot (fence-safe, same as depth). EMA-smoothed and handed
    // to the runtime for the cursor-independent menu detector.
    ComPtr<ID3D12PipelineState> m_coverage_pso{};
    ComPtr<ID3D12Resource> m_coverage_rt{};              // 1x1 R32_FLOAT
    ComPtr<ID3D12Resource> m_coverage_readback[kRing]{}; // 256B each (footprint-aligned)
    bool m_coverage_copied[kRing]{};
    float m_coverage_ema{0.0f};
    bool m_coverage_disabled{false}; // a failed close permanently disables it

    // Even Frame Pacing, GPU side: when the GPU finished the command list of
    // each Native frame generation present (the generated pair follows the
    // scene's heavy command lists, so it flips well after Present is called;
    // the real pair flips at once). One timestamp per ring slot at the end of
    // composite()'s command list, read back when the slot comes around again
    // (fence-safe, same as depth), converted into the steady_clock seconds the
    // pacer gets and fed to m_pacer.on_gpu_done(). Nothing exists or is recorded
    // until the first such present; any creation failure disables it for the
    // session (one warning), and the pacer then paces on present times only.
    struct PaceGpuSlot {
        bool written{false};    // a timestamp was resolved into this slot's readback
        bool fed{false};        // framegen_pacing_presented attached the present's data below
        PresentKind kind{PresentKind::REAL};
        bool generating{false}; // m_pace.generating of that present
        double t_present_s{0.0}; // when Present was called (a deferred one: its target time)
        uint64_t seq{0};         // FramePacer::last_seq() of that present
        bool deferred{false};    // its Present was deferred: fed from m_pace_deferred, not the timestamp
        int8_t phase{-1};        // PaceInfo::phase of that present (>= 0: fed to m_phase_spacing)
    };
    // Deferred presents' results by seq (framegen_pacing_deferred_result),
    // waiting for the ring harvest of their slot. A result not found there is
    // a gap in the pacer's sequence.
    struct PaceDeferredResult {
        bool valid{false};
        uint64_t seq{0};
        double t_call_s{0.0};
        double t_shown_s{0.0};
    };
    static constexpr uint32_t kPaceDeferredSlots = 8;
    PaceDeferredResult m_pace_deferred[kPaceDeferredSlots]{};
    ComPtr<ID3D12QueryHeap> m_pace_ts_heap{};      // kRing timestamps
    ComPtr<ID3D12Resource> m_pace_ts_readback{};   // kRing * 8 bytes, COPY_DEST
    PaceGpuSlot m_pace_gpu[kRing]{};
    int m_pace_gpu_slot{-1};      // the slot the last composite() recorded into (-1 = none)
    uint64_t m_pace_ts_hz{0};     // the queue's timestamp frequency
    bool m_pace_ts_failed{false}; // sticky for the session: present times only
    // GPU ticks -> steady_clock seconds: m_pace_cal_gpu_ticks happened at
    // m_pace_cal_cpu_s. Refreshed every 2 s; a failed refresh keeps the old one.
    bool m_pace_cal_valid{false};
    uint64_t m_pace_cal_gpu_ticks{0};
    double m_pace_cal_cpu_s{0.0};
    double m_pace_cal_tried_s{-1.0}; // steady seconds of the last attempt (< 0 = never)

    // Side-by-side scratch (LeiaSR input, display-res). PSR between uses.
    ComPtr<ID3D12Resource> m_sbs_tex{};
    ComPtr<ID3D12DescriptorHeap> m_sbs_rtv_heap{}; // single RTV for the SbS build
    uint32_t m_sbs_w{0};
    uint32_t m_sbs_h{0};

    // LeiaSR HDR weave (experimental). Nothing here exists
    // until it is first wanted (leia_hdr_wanted); released with the weaver in
    // destroy_leiasr. Both textures R16G16B16A16_FLOAT, PSR at rest:
    // m_leia_hdr_in the weaver input (2W x H), m_leia_hdr_out the weave's target
    // (the backbuffer's size; its SRV in m_srv_heap slot kLeiaHdrSrvSlot).
    static constexpr uint32_t kLeiaHdrSrvSlot = 16; // a free slot; the 5-wide table (t0..t4) ends at 20
    ComPtr<ID3D12Resource> m_leia_hdr_in{};
    ComPtr<ID3D12Resource> m_leia_hdr_out{};
    ComPtr<ID3D12DescriptorHeap> m_leia_hdr_rtv_heap{}; // [in, out]
    ComPtr<ID3D12PipelineState> m_leia_hdr_build_pso{};   // the repack shader into FP16
    ComPtr<ID3D12PipelineState> m_leia_hdr_restore_pso{}; // g_flat3d_leia_hdr_restore_hlsl into the backbuffer format
    uint32_t m_leia_hdr_w{0};
    uint32_t m_leia_hdr_h{0};
    // Sticky for the session (not cleared by reset()): the SDR weave from now on.
    bool m_leia_hdr_failed{false};
    bool m_leia_hdr_failure_pending{false}; // take_leia_hdr_failure

#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
    // SR-lib owns the SRContext and the IDX12Weaver1 behind this handle,
    // including the create/deleteSRContext pairing and destroying the weaver
    // before the context. Released with Delete(), not delete.
    SimulatedReality::SRInterfaceDX12* m_sr{nullptr};
    bool m_sr_attempted{false};
    bool m_sr_input_bound{false};
    // Last weaver anti-crosstalk pushed to THIS interface; reset whenever it
    // is created or deleted so a new weaver gets the settings re-applied.
    leiasr::CrosstalkTracker m_sr_crosstalk{};
    // Whether the last composite actually wove (tracked in set_leiasr_lens).
    bool m_sr_woven{false};
    // The weave THIS interface is set up for: false = SDR (sRGB conversion on
    // read and write, m_sbs_tex in, the backbuffer's format out - how it is
    // created), true = HDR (no conversion, m_leia_hdr_in in, FP16 out). A
    // switch re-applies the conversions and rebinds (m_sr_input_bound).
    bool m_sr_hdr{false};
#endif
};

} // namespace vrmod::flat3d
