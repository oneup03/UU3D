#pragma once

// Per-eye frame generation inputs (Flat3D, D3D12): the camera ring and the
// input-resolve compute pass that turns the selected Flat3D depth source into
// FSR's per-eye depth + motion vectors (camera-only tier).
//
// Self-contained like Flat3DFrameGen.hpp (D3D12 + Win32 only, no UEVR includes)
// so tools/ffx-fg-harness compiles the same file. No dependency on the PDAFW
// plugin: own descriptor heap, root signature and PSO.
//
// Conventions (the camera ring stores what the stereo hook already computes):
//   - view_to_world: FFakeStereoRenderingHook's per-eye view_inv_matrix. Right-
//     handed, x right, y up, camera looks down -z, METRES (UE location / world
//     to meters, axes (UE y, UE z, -UE x)).
//   - projection: the Flat3D render_projection_matrix .curr ("warp_proj"). RH
//     view -> clip with w = -z_view. Only [0][0], [1][1] (scales) and [2][0],
//     [2][1] (off-axis shear) are read; its z row is ignored.
//   - near_m: the engine near plane in metres. The engine depth buffer is
//     reversed-Z with an infinite far plane: device depth d = near_m / D, D the
//     forward distance in metres (d = 0 is the sky / far plane).
//   - Matrices are column-major in glm::mat4 memory layout: m[col * 4 + row],
//     v' = M * v. Pass &glm_mat[0][0].
//
// Motion vectors (what FSR needs): previous minus current, in PIXELS of the
// output size, +y down, scale (1,1). Camera-only reprojection: each pixel's depth
// is unprojected with the current camera and reprojected with the previous
// camera of the SAME eye. Sky pixels (d = 0) are reprojected as directions, so
// they carry the camera-rotation motion, not zero. Moving objects get their
// camera-induced motion only (FSR's optical flow covers the rest).
//
// Motion vector tiers (per eye, per dispatch; the compositor picks):
//   1. DLSS_INPUTS: the game's DLSS motion vectors, copied plugin-free in the
//      NGX EvaluateFeature hook (dlss_mv_ring()). DLSS convention: raw * MV
//      scale = previous minus current in render pixels, +y down; the render
//      subrect is resampled to the eye size here.
//   2. UE_VELOCITY: UE's encoded velocity target, harvested on the game's
//      command list from D3D12Hook's post-original ResourceBarrier callback
//      (velocity_harvest() -> velocity_ring()). Written pixels decode
//      EncodeVelocityToTexture (xy = V * 0.2495 + 32767/65535, V = NDC current
//      minus previous, y up); unwritten (static) pixels take the camera term.
//   3. CAMERA_ONLY: the depth reprojection above (always available).
//   Tiers 1 and 2 are UE's own motion: their camera part is relative to the
//   view state's previous frame, which is this eye's previous draw only while
//   the engine keeps one history per eye (UEVR's ghosting fix active). The
//   compositor uses them only then.
//   Object span: UE's previous object transform is per ENGINE frame, while a
//   per-eye view state's previous camera is that eye's previous draw. Under
//   AFR the eye's history is two engine frames old but the object motion in
//   UE's vectors covers one, so the object part is scaled: written pixels get
//   cam + span * (ue - cam), span = 2 for AFR and 1 for Synced Sequential
//   (both eyes of a pair share one tick) and Native Stereo (both eyes every
//   engine frame). Static pixels are unaffected.
//   Other-eye object motion (Native Stereo Fix right eye): that eye's scene
//   pass leaves no motion source of its own, so after both eyes are resolved
//   InputResolver::borrow_object_motion adds the LEFT eye's object motion
//   (its tier 1 / 2 vector minus its camera term), looked up through the right
//   eye's depth, to the right eye's camera term.
//   Native Stereo renders both views every frame into one double-wide target:
//   one DLSS evaluate per view (captures keyed by frame AND view, the view
//   named by the subrect position: left at x = 0, right at x >= its width) and
//   one UE velocity target holding both views (captured whole, cropped per eye
//   half on the present side). Each view has its own engine view state there,
//   so UE's vectors of an eye reference that eye's previous frame without
//   UEVR's ghosting fix.

