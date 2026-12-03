#pragma once

// Shared (D3D11/D3D12) definitions for the Flat 3D monitor compositor:
// output-mode enum, per-frame parameter block, and the repack HLSL.
//
// The repack pixel shader is a 1:1 port of VRto3D's repack shader
// (VRto3D/vrto3d/shaders/repack.frag + the HLSL mirror in
// presenter/window_presenter.cpp) adapted to two separate per-eye textures
// instead of one double-wide SbS input. Anaglyph matrices: 3DToElse /
// Dubois / iaian7+vectorform — same constants as VRto3D.
//
// IMPORTANT: the pattern for interlaced/checkerboard is selected from the
// OUTPUT pixel coordinate (SV_Position) AFTER the per-eye texture has been
// (bilinearly) sampled at output resolution — i.e. upscale-then-pattern, so
// the line pattern stays display-pixel-exact regardless of render resolution.

#include <algorithm>
#include <cstdint>

namespace vrmod::flat3d {

// Keep in sync with VR::s_flat3d_output_mode_names (VR.hpp) AND the k*
// constants in the repack shader below.
enum class Flat3DOutputMode : int32_t {
    SBS = 0,
    TAB,
    ROW_INTERLACED,
    COL_INTERLACED,
    CHECKERBOARD,
    LEIA_SR,             // handled by the SR weaver when available; SbS fallback in the PS
    FRAMEPACKED_720P60,  // HDMI 1.4 TaB + blank gap (30 rows)
    FRAMEPACKED_1080P24, // HDMI 1.4 TaB + blank gap (45 rows)
    FRAMEPACKED_1080P60, // HDMI 1.4 TaB + blank gap (45 rows)
    DUAL_DISPLAY,        // horizontal split spanning two monitors (left=L, right=R)
    DUAL_DISPLAY_FLIP,   // as DUAL_DISPLAY but the left image is vertically flipped
    KATANGA,             // shares a SbS texture with Katanga.exe/VRScreenCap; forces windowed; left-eye preview
    // Anaglyph family grouped at the bottom of the list.
    ANAGLYPH_RC,
    ANAGLYPH_RC_DUBOIS,
    ANAGLYPH_RC_DEGHOSTED,
    ANAGLYPH_RC_COMPROMISE,
    ANAGLYPH_GM,
    ANAGLYPH_GM_DUBOIS,
    ANAGLYPH_GM_DEGHOSTED,
    ANAGLYPH_BLUE_AMBER,
    COUNT,
};

// Full-SbS UI aspect handling. Keep in sync with VR::s_flat3d_ui_aspect_names.
enum class Flat3DUIAspect : int32_t {
    CROP = 0,   // cover: central slice fills the eye (crop factor < 1)
    FIT,        // contain: whole UI letterboxed at correct aspect (crop factor > 1)
    STRETCH,    // no reconcile: sample 1:1, accept the squish
};

// Reconcile a UI-target aspect to the per-eye reference aspect, producing the
// x/y crop factors the overlay pass consumes (ui = 0.5 + crop*(eye-0.5)):
//   factor < 1 => COVER (sample a central slice, fill the eye) — loses edges
//   factor > 1 => CONTAIN (letterbox: whole UI in a centred band) — shows all
//   factor = 1 => pass-through
// When ui_aspect == ref_aspect every mode yields 1,1 (no-op), so a normal
// 16:9 / half-SbS output is never touched regardless of the selected mode.
inline void compute_ui_aspect_crop(int32_t mode, float ui_aspect, float ref_aspect,
                                   float& crop_x, float& crop_y) {
    crop_x = 1.0f;
    crop_y = 1.0f;
    if (ui_aspect <= 0.0f || ref_aspect <= 0.0f) {
        return;
    }

    switch ((Flat3DUIAspect)mode) {
    case Flat3DUIAspect::STRETCH:
        break; // 1,1 — sample the whole UI 1:1 into the eye (squish)
    case Flat3DUIAspect::FIT:
        // Contain: the letterboxed axis gets a >1 factor so the eye samples
        // BEYOND the UI on the short axis (shader discards -> empty band).
        if (ui_aspect > ref_aspect) {
            crop_y = ui_aspect / ref_aspect; // wider UI -> vertical letterbox
        } else if (ui_aspect < ref_aspect) {
            crop_x = ref_aspect / ui_aspect; // taller UI -> horizontal letterbox
        }
        break;
    case Flat3DUIAspect::CROP:
    default:
        // Cover: the cropped axis gets a <1 factor (central slice fills eye).
        if (ui_aspect > ref_aspect) {
            crop_x = ref_aspect / ui_aspect; // wider UI -> central horizontal crop
        } else if (ui_aspect < ref_aspect) {
            crop_y = ui_aspect / ref_aspect; // taller UI -> central vertical crop
        }
        break;
    }
}

// --- Output layout geometry ---------------------------------------------------
// D3D-free: tests/Flat3DDepthShapeTests.cpp.

// 3D screenshots are saved as JPEG at this quality (WIC "ImageQuality", 0..1).
inline constexpr float kScreenshotJpegQuality = 0.9f;

// Modes that show the eyes side by side / one above the other.
inline bool is_sbs_family(Flat3DOutputMode m) {
    return m == Flat3DOutputMode::SBS || m == Flat3DOutputMode::LEIA_SR ||
           m == Flat3DOutputMode::DUAL_DISPLAY || m == Flat3DOutputMode::DUAL_DISPLAY_FLIP;
}
inline bool is_tab_family(Flat3DOutputMode m) {
    return m == Flat3DOutputMode::TAB || m == Flat3DOutputMode::FRAMEPACKED_720P60 ||
           m == Flat3DOutputMode::FRAMEPACKED_1080P24 || m == Flat3DOutputMode::FRAMEPACKED_1080P60;
}

// HDMI 1.4 frame packing: rows of blank active space between the two eyes, in
// OUTPUT rows (the repack shader blanks exactly these), and the rows of the
// whole packed frame. 0 for every other mode.
inline uint32_t frame_pack_gap_rows(Flat3DOutputMode m) {
    switch (m) {
    case Flat3DOutputMode::FRAMEPACKED_720P60:
        return 30;
    case Flat3DOutputMode::FRAMEPACKED_1080P24:
    case Flat3DOutputMode::FRAMEPACKED_1080P60:
        return 45;
    default:
        return 0;
    }
}
inline uint32_t frame_pack_total_rows(Flat3DOutputMode m) {
    switch (m) {
    case Flat3DOutputMode::FRAMEPACKED_720P60:
        return 1470;
    case Flat3DOutputMode::FRAMEPACKED_1080P24:
    case Flat3DOutputMode::FRAMEPACKED_1080P60:
        return 2205;
    default:
        return 0;
    }
}

// One eye's share of a top-and-bottom surface's HEIGHT: half, less the frame
// packing gap (1080 of 2205, 720 of 1470). For a height that is a scaled copy
// of the surface (a render resolution), where the gap scales with it.
inline float tab_eye_fraction(Flat3DOutputMode m) {
    const auto total = frame_pack_total_rows(m);
    return total != 0 ? (float)(total - frame_pack_gap_rows(m)) * 0.5f / (float)total : 0.5f;
}

// The slice of the OUTPUT one eye is shown in. The frame packing gap is a
// fixed number of output rows, as in the repack shader.
inline void output_eye_slice(Flat3DOutputMode m, float out_w, float out_h, float& slice_w, float& slice_h) {
    slice_w = is_sbs_family(m) ? out_w * 0.5f : out_w;
    slice_h = out_h;

    if (is_tab_family(m)) {
        const float gap = (std::min)((float)frame_pack_gap_rows(m), out_h); // (min): windows.h macro
        slice_h = (out_h - gap) * 0.5f;
    }
}

// "Packed native" output: the display shows each eye in its own slice 1:1,
// with no stretch of its own - a full-SbS panel or a two-monitor span (32:9),
// or a full top-and-bottom surface such as an HDMI frame-packed timing
// (1920x2205). The whole surface then has twice a normal aspect on one axis,
// and an engine sized to it renders, and lays its UI out, for that shape: the
// scene squishes or collapses to half an eye (P3R) and the UI is scaled and
// cut (Scorn under Frame Packed). So the engine is shown a client rect of ONE
// slice (the client-rect spoof, VR_Flat3D.cpp) while the window and swapchain
// stay whole. w_frac / h_frac: the slice as a fraction of the output.
//
// A normal-aspect output is never packed-native: a half-SbS / half-TaB display
// stretches the halves back itself, and a frame-packed timing reached through a
// GPU-scaled 16:9 desktop mode (3840x2205 scaled to 1920x2205) already hands
// the engine a 16:9 window.
struct NativePack {
    bool engaged{false};
    float w_frac{1.0f};
    float h_frac{1.0f};
};

inline NativePack native_pack_for(Flat3DOutputMode m, uint32_t out_w, uint32_t out_h) {
    NativePack pack{};

    if (out_w == 0 || out_h == 0) {
        return pack;
    }

    const float aspect = (float)out_w / (float)out_h;
    const bool wide_mode = m == Flat3DOutputMode::SBS || m == Flat3DOutputMode::DUAL_DISPLAY ||
                           m == Flat3DOutputMode::DUAL_DISPLAY_FLIP;

    if (wide_mode && aspect >= 2.5f) {
        pack.engaged = true;
        pack.w_frac = 0.5f;
    } else if (is_tab_family(m) && aspect <= 1.0f) {
        float slice_w = 0.0f;
        float slice_h = 0.0f;
        output_eye_slice(m, (float)out_w, (float)out_h, slice_w, slice_h);
        pack.engaged = true;
        pack.h_frac = slice_h / (float)out_h;
    }

    return pack;
}

// Where the eye's top-left corner sits inside the UI target, in UI uv, for a
// crop factor on that axis: eye_uv = (ui_uv - origin) / crop. The central crop
// is centred; the packed-native crop is anchored at the target's origin (the
// engine lays its UI out in the perceived client rect, which starts there).
inline float ui_region_origin(bool topleft, float crop) {
    return topleft ? 0.0f : 0.5f - 0.5f * crop;
}

// Output color space of the game's swapchain (for the HDR-aware passes).
enum class Flat3DColorSpace : int32_t {
    SDR = 0,    // 8-bit UNORM sRGB-encoded — byte pass-through
    HDR10_PQ,   // R10G10B10A2 + ST-2084 (PQ) encoding
    SCRGB,      // R16G16B16A16_FLOAT linear (1.0 = 80 nits)
};

// Computed once per frame on the CPU (VR::build_flat3d_frame_params) and
// consumed by both compositors.
struct Flat3DFrameParams {
    int32_t mode{0};            // Flat3DOutputMode
    // 0 = respect the game, 1 = force interval 1, 2 = "No-Tear Fast" (interval
    // 0 with ALLOW_TEARING stripped: flip-model scanout stays tear-free while
    // both AFR eye frames present every refresh; t.MaxFPS auto-caps at 2x
    // refresh under AFR, 1x under native stereo), 3 = "Force 1/2" (stereo pair
    // rate at half the display refresh: interval 2 under native stereo, 1 under
    // the AFR family, enforced on vblank by the present hook when DXGI does
    // not block; t.MaxFPS uncapped).
    int32_t vsync_override{0};
    // Display refresh period for the Force 1/2 vblank guard (0 = unknown).
    double refresh_period_ms{0.0};
    bool eye_swap{false};
    bool afr_frame{false};      // only one eye is fresh this frame
    bool afr_left_eye{false};   // which eye is fresh (when afr_frame OR warp_frame)
    // Synced Sequential pair lock: the engine renders the two eyes back-to-back
    // from the SAME game state; only flip the displayed pair when BOTH halves
    // have arrived (stash the first, re-present the previous complete pair).
    // Without this, every other present shows a fresh@T + stale@T-1 mismatch —
    // on an HMD the runtime's reprojection hides that, on a monitor it reads as
    // camera judder + inter-eye shimmer on animated HUD elements.
    bool afr_synced_pair{false};
    // This present is the pair's SECOND half: the engine frame number did not
    // advance (the forced same-state draw), detected per-present in VR — the
    // pair boundary is NOT a stable frame parity (consecutive pairs swap eye
    // order), so it cannot be derived from afr_left_eye.
    bool afr_pair_second{false};
    // Frame generation evidence (build_flat3d_frame_params; nothing consumes it
    // while frame generation is off). The same reads the pair lock makes, so the
    // scheduler (Flat3DFrameGenScheduler.hpp) can tell a proven pair from a naive
    // or anti-freeze publish.
    bool afr_pair_record_valid{false}; // afr_pair_second came from a popped record (false = naive default / not synced)
    bool new_engine_frame{false};      // m_frame_count != m_render_frame_count (false = re-present)
    uint32_t presenting_frame{0};      // m_render_frame_count, the clock pair records are keyed by
    // Pair records lost so far: present-side drops of records older than the
    // presenting frame + push-side FIFO overflow clears. Monotonic; a change
    // between two pairs means the record chain between them broke.
    uint32_t afr_pair_drop_serial{0};
    // The UI of this present is one world tick AHEAD of the scene depth: the
    // pair's forced second draw under Synchronized Sequential + Skip Draw (the
    // world ticks after that draw, before Slate paints). Only the HUD tile-depth
    // pre-pass reads it (HudDepthEyeAnchor); false = same state, or not known.
    bool hud_ui_ahead_of_depth{false};
    bool native_stereo_layout{false}; // native-stereo-fix: sample left half
    // Which eye the bound scene depth is when the caller knows better than the
    // layout rule in sampled_eye_dir (+1 = left, -1 = right, 0 = derive). Only the
    // frame generation NSF left-depth probe sets it.
    int8_t depth_eye_override{0};
    // AFW: the engine rendered one eye (the afr_left_eye half of the double-wide)
    // and the OTHER eye is supplied as a discrete warped texture (via right_eye_src,
    // arriving in ALL_SHADER_RESOURCE state). Both eyes are refreshed this frame.
    bool warp_frame{false};

