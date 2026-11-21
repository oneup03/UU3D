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

#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "Flat3DFrameGen.hpp"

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
    float max_translation_m{2.0f};  // camera moved further than this between the eye's frames -> reset hint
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
    // caller must not keep more than kDescriptorSets / 2 frames (two eyes each)
    // in flight.
    // Returns false (nothing recorded, out untouched) when not ready, the
    // camera is missing or the source is unusable; status() says why.
    bool resolve_eye(ID3D12GraphicsCommandList* cmd, int eye, uint32_t frame, const DepthSource& depth,
                     uint32_t out_w, uint32_t out_h, EyeInputs& out);

    // Forget the previous camera of eye (0/1, -1 = both): the next resolve has
    // reset_hint set and zero motion.
    void reset_eye(int eye = -1);
    void set_thresholds(const ResolveThresholds& t);

    ID3D12Resource* depth_texture(int eye) const;
    ID3D12Resource* motion_texture(int eye) const;

    static constexpr uint32_t kDescriptorSets = 16;

    // EXTENSION POINTS (plan "Inputs", not implemented): tier 2 (UE velocity +
    // camera reprojection) and tier 1 (DLSS motion vectors, crop of the
    // double-wide subrect) add a velocity / motion-vector SRV to the root
    // signature's table and a mode constant; resolve_eye() then takes the tier
    // and the extra source, and EyeInputs::tier reports it. In AFR-family
    // modes those tiers are trusted only while the ghosting fix is active.

private:
    struct EyeState {
        Microsoft::WRL::ComPtr<ID3D12Resource> depth_out{};
        Microsoft::WRL::ComPtr<ID3D12Resource> mv_out{};
        Microsoft::WRL::ComPtr<ID3D12Resource> stage{}; // typed-depth staging copy
        uint32_t w{0}, h{0};
        bool have_prev{false};
        CameraRecord prev{};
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

} // namespace vrmod::flat3d::framegen