#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "Flat3DFrameGen.hpp"
#include "Flat3DFrameGenScheduler.hpp"

namespace vrmod::flat3d::framegen {

// Column-major 4x4 (glm::mat4 layout): m[col * 4 + row].
struct Mat4 {
    float m[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};

struct CameraRecord {
    uint32_t frame{0};     // engine frame (g_frame_count) of the draw
    uint8_t eye{0};        // 0 = left
    uint8_t parts{0};      // kViewPart | kProjectionPart received
    Mat4 view_to_world{};  // see header conventions
    Mat4 projection{};
    float near_m{0.0f};
    int64_t qpc{0};        // QueryPerformanceCounter at the first push of this record

    static constexpr uint8_t kViewPart = 1;
    static constexpr uint8_t kProjectionPart = 2;
    bool complete() const { return parts == (kViewPart | kProjectionPart); }
};

// Frame-keyed per-eye camera ring. The game / render thread pushes the two
// halves of a record from the two stereo-hook matrix sites (in either order);
// the present thread looks records up by (frame, eye). One mutex, a few hundred
// bytes copied per push. Records older than kSize pushes are overwritten.
class CameraRing {
public:
    static constexpr uint32_t kSize = 32;

    void push_view(uint32_t frame, int eye, const float* view_to_world16);
    void push_projection(uint32_t frame, int eye, const float* projection16, float near_m);

    // Complete record for (frame, eye), false if missing or incomplete.
    bool find(uint32_t frame, int eye, CameraRecord& out) const;
    // Newest complete record of eye (highest frame), false if none.
    bool latest(int eye, CameraRecord& out) const;
    void clear();

private:
    CameraRecord* upsert(uint32_t frame, int eye); // m_mtx held

    mutable std::mutex m_mtx{};
    CameraRecord m_slots[kSize]{};
    bool m_used[kSize]{};
    uint32_t m_next{0};
};

// Process-wide ring the stereo hook pushes into.
CameraRing& camera_ring();

// --- Present serial ---------------------------------------------------------------
// Counts presents the frame generation path has completed. Motion captures are
// stamped with it, so a capture is "this present's" only when it was recorded
// after the previous present (key = engine frame AND serial). That also tells
// apart the two draws of a Hogwarts-class Synced pair, which share an engine
// frame number. Bumped once per present by the compositor, after its lookups.
uint64_t present_serial();
void advance_present_serial();

// --- Motion captures (tiers 1 and 2) -------------------------------------------------
// One owned copy of a game motion source: the view's sub-rectangle copied to the
// origin of an owned texture, keyed by (engine frame, present serial, view).
// Rests in NON_PIXEL_SHADER_RESOURCE.
struct MotionCapture {
    Microsoft::WRL::ComPtr<ID3D12Resource> texture{};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    DXGI_FORMAT srv_format{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT source_format{DXGI_FORMAT_UNKNOWN};
    uint32_t w{0}, h{0};           // valid region (the view at the source's resolution)
    float scale[2]{1.0f, 1.0f};    // DLSS: raw * scale = pixels of the region; UE velocity: (1,1)
    uint32_t frame{0};
    uint64_t serial{0};
    // Which view of the frame (0 = left, 1 = right) when a frame has several
    // (Native Stereo: one DLSS evaluate per view); -1 = the frame's only view.
    int8_t view{-1};
};

// Frame-keyed ring of motion captures. capture() runs on whatever thread records
// the game's command list (RHI thread); find() on the present thread. Replaced
// textures are kept alive for a while (a frame in flight may still use them).
class MotionRing {
public:
    static constexpr uint32_t kSlots = 4;

    // unorm: the source is UE's UNORM-encoded velocity (typeless sources are read
    // as UNORM); otherwise float vectors (DLSS).
    MotionRing(const char* tag, bool unorm) : m_tag{tag}, m_unorm{unorm} {}

    // Whether captures are wanted (set by the present thread, read by the hooks).
    void set_enabled(bool on) { m_enabled.store(on, std::memory_order_relaxed); }
    bool enabled() const { return m_enabled.load(std::memory_order_relaxed); }