    // GUI layer (per-eye parallax; dir = +1 left eye, -1 right eye).
    bool ui_enabled{false};
    float ui_shift_px{0.0f};    // horizontal shift in EYE pixels
    float ui_scale{1.0f};       // auto-scale so the UI fills the eye after the shift
    // Aspect crop for the game-UI layers (0/1). The game draws its HUD into a
    // target sized to its (32:9-ish) window, but constrains the HUD to a central
    // slice matching the per-eye display aspect (dead space on the far sides).
    // Sampling the whole target into the 16:9 eye squishes it; instead sample
    // only that central crop. <1 crops that axis toward center; 1 = no crop.
    // Computed CPU-side from the UI-texture aspect vs the per-eye slice aspect.
    float ui_crop_x{1.0f};
    float ui_crop_y{1.0f};
    // UI uv of the eye's top-left corner under that crop (ui_region_origin):
    // every pass that bridges UI space and eye space needs it, not just the
    // overlay - eye_uv = (ui_uv - org) / crop.
    float ui_org_x{0.0f};
    float ui_org_y{0.0f};
    // Native Render + Upscale (packed-native output, see NativePack): game and
    // menu draw their UI at the perceived ONE-SLICE size into the TOP-LEFT of
    // the whole-surface target, so the UI layers (and the menu) sample a
    // top-left-anchored crop (about 0) instead of the central one.
    bool ui_topleft_crop{false};
    // The UU3D menu's OWN top-left crop under packed-native output. Its texture
    // is always the size of the whole output, whatever the game's UI target is
    // (that one can be one eye's size already, or missing), so the menu cannot
    // borrow ui_crop_x/y: with those at 1 it was squeezed to half width and cut
    // off at the middle of the eye (Dual Display, issue #11).
    float menu_crop_x{1.0f};
    float menu_crop_y{1.0f};
    float ui_invert_alpha{0.0f}; // UI_InvertAlpha (0=off..1=full); flips the game UI alpha in the overlay shader
    // Color-gated UI alpha: zero the UI's alpha where it has ~no color (max rgb
    // below this threshold). Rescues the "invert alpha 0.5" workaround (which
    // collapses ALL alpha to a flat 0.5, tinting the whole scene through the
    // empty UI regions): drawn UI has color, empty screen doesn't. 0 = off.
    float ui_color_gate{0.0f};

    // HUD depth mode: 0 = flat at GUI depth, 1 = depth-adaptive with
    // camera-flow auto-classification (world-tracking UI tiles get scene
    // depth, static HUD stays flat), 2 = world-marker anchors (engine
    // projection-call hook; non-anchor pixels stay flat).
    int32_t hud_depth_mode{0};
    float hud_k_px{0.0f};         // pixel shift per (1/z_uu - 1/conv_uu): sep_uu*p00*eye_w/4
    float hud_inv_conv_uu{0.0f};
    float hud_nearz_uu{0.0f};     // reversed-Z: z_uu = nearz / device_depth
    float hud_marker_radius{0.06f}; // anchor influence radius (eye-width UV)

    // Predicted screen-space flow of WORLD-anchored UI content this frame
    // (from the camera yaw/pitch delta), in UV units. Drives the mode-1
    // world/static classification.
    float hud_flow_du{0.0f};
    float hud_flow_dv{0.0f};
    bool hud_flow_valid{false};
    bool hud_translating{false}; // lateral camera translation this frame (mode-1)
    bool hud_debug{false}; // visualize the world/static classification
    // Dilation radius around classified tiles (fraction of screen width) so
    // a whole icon (+ its text) moves as one piece and brief classification
    // gaps while it travels across tiles don't cut it apart.
    float hud_icon_radius{0.035f};
    // Vertical stem reach: extend the dilation window UP or DOWN so a marker's
    // thin leader line inherits the icon's class + depth without the sideways
    // bleed a big symmetric radius causes. Signed UV (converted to tiles like
    // radius): >0 stem hangs down, <0 hangs up, 0 = off.
    float hud_stem_reach{0.0f};

    // Mode-1 classification tuning (false-positive rejection). See the classify
    // shader: gates are live-tunable; anim/occupancy suppress animated HUD and
    // permanent panels; exclusion rects hard-flatten fixed screen regions.
    float hud_trans_gate{0.06f};   // #3 translation-world zero-offset change gate
    float hud_rot_gate{0.05f};     // #3 rotation-world flow-tracking gate
    float hud_occ_gate{0.85f};     // #2 permanent-panel occupancy threshold
    int32_t hud_halo_tiles{0};     // #2 permanent-panel halo dilation (0 = off)
    float hud_occ_safe_hw{0.0f};   // #2 central marker safe-zone half-extents (occupancy off inside)
    float hud_occ_safe_hh{0.0f};
    float hud_fill_radius{6.0f};   // #5 areal-fill reject block half-extent (tiles)
    float hud_fill_gate{2.0f};     // #5 coverage above which a tile is a panel/backdrop (>1 = off)
    int32_t hud_excl_count{0};     // #4 active exclusion rects
    float hud_excl[4][4]{};        // #4 cx, cy, half_w, half_h in UV

    // World-marker anchors (mode 2): xy = eye UV, z = 1/z_uu.
    static constexpr uint32_t kMaxHudAnchors = 32;
    uint32_t anchor_count{0};
    float anchors[kMaxHudAnchors][3]{};

    // UEVR's own ImGui menu, composited into the eyes at its own depth
    // (the flat backbuffer draw is skipped while this layer is consumed).
    float menu_shift_px{0.0f};
    float menu_scale{1.0f};

    // Stereo cursor: replaces the (suppressed) hardware cursor with a
    // per-eye arrow at GUI depth. cursor_uv = position in output/window UV.
    bool cursor_enabled{false};
    float cursor_uv[2]{0.5f, 0.5f};
    float cursor_size_px{32.0f}; // arrow height in eye pixels
    int32_t cursor_depth_mode{0}; // 0 = GUI depth, 1 = geometry depth under the tip (this frame)

    // Crosshair.
    uint32_t crosshair_mode{0}; // 0=off 1=game-crosshair 2=laser
    float crosshair_shift_px{0.0f};
    float crosshair_region_radius{0.04f}; // fraction of eye width (mode 1)
    float crosshair_region_center_y{0.5f}; // output-UV vertical center of the region (mode 1)
    float crosshair_size_px{8.0f};        // laser dot radius-ish (mode 2)
    uint32_t crosshair_color_argb{0xFFFFFFFF};

    // HDR.
    int32_t colorspace{0};      // Flat3DColorSpace
    float paper_white_nits{200.0f};

    // Ghost reduction (1.0 == off). Every stereo display leaks some of each
    // eye's image into the other; the leak is visible in proportion to the
    // luminance difference between the eyes, so compressing the signal range
    // before it reaches the display reduces what you see. This is the standard
    // range-compression approach from the stereo-crosstalk literature.
    //
    // A squeeze toward mid-grey shrinks |L - R| directly, and additionally
    // leaves (1 - ghost_contrast)/2 of headroom at each end of the range. That
    // second effect matters on displays that perform their own crosstalk
    // cancellation: cancellation pre-subtracts a fraction of the opposite eye,
    // which drives values past the ends of the range where the render target
    // clamps them, and the clamped part is what survives as residual ghosting.
    //
    // Applied in LINEAR light with a 0.5 pivot via pow(2.2). Displays that
    // cancel generally do so in linear light, so matching that keeps the two
    // consistent; see ApplyGhostReduction.
    //
    // SDR only (the shader gates on colorspace), and deliberately not applied
    // to 3D screenshots - a capture should not bake in a fix for one display.
    float ghost_contrast{1.0f};

    // The other half of the same knob: raise the black floor instead of
    // squeezing the whole range. Cancellation clips at the BOTTOM, since
    // subtracting the opposite eye drives dark pixels below zero, so lifting
    // blacks targets that directly and trades black level rather than contrast.
    // The stereo literature calls the resulting margin "foot-room".
    //
    // Only meaningful on displays that actually cancel; where nothing subtracts
    // there is no clipping to relieve and only ghost_contrast helps.
    float ghost_lift{0.0f};

    // LeiaSR weaver anti-crosstalk (SR-lib SetCrosstalk). Unlike the two levers
    // above these are the PANEL's settings, not part of our shader pass: mode is
    // SimulatedReality::SRCrosstalkMode (-1 = the panel's own), strength and
    // contrast are multiples of the panel's measured defaults. (-1, 1, 1) is the
    // display as shipped. Ignored by every other output mode.
    int32_t leia_act_mode{-1};
    float leia_act_strength{1.0f};
    float leia_act_contrast{1.0f};

    // Symmetric-projection mode: per-eye matrices identical (no shear);
    // convergence applied as a compositor image shift instead.
    float scene_shift_px{0.0f}; // LEFT-eye value (right eye = -)
    float scene_scale{1.0f};

    // Extreme compatibility mode: the eye source is the REAL BACKBUFFER
    // (one full-width eye per frame, AFR forced; no double-wide exists).
    bool extreme_backbuffer_src{false};

    // Depth sampling wishes (drives the SceneDepthZ readback).
    bool want_depth{false};
};

// Snapshot of the stereo state a depth capture was taken UNDER, so the lateral
// eye-offset correction that reads it back uses the right numbers.
//
// The scene-depth buffer is a PER-EYE buffer: there is no centre view, and
// everything in it is displaced horizontally by the disparity for its own
// depth. A screen position expressed in undisplaced (fused) terms therefore
// reads a column of the scene offset to one side - worst at distance, and
// ASYMMETRIC, so an object is detected earlier when approached from one
// direction than from the other. Correcting it means sampling at
//     x + dir * separation * (conv/z - 1) * eye_w/2
// which is exactly the shift the compositor gives an overlay that should land
// at depth z, so it is expressed here in the same (k_px, inv_conv_uu) terms the
// HUD path already uses rather than as a second derivation of the same formula.
//
// It is a SNAPSHOT because the readback is a few frames behind the GPU: the
// live convergence is not the one the stripes were captured under.
struct Flat3DDepthAim {
    float k_px{0.0f};        // px per (1/z_uu - 1/conv_uu), in DEPTH-BUFFER texels
    // Whole-frame bias, same texels. Zero in the normal projection mode; under
    // the symmetric-projection compat path the shear is dropped but the eye
    // TRANSLATION remains, so the buffer keeps a per-eye offset that converges
    // at infinity instead of at the screen plane, and this term describes it.
    float bias_px{0.0f};
    float inv_conv_uu{0.0f};
    float eye_w{0.0f};       // per-eye width of the depth target, in texels
    // +1 = the captured buffer is the LEFT eye's, -1 = the RIGHT eye's, in the
    // COMPOSITOR's per-eye convention (eye 0 = +1), which is the one that
    // answers "which way is this eye's copy of the content displaced". Note it
    // is the opposite sign from the projection shear's convention - see the
    // dir used when recording overlays.
    float dir{1.0f};

    // Lateral offset, in depth-buffer texels, from an undisplaced screen
    // position to the column this eye's buffer actually holds depth-z content
    // at. Add it to the sample position. Zero when the snapshot is unset or the
    // depth estimate is invalid, which is the correct no-op.
    float offset_px(float z_uu) const {
        if (z_uu <= 0.0f || eye_w <= 0.0f) {
            return 0.0f;
        }

        // POSITIVE when the sample is NEARER than the screen plane.
        const float raw = 1.0f / z_uu - inv_conv_uu;

        // Asymmetric limits, matching the overlay clamp in the shaders: BEHIND
        // the screen plane the constraint is physical (uncrossed disparity past
        // IPD cannot be fused), but IN FRONT the eyes converge inward and there
        // is no divergence to protect against, so reusing the tight cap there
        // would just stop near content tracking depth. This is a backstop
        // against a bad depth sample flinging the sample column across the
        // frame, not a limit normal geometry runs into.
        //
        // Branch on raw, never on the sign of the result: dir is folded into
        // that, so its sign encodes WHICH EYE, not near-vs-far.
        const float lim = (raw > 0.0f ? 0.15f : 0.05f) * eye_w;
        return std::clamp(dir * (k_px * raw - bias_px), -lim, lim);
    }
};

// Whether a scene-depth buffer holds both views side by side (the left view in
// its left half): at least twice the eye width, or twice the eye aspect - a
// render-resolution depth (DLSS, TSR, FSR, a screen percentage) is narrower than
// two eyes but keeps the double-wide shape. Same rule as frame generation's.
inline bool depth_is_double_wide(uint64_t depth_w, uint64_t depth_h, uint64_t eye_w, uint64_t eye_h) {
    if (depth_w >= eye_w * 2) {
        return true;
    }
    if (eye_h == 0 || depth_h == 0 || eye_w == 0) {
        return false;
    }
    const double two_eye_aspect = 2.0 * (double)eye_w / (double)eye_h;
    const double diff = (double)depth_w / (double)depth_h - two_eye_aspect;
    return (diff < 0.0 ? -diff : diff) <= 0.03 * two_eye_aspect;
}

// Which eye a bound scene-depth buffer belongs to, in the COMPOSITOR's per-eye
// convention (+1 = left).
//
// params.eye_swap must NOT enter this - it is an output-LAYOUT swap applied in
// the repack shader and says nothing about which eye the engine drew.
inline float sampled_eye_dir(const Flat3DFrameParams& params, bool depth_is_double_wide) {
    if (params.depth_eye_override != 0) {
        return params.depth_eye_override > 0 ? 1.0f : -1.0f;
    }
    if (depth_is_double_wide) {
        return 1.0f; // we copy / sample the LEFT half
    }

    // Native Stereo Fix: the engine's own stereo pair, produced as TWO full
    // scene passes - the primary (left) view first, then the capture pass
    // re-enters BeginRenderingViewFamilies for the secondary (right) eye. The
    // colour output of that second pass is redirected to the capture target,
    // but nothing redirects its DEPTH: a second scene render in the same frame
    // takes the pooled SceneDepthZ the first one just released. So a
    // single-width depth under NSF holds whichever view rendered LAST - the
    // RIGHT eye. (Returnal: one 1920x1080 depth entry takes every draw while
    // the colour target is 3840 wide.) Reading it as the left eye put the aim
    // correction on the wrong side, which presented as the depth buffer being
    // "shifted left" - and the old +-6% window had been wide enough to hide it.
    //
    // Not covered: an NSF title whose capture pass owns a SEPARATE depth, where
    // GameDepthCapture's draw-count winner is a per-frame coin flip. The
    // depth-sample trace's uncorr/aim/mirror probe is what exposes that case.
    if (params.native_stereo_layout) {
        return -1.0f;
    }

    // AFR / AFW: the engine renders ONE view per frame and afr_left_eye names
    // it (AFW rides AFR, so it carries the fresh eye there too). Anything else
    // defaults to left.
    const bool one_view = params.afr_frame || params.warp_frame;
    return (!one_view || params.afr_left_eye) ? 1.0f : -1.0f;
}

// Matches the cbuffer in the repack shader below. 12 dwords (3x float4):
// nine meaningful values, then the tail padding an HLSL cbuffer rounds up to.
// The D3D11 path uses sizeof() directly as the buffer ByteWidth, which D3D11
// requires to be a 16-byte multiple, so the padding is load-bearing.
struct RepackConstants {
    int32_t out_size[2]{};
    int32_t mode{0};
    int32_t eye_swap{0};
    int32_t colorspace{0};   // Flat3DColorSpace of the OUTPUT (backbuffer)
    float paper_white{200.0f};
    int32_t src_srgb{0};     // eye textures are 8-bit sRGB while output is HDR
    // Symmetric-projection convergence (identity when the mode is off).
    float scene_shift_uv{0.0f};
    float scene_scale{1.0f};
    // Ghost reduction; the defaults are exact no-ops, so any pass that wants the
    // image untouched (3D screenshots) simply leaves them alone. ghost_lift takes
    // one of the old padding slots, so the struct stays 48 bytes / 12 dwords and
    // the D3D12 root-constant count is unchanged.
    float ghost_contrast{1.0f};
    float ghost_lift{0.0f};
    float pad[1]{};
};

// Matches the cbuffer in the overlay shader below (16-byte aligned).
// One draw per (eye, layer). uv_scale/uv_offset map output-pixel UV ->
// source-texture UV (precomputed CPU-side).
struct OverlayConstants {
    float uv_scale[2]{1.0f, 1.0f};
    float uv_offset[2]{0.0f, 0.0f};
    float color[4]{1.0f, 1.0f, 1.0f, 1.0f}; // laser tint (straight alpha)
    int32_t layer{0};        // 0 = UI, 1 = UI crosshair region, 2 = laser dot, 3 = UEVR menu, 4 = cursor
    int32_t colorspace{0};   // Flat3DColorSpace of the EYE texture (== swapchain family)
    float paper_white{200.0f};
    float region_radius_uv{0.0f}; // mode 0: cutout hole; mode 1: region bound (in eye-U units)
    float region_center[2]{0.5f, 0.5f}; // in output UV (post-shift center; cursor hotspot for layer 4)
    float dot_radius_px{4.0f};   // laser dot radius / cursor arrow height (layer 4)
    float eye_width_px{0.0f};
    float eye_height_px{0.0f};
    // HUD depth mode for THIS draw (layer 0 only; 0 for everything else).
    // Low 4 bits = mode (0/1/2, 3 = mode 1 + debug tint); high bits = the
    // dilation radius in TILES (packed — the constant block is full).
    // k/bias/flat_shift are per-eye SIGNED and pre-divided by scene_scale.
    int32_t hud_mode{0};
    float hud_k_px{0.0f};
    float hud_bias_px{0.0f};
    float hud_inv_conv_uu{0.0f};
    float hud_nearz_uu{0.0f};
    float hud_depth_uscale{1.0f}; // 0.5 when SceneDepthZ is double-wide
    float hud_flat_shift_uv{0.0f};
    int32_t cursor_depth{0};      // layer 4: 1 = sample geometry depth under the tip
    float ui_invert_alpha{0.0f};  // UI_InvertAlpha: 0 = off, 1 = full alpha invert (game UI layers only)
    int32_t hud_stem_reach{0};    // depth-adaptive: signed extra dilation tiles (>0 down, <0 up, 0 off)
    float ui_color_gate{0.0f};    // zero UI alpha where max rgb < gate (fixes invert-0.5 full-screen tint)
};

// Anchor constant buffer (b1) for the world-marker HUD mode. Bound only for
// the overlay pass; identity/empty when the mode is off.
struct HudAnchorConstants {
    int32_t count{0};
    float radius_uv{0.06f};
    float feather_uv{0.02f};
    float pad{0.0f};
    float anchors[Flat3DFrameParams::kMaxHudAnchors][4]{}; // xy = uv, z = 1/z_uu
};

// Constants for the HUD world/static classification pass (32 dwords; laid out
// on 16-byte cbuffer rows so the C++ struct matches HLSL packing exactly).
// Persistent per-tile state lives in the RGBA8 mask: r = world/static class,
// g = suppression-reason code (debug view only: 0 = none, ~0.35 = permanent
// panel, ~0.6 = large-fill reject, ~0.9 = exclusion zone), b = occupancy
// (long-term presence). Only r and b drive depth; g is purely for the Show
// Classification overlay and never read by the depth/shift passes.
struct HudClassifyConstants {
    // row 0
    float   flow_uv[2]{0.0f, 0.0f}; // predicted world-content flow (cur ~= prev shifted by this)
    float   blend_alpha{0.15f};     // temporal EMA rate when the signal is valid
    int32_t flow_valid{0};
    // row 1
    float   inv_mask_size[2]{1.0f / 64.0f, 1.0f / 36.0f}; // tile size in UV
    int32_t translating{0};         // lateral camera translation this frame (parallax)
    float   trans_d0_gate{0.06f};   // #3: zero-offset change needed for translation-world
    // row 2
    float   rot_move_gate{0.05f};   // #3: flow-tracking evidence needed for rotation-world
    float   occ_gate{0.85f};        // #2: occupancy above which a tile is a permanent HUD panel
    float   halo_tiles{0.0f};       // #2: dilation (tiles) of the permanent-panel halo (0 = off)
    int32_t excl_count{0};          // #4: number of active exclusion rects
    // row 3
    float   occ_safe_hw{0.0f};      // #2: central marker safe-zone half-width (occupancy OFF inside)
    float   occ_safe_hh{0.0f};      // #2: central marker safe-zone half-height
    float   fill_radius{6.0f};      // #5: areal-fill reject block half-extent (tiles); 0 = off
    float   fill_gate{2.0f};        // #5: coverage fraction above which a tile is a panel/backdrop (>1 = off)
    // rows 4-7: exclusion rects (cx, cy, half_w, half_h) in UV
    float   excl[4][4]{};
    // row 8
    float   ui_invert_alpha{0.0f}; // UI_InvertAlpha: undo the game's inverted UI
                                   // alpha (empty=1, drawn=0) before the silhouette
                                   // signal, else the whole screen reads as HUD.
    float   ui_color_gate{0.0f};   // zero UI alpha where max rgb < gate — restores a
                                   // real silhouette when a partial invert (0.5)
                                   // flattens the alpha channel. 0 = off.
    float   safe_center[2]{0.5f, 0.5f}; // #2: the SCREEN centre in UI uv (the safe
                                        // zone's origin; not 0.5 under a top-left crop)
};
static_assert(sizeof(HudClassifyConstants) == 36 * sizeof(uint32_t), "hud classify constant size");

// HUD classification mask resolution (small: one texel per UI tile).
// D3D11 depth stripe extraction (Flat3DCompositorD3D11::sample_depth).
// D3D11 refuses to copy a BOXED region out of a depth-stencil resource, and
// refuses any copy out of a multisampled one into a single-sample texture.
// Both return void and leave the staging texture untouched, which reads back
// as every texel exactly 0.0 - the first D3D11 title this ran on showed that
// signature on 105 consecutive readbacks. So the stripes are READ through a
// shader resource view and written to a small R32_FLOAT target, which is then
// copied whole. 12 dwords / 48 bytes (the D3D11 cbuffer ByteWidth rule).
struct DepthExtractConstants {
    uint32_t roi_x0{0};        // first depth texel column of the ROI
    uint32_t roi_y0{0};        // first ROI row
    uint32_t roi_y_span{0};    // roi_y1 - roi_y0 - stripe_rows: stripe centres spread over this
    uint32_t stripes{9};
    uint32_t stripe_rows{2};
    uint32_t msaa_samples{1};  // > 1: read the Texture2DMS at t1 and keep the NEAREST sample
    uint32_t pad_[6]{};
};

constexpr uint32_t kHudMaskW = 64;
constexpr uint32_t kHudMaskH = 36;

// Per-tile depth pre-pass (mode 1): resolve one nearest-surface depth per world
// tile, then min-z-flood it across CONTIGUOUS world tiles so a whole icon shifts
// at ONE depth (no per-tile shear). Runs at the mask resolution; output R32F
// stores inv-z (1/z_uu), 0 == no surface / non-world tile (safe "flat").
struct HudDepthConstants {
    // 0 = resolve (radial search), >=1 = diffuse, -1 = the first diffuse pass of
    // a CARRY present (see HudDepthEyeAnchor). 'pass' is an HLSL keyword.
    int32_t pass_idx{0};
    float mask_thr{0.2f};          // world-tile threshold on the classification mask
    float inv_mask_size[2]{1.0f / 64.0f, 1.0f / 36.0f};
    float hud_depth_uscale{1.0f};  // 0.5 when scene depth is double-wide
    float hud_nearz_uu{0.0f};      // reversed-Z: z_uu = nearz / device_depth
    float aspect_xy{0.5625f};      // eye_h/eye_w, for circular search rings
    // The overlay reads the game UI from a central CROP of its target (the game
    // constrains its HUD to a slice matching the eye aspect). The mask/tiledepth
    // live in the UI target's uv, so un-crop by these to reach scene/eye uv when
    // sampling scene depth — else a marker reads the depth of geometry offset to
    // the side. 1 = no crop (UI already at eye aspect).
    float ui_crop_x{1.0f};
    float ui_crop_y{1.0f};
    // Lateral eye-offset correction for the PER-EYE depth buffer (see
    // resolve_invz). hud_aim_k_uv is in eye-U units per (1/z_uu - 1/conv_uu),
    // with the SAMPLED eye's direction already folded into its sign. Both take
    // former padding slots, so the struct stays 12 dwords / 48 bytes.
    float hud_aim_k_uv{0.0f};
    float hud_aim_bias_uv{0.0f};
    float hud_inv_conv_uu{0.0f};
    // UI uv of the eye's top-left corner (ui_region_origin): the un-crop is
    // eye = (ui - org) / crop, which is the central inverse only when the crop
    // is central. Under the packed-native top-left crop org is 0.
    float ui_org_x{0.0f};
    float ui_org_y{0.0f};
    float _pad[2]{};               // 16 dwords / 64 bytes (D3D11 constant buffer)
};
static_assert(sizeof(HudDepthConstants) == 16 * sizeof(uint32_t), "hud depth constant size");

// Min-z diffusion iterations: floods the nearest depth across a contiguous
// marker up to ~this many tiles of radius (8-neighbourhood per pass).
constexpr uint32_t kHudDepthDiffusePasses = 6;

// Which presents the tile-depth pre-pass resolves on (mode 1).
//
// EYE. In the one-eye-per-present methods (Alternating/AFR, Synchronized
// Sequential) the scene-depth buffer belongs to the left eye on one present and
// the right eye on the next. The lateral eye correction in resolve_invz is
// exact on a flat surface, but a tile beside a depth EDGE resolves to the near
// surface in one eye's buffer and to the far one in the other's (the edge sits
// half the disparity difference to either side). Resolving every present
// therefore flips a marker near an edge between two depths at the present rate
// - seen as a doubled icon once frame generation re-draws the HUD on both eyes
// every present.
//
// PHASE. Synchronized Sequential with the Skip Draw method draws the pair's
// second eye at the start of the next engine tick and then lets the world tick:
// on that present the UI already shows the NEXT world state while the depth
// buffer still holds the pair's. A resolve there reads the depth one tick of
// camera motion beside the marker; a resolve on the pair's first present reads
// it exactly under it. The eye order swaps every pair in some titles (Hogwarts:
// L R, R L, L R ...), so "the anchor eye's presents" alternate between the two
// phases and a marker near an edge flips between two depths while the camera
// moves. `exact` = this present's UI and depth are the same world state.
//
// So the first eye seen is the ANCHOR: its exact presents resolve, every other
// present CARRIES the last resolved tile depth (the diffuse passes re-flood it
// under the current mask, so a moving marker keeps its depth; a tile nothing
// reaches is resolved fresh as a fallback). A buffer that is always the same
// eye and state (Native Stereo, Native Stereo Fix, double-wide depth) resolves
// every present exactly as before. D3D-free: tests/Flat3DDepthShapeTests.cpp.
struct HudDepthEyeAnchor {
    // Consecutive carries before a present resolves whatever it is (a cadence
    // that stopped alternating must not freeze the depth). Three covers the
    // longest regular wait: with eye order L R, R L and only the pair's first
    // present exact, the anchor eye's exact present is every fourth one.
    static constexpr uint32_t kMaxCarry = 3;

    // One call per pre-pass. sampled_dir: the eye of this present's depth
    // buffer (+1 left, -1 right). serial: advances by one on every present the
    // HUD is classified on, whether or not the pre-pass runs, so a gap is
    // visible. exact: the UI was drawn for the world state the depth buffer
    // holds. true = resolve from this buffer, false = carry.
    bool resolve_now(float sampled_dir, uint32_t serial, bool exact = true) {
        const bool continuous = m_valid && serial - m_serial == 1;
        m_serial = serial;

        // An anchor taken on an inexact present (the first one seen, or a forced
        // resolve) moves to the first exact present, whichever eye that is.
        const bool better_anchor = exact && !m_exact;

        m_stats.inexact += exact ? 0u : 1u;

        if (continuous && !better_anchor && (sampled_dir != m_dir || !exact) && m_carried < kMaxCarry) {
            ++m_carried;
            ++m_stats.carries;
            return false;
        }

        ++m_stats.resolves;
        m_stats.inexact_resolves += exact ? 0u : 1u;
        m_stats.eye_changes += (m_valid && sampled_dir != m_dir) ? 1u : 0u;

        m_valid = true;
        m_dir = sampled_dir;
        m_exact = exact;
        m_carried = 0;
        return true;
    }

    // What the pre-pass did since the last call (the paced [Flat3D][hud-depth]
    // log line). A steady marker depth needs inexact_resolves and eye_changes
    // at zero; either one counting up is a depth that can flip between two values.
    struct Stats {
        uint32_t resolves{0};
        uint32_t carries{0};
        uint32_t inexact{0};          // presents whose UI was ahead of the depth
        uint32_t inexact_resolves{0}; // of those, the ones that resolved anyway
        uint32_t eye_changes{0};      // resolves from the other eye than the resolve before
    };

    Stats take_stats() {
        const Stats s = m_stats;
        m_stats = {};
        return s;
    }