    // Records a copy of src's sub-rectangle (x, y, w, h) on cmd: src goes
    // src_state -> COPY_SOURCE -> src_state around it. frame = the engine frame
    // the command list belongs to; view = which view of that frame (-1 = its
    // only one). A second capture of the same (frame, serial, view) overwrites
    // the first (the later copy is the more complete one) unless keep_first.
    // False (nothing recorded) for an unsupported source; reasons go to the
    // census.
    bool capture(ID3D12GraphicsCommandList* cmd, ID3D12Resource* src, D3D12_RESOURCE_STATES src_state, uint32_t x,
                 uint32_t y, uint32_t w, uint32_t h, uint32_t frame, const float scale[2], int view = -1,
                 bool keep_first = false);
    // The capture of (frame, the current present serial) for view (-1 = the
    // newest of any view), false if none.
    bool find(uint32_t frame, MotionCapture& out, int view = -1) const;
    // Whether a capture of (frame, the current present serial, view) exists.
    bool has(uint32_t frame, int view) const;

    struct Stats {
        uint64_t captures{0};
        uint64_t refused{0};
        uint32_t last_frame{0};
        uint64_t last_serial{0};
        DXGI_FORMAT last_refused_format{DXGI_FORMAT_UNKNOWN};
        const char* last_refusal{""};
    };
    Stats stats() const;

    // Releases idle textures once nothing captured for a long while (present
    // thread, after the frames that used them completed).
    void trim(uint64_t serial_now);

private:
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D12Resource> tex{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        uint32_t alloc_w{0}, alloc_h{0};
        MotionCapture cap{};
        bool valid{false};
        uint64_t seq{0};
    };

    mutable std::mutex m_mtx{};
    const char* m_tag;
    bool m_unorm{false};
    std::atomic<bool> m_enabled{false};
    Slot m_slots[kSlots]{};
    uint64_t m_seq{0};
    Stats m_stats{};
    std::vector<std::pair<uint64_t, Microsoft::WRL::ComPtr<ID3D12Resource>>> m_graveyard{};
};

// --- Native Stereo Fix: the frame's two DLSS input depths (left eye, source b) --------
// Under the Native Stereo Fix each scene pass evaluates DLSS once per engine
// frame: the first evaluate is the primary pass (left eye), the second the
// capture pass (right eye). capture() runs in the NGX EvaluateFeature hook for
// every evaluate while enabled: it numbers the frame's evaluates
// (EvaluatePairBook) and records an owned whole-resource copy of the first two
// input depths on the game's command list, with each evaluate's depth subrect.
// find() returns the frame's pair only when it had exactly two evaluates.
// Copies rest in PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE.
struct DepthPair {
    Microsoft::WRL::ComPtr<ID3D12Resource> depth[2]{}; // [0] = first evaluate (left eye), [1] = second (right eye)
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    uint32_t rect[2][4]{}; // each evaluate's depth subrect x, y, w, h (texels)
    uint32_t frame{0};
};

class DlssDepthPairRing {
public:
    // Whether copies are wanted (present thread sets it, the NGX hook reads it).
    void set_enabled(bool on) { m_enabled.store(on, std::memory_order_relaxed); }
    bool enabled() const { return m_enabled.load(std::memory_order_relaxed); }

    // One DLSS evaluate of engine frame `frame` (the hook's render frame): src
    // is its input depth in src_state, rect its depth subrect. src goes
    // src_state -> COPY_SOURCE -> src_state around the copy. Returns the
    // evaluate's ordinal in its frame (0 = first).
    uint32_t capture(ID3D12GraphicsCommandList* cmd, ID3D12Resource* src, D3D12_RESOURCE_STATES src_state,
                     const uint32_t rect[4], uint32_t frame);
    // The pair of frame (exactly two evaluates, both copied), false otherwise.
    bool find(uint32_t frame, DepthPair& out) const;
    // DLSS evaluates recorded for frame (0 = none / no record any more).
    uint32_t evaluates(uint32_t frame) const;

    struct Stats {
        uint64_t evaluates{0};
        uint64_t copies{0};
        uint64_t refused{0};
        const char* last_refusal{""};
    };
    Stats stats() const;