    bool anchor_is_left() const { return m_dir > 0.0f; }

    void reset() {
        m_valid = false;
        m_exact = true;
        m_carried = 0;
    }

private:
    bool m_valid{false};
    bool m_exact{true}; // the anchor was taken on an exact present
    float m_dir{1.0f};
    uint32_t m_serial{0};
    uint32_t m_carried{0};
    Stats m_stats{};
};

// What the depth-adaptive HUD pre-pass handed the overlay on each present,
// summarised per kind of present (resolve / carry) for the paced
// [Flat3D][hud-probe] log line. Fed with the final classification mask and the
// final tile depth of every present, in present order. D3D-free.
//
// Reading it: a marker that sits at ONE depth needs `toggled` and `jumps` near
// zero on both kinds of present. `ui_change` tells whether the game redrew the
// HUD somewhere else on that kind of present (about zero = the same HUD as the
// present before).
struct HudTileProbe {
    static constexpr uint32_t kTiles = kHudMaskW * kHudMaskH;

    struct Phase {
        uint32_t n{0};             // presents
        uint32_t world{0};         // tiles classified world (mask >= 0.2)
        uint32_t depth{0};         // of those, tiles that carry a depth
        uint32_t flat{0};          // committed world tiles (mask >= 0.45) with NO depth: drawn flat
        double ui_change{0.0};     // summed UI change of the world tiles (classify alpha)
        double z_sum{0.0};         // nearest tile depth, uu
        uint32_t z_n{0};
        uint32_t compared{0};      // presents with a present before them
        uint32_t mask_changed{0};  // tiles that crossed the world threshold since the present before
        uint32_t toggled{0};       // tiles world on both presents whose depth appeared / vanished
        uint32_t depth_changed{0}; // tiles world on both presents whose depth moved by more than 5%
        uint32_t jumps{0};         // presents whose nearest depth moved by more than 10%
    };

    // One present of the raw trace (the [Flat3D][hud-trace] line).
    struct Entry {
        uint8_t resolve{0};   // 1 = resolve present, 0 = carry present
        uint8_t jump{0};      // nearest depth moved by more than 10% against the present before
        uint16_t tiles{0};    // world tiles
        float cx{0.0f};       // mask-weighted centre of the world tiles, in tiles
        float cy{0.0f};
        float ui_change{0.0f};
        float invz{0.0f};     // nearest tile depth (0 = none)
        float shift_px{0.0f}; // the left eye's HUD shift that depth gives
    };
    static constexpr uint32_t kTrace = 64;
    static constexpr uint32_t kTraceAfter = 16; // presents recorded after the trigger

    // mask: RGBA8 rows, tile_depth: R32F rows (inv-z, 0 = none); pitches in bytes.
    // k_px / inv_conv: the present's HUD shift constants (left eye px per
    // (1/z - 1/conv), and 1/conv), so the trace can print the shift itself.
    void add(bool resolve, const uint8_t* mask, uint32_t mask_pitch, const uint8_t* tile_depth, uint32_t depth_pitch,
             float k_px = 0.0f, float inv_conv = 0.0f) {
        auto& ph = m_phase[resolve ? 0 : 1];
        ++ph.n;

        double wsum = 0.0, wx = 0.0, wy = 0.0, change = 0.0;
        uint32_t tiles = 0;
        bool jumped = false;
        float max_invz = 0.0f;
        for (uint32_t y = 0; y < kHudMaskH; ++y) {
            const uint8_t* mrow = mask + (size_t)y * mask_pitch;
            const float* drow = reinterpret_cast<const float*>(tile_depth + (size_t)y * depth_pitch);
            for (uint32_t x = 0; x < kHudMaskW; ++x) {
                const uint32_t i = y * kHudMaskW + x;
                const float m = mrow[x * 4 + 0] / 255.0f;
                const bool world = m >= 0.2f;
                const float invz = world ? drow[x] : 0.0f;

                if (world) {
                    ++ph.world;
                    ph.ui_change += mrow[x * 4 + 3] / 255.0;
                    ++tiles;
                    wsum += m;
                    wx += m * (x + 0.5);
                    wy += m * (y + 0.5);
                    change += mrow[x * 4 + 3] / 255.0;
                    if (invz > 0.0f) {
                        ++ph.depth;
                        max_invz = invz > max_invz ? invz : max_invz;
                    } else if (m >= 0.45f) {
                        ++ph.flat;
                    }
                }

                if (m_have_prev) {
                    const bool was_world = m_prev_world[i] != 0;
                    const float was = m_prev_invz[i];
                    if (world != was_world) {
                        ++ph.mask_changed;
                    } else if (world) {
                        if ((invz > 0.0f) != (was > 0.0f)) {
                            ++ph.toggled;
                        } else if (invz > 0.0f) {
                            const float hi = invz > was ? invz : was;
                            const float lo = invz > was ? was : invz;
                            if (hi - lo > 0.05f * hi) {
                                ++ph.depth_changed;
                            }
                        }
                    }
                }

                m_prev_world[i] = world ? (mrow[x * 4 + 0] != 0 ? mrow[x * 4 + 0] : (uint8_t)1) : (uint8_t)0;
                m_prev_invz[i] = invz;
            }
        }

        if (max_invz > 0.0f) {
            ph.z_sum += 1.0 / max_invz;
            ++ph.z_n;
        }
        if (m_have_prev) {
            ++ph.compared;
            const float hi = max_invz > m_prev_max ? max_invz : m_prev_max;
            const float lo = max_invz > m_prev_max ? m_prev_max : max_invz;
            if (hi > 0.0f && hi - lo > 0.1f * hi) {
                ++ph.jumps;
                jumped = true;
            }
        }
        m_prev_max = max_invz;
        m_have_prev = true;

        Entry e{};
        e.resolve = resolve ? 1 : 0;
        e.jump = jumped ? 1 : 0;
        e.tiles = (uint16_t)tiles;
        e.cx = wsum > 0.0 ? (float)(wx / wsum) : 0.0f;
        e.cy = wsum > 0.0 ? (float)(wy / wsum) : 0.0f;
        e.ui_change = (float)change;
        e.invz = max_invz;
        e.shift_px = max_invz > 0.0f ? k_px * (max_invz - inv_conv) : 0.0f;
        m_trace[m_trace_head % kTrace] = e;
        ++m_trace_head;

        // A depth change on a CARRY present is the one thing the other
        // one-eye-per-present method never shows: keep the presents around it.
        if (m_trace_countdown > 0) {
            if (--m_trace_countdown == 0) {
                m_trace_ready = true;
            }
        } else if (!m_trace_ready && jumped && !resolve) {
            m_trace_countdown = kTraceAfter;
            m_trace_why = 1;
        }
    }

    // The world tiles of the latest present: tile x / y, mask (0..1), inv-z.
    struct Tile {
        uint8_t x{0};
        uint8_t y{0};
        float mask{0.0f};
        float invz{0.0f};
    };
    uint32_t last_tiles(Tile* out, uint32_t max) const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kTiles && n < max; ++i) {
            if (m_prev_world[i] != 0) {
                out[n].x = (uint8_t)(i % kHudMaskW);
                out[n].y = (uint8_t)(i / kHudMaskW);
                out[n].mask = m_prev_world[i] / 255.0f;
                out[n].invz = m_prev_invz[i];
                ++n;
            }
        }
        return n;
    }

    // Ask for a trace of the next presents whatever happens in them (the
    // periodic baseline); ignored while one is pending.
    void request_trace() {
        if (m_trace_countdown == 0 && !m_trace_ready) {
            m_trace_countdown = kTrace;
            m_trace_why = 0;
        }
    }

    // A finished trace, oldest present first: fills out[0..count) and says
    // why it was taken (1 = a depth change on a carry present, 0 = periodic).
    bool take_trace(Entry (&out)[kTrace], uint32_t& count, int& why) {
        if (!m_trace_ready) {
            return false;
        }
        m_trace_ready = false;
        count = m_trace_head < kTrace ? m_trace_head : kTrace;
        for (uint32_t i = 0; i < count; ++i) {
            out[i] = m_trace[(m_trace_head - count + i) % kTrace];
        }
        why = m_trace_why;
        return true;
    }

    // A present the pre-pass did not run on: the next one has nothing to compare with.
    void gap() { m_have_prev = false; }

    // which: 0 = resolve presents, 1 = carry presents. Clears that phase.
    Phase take(int which) {
        const Phase p = m_phase[which & 1];
        m_phase[which & 1] = {};
        return p;
    }

    bool any() const { return m_phase[0].n != 0 || m_phase[1].n != 0; }

private:
    Phase m_phase[2]{};
    bool m_have_prev{false};
    float m_prev_max{0.0f};
    uint8_t m_prev_world[kTiles]{};
    float m_prev_invz[kTiles]{};
    Entry m_trace[kTrace]{};
    uint32_t m_trace_head{0};
    uint32_t m_trace_countdown{0};
    bool m_trace_ready{false};
    int m_trace_why{0};
};

// Fullscreen-triangle VS + repack PS. Compiled at runtime with D3DCompile
// (vs_5_0 / ps_5_0) — same approach as VRto3D's DX11 presenter.
static const char* const g_flat3d_repack_hlsl = R"(
cbuffer RepackParams : register(b0) {
    int2  out_size;
    int   mode;
    int   eye_swap;
    int   colorspace;   // OUTPUT space: 0 = SDR, 1 = HDR10/PQ, 2 = scRGB
    float paper_white;  // nits
    int   src_srgb;     // eye textures are 8-bit sRGB while output is HDR
    // Symmetric-projection mode: convergence applied here instead of the
    // projection shear (identical per-eye matrices fix one-eye effects).
    float  scene_shift_uv; // LEFT-eye image shift in eye-UV units (right = -)
    float  scene_scale;    // mild zoom so the shifted image still fills the eye
    float  ghost_contrast;   // ghost reduction, contrast squeeze (1.0 = no-op)
    float  ghost_lift;       // ghost reduction, black lift    (0.0 = no-op)
};

// Ghost reduction: standard range compression for stereo crosstalk. Linear
// light, 0.5 pivot, pow(2.2) rather than the piecewise sRGB curve. Full
// rationale is on Flat3DFrameParams::ghost_contrast (kept out of this string:
// MSVC caps a literal at 16 KB and this one is already split).
//
// Two levers, both no-ops at their defaults, applied in that order:
//
//   ghost_contrast - squeeze toward mid-grey. Shrinks |L - R| AND opens headroom
//                  at both ends of the range. Costs contrast across the image.
//   ghost_lift     - raise the black floor, leaving white alone. Crosstalk
//                  cancellation clips at the BOTTOM (it subtracts the opposite
//                  eye and drives values below 0), so lift is the targeted fix
//                  for that; the stereo literature calls the margin "foot-room".
//                  Squeezing the highlights, as contrast does, is mostly wasted
//                  on it. Costs black level rather than contrast.
//
// Lift only helps on displays that actually cancel. Where nothing subtracts
// there is no clipping to give foot-room to, and only ghost_contrast (shrinking
// |L - R|) reduces visible ghosting.
float3 ApplyGhostReduction(float3 c) {
    float3 lin = pow(saturate(c), 2.2);
    lin = (lin - 0.5) * ghost_contrast + 0.5;
    lin = lin * (1.0 - ghost_lift) + ghost_lift;
    return pow(saturate(lin), 1.0 / 2.2);
}

float3 srgb_to_linear(float3 c) {
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(hi, lo, step(c, 0.04045));
}

float3 linear_to_srgb(float3 c) {
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(hi, lo, step(c, 0.0031308));
}

// ---- color-space helpers (HDR anaglyph support) ---------------------------
// Resampling modes never touch pixel values; only the anaglyph matrix modes
// convert to a normalized display-referred space first, apply the matrix,
// and convert back. SDR path is byte-exact pass-through.
static const float PQ_M1 = 0.1593017578125;
static const float PQ_M2 = 78.84375;
static const float PQ_C1 = 0.8359375;
static const float PQ_C2 = 18.8515625;
static const float PQ_C3 = 18.6875;

float3 pq_to_nits(float3 e) {
    float3 ep = pow(max(e, 0.0), 1.0 / PQ_M2);
    float3 num = max(ep - PQ_C1, 0.0);
    float3 den = PQ_C2 - PQ_C3 * ep;
    return 10000.0 * pow(num / max(den, 1e-6), 1.0 / PQ_M1);
}

float3 nits_to_pq(float3 n) {
    float3 y = pow(max(n, 0.0) / 10000.0, PQ_M1);
    return pow((PQ_C1 + PQ_C2 * y) / (1.0 + PQ_C3 * y), PQ_M2);
}

// Normalize a SOURCE (eye-texture) color to ~[0,1] display-referred range
// for the anaglyph matrices (paper-white maps to 1.0). The source is either
// in the output's space, or 8-bit sRGB when src_srgb is set (SDR engine
// target under an HDR swapchain).
float3 to_normalized(float3 c) {
    if (src_srgb != 0 || colorspace == 0) {
        return c; // sRGB-encoded [0,1]: anaglyph matrices are defined for this
    }
    if (colorspace == 1) { // PQ
        return saturate(linear_to_srgb(pq_to_nits(c) / paper_white));
    }
    // scRGB: 1.0 == 80 nits, linear
    return saturate(linear_to_srgb(c * (80.0 / paper_white)));
}

// Encode a normalized (sRGB-encoded display-referred) color to the OUTPUT
// swapchain space.
float3 from_normalized(float3 c) {
    if (colorspace == 1) {
        return nits_to_pq(srgb_to_linear(c) * paper_white);
    }
    if (colorspace == 2) {
        return srgb_to_linear(c) * (paper_white / 80.0);
    }
    return c;
}

Texture2D eye_left  : register(t0);
Texture2D eye_right : register(t1);
SamplerState samp   : register(s0);

// Keep in sync with Flat3DOutputMode.
static const int kSbS                = 0;
static const int kTaB                = 1;
static const int kRowInterlaced      = 2;
static const int kColInterlaced      = 3;
static const int kCheckerboard       = 4;
static const int kLeiaSR             = 5;
static const int kFramePacked720p60  = 6;
static const int kFramePacked1080p24 = 7;
static const int kFramePacked1080p60 = 8;
static const int kDualDisplay        = 9;
static const int kDualDisplayFlip    = 10;
static const int kKatanga            = 11;
static const int kAnaRC              = 12;
static const int kAnaRCDubois        = 13;
static const int kAnaRCDeghosted     = 14;
static const int kAnaRCCompromise    = 15;
static const int kAnaGM              = 16;
static const int kAnaGMDubois        = 17;
static const int kAnaGMDeghosted     = 18;
static const int kAnaBlueAmber       = 19;

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