    // Releases the copies once disabled and nothing captured for a long while
    // (present thread, after the frames that used them completed).
    void trim(uint64_t serial_now);

private:
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D12Resource> tex[2]{};
        uint32_t rect[2][4]{};
    };

    mutable std::mutex m_mtx{};
    std::atomic<bool> m_enabled{false};
    EvaluatePairBook m_book{};
    Slot m_slots[EvaluatePairBook::kSlots]{};
    Stats m_stats{};
    uint64_t m_last_serial{0};
    uint64_t m_seq{0};
    std::vector<std::pair<uint64_t, Microsoft::WRL::ComPtr<ID3D12Resource>>> m_graveyard{};
};
DlssDepthPairRing& dlss_depth_pairs();

// Tier 1: the DLSS motion vectors (filled from the NGX EvaluateFeature hook).
MotionRing& dlss_mv_ring();
// Tier 2: UE's velocity target (filled by velocity_harvest()).
MotionRing& velocity_ring();

// Tier 2 harvest. Fed every ResourceBarrier call of the game (D3D12Hook's
// post-original callback, no vtable patch of its own). Finds UE's velocity
// target the way the AFW raw harvest does (R16G16B16A16_UNORM, or the UE4
// R16G16_UNORM layout, going RENDER_TARGET / ALL_SHADER_RESOURCE -> a state with
// NON_PIXEL_SHADER_RESOURCE) but matches the extent against the engine's stereo
// render target (renderSize is not set under Flat3D without DLSS): the same
// aspect as the double-wide, at 20..102% of its height (screen percentage). The
// view is the left half of a double-wide-shaped target (AFR-family views render
// there) or the whole of a single-eye one, copied into velocity_ring().
class VelocityHarvest {
public:
    struct Config {
        bool enabled{false};
        uint32_t target_w{0}, target_h{0}; // the engine stereo render target (double-wide or single eye)
        uint8_t eyes_in_target{2};          // 2: views render into the left half; 1: the whole target
        // Native Stereo: both views live side by side in the velocity target.
        // The whole target is copied; the present side crops each eye's half.
        bool both_views{false};
        // Native Stereo Fix: a frame has two scene passes, each with a velocity
        // pass of its own (usually one pooled target used twice), the capture
        // pass (right eye) second. The frame's first capture is kept as view 0
        // (left eye), the next transition of the same shape and state pair as
        // view 1 (right eye); anything later in the frame is ignored.
        bool two_passes{false};
    };
    void configure(const Config& c);
    bool enabled() const { return m_enabled.load(std::memory_order_relaxed); }

    // Game thread / RHI thread, AFTER the original ResourceBarrier. frame = the
    // engine frame being recorded. Cheap when nothing matches (states first).
    void on_barriers(ID3D12GraphicsCommandList* cmd, uint32_t count, const D3D12_RESOURCE_BARRIER* barriers,
                     uint32_t frame);

    struct Census {
        uint64_t format_matches{0};  // barriers with a velocity-like state pair and format
        uint64_t extent_matches{0};  // of those, the scene extent -> captured
        uint64_t other_targets{0};   // of those, a second target in a frame that already had one (ignored)
        uint32_t last_reject_w{0}, last_reject_h{0};
        DXGI_FORMAT last_reject_format{DXGI_FORMAT_UNKNOWN};
        uint32_t last_match_w{0}, last_match_h{0};
        DXGI_FORMAT last_match_format{DXGI_FORMAT_UNKNOWN};
    };
    Census census() const;

private:
    mutable std::mutex m_mtx{};
    std::atomic<bool> m_enabled{false};
    Config m_cfg{};
    Census m_census{};
    static constexpr uint32_t kCensusLines = 16;
    uint64_t m_logged_keys[kCensusLines]{};
    uint32_t m_logged{0};
    // The target captured for the frame being recorded (one per frame).
    bool m_frame_valid{false};
    uint32_t m_frame{0};
    uint64_t m_frame_serial{0};
    ID3D12Resource* m_frame_resource{nullptr}; // identity only, never dereferenced
    // two_passes: captures taken this frame and the first one's shape / states.
    uint32_t m_frame_passes{0};
    uint64_t m_frame_shape{0};
};
VelocityHarvest& velocity_harvest();

// Motion source for one resolve (tiers 1 and 2), filled from a MotionCapture.
struct MotionInput {
    MotionTier tier{MotionTier::CAMERA_ONLY};
    ID3D12Resource* texture{nullptr};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    DXGI_FORMAT srv_format{DXGI_FORMAT_UNKNOWN};
    uint32_t x{0}, y{0}, w{0}, h{0}; // region of texture holding the view
    float scale[2]{1.0f, 1.0f};      // DLSS: raw * scale = region pixels
    float object_span{1.0f};         // see the header comment ("Object span")
};

// One eye's source depth for the resolve pass.
struct DepthSource {
    ID3D12Resource* texture{nullptr};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_COMMON}; // real current state; restored after the pass
    // Sub-rectangle in texels (w == 0 or h == 0: the whole texture). Native
    // Stereo double-wide: the eye's half. Point-sampled, scaled to the output.
    uint32_t x{0}, y{0}, w{0}, h{0};
    bool reversed_z{true}; // false: forward-Z infinite (d = 1 - near/D), flipped on resolve
};

struct ResolveThresholds {
    // Camera moved further than this between the eye's frames AND out of line
    // with its recent speed (framegen::translation_is_cut) -> reset hint.
    float max_translation_m{2.0f};
    float max_rotation_deg{45.0f};  // or rotated more than this
    float max_fov_ratio{1.25f};     // or the vertical FoV jumped by more than this factor
};

class InputResolver {
public:
    InputResolver() = default;
    ~InputResolver();
    InputResolver(const InputResolver&) = delete;
    InputResolver& operator=(const InputResolver&) = delete;

    // Root signature, PSO (D3DCompile cs_5_0) and the descriptor heap. Idempotent;
    // a failure is permanent (status() says why).
    bool init(ID3D12Device* device);
    bool ready() const;
    const char* status() const; // ASCII, never null

    // Releases every GPU object. GPU idle required (no submitted work may still
    // use the outputs, staging copies or the descriptor heap).
    void shutdown();

    // Records the resolve pass for one eye (0 = left) on cmd:
    //   - looks up the camera of (frame, eye) in camera_ring(); the previous
    //     camera is the one this eye was last resolved with (= the FSR history
    //     frame of that eye's context);
    //   - writes depth_texture(eye) (R32_FLOAT, reversed-Z) and
    //     motion_texture(eye) (R16G16_FLOAT pixels) at out_w x out_h;
    //   - fills `out` (resources + states + camera terms + reset hint).
    // Source formats: R32 / D32 / R32G8X24 / D32S8 / R24G8 / D24S8 / R16 / D16
    // families, typeless or typed (typed depth formats go through an owned
    // staging copy). The source is transitioned as needed and left in
    // depth.state. Outputs rest in NON_PIXEL_SHADER_RESOURCE.
    // Changes the command list's descriptor heaps, compute root signature and
    // PSO: REBIND after. Descriptor sets rotate through kDescriptorSets, so the
    // caller must not keep more than kDescriptorSets / 3 frames (two eyes each
    // and one borrow_object_motion) in flight.
    // Returns false (nothing recorded, out untouched) when not ready, the
    // camera is missing or the source is unusable; status() says why.
    // motion (optional): a tier 1 / tier 2 source for this eye's frame; null or
    // CAMERA_ONLY = the camera-only tier. EyeInputs::tier reports what was used
    // (an unusable motion source falls back to the camera tier, status() notes it).
    bool resolve_eye(ID3D12GraphicsCommandList* cmd, int eye, uint32_t frame, const DepthSource& depth,
                     uint32_t out_w, uint32_t out_h, EyeInputs& out, const MotionInput* motion = nullptr);