// half_idx: 0 = left half of the OUTPUT layout, 1 = right/bottom half.
// Samples the corresponding per-eye texture at (u, v) within the eye image.
float4 SampleEye(int half_idx, float u, float v) {
    int eye = (eye_swap != 0) ? (1 - half_idx) : half_idx;

    // Symmetric-projection convergence: shift each eye's image horizontally
    // (equivalent to the [2][0] shear, which adds a constant NDC offset) and
    // zoom slightly so the shifted image still covers the eye.
    float dir = (eye == 0) ? 1.0 : -1.0;
    float2 uv = float2((u - 0.5 - dir * scene_shift_uv) / scene_scale + 0.5,
                       (v - 0.5) / scene_scale + 0.5);

    return (eye == 0) ? eye_left.Sample(samp, uv) : eye_right.Sample(samp, uv);
}
)" /* split: MSVC caps a single string literal at 16 KB; adjacent literals concatenate */ R"(
float4 Repack(float2 uv, float2 pixel) {
    int m = mode;

    // SbS (+ LeiaSR fallback until the weaver takes over, + DualDisplay:
    // output window spans two monitors, left half = left eye).
    if (m == kSbS || m == kLeiaSR || m == kDualDisplay) {
        int   half_idx = (uv.x < 0.5) ? 0 : 1;
        float u_half   = (uv.x < 0.5) ? (uv.x * 2.0) : ((uv.x - 0.5) * 2.0);
        return SampleEye(half_idx, u_half, uv.y);
    }

    // Katanga: the stereo pair goes out via the shared texture; the local
    // window is a normal desktop preview showing the LEFT eye only (mono,
    // eye_swap-aware).
    if (m == kKatanga) {
        return SampleEye(0, uv.x, uv.y);
    }

    // DualDisplayFlip: SbS split, left half vertically flipped.
    if (m == kDualDisplayFlip) {
        int   half_idx = (uv.x < 0.5) ? 0 : 1;
        float u_half   = (uv.x < 0.5) ? (uv.x * 2.0) : ((uv.x - 0.5) * 2.0);
        float v_src    = (half_idx == 0) ? (1.0 - uv.y) : uv.y;
        return SampleEye(half_idx, u_half, v_src);
    }

    // TaB: top rows = left eye, bottom rows = right eye, no gap.
    // Frame-packed: HDMI 1.4 TaB with a blank active-space gap between the two
    // half-frames (30 rows @720p, 45 rows @1080p). Gap fraction derives from
    // the output height so the eye halves line up with the display's stereo
    // frame structure.
    if (m == kTaB || m == kFramePacked720p60 || m == kFramePacked1080p24 || m == kFramePacked1080p60) {
        float gap_px = 0.0;
        if (m == kFramePacked720p60)  gap_px = 30.0;
        else if (m != kTaB)           gap_px = 45.0; // 1080p24 / 1080p60
        float gap = (gap_px > 0.0) ? (gap_px / (float)out_size.y) : 0.0;
        float half_h = (1.0 - gap) * 0.5;
        if (uv.y < half_h) {
            return SampleEye(0, uv.x, uv.y / half_h);
        } else if (uv.y >= half_h + gap) {
            return SampleEye(1, uv.x, (uv.y - half_h - gap) / half_h);
        }
        return float4(0.0, 0.0, 0.0, 1.0); // frame-pack blanking gap
    }

    // Interlaced/checkerboard: pattern in OUTPUT pixel space (after the
    // full-res sample) so lines are display-pixel-exact at any render res.
    if (m == kRowInterlaced) {
        int row = (int)pixel.y;
        return SampleEye(row & 1, uv.x, uv.y);
    }

    if (m == kColInterlaced) {
        int col = (int)pixel.x;
        return SampleEye(col & 1, uv.x, uv.y);
    }

    if (m == kCheckerboard) {
        int row = (int)pixel.y;
        int col = (int)pixel.x;
        return SampleEye((row + col) & 1, uv.x, uv.y);
    }

    // ----- Anaglyph variants: full-frame sample of each eye ---------------
    // Work in normalized display-referred space (HDR-aware); re-encode at
    // the end. In SDR both conversions are identity.
    float4 cA = SampleEye(0, uv.x, uv.y); // left
    float4 cB = SampleEye(1, uv.x, uv.y); // right
    cA.rgb = to_normalized(cA.rgb);
    cB.rgb = to_normalized(cB.rgb);

    if (m == kAnaRC) {
        return float4(from_normalized(float3(cA.r, cB.g, cB.b)), 1.0);
    }

    if (m == kAnaRCDubois) {
        float r = saturate( 0.437 * cA.r + 0.449 * cA.g + 0.164 * cA.b
                           - 0.011 * cB.r - 0.032 * cB.g - 0.007 * cB.b);
        float g = saturate(-0.062 * cA.r - 0.062 * cA.g - 0.024 * cA.b
                           + 0.377 * cB.r + 0.761 * cB.g + 0.009 * cB.b);
        float b = saturate(-0.048 * cA.r - 0.050 * cA.g - 0.017 * cA.b
                           - 0.026 * cB.r - 0.093 * cB.g + 1.234 * cB.b);
        return float4(from_normalized(float3(r, g, b)), 1.0);
    }

    if (m == kAnaRCDeghosted) {
        float Contrast = 1.0;
        float DeGhost  = 0.06 * 0.1;
        float contrast = (Contrast * 0.5) + 0.5;
        float LOne = contrast * 0.45;
        float ROne = contrast;

        float4 image = float4(0.0, 0.0, 0.0, 1.0);
        float4 accum;
        accum = saturate(cA * float4(LOne, (1.0 - LOne) * 0.5, (1.0 - LOne) * 0.5, 1.0));
        image.r = pow(accum.r + accum.g + accum.b, 1.00);
        accum = saturate(cB * float4(1.0 - ROne, ROne, 0.0, 1.0));
        image.g = pow(accum.r + accum.g + accum.b, 1.15);
        accum = saturate(cB * float4(1.0 - ROne, 0.0, ROne, 1.0));
        image.b = pow(accum.r + accum.g + accum.b, 1.15);

        accum = image;
        image.r = accum.r + (accum.r * DeGhost)           + (accum.g * (DeGhost * -0.5))  + (accum.b * (DeGhost * -0.5));
        image.g = accum.g + (accum.r * (DeGhost * -0.25)) + (accum.g * (DeGhost * 0.5))   + (accum.b * (DeGhost * -0.25));
        image.b = accum.b + (accum.r * (DeGhost * -0.25)) + (accum.g * (DeGhost * -0.25)) + (accum.b * (DeGhost * 0.5));
        image.a = 1.0;
        return float4(from_normalized(image.rgb), 1.0);
    }

    if (m == kAnaRCCompromise) {
        float r = dot(float3( 0.439,  0.447,  0.148), cA.rgb);
        float g = dot(float3( 0.095,  0.934, -0.005), cB.rgb);
        float b = dot(float3(-0.018, -0.028,  1.057), cB.rgb);
        return float4(from_normalized(saturate(float3(r, g, b))), 1.0);
    }

    if (m == kAnaGM) {
        return float4(from_normalized(float3(cB.r, cA.g, cB.b)), 1.0);
    }

    if (m == kAnaGMDubois) {
        float r = saturate(-0.062 * cA.r - 0.158 * cA.g - 0.039 * cA.b
                           + 0.529 * cB.r + 0.705 * cB.g + 0.024 * cB.b);
        float g = saturate( 0.284 * cA.r + 0.668 * cA.g + 0.143 * cA.b
                           - 0.016 * cB.r - 0.015 * cB.g + 0.065 * cB.b);
        float b = saturate(-0.015 * cA.r - 0.027 * cA.g + 0.021 * cA.b
                           + 0.009 * cB.r + 0.075 * cB.g + 0.937 * cB.b);
        return float4(from_normalized(float3(r, g, b)), 1.0);
    }

    if (m == kAnaGMDeghosted) {
        float Contrast = 1.0;
        float DeGhost  = 0.06 * 0.275;
        float contrast = (Contrast * 0.5) + 0.5;
        float LOne = contrast * 0.45;
        float ROne = contrast * 0.8;

        float4 image = float4(0.0, 0.0, 0.0, 1.0);
        float4 accum;
        accum = saturate(cB * float4(ROne, 1.0 - ROne, 0.0, 1.0));
        image.r = pow(accum.r + accum.g + accum.b, 1.15);
        accum = saturate(cA * float4((1.0 - LOne) * 0.5, LOne, (1.0 - LOne) * 0.5, 1.0));
        image.g = pow(accum.r + accum.g + accum.b, 1.05);
        accum = saturate(cB * float4(0.0, 1.0 - ROne, ROne, 1.0));
        image.b = pow(accum.r + accum.g + accum.b, 1.15);

        accum = image;
        image.r = accum.r + (accum.r * (DeGhost * 0.5))   + (accum.g * (DeGhost * -0.25)) + (accum.b * (DeGhost * -0.25));
        image.g = accum.g + (accum.r * (DeGhost * -0.5))  + (accum.g * (DeGhost * 0.25))  + (accum.b * (DeGhost * -0.5));
        image.b = accum.b + (accum.r * (DeGhost * -0.25)) + (accum.g * (DeGhost * -0.25)) + (accum.b * (DeGhost * 0.5));
        image.a = 1.0;
        return float4(from_normalized(image.rgb), 1.0);
    }

    if (m == kAnaBlueAmber) {
        float Contrast = 1.0;
        float DeGhost  = 0.06 * 0.275;
        float contrast = (Contrast * 0.5) + 0.5;
        float LOne = contrast * 0.45;
        float ROne = contrast;

        float4 image = float4(0.0, 0.0, 0.0, 1.0);
        float4 accum;
        accum = saturate(cA * float4(ROne, 0.0, 1.0 - ROne, 1.0));
        image.r = pow(accum.r + accum.g + accum.b, 1.05);
        accum = saturate(cA * float4(0.0, ROne, 1.0 - ROne, 1.0));
        image.g = pow(accum.r + accum.g + accum.b, 1.10);
        accum = saturate(cB * float4((1.0 - LOne) * 0.5, (1.0 - LOne) * 0.5, LOne, 1.0));
        image.b = pow(accum.r + accum.g + accum.b, 1.0);
        image.b = lerp(pow(image.b, (DeGhost * 0.15) + 1.0),
                       1.0 - pow(abs(1.0 - image.b), (DeGhost * 0.15) + 1.0),
                       image.b);

        accum = image;
        image.r = accum.r + (accum.r * (DeGhost * 1.5))   + (accum.g * (DeGhost * -0.75)) + (accum.b * (DeGhost * -0.75));
        image.g = accum.g + (accum.r * (DeGhost * -0.75)) + (accum.g * (DeGhost * 1.5))   + (accum.b * (DeGhost * -0.75));
        image.b = accum.b + (accum.r * (DeGhost * -1.5))  + (accum.g * (DeGhost * -1.5))  + (accum.b * (DeGhost * 3.0));
        image = saturate(image);
        return float4(from_normalized(image.rgb), 1.0);
    }

    // Fallback (debug)
    return float4(uv, 0.0, 1.0);
}

float4 ps_main(VSOut input) : SV_Target {
    float4 c = Repack(input.uv, input.pos.xy);

    // Ghost reduction. SDR only: the remap is defined on sRGB-encoded [0,1],
    // which is what every mode returns here when colorspace == 0. 1.0 is the
    // default everywhere, which makes the branch free.
    if ((ghost_contrast != 1.0 || ghost_lift != 0.0) && colorspace == 0) {
        c.rgb = ApplyGhostReduction(c.rgb);
    }

    // Pass-through / resampling modes with an sRGB source and an HDR output
    // still need the space conversion (anaglyph modes already returned
    // output-space; the frame-pack gap returns black which encodes to black).
    bool passthrough = (mode < kAnaRC); // every non-anaglyph mode (anaglyphs are grouped at the end)
    if (passthrough && src_srgb != 0 && colorspace != 0) {
        c.rgb = from_normalized(c.rgb);
    }

    return c;
}
)";

// Overlay pass: composites the game UI layer (at GUI depth), the extracted
// game-crosshair region (at aim depth), or a procedural laser dot into ONE
// eye texture. Drawn with premultiplied-alpha blending, once per (eye,
// layer). uv_scale/uv_offset map the eye's output UV to the source UV
// (shift + auto-scale precomputed CPU-side).
static const char* const g_flat3d_overlay_hlsl = R"(
cbuffer OverlayParams : register(b0) {
    float2 uv_scale;
    float2 uv_offset;
    float4 tint;             // laser color, straight alpha
    int    layer;            // 0 = UI, 1 = UI crosshair region, 2 = laser dot, 3 = UEVR menu, 4 = cursor
    int    colorspace;       // EYE texture space: 0 = sRGB bytes, 1 = PQ, 2 = scRGB
    float  paper_white;
    float  region_radius_uv; // layer 0: cutout hole; layer 1: region bound (eye-U units)
    float2 region_center;    // output UV of the (shifted) crosshair center / cursor hotspot
    float  dot_radius_px;    // laser dot radius / cursor arrow height (layer 4)
    float  eye_width_px;
    float  eye_height_px;
    // HUD depth mode (layer 0): low 4 bits = mode (0 flat, 1 depth-adaptive,
    // 2 anchors, 3 = mode 1 + debug tint); high bits = dilation radius in
    // tiles. k/bias/flat_shift are per-eye SIGNED, pre-divided by scene_scale.
    int    hud_mode;
    float  hud_k_px;          // pixel shift per (1/z_uu - 1/conv_uu)
    float  hud_bias_px;       // symmetric-mode scene shift bias
    float  hud_inv_conv_uu;
    float  hud_nearz_uu;      // reversed-Z: z_uu = nearz / device_depth
    float  hud_depth_uscale;  // 0.5 when SceneDepthZ is double-wide
    float  hud_flat_shift_uv; // fallback drawn shift (non-anchor pixels)
    int    cursor_depth;      // layer 4: 1 = geometry depth under the tip
    float  ui_invert_alpha;   // UI_InvertAlpha: 0 = off .. 1 = full alpha invert
    int    hud_stem_reach;    // mode 1: signed extra dilation tiles (>0 down, <0 up, 0 off)
    float  ui_color_gate;     // zero UI alpha where max rgb < gate (0 = off)
};