    // Object motion of the OTHER eye for an eye whose scene pass has no motion
    // vectors of its own (Native Stereo Fix right eye: its capture pass reuses
    // the left pass's pooled velocity / DLSS inputs). Call after resolve_eye()
    // of BOTH eyes for `frame` (same output size), before dst_eye's dispatch.
    // dst_eye must have been resolved on the camera tier, the other (source)
    // eye on tier 1 / 2. One thread per dst pixel:
    //   - its surface point (own depth) is projected into the source eye's view
    //     of the same frame (Cross = P_src * inverse(V_src) * V_dst);
    //   - the point counts as seen by the source eye when the source eye's
    //     depth at that texel agrees (kBorrowDepthTolerance, relative);
    //   - object motion there = the source eye's resolved vector minus the
    //     source eye's own camera term at that texel; when it is at least
    //     kBorrowMinObjectPx it is added to dst's camera term (which is exact
    //     for dst's own camera pair, so static pixels keep the camera tier's
    //     vectors and a moving object keeps its motion relative to the scene;
    //     the change of its disparity with depth is neglected).
    //   Occluded / off-screen / static points keep dst's camera term.
    // Rewrites motion_texture(dst_eye) and sets dst_inputs.tier to the source
    // eye's tier and dst_inputs.motion_from_other_eye. On the first frame after
    // a reset (an eye without a previous camera: that dispatch reads no
    // vectors) it only reports the tier, so the tier does not change one frame
    // later. Returns false (nothing recorded, dst_inputs untouched) when it
    // does not apply; borrow_status() says why. Same REBIND obligation as
    // resolve_eye; uses one descriptor set.
    bool borrow_object_motion(ID3D12GraphicsCommandList* cmd, int dst_eye, uint32_t frame, EyeInputs& dst_inputs);
    const char* borrow_status() const; // ASCII static string, never null
    static constexpr float kBorrowDepthTolerance = 0.05f;
    static constexpr float kBorrowMinObjectPx = 0.5f;

    // Forget the previous camera of eye (0/1, -1 = both): the next resolve has
    // reset_hint set and zero motion.
    void reset_eye(int eye = -1);
    void set_thresholds(const ResolveThresholds& t);

    ID3D12Resource* depth_texture(int eye) const;
    ID3D12Resource* motion_texture(int eye) const;

    static constexpr uint32_t kDescriptorSets = 24;
    // resolve: t0 depth, t1 motion source, u0 depth, u1 motion;
    // borrow: t0 dst depth, t1 source depth, t2 source motion, u0 dst motion
    static constexpr uint32_t kDescriptorsPerSet = 4;

private:
    struct EyeState {
        Microsoft::WRL::ComPtr<ID3D12Resource> depth_out{};
        Microsoft::WRL::ComPtr<ID3D12Resource> mv_out{};
        Microsoft::WRL::ComPtr<ID3D12Resource> stage{}; // typed-depth staging copy
        uint32_t w{0}, h{0};
        bool have_prev{false};
        CameraRecord prev{};
        double prev_speed_mps{-1.0}; // camera speed over the step before (< 0: unknown), for the cut test
        // The last resolve of this eye (borrow_object_motion): its frame, the
        // camera it used, whether it had a previous camera, the previous-camera
        // reprojection it gave the shader and the tier it wrote.
        bool last_valid{false};
        bool last_had_prev{false};
        uint32_t last_frame{0};
        CameraRecord last_cam{};
        float last_reproj[16]{};
        MotionTier last_tier{MotionTier::CAMERA_ONLY};
    };

    bool ensure_outputs(EyeState& e, uint32_t w, uint32_t h);
    void fail(const char* why); // status + throttled log
    // Replaced outputs / staging copies stay alive for kDescriptorSets more
    // resolves, so a frame still in flight never reads a released resource.
    void bury(Microsoft::WRL::ComPtr<ID3D12Resource>& r);
    void collect_graveyard();