cbuffer HudAnchors : register(b1) {
    int    anchor_count;
    float  anchor_radius_uv;
    float  anchor_feather_uv;
    float  anchor_pad;
    float4 anchors[32]; // xy = eye UV, z = 1/z_uu
};

Texture2D ui_tex       : register(t0);
Texture2D menu_tex     : register(t1); // UEVR's own ImGui render target
Texture2D scene_depth  : register(t2); // depth-adaptive HUD (mode 1) - now unused here; resolved in the pre-pass
Texture2D hud_tiledepth : register(t4); // mode 1: per-tile unified inv-z (0 = flat)
Texture2D hud_mask    : register(t3); // world/static classification (mode 1)
SamplerState samp     : register(s0);

int HudMode() { return hud_mode & 15; }
// Dilation half-extents in MASK TILES, packed x=[bits 4..7], y=[bits 8..11].
// They already carry the UI-crop factor (baked CPU-side) so the neighbourhood
// stays a fixed SHAPE on screen regardless of the central UI crop.
int HudTiles()  { return max((hud_mode >> 4) & 15, 1); }
int HudTilesY() { return max((hud_mode >> 8) & 15, 1); }

// Bit 12: which eye the bound scene_depth belongs to (set = RIGHT). This is NOT
// the eye being drawn. The overlay pass runs once per eye, and hud_k_px already
// carries the DRAWING eye's direction - but the depth buffer is a single eye's
// buffer whichever eye we are drawing, so using hud_k_px's sign to correct a
// depth SAMPLE POSITION would push the right-eye draw the wrong way. Take the
// magnitude from abs(hud_k_px) and the direction from here.
float AimDir() { return ((hud_mode >> 12) & 1) != 0 ? -1.0 : 1.0; }
// Bit 13: which eye is being DRAWN (set = right) - the one hud_k_px/hud_bias_px
// are signed for. Carried separately so AimShiftUV can re-sign them from the
// drawing eye to the sampled one; the two agree on half the frames under AFR
// and disagree on the other half, which is exactly the bug this avoids.
float DrawDir() { return ((hud_mode >> 13) & 1) != 0 ? -1.0 : 1.0; }

// Safety limits on the HUD depth shift, in eye-U units (per eye, so the
// on-screen disparity is twice these).
//
// BEHIND the screen plane the constraint is physical: uncrossed disparity
// larger than the viewer's IPD forces the eyes to diverge, which cannot be
// fused at all. 0.05 per eye = 0.10 screen widths, which is about
// IPD / screen_width on a 27in 16:9 panel - the right place to stop.
//
// IN FRONT the eyes converge inward, which is never divergence, so that hard
// limit does not apply and reusing it just clips valid pop-out. Both sides
// used to share the 0.05 cap, which made near HUD content saturate and stop
// tracking depth entirely once convergence got large (anything nearer than
// conv/(1 + 0.1/separation) - at separation 0.05 that is conv/3, so a 5m
// convergence broke everything closer than about 1.7m). The near side gets
// 3x the room; it stays a backstop against a bad depth sample flinging an
// icon off, rather than a limit normal geometry runs into.
static const float kHudShiftLimitBehind = 0.05;
static const float kHudShiftLimitNear   = 0.15;

// raw = invz - hud_inv_conv_uu, POSITIVE when the sample is nearer than the
// screen plane. Note the sign of s_px cannot be used for this test: hud_k_px
// carries the per-eye direction, so s_px flips sign between eyes while the
// near/far sense does not.
float ClampHudShiftUV(float s_px, float raw, float extra) {
    float lim = ((raw > 0.0) ? kHudShiftLimitNear : kHudShiftLimitBehind) + extra;
    return clamp(s_px / max(eye_width_px, 1.0), -lim, lim);
}

// Lateral correction (eye-U units) from an undisplaced screen position to the
// column THIS EYE's depth buffer actually holds depth-z content at. The scene
// depth we sample is a PER-EYE buffer: only content at the convergence depth
// sits where the fused image puts it, everything else is displaced by its own
// disparity, so an uncorrected sample reads past the target - worst at
// distance, and asymmetrically.
//
// invz is an ESTIMATE of the depth being measured (the shift depends on it), so
// callers take one uncorrected tap first and correct with that. Same asymmetric
// limits as ClampHudShiftUV, branched on raw for the same reason: AimDir() is
// folded into the result, so its sign encodes which eye, not near-vs-far.
float AimShiftUV(float invz) {
    float raw = invz - hud_inv_conv_uu;
    // (hud_k_px * raw - hud_bias_px) is EXACTLY the depth buffer's lateral
    // displacement in BOTH projection modes, and the bias term is not optional.
    // Normally scene_shift_px is 0 and it reduces to k*raw. Under the
    // symmetric-projection compat path the shear is dropped but the eye
    // TRANSLATION remains, so the buffer still has a per-eye offset - a
    // different one, converging at infinity instead of at the screen plane.
    // Both terms are pre-divided by scene_scale and the frustum is widened by
    // exactly that same (1 + separation), so the factor cancels and this stays
    // exact rather than approximate.
    //
    // Re-signed from the DRAWING eye (which both constants carry) to the
    // SAMPLED eye: the overlay pass runs once per eye against one buffer.
    float s_uv = AimDir() * DrawDir() * (hud_k_px * raw - hud_bias_px) / max(eye_width_px, 1.0);
    float lim = (raw > 0.0) ? kHudShiftLimitNear : kHudShiftLimitBehind;
    return clamp(s_uv, -lim, lim);
}

// Per-pixel HUD shift (eye-U units) for the depth modes. For depth-adaptive
// the depth is sampled in a short strip BELOW the pixel — world markers
// float above the thing they track, so the object is usually underneath.
float ComputeHudShiftUV(float2 uv) {
    if (HudMode() == 1 || HudMode() == 3) {
        // Everything is quantized PER MASK TILE so a classified element
        // shifts rigidly — per-pixel mask gradients / depth variation shear
        // and squish the glyph. UI-TEXTURE space (not screen space) so both
        // eyes read the same classification for the same UI content. Keep
        // the tile grid in sync with kHudMaskW/H.
        float2 ui_uv = uv * uv_scale + uv_offset;
        float2 tile_uv = (floor(ui_uv * float2(64.0, 36.0)) + 0.5) / float2(64.0, 36.0);

        // Dilate by the icon-region radius: the whole glyph (+ its text)
        // must move as ONE piece, and the halo also bridges the brief gaps
        // while a moving marker's new tiles accumulate evidence — without
        // it the icon tears/flickers at tile boundaries.
        int tiles_x = HudTiles();
        int tiles_y = HudTilesY(); // packed with the 36/64 grid + UI-crop baked in

        // Vertical stem reach. A marker's leader line is a thin stem hanging off
        // the icon (usually straight down); thin lines are the least stable case
        // for the flow classifier. Rather than grow the symmetric radius (which
        // bleeds sideways into unrelated HUD), extend the dilation window only
        // OPPOSITE the hang direction: a pixel on the stem then reaches back to
        // the stable icon and inherits its class + depth. hud_stem_reach is
        // signed: >0 the stem hangs down (search up), <0 hangs up (search down).
        int tx_min = -tiles_x, tx_max = tiles_x;
        int ty_min = -tiles_y, ty_max = tiles_y;
        if (hud_stem_reach > 0)      ty_min -= hud_stem_reach;  // hangs down -> search up
        else if (hud_stem_reach < 0) ty_max += -hud_stem_reach; // hangs up   -> search down

        float m = 0.0;
        float invz = 0.0; // unified nearest inv-z across the dilated marker

        [loop]
        for (int ty = ty_min; ty <= ty_max; ++ty) {
            [loop]
            for (int tx = tx_min; tx <= tx_max; ++tx) {
                float2 nuv = saturate(tile_uv + float2((float)tx / 64.0, (float)ty / 36.0));
                m = max(m, hud_mask.SampleLevel(samp, nuv, 0).r);
                // Tile-depth is already min-z-flooded across each contiguous
                // marker, so the dilation max just picks up the marker's one
                // shared depth and carries it out to the fringe tiles.
                invz = max(invz, hud_tiledepth.SampleLevel(samp, nuv, 0).r);
            }
        }

        // Full commitment on the first latch hit (the latch writes ~0.45):
        // partial ramp values half-shift the icon, which reads as flicker.
        float world_ness = smoothstep(0.2, 0.45, m);

        if (world_ness < 0.02) {
            return hud_flat_shift_uv;
        }

        // ONE depth for the whole contiguous icon (resolved + min-z-flooded in
        // the tile-depth pre-pass) so it shifts rigidly instead of shearing
        // tile-by-tile. invz ~0 => no non-sky surface under the marker => flat.
        if (invz <= 1e-7) {
            return hud_flat_shift_uv;
        }

        float raw = invz - hud_inv_conv_uu;
        float s_px = hud_k_px * raw - hud_bias_px;
        float depth_shift = ClampHudShiftUV(s_px, raw, 0.0);
        return lerp(hud_flat_shift_uv, depth_shift, world_ness);
    }

    // Mode 2: nearest world-marker anchor, blended toward the flat shift at
    // the influence radius edge (soft island around each marker).
    float aspect = eye_height_px / max(eye_width_px, 1.0);
    float best_d = 1e9;
    float best_inv_z = 0.0;

    for (int i = 0; i < anchor_count; ++i) {
        float d = length((uv - anchors[i].xy) * float2(1.0, aspect));
        if (d < best_d) {
            best_d = d;
            best_inv_z = anchors[i].z;
        }
    }

    if (best_inv_z > 0.0 && best_d < anchor_radius_uv + anchor_feather_uv) {
        float raw = best_inv_z - hud_inv_conv_uu;
        float s_px = hud_k_px * raw - hud_bias_px;
        float a_shift = ClampHudShiftUV(s_px, raw, 0.0);
        float t = saturate((anchor_radius_uv + anchor_feather_uv - best_d) / max(anchor_feather_uv, 1e-4));
        return lerp(hud_flat_shift_uv, a_shift, t);
    }

    return hud_flat_shift_uv;
}

static const float PQ_M1 = 0.1593017578125;
static const float PQ_M2 = 78.84375;
static const float PQ_C1 = 0.8359375;
static const float PQ_C2 = 18.8515625;
static const float PQ_C3 = 18.6875;

float3 nits_to_pq(float3 n) {
    float3 y = pow(max(n, 0.0) / 10000.0, PQ_M1);
    return pow((PQ_C1 + PQ_C2 * y) / (1.0 + PQ_C3 * y), PQ_M2);
}

float3 srgb_to_linear(float3 c) {
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(hi, lo, step(c, 0.04045));
}

// Convert an sRGB-encoded (UI) color to the eye texture's space.
float3 ui_to_eye_space(float3 c) {
    if (colorspace == 1) {
        return nits_to_pq(srgb_to_linear(c) * paper_white);
    }
    if (colorspace == 2) {
        return srgb_to_linear(c) * (paper_white / 80.0);
    }
    return c;
}

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

// Point-in-triangle via edge cross products (consistent winding either way).
float cross2(float2 a, float2 b) { return a.x * b.y - a.y * b.x; }

bool in_tri(float2 p, float2 a, float2 b, float2 c) {
    float c1 = cross2(b - a, p - a);
    float c2 = cross2(c - b, p - b);
    float c3 = cross2(a - c, p - c);
    return (c1 <= 0.0 && c2 <= 0.0 && c3 <= 0.0) || (c1 >= 0.0 && c2 >= 0.0 && c3 >= 0.0);
}

// Navigation arrow pointing UP-LEFT like a normal cursor: tip/hotspot at the
// origin, body extends down-right (x right, y down), split by a DIAGONAL centre
// crease (the arrow axis). The two facets shade light/dark and the crease is
// given a per-eye disparity so the cursor reads as a folded 3D triangle whose
// ridge pops toward the viewer. kAxis = tip->back, kPerp = across the crease.
static const float2 kAxis     = float2(0.70711, 0.70711);
static const float2 kPerp     = float2(-0.70711, 0.70711);
static const float2 kNavTip   = float2(0.0, 0.0);
static const float2 kNavNotch = float2(0.495, 0.495);
static const float2 kNavWingL = float2(0.375, 0.969);
static const float2 kNavWingR = float2(0.969, 0.375);
bool nav_any(float2 p) {
    return in_tri(p, kNavTip, kNavWingL, kNavNotch) || in_tri(p, kNavTip, kNavNotch, kNavWingR);
}
)" /* split: MSVC caps a single string literal at 16 KB; adjacent literals concatenate */ R"(
float4 ps_main(VSOut input) : SV_Target {
    // Elliptical distance to the crosshair region center, in eye-U units
    // (y corrected by the eye aspect via uv_scale-free heuristic: region is
    // defined as a circle in eye-width fractions on both axes).
    float2 d = input.uv - region_center;
    float region_dist = length(d);

    if (layer == 4) {
        // Geometry-depth cursor: sample the scene depth under the tip and shift
        // the WHOLE arrow rigidly to that depth (per-eye SIGNED via hud_k_px),
        // reusing the HUD depth formula. region_center is the mono tip position;
        // sky / no surface -> screen plane. Clamped so a very near hit still fuses.
        if (cursor_depth != 0) {
            // TWO-TAP: the depth buffer is a PER-EYE buffer, so the tip's
            // undisplaced position does not point at the same content the fused
            // image shows there. Tap 1 is uncorrected and exists only to
            // estimate the depth the correction needs; tap 2 reads the column
            // this eye's buffer actually holds it at. One iteration suffices -
            // the residual is second order in the depth error.
            float u0 = region_center.x;
            float dev0 = scene_depth.SampleLevel(samp, float2(u0 * hud_depth_uscale, region_center.y), 0).r;
            float invz0 = (dev0 > 1e-7) ? (dev0 / max(hud_nearz_uu, 1e-6)) : hud_inv_conv_uu;

            float u1 = saturate(u0 + AimShiftUV(invz0));
            float dev = scene_depth.SampleLevel(samp, float2(u1 * hud_depth_uscale, region_center.y), 0).r;
            float invz = (dev > 1e-7) ? (dev / max(hud_nearz_uu, 1e-6)) : hud_inv_conv_uu;

            float raw = invz - hud_inv_conv_uu;
            float s_px = hud_k_px * raw - hud_bias_px;
            d.x -= ClampHudShiftUV(s_px, raw, 0.01); // cursor keeps its extra headroom
        }

        // Stereo cursor: folded 3D navigation arrow. dot_radius_px = arrow height.
        float inv_size = 1.0 / max(dot_radius_px, 1.0);
        float pxu = inv_size; // one output pixel in arrow units
        float2 p = float2(d.x * eye_width_px, d.y * max(eye_height_px, 1.0)) * inv_size;

        // Solid silhouette + outline from the UNWARPED shape — identical in both
        // eyes, so the arrow fuses as one flat cutout at GUI depth (stable hotspot,
        // no squeezing). 4x rotated-grid supersample for smooth edges.
        const float2 J[4] = { float2(0.125, 0.375), float2(0.375, -0.125),
                              float2(-0.125, -0.375), float2(-0.375, 0.125) };
        float fill = 0.0, edge = 0.0;
        [unroll]
        for (int i = 0; i < 4; ++i) {
            float2 s = p + J[i] * (pxu * 2.0);
            if (nav_any(s)) fill += 0.25;
            if (nav_any(s * (1.0 / 1.32))) edge += 0.25; // enlarged silhouette = fill+outline
        }
        float outline = saturate(edge - fill);

        // Two-facet shading + a crease highlight: a flat folded LOOK, drawn
        // identically in both eyes (no stereo disparity).
        float side  = dot(p, kPerp);   // signed distance across the crease
        float axial = dot(p, kAxis);   // 0 at tip -> ~0.95 at wings
        float crease = saturate(1.0 - abs(side) / 0.42)
                     * smoothstep(0.0, 0.18, axial) * (1.0 - smoothstep(0.62, 0.95, axial));

        float t  = saturate(abs(side) * 2.4);  // 0 at crease -> 1 at wing
        float vv = saturate(axial / 0.95);     // 0 at tip -> 1 at base
        float shade = ((side > 0.0) ? 0.98 : 0.80) - 0.10 * t - 0.12 * vv;
        shade = saturate(shade + smoothstep(0.06, 0.0, abs(side)) * crease * 0.12); // crease highlight

        float3 fill_col = ui_to_eye_space(float3(shade, shade, shade));
        float3 dark = ui_to_eye_space(float3(0.03, 0.03, 0.03));

        // Premultiplied over: outline (behind) then the facet fill.
        float3 col = dark * outline;
        float a = outline;
        col = fill_col * fill + col * (1.0 - fill);
        a = fill + a * (1.0 - fill);
        return float4(col, a);
    }

    if (layer == 2) {
        // Procedural anti-aliased laser dot with a thin dark outline for
        // visibility on bright scenes.
        float radius_uv = dot_radius_px / max(eye_width_px, 1.0);
        float aa = 1.0 / max(eye_width_px, 1.0);
        float alpha = 1.0 - smoothstep(radius_uv - aa, radius_uv + aa, region_dist);
        float outline = (1.0 - smoothstep(radius_uv * 1.4 - aa, radius_uv * 1.4 + aa, region_dist)) - alpha;

        float3 color = ui_to_eye_space(tint.rgb) * alpha; // premultiplied
        float a = saturate(alpha * tint.a + outline * 0.6 * tint.a);
        return float4(color, a);
    }

    // Layers 0/1 sample the redirected game UI texture; layer 3 samples the
    // UEVR menu texture (both premultiplied-alpha sRGB).
    float2 in_uv = input.uv;

    // HUD depth modes: the FLAT transform (fit-scale included) is applied by
    // uv_scale/uv_offset as usual; the shader adds only the per-pixel DELTA
    // from the flat shift. Static/fallback pixels have delta 0 and follow
    // the flat path exactly (no edge overshoot).
    if (layer == 0 && HudMode() != 0) {
        in_uv.x -= ComputeHudShiftUV(input.uv) - hud_flat_shift_uv;
    }

    float2 src_uv = in_uv * uv_scale + uv_offset;

    if (any(src_uv < 0.0) || any(src_uv > 1.0)) {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    float4 c = (layer == 3) ? menu_tex.Sample(samp, src_uv) : ui_tex.Sample(samp, src_uv);

    // UI_InvertAlpha: flip the game UI's alpha toward its complement
    // (lerp(a, 1-a, amount)), matching the VR-path alpha-invert. Some titles
    // (e.g. FF7 Rebirth) store the HUD/UI alpha inverted, so it reads bright and
    // transparent until corrected. Not applied to the UEVR ImGui menu (layer 3).
    if ((layer == 0 || layer == 1) && ui_invert_alpha > 0.0) {
        // UI_InvertAlpha, matching the VR path exactly: lerp(a, 1-a, amount).
        // This is correct ONLY because the UI target's EMPTY regions are
        // pre-cleared to alpha = ui_invert_alpha (see the clear in the Flat3D
        // submit): the game draws real content (HUD, loading-screen fills) with
        // a=0, empty stays at the clear value, and 1-a then makes drawn content
        // opaque and empty transparent. Without that clear this just blacks the
        // whole frame (empty a=0 -> opaque).
        c.a = lerp(c.a, 1.0 - c.a, ui_invert_alpha);
    }

    // Color-gated alpha: partial invert amounts (esp. 0.5) collapse ALL alpha to
    // a flat constant — including the EMPTY screen (cleared black), which then
    // tints the whole scene dark. Drawn UI has color, empty screen doesn't, so
    // fade the alpha in with the pixel's max colour channel. Dark-but-drawn UI
    // is partially kept (smooth ramp); tune the gate low (~0.03-0.08).
    if ((layer == 0 || layer == 1) && ui_color_gate > 0.0) {
        float maxc = max(max(c.r, c.g), c.b);
        c.a *= smoothstep(0.0, ui_color_gate, maxc);
    }

    // Classification debug view (hud_mode 3), tinted over the UI plus a faint
    // full-screen wash so empty tiles are visible too. Base call from mask.r
    // (red = world-anchored, green = static); mask.g carries a suppression-reason
    // code so you can see WHY a tile is flat:
    //   red     = world-anchored (gets scene depth)
    //   green   = plain static HUD
    //   blue    = suppressed: permanent panel (occupancy/halo)
    //   yellow  = suppressed: large-UI-fill reject
    //   magenta = inside an exclusion zone
    if (layer == 0 && HudMode() == 3) {
        float4 mm = hud_mask.SampleLevel(samp, src_uv, 0);
        float m = mm.r;
        float reason = mm.g;
        float3 cls_color;
        if (reason >= 0.75)      cls_color = float3(1.0, 0.0, 1.0);  // exclusion zone
        else if (reason >= 0.5)  cls_color = float3(1.0, 0.85, 0.0); // large-fill reject
        else if (reason >= 0.2)  cls_color = float3(0.1, 0.4, 1.0);  // permanent panel
        else                     cls_color = float3(m, 1.0 - m, 0.0); // world / static
        c.rgb = c.rgb * 0.35 + cls_color * (0.5 * max(c.a, 0.2));
        c.a = max(c.a, 0.2);
    }

    if (layer == 0 && region_radius_uv > 0.0) {
        // Cut the crosshair region out of the flat UI pass (drawn separately
        // at aim depth as layer 1). Soft edge to avoid a hard seam.
        float aa = 2.0 / max(eye_width_px, 1.0);
        c *= smoothstep(region_radius_uv - aa, region_radius_uv + aa, region_dist);
    } else if (layer == 1) {
        float aa = 2.0 / max(eye_width_px, 1.0);
        c *= 1.0 - smoothstep(region_radius_uv - aa, region_radius_uv + aa, region_dist);
    }

    // The UI target is premultiplied-alpha sRGB (drawn onto the backbuffer
    // with SpriteBatch's premultiplied blend in HMD mode). Convert color to
    // the eye texture's space; alpha stays.
    c.rgb = ui_to_eye_space(c.rgb);
    return c;
}
)";

// HUD world/static classification pass: one texel per UI tile. Compares the
// current UI content against last frame's at (a) zero offset and (b) the
// camera-predicted world flow (both signs — the sign convention is
// self-correcting). Content that tracks the camera flow is world-anchored
// (mask -> 1, gets scene depth); content that matches at zero offset is
// screen-anchored (mask -> 0, stays flat). Temporal EMA smooths flicker;
// with no rotation this frame there is no signal and the mask holds.
static const char* const g_flat3d_hudclass_hlsl = R"(
cbuffer ClassifyParams : register(b0) {
    float2 flow_uv;
    float  blend_alpha;
    int    flow_valid;
    float2 inv_mask_size;
    int    translating;
    float  trans_d0_gate;
    float  rot_move_gate;
    float  occ_gate;
    float  halo_tiles;
    int    excl_count;
    float  occ_safe_hw;    // central marker safe-zone (occupancy off inside)
    float  occ_safe_hh;
    float  fill_radius;    // #5: areal-fill reject block half-extent (tiles)
    float  fill_gate;      // #5: coverage above which the tile is a big fill (panel/backdrop)
    float4 excl[4];        // cx, cy, half_w, half_h in UV
    float  ui_invert_alpha; // UI_InvertAlpha: undo inverted game-UI alpha in sil()
    float  ui_color_gate;   // zero UI alpha where max rgb < gate (0 = off)
    float2 safe_center;     // the SCREEN centre in UI uv (0.5 unless the crop is top-left)
};

Texture2D cur_ui   : register(t0);
Texture2D prev_ui  : register(t1);
Texture2D old_mask : register(t2); // r = class, b = occupancy (g/a unused)
SamplerState samp  : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

// Silhouette signal for classification. Premultiplied UI: alpha is the coverage
// mask — the thing that TRANSLATES across the screen for a world-anchored
// element, while an in-place animation (a spinning minimap, a side video) keeps
// its alpha silhouette parked and only churns its interior content. So we key
// on alpha, with a small content term so a uniform-alpha glyph that merely
// recolors doesn't read as empty. Alpha is a CONTINUOUS weight here, never
// thresholded to "opaque", so feathered / semi-transparent UI still works.
float sil(float4 c) {
    // UI_InvertAlpha: some titles (e.g. FF7 Rebirth) store the HUD alpha inverted
    // (empty screen = 1, drawn UI = 0). Undo it to match the composited opacity —
    // otherwise the empty screen reads as the silhouette and the HUD reads as void.
    float a = lerp(c.a, 1.0 - c.a, ui_invert_alpha);
    // Color gate: a partial invert (0.5) flattens alpha to a constant, erasing
    // the silhouette; gate on colour so only drawn content carries the signal.
    if (ui_color_gate > 0.0) {
        a *= smoothstep(0.0, ui_color_gate, max(max(c.r, c.g), c.b));
    }
    return a + dot(c.rgb, float3(0.299, 0.587, 0.114)) * 0.15;
}

float4 ps_main(VSOut input) : SV_Target {
    float4 om   = old_mask.SampleLevel(samp, input.uv, 0);
    float  old  = om.r;
    float  occ  = om.b; // long-term occupancy (presence)

    // #4 Exclusion rects: user-marked screen regions that are ALWAYS flat HUD
    // (minimap, gauges, action bar). Force static; leave occupancy inert so a
    // later toggle-off recovers cleanly.
    [loop]
    for (int e = 0; e < excl_count; ++e) {
        float2 d = abs(input.uv - excl[e].xy);
        if (d.x <= excl[e].z && d.y <= excl[e].w) {
            return float4(0.0, 0.9, occ, 0.0); // g=0.9: exclusion zone (debug)
        }
    }

    // Peak / best-tap metrics (NOT sums): a tiny marker (a waypoint diamond is
    // ~1/3 of a tile) lands on only a few taps, so its motion evidence must be
    // the strongest single tap, never averaged into the surrounding void.
    float peak      = 0.0;  // strongest current coverage (presence)
    float peak_d0   = 0.0;  // strongest zero-offset change (any tap)
    float peak_move = -1.0; // best (d0 - dw): tap tracked the rotation flow
    float peak_stat = -1.0; // best (dw - d0): tap best at zero offset (screen)

    [unroll]
    for (int y = -2; y <= 2; ++y) {
        [unroll]
        for (int x = -2; x <= 2; ++x) {
            float2 p = input.uv + float2((float)x, (float)y) * inv_mask_size * 0.2;
            // Skip taps that leave the UI: clamp-sampling folds real content
            // back in and misclassifies markers parked at the screen edge.
            if (p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0) {
                continue;
            }

            float c = sil(cur_ui.SampleLevel(samp, p, 0));
            peak = max(peak, c);

            float d0 = abs(c - sil(prev_ui.SampleLevel(samp, p, 0)));
            peak_d0 = max(peak_d0, d0);

            if (flow_valid != 0) {
                float dp = abs(c - sil(prev_ui.SampleLevel(samp, p - flow_uv, 0)));
                float dm = abs(c - sil(prev_ui.SampleLevel(samp, p + flow_uv, 0)));
                float dw = min(dp, dm);
                peak_move = max(peak_move, d0 - dw); // >0: this tap tracks the flow
                peak_stat = max(peak_stat, dw - d0); // >0: this tap best at zero
            }
        }
    }

    bool present = peak > 0.06;

    // #2 Occupancy: slow rise, fast decay. Only a tile covered EVERY frame (a
    // permanent panel) saturates; a marker that ever moves or briefly clears
    // resets and never reaches the gate. Separates "always-there fixture" from
    // "lingering marker" far better than a symmetric EMA.
    occ = present ? min(occ + 0.008, 1.0) : max(occ - 0.04, 0.0);

    // #5 Areal-fill reject: a real world-marker is a small isolated island; a
    // menu backdrop / scene-blur scrim is a LARGE contiguous fill. Sample the
    // current UI's coverage over a +/- fill_radius tile block: if most of it is
    // covered, this tile is interior to a panel/backdrop and can never be a
    // marker -> ease flat. Purely spatial, so it catches a menu the frame it
    // opens (no occupancy build-up) and works dead-center, independent of the
    // occupancy safe-zone that otherwise protects a central backdrop. Runs
    // before the hold/motion tests so it pulls down an already-latched tile AND
    // blocks a fresh latch outright.
    if (present && fill_gate < 1.0 && fill_radius > 0.0) {
        float cov = 0.0;
        float n   = 0.0;
        [unroll]
        for (int fy = -2; fy <= 2; ++fy) {
            [unroll]
            for (int fx = -2; fx <= 2; ++fx) {
                float2 fp = input.uv + float2((float)fx, (float)fy)
                          * (fill_radius * 0.5) * inv_mask_size;
                if (fp.x < 0.0 || fp.x > 1.0 || fp.y < 0.0 || fp.y > 1.0) {
                    continue;
                }
                n += 1.0;
                if (sil(cur_ui.SampleLevel(samp, fp, 0)) > 0.06) {
                    cov += 1.0;
                }
            }
        }
        if (n > 0.0 && cov / n >= fill_gate) {
            return float4(lerp(old, 0.0, blend_alpha), 0.6, occ, saturate(peak_d0)); // g=0.6: large-fill reject (debug)
        }
    }

    // Presence gate on the PEAK tap: if nothing is there anymore, decay toward
    // flat — EVEN WITH A STILL CAMERA. A world element that slides across the
    // screen latches these tiles; when it moves on or vanishes the alpha is gone,
    // and the tile must not keep its stale depth or it leaves a "red trail". This
    // runs BEFORE the still-camera hold so an emptied tile always releases (the
    // hold is only meant to preserve a marker that is STILL present). A
    // tiny/semi-transparent marker covers only a few taps, so gate on the peak.
    if (!present) {
        return float4(lerp(old, 0.0, blend_alpha), 0.0, occ, 0.0); // empty -> flat
    }

    // Still present but no usable camera motion this frame -> no fresh world/
    // static evidence; hold the classification so a stationary marker keeps its
    // depth while the camera is still (occupancy still updated above).
    if (flow_valid == 0 && translating == 0) {
        return float4(old, om.g, occ, saturate(peak_d0)); // hold class + reason (still camera)
    }

    // #2 Permanent-panel halo: dilate saturated occupancy by halo_tiles so a
    // marginal-coverage rim (minimap edge, icons protruding past the disc) is
    // absorbed into the panel and forced flat too.
    float halo = occ;
    if (halo_tiles > 0.0) {
        int R = (int)halo_tiles;
        [loop]
        for (int hy = -R; hy <= R; ++hy) {
            [loop]
            for (int hx = -R; hx <= R; ++hx) {
                float2 np = saturate(input.uv + float2((float)hx, (float)hy) * inv_mask_size);
                halo = max(halo, old_mask.SampleLevel(samp, np, 0).b);
            }
        }
    }
    // #2 Central marker safe-zone: permanent panels live at the edges/corners,
    // world markers live centrally. Only suppress occupancy OUTSIDE the safe box
    // so a marker that lingers long enough to saturate occupancy is never grabbed.
    bool in_safe = (abs(input.uv.x - safe_center.x) < occ_safe_hw) &&
                   (abs(input.uv.y - safe_center.y) < occ_safe_hh);
    bool permanent = !in_safe && (halo > occ_gate);

    // World evidence: rot_world is direction-verified (the silhouette tracked the
    // predicted rotation flow, stronger); trans_world is the weak "changed while
    // walking" proxy. Permanent-panel suppression (occupancy) handles the animated
    // fixtures these would otherwise mis-fire on.
    bool rot_world   = (flow_valid != 0) && (peak_move > rot_move_gate);
    bool trans_world = (translating != 0) && (peak_d0 > trans_d0_gate) &&
                       (flow_valid == 0 || peak_move > -0.02);

    // Asymmetric latch: world evidence is sporadic, so grab it fast and let it
    // decay slowly; the static call has to be decisive to pull a tile down.
    float target = old;
    float a = blend_alpha;
    float reason = 0.0; // debug: 0 = plain world/static, 0.35 = permanent panel

    if (permanent) {
        target = 0.0; // #2 permanent fixture / halo -> ease to flat
        a = blend_alpha;
        reason = 0.35; // g=0.35: permanent panel (debug)
    } else if (rot_world || trans_world) {
        target = 1.0; // world-anchored -> gets scene depth
        a = min(blend_alpha * 3.0, 1.0);
    } else if (flow_valid != 0 && peak_stat > 0.05) {
        target = 0.0; // clearly best at zero offset -> screen-anchored
        a = blend_alpha * 0.4;
    }

    // alpha = how much this tile's UI changed since the last present (read by
    // the hud-probe diagnostic only; nothing samples the mask's alpha).
    return float4(lerp(old, target, a), reason, occ, saturate(peak_d0));
}
)";