    mutable std::mutex m_mtx{};
    ID3D12Device* m_device{nullptr}; // not owned
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_root_sig{};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso{};
    // borrow_object_motion (optional: a failure only disables that pass)
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_borrow_root_sig{};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_borrow_pso{};
    const char* m_borrow_status{"not used yet"};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_heap{};
    uint32_t m_descriptor_size{0};
    uint32_t m_set{0};
    bool m_attempted{false};
    bool m_ready{false};
    const char* m_status{"not initialised"};
    const char* m_last_fail_logged{nullptr};
    ResolveThresholds m_thresholds{};
    EyeState m_eye[2]{};
    std::vector<std::pair<uint64_t, Microsoft::WRL::ComPtr<ID3D12Resource>>> m_graveyard{};
    uint64_t m_resolves{0};
};

// --- Reprojected eye depth (Native Stereo Fix left eye) ---------------------------------
// Under the Native Stereo Fix both eyes render, but every depth source holds the
// right eye's depth at Present (the capture pass takes the same pooled depth after
// the primary pass); without a copy of the first pass the left eye has none.
// This pass builds one: the source eye's normalised depth (the resolver's
// depth_texture() of that eye: R32_FLOAT, reversed-Z, eye size) is reprojected into
// the other eye's view of the SAME frame, both cameras from camera_ring() (both
// views' own records). Forward splat, nearest surface wins
// (each source texel covers the destination pixel centres within +-0.55 px of its
// reprojected centre on its row, so sub-pixel disparity steps leave no cracks); then
// the disocclusion holes take the FARTHER of the nearest valid samples to the left
// and right on the same row (the background the other view reveals; kHoleSearch px at most,
// none found = sky). Output: R32_FLOAT reversed-Z at the eye size, resting in
// NON_PIXEL_SHADER_RESOURCE: a DepthSource for resolve_eye() of the target eye,
// whose camera-only motion vectors then come from it.
// Same conventions as InputResolver (Mat4 layout, h = (x/D, y/D, -1, 1/D) with
// 1/D = d / near: sky texels reproject as directions; output depth = d / w').
class DepthReprojector {
public:
    DepthReprojector() = default;
    ~DepthReprojector();
    DepthReprojector(const DepthReprojector&) = delete;
    DepthReprojector& operator=(const DepthReprojector&) = delete;

    static constexpr uint32_t kHoleSearch = 128;
    static constexpr uint32_t kDescriptorSets = 8;
    static constexpr uint32_t kDescriptorsPerSet = 3; // t0 source depth, u0 splat, u1 output depth

    // Root signature, three PSOs (D3DCompile cs_5_0) and the descriptor heap.
    // Idempotent; a failure is permanent (status() says why).
    bool init(ID3D12Device* device);
    bool ready() const;
    const char* status() const; // ASCII, never null
    // GPU idle required (no submitted work may still use the textures or heap).
    void shutdown();

    // Records the reprojection of src_depth (src_eye's normalised depth of frame,
    // eye size w x h, R32_FLOAT, in src_state; left in it) into dst_eye's view on
    // cmd. False (nothing recorded) when not ready, a camera record is missing or
    // the source is unusable; status() says why. Changes the descriptor heaps,
    // compute root signature and PSO: REBIND after. At most kDescriptorSets
    // frames in flight.
    bool reproject(ID3D12GraphicsCommandList* cmd, uint32_t frame, int src_eye, int dst_eye, ID3D12Resource* src_depth,
                   D3D12_RESOURCE_STATES src_state, uint32_t w, uint32_t h);

    // The last reprojection's output (NON_PIXEL_SHADER_RESOURCE), null before one.
    ID3D12Resource* output() const;
    uint64_t reprojections() const;

private:
    bool ensure_textures(uint32_t w, uint32_t h);
    void fail(const char* why);
    void bury(Microsoft::WRL::ComPtr<ID3D12Resource>& r);

    mutable std::mutex m_mtx{};
    ID3D12Device* m_device{nullptr}; // not owned
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_root_sig{};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_clear_pso{};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_splat_pso{};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_fill_pso{};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_heap{};
    uint32_t m_descriptor_size{0};
    uint32_t m_set{0};
    bool m_attempted{false};
    bool m_ready{false};
    const char* m_status{"not initialised"};
    const char* m_last_fail_logged{nullptr};
    Microsoft::WRL::ComPtr<ID3D12Resource> m_splat{};  // R32_UINT, UNORDERED_ACCESS at rest (internal)
    Microsoft::WRL::ComPtr<ID3D12Resource> m_out{};    // R32_FLOAT, NON_PIXEL_SHADER_RESOURCE at rest
    uint32_t m_w{0}, m_h{0};
    std::vector<std::pair<uint64_t, Microsoft::WRL::ComPtr<ID3D12Resource>>> m_graveyard{};
    uint64_t m_count{0};
};

} // namespace vrmod::flat3d::framegen