// HUD per-tile depth pre-pass (mode 1). Pass 0 resolves ONE nearest-surface
// inv-z per world tile (a small radial scene-depth search, done once per tile
// instead of per screen-pixel). Passes >=1 min-z-flood that value across
// CONTIGUOUS world tiles (8-neighbourhood, gated by the classification mask) so
// every tile of one icon converges to the icon's single nearest depth. The
// flood stops at non-world tiles, so separate icons never bleed together — the
// contiguous-component behaviour falls out for free, no labeling needed.
static const char* const g_flat3d_huddepth_hlsl = R"(
cbuffer DepthParams : register(b0) {
    int    pass_idx; // 'pass' is a reserved HLSL keyword
    float  mask_thr;
    float2 inv_mask_size;
    float  hud_depth_uscale;
    float  hud_nearz_uu;
    float  aspect_xy;
    float  ui_crop_x;   // un-crop UI-tile uv -> scene/eye uv: eye = (ui - ui_org) / crop
    float  ui_crop_y;
    // Lateral eye-offset correction for sampling the PER-EYE depth buffer (see
    // resolve_invz). k is in eye-U units per (1/z_uu - 1/conv_uu), with the
    // SAMPLED eye's direction already folded into its sign - this pre-pass runs
    // once, not per eye, so there is no drawing-eye sign to confuse it with.
    float  hud_aim_k_uv;
    float  hud_aim_bias_uv;
    float  hud_inv_conv_uu;
    float2 ui_org;      // UI uv of the eye's top-left corner (0 = top-left crop)
};

Texture2D hud_mask      : register(t0); // classification mask (world = high)
Texture2D scene_depth   : register(t1); // reversed-Z device depth
Texture2D prev_tiledep  : register(t2); // last iteration's tile-depth (diffuse)
SamplerState samp       : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

// Nearest non-sky scene inv-z (1/z_uu) under a tile; 0 = no surface / sky only.
// uv is in UI-TARGET space (mask/tiledepth grid); un-crop it into scene/eye uv
// so the depth is read from where this tile actually appears on screen.
float resolve_invz(float2 uv) {
    float best = 0.0; // larger inv-z = nearer

    // Inverse of the overlay's UI crop: eye = (ui - org)/crop. For the central
    // crop org = 0.5 - crop/2, i.e. 0.5 + (ui - 0.5)/crop; the packed-native
    // crop is anchored at the UI target's origin instead (org = 0).
    float2 sc = saturate((uv - ui_org) / float2(ui_crop_x, ui_crop_y));

    // Lateral eye offset. scene_depth is a PER-EYE buffer: only content at the
    // convergence depth sits where the fused image puts it, so an uncorrected
    // sample reads a column displaced to one side - worst at distance, and
    // asymmetric, which shows up as a marker latching to an object sooner from
    // one approach direction than the other.
    //
    // TWO-TAP, because the shift depends on the depth being measured: tap 0
    // only estimates it. A sky / no-surface tap 0 leaves the correction at
    // zero, which is self-consistent (nothing to correct toward) and lets the
    // ring search below run uncorrected, exactly as it did before.
    float dev0 = scene_depth.SampleLevel(samp, float2(sc.x * hud_depth_uscale, sc.y), 0).r;
    if (dev0 > 1e-9) {
        float raw0 = dev0 / max(hud_nearz_uu, 1e-6) - hud_inv_conv_uu;
        // k*raw - bias. The bias is zero in the normal projection mode; under
        // the symmetric-projection compat path the shear is dropped but the eye
        // TRANSLATION remains, so the buffer still carries a per-eye offset and
        // this term is what describes it. Both coefficients already have the
        // sampled eye's direction folded in - this pre-pass runs once, not per
        // eye, so there is no drawing-eye sign to reconcile.
        //
        // Asymmetric backstop, matching the overlay clamp: pop-out is not
        // divergence, so the near side gets more room. Branch on raw0, never on
        // the shift's sign - that sign encodes which eye, not near-vs-far.
        float lim = (raw0 > 0.0) ? 0.15 : 0.05;
        sc.x = saturate(sc.x + clamp(hud_aim_k_uv * raw0 - hud_aim_bias_uv, -lim, lim));
    }

    float dev = scene_depth.SampleLevel(samp, float2(sc.x * hud_depth_uscale, sc.y), 0).r;
    if (dev > 1e-9) {
        float z = hud_nearz_uu / dev;
        if (z < 1.0e6) best = 1.0 / z;
    }

    [loop]
    for (int ring = 1; ring <= 8 && best <= 0.0; ++ring) {
        float r = (float)ring * 0.03;
        [unroll]
        for (int a = 0; a < 8; ++a) {
            float ang = (float)a * 0.785398163; // 2*pi/8
            float2 duv = saturate(sc + float2(cos(ang) * r * aspect_xy, sin(ang) * r));
            float d = scene_depth.SampleLevel(samp, float2(duv.x * hud_depth_uscale, duv.y), 0).r;
            if (d > 1e-9) {
                float z = hud_nearz_uu / d;
                if (z < 1.0e6) best = max(best, 1.0 / z);
            }
        }
    }
    return best;
}

float ps_main(VSOut input) : SV_Target {
    // Non-world tiles carry no depth (0 => the composite keeps them flat). This
    // also bounds the flood: it never crosses a non-world gap between icons.
    if (hud_mask.SampleLevel(samp, input.uv, 0).r < mask_thr) {
        return 0.0;
    }

    if (pass_idx == 0) {
        return resolve_invz(input.uv);
    }

    // Diffuse: take the max inv-z (= nearest) over self + world neighbours.
    // On a carry present (pass_idx -1, no resolve pass ran) prev_tiledep is the
    // last present's final tile depth, resolved from the anchor eye's buffer.
    float best = prev_tiledep.SampleLevel(samp, input.uv, 0).r;
    [unroll]
    for (int y = -1; y <= 1; ++y) {
        [unroll]
        for (int x = -1; x <= 1; ++x) {
            float2 nuv = input.uv + float2((float)x, (float)y) * inv_mask_size;
            if (nuv.x < 0.0 || nuv.x > 1.0 || nuv.y < 0.0 || nuv.y > 1.0) {
                continue;
            }
            if (hud_mask.SampleLevel(samp, nuv, 0).r >= mask_thr) {
                best = max(best, prev_tiledep.SampleLevel(samp, nuv, 0).r);
            }
        }
    }

    // Carry present: a world tile the carried depth does not reach (a marker
    // that appeared, or jumped more than a tile, since the last resolve) takes
    // this present's depth instead of going flat until the next resolve.
    if (pass_idx < 0 && best <= 0.0) {
        best = resolve_invz(input.uv);
    }
    return best;
}
)";

// Depth stripe extraction (D3D11 readback path). One output texel per (stripe
// row, ROI column); device depth passes through untouched and the CPU reader
// owns the reversed-Z inversion exactly as before. See DepthExtractConstants.
static const char* const g_flat3d_depthextract_hlsl = R"(
cbuffer ExtractParams : register(b0) {
    uint roi_x0;
    uint roi_y0;
    uint roi_y_span;
    uint stripes;
    uint stripe_rows;
    uint msaa_samples;
    uint2 pad_;
    uint4 pad2_;
};

Texture2D<float>   depth_tex : register(t0); // single-sample source
Texture2DMS<float> depth_ms  : register(t1); // multisampled source

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

// Output row y belongs to stripe y / stripe_rows, placed at the same evenly
// spread centres the CPU reader lays its rows out from.
float ps_main(VSOut input) : SV_Target {
    uint x = (uint)input.pos.x;
    uint y = (uint)input.pos.y;
    uint s = y / stripe_rows;
    uint r = y - s * stripe_rows;
    float frac = ((float)s + 0.5) / (float)stripes;
    uint src_y = roi_y0 + (uint)((float)roi_y_span * frac) + r;
    int2 coord = int2(roi_x0 + x, src_y);

    if (msaa_samples > 1) {
        // Reversed-Z: the NEAREST covered surface is the LARGEST device depth,
        // which is the sample "nearest object" statistics want.
        float d = 0.0;
        [loop]
        for (uint i = 0; i < msaa_samples; ++i) {
            d = max(d, depth_ms.Load(coord, (int)i));
        }
        return d;
    }

    return depth_tex.Load(int3(coord, 0));
}
)";

// Full-screen-GUI coverage reduction: averages the redirected UI's screen
// COVERAGE (fraction of a coarse grid whose alpha clears a low bar) to a single
// value in [0,1], read back with a frame or two of latency to drive the
// cursor-independent full-screen-menu detector. Partial opacity counts — a dim
// full-screen overlay still reads as covered; it is never a hard "opaque" test.
static const char* const g_flat3d_coverage_hlsl = R"(
cbuffer CovParams : register(b0) {
    float ui_invert_alpha; // UI_InvertAlpha: undo inverted game-UI alpha before the count
    float ui_color_gate;   // zero UI alpha where max rgb < gate (0 = off) — else a
                           // partial invert (0.5) reads the empty screen as covered
    float2 ui_org;         // the part of the UI target the eye shows (UI uv origin +
    float2 ui_crop;        // extent): coverage is of the SCREEN, not of the target
};
Texture2D ui_tex  : register(t0);
SamplerState samp : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

float ps_main(VSOut input) : SV_Target {
    const int NX = 40;
    const int NY = 23; // ~16:9, 920 taps — plenty for a menu/HUD decision
    float cov = 0.0;

    [loop]
    for (int y = 0; y < NY; ++y) {
        [loop]
        for (int x = 0; x < NX; ++x) {
            float2 uv = (float2((float)x, (float)y) + 0.5) / float2((float)NX, (float)NY);
            uv = saturate(ui_org + uv * ui_crop);
            float4 c = ui_tex.SampleLevel(samp, uv, 0);
            float a = lerp(c.a, 1.0 - c.a, ui_invert_alpha); // undo inverted game-UI alpha
            if (ui_color_gate > 0.0) { // colour gate, same as the overlay/classify passes
                a *= smoothstep(0.0, ui_color_gate, max(max(c.r, c.g), c.b));
            }
            cov += a > 0.15 ? 1.0 : 0.0; // partial opacity still counts
        }
    }

    return cov / (float)(NX * NY);
}
)";

} // namespace vrmod::flat3d
