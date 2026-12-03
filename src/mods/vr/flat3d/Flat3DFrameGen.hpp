#pragma once

// Per-eye AMD FSR 3.1 frame generation backend (Flat3D, D3D12 only).
//
// Two FSR frame generation contexts, one per eye, each with its own history and
// frame IDs, run in FSR's manual mode (NO_SWAPCHAIN_CONTEXT_NOTIFY): no FSR
// swapchain proxy, the caller owns presentation and pacing. One generated frame
// per dispatch: the temporal midpoint between the eye's previous dispatch and
// this one.
//
// Self-contained on purpose (D3D12 + the vendored FFX headers in the .cpp only,
// no UEVR / engine / ImGui includes) so tools/ffx-fg-harness compiles this exact
// file. The FFX headers stay out of this header: only Flat3DFrameGen.cpp needs
// dependencies/vendor/ffx-api on its include path.
//
// Loading: amd_fidelityfx_framegeneration_dx12.dll is loaded by FULL PATH from
// the directory passed to load() (the backend DLL's directory), or from its
// parent when that directory is the package's "modern" folder and holds no copy
// (the package ships one provider, at its root), and its five exports are
// resolved with GetProcAddress. The FFX loader DLL is never used: it
// resolves the provider by bare name, so a game's older copy would win (SDK 2.0.0
// rejects PrepareV2 and generation silently does nothing). The analytical 3.1.x
// provider is pinned with ffxOverrideVersion (id queried at runtime: the same DLL
// also carries the ML FG 4 provider, which RX 9000 picks by default).
//
// CALLER OBLIGATIONS (each one proven by the Phase 0 harness, see memory note
// uevr3d-fsr-fg-manual-mode-facts):
//   - The OUTPUT texture must be created with D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
//     (without it the device is removed). It must have a UAV-capable format:
//     typeless or a typed non-sRGB format; any of RGBA8, BGRA8, RGB10A2, RGBA16F,
//     R11G11B10F, and it may differ from the input format. dispatch_eye() refuses
//     an output without the UAV flag.
//   - The output ALPHA channel is garbage. Never read it (force 1 when sampling).
//   - The input color must not be read as sRGB: an sRGB-typed input breaks
//     generation. The color resource must be TYPELESS or a typed non-sRGB format;
//     the backend describes it to FFX as the matching UNORM / FLOAT format, which
//     is also the context's backBufferFormat. A fully typed *_UNORM_SRGB resource
//     cannot be re-viewed as UNORM, so dispatch_eye() refuses it: create the eye
//     copies with the typeless family when the engine's eye format is sRGB.
//     ensure() accepts any member of the family (typeless / UNORM / sRGB).
//   - dispatch_eye() changes the command list's descriptor heaps, compute root
//     signature and pipeline state (FFX binds its own and does not restore them).
//     REBIND heaps, root signatures and PSO after every dispatch_eye().
//   - cameraFar must never be 0 (3.5x the error). EyeInputs::camera_far must be a
//     finite value well above camera_near even though the depth is infinite.
//   - Depth is reversed-Z with an infinite far plane (contexts are created with
//     ENABLE_DEPTH_INVERTED | ENABLE_DEPTH_INFINITE). Motion vectors are
//     previous minus current, +y down, either pixels with scale (1,1) or UV with
//     scale = render size, at render size (no display-resolution flag, no jitter).
//   - Configure + PrepareV2 + Dispatch are all required every frame per context
//     with the same frame ID (dispatch_eye does all three; skipping Configure turns
//     every frame into a reset, skipping Prepare dispatches garbage).
//   - GPU IDLE: shutdown(), the destructor and an ensure() that recreates the
//     contexts (size / format / transfer change, see needs_recreate()) destroy FFX
//     contexts and their internal resources. The caller must guarantee that no
//     submitted GPU work still references them (wait for the frames that ran
//     dispatch_eye to complete) BEFORE calling.
//
// Threading: every public method takes one internal mutex (FFX requires one
// around create / destroy / dispatch). In UEVR all calls come from the
// present / render thread.
//
// Error latch: any FFX return code other than OK (create, configure, prepare,
// dispatch, query of a live context) latches the session: available() turns
// false, status() names the call and code, and dispatch_eye() refuses until the
// process restarts. The contexts stay alive until shutdown() (destroying them
// from inside dispatch_eye would not be GPU-idle safe).

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include <d3d12.h>

namespace vrmod::flat3d::framegen {

// --- tiny logging shim (shared with Flat3DFrameGenInputs) ---------------------
// UEVR routes this to spdlog with set_log_sink(); the default sink is
// OutputDebugStringA. Messages are plain ASCII, one line, no trailing newline.
enum class LogLevel : uint8_t { INFO = 0, WARN, ERR };
using LogSink = void (*)(LogLevel level, const char* message);
void set_log_sink(LogSink sink); // nullptr restores the default
void log_message(LogLevel level, const char* fmt, ...);

// Video memory of the adapter the device runs on (DXGI local segment group: the
// dedicated VRAM of a discrete GPU). budget = what the OS currently lets this
// process commit before it starts demoting memory (paging, stutter); usage =
// what the process has committed. valid = false when DXGI gives no answer.
// One adapter lookup per device, then a single cheap query per call.
struct VideoMemory {
    bool valid{false};
    uint64_t budget{0};
    uint64_t usage{0};
};
VideoMemory query_video_memory(ID3D12Device* device);

// Transfer function of the eye color the contexts interpolate. Anything but SRGB
// creates the contexts with ENABLE_HIGH_DYNAMIC_RANGE.
enum class ColorTransfer : uint8_t { SRGB = 0, PQ, SCRGB };

// Which motion vector source produced EyeInputs::motion_vectors.
enum class MotionTier : uint8_t {
    CAMERA_ONLY = 0, // depth reprojection with the eye's camera pair (always available)
    UE_VELOCITY,     // UE velocity buffer + camera reprojection (Flat3DFrameGenInputs harvest + decode)
    DLSS_INPUTS,     // the game's DLSS motion vectors (NGX hook copy, resampled to the eye size)
};

// Per-eye inputs for one dispatch. Flat3DFrameGenInputs fills it (camera-only
// tier); any producer must honour the conventions in the header comment.
struct EyeInputs {
    ID3D12Resource* depth{nullptr};                     // reversed-Z, infinite far, render size
    D3D12_RESOURCE_STATES depth_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    ID3D12Resource* motion_vectors{nullptr};            // previous - current, +y down
    D3D12_RESOURCE_STATES motion_vectors_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    float motion_vector_scale[2]{1.0f, 1.0f};           // (1,1) = pixels; render size = UV
    uint32_t render_width{0};                           // depth / motion vector size (<= eye size)
    uint32_t render_height{0};
    float camera_near{0.1f};                            // view-space units (metres from the inputs module)
    float camera_far{10000.0f};                         // finite and >> near, never 0
    float fov_vertical{1.0f};                           // radians
    float view_space_to_meters{1.0f};
    float frame_time_delta_ms{1000.0f / 60.0f};
    float camera_position[3]{};                         // world space, same units as near/far
    float camera_up[3]{0.0f, 1.0f, 0.0f};
    float camera_right[3]{1.0f, 0.0f, 0.0f};
    float camera_forward[3]{0.0f, 0.0f, -1.0f};
    bool reset_hint{false};                             // no previous camera, or the camera jumped
    MotionTier tier{MotionTier::CAMERA_ONLY};
    // The tier's object motion was taken from the other eye's vectors through
    // depth (InputResolver::borrow_object_motion); tier names that eye's tier.
    bool motion_from_other_eye{false};
    uint32_t frame{0};                                  // engine frame the inputs describe (informational)
};

class Backend {
public:
    Backend();
    ~Backend(); // destroys live contexts: same GPU-idle requirement as shutdown()
    Backend(const Backend&) = delete;
    Backend& operator=(const Backend&) = delete;

    // Loads amd_fidelityfx_framegeneration_dx12.dll by full path from dll_dir
    // (or from the package root above a "modern" dll_dir, see provider_dir_for)
    // and resolves its exports. The first call decides; later calls return the same
    // result. The module is never unloaded (FreeLibrary of a D3D12 provider with
    // possible in-flight work is not safe).
    bool load(const wchar_t* dll_dir);

    // Loaded, exports resolved, no latched error.
    bool available() const;
    // One-line ASCII state: "ready", "not loaded", "provider DLL not found: ...",
    // "FSR error latched: ...". Never empty.
    std::string status() const;
    // Provider name from the FFX version query ("3.1.6"), empty before the first
    // context exists.
    std::string provider_version() const;

    // Creates both contexts, or destroys and recreates them when the device, eye
    // size, color format or transfer changed (call needs_recreate() first and
    // wait for the GPU when it says yes). color_format is the eye color texture's
    // format (typeless / sRGB are mapped to the typed UNORM / FLOAT format).
    // Cheap when nothing changed. Returns false when unavailable or creation
    // failed (latched).
    bool ensure(ID3D12Device* device, uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT color_format,
                ColorTransfer transfer);
    bool needs_recreate(ID3D12Device* device, uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT color_format,
                        ColorTransfer transfer) const;
    bool has_contexts() const;

    // Records Configure + PrepareV2 + Dispatch for one eye (0 = left) on cmd.
    // color: this frame's scene color for the eye (eye size, the ensure() format
    // family) in color_state; output: the generated eye (see obligations) in
    // output_state. Every resource is left in the state it came in (FFX
    // transitions and restores; states FFX cannot express are bridged here).
    // The effective reset is reset || request_reset() || in.reset_hint; a reset
    // dispatch outputs a copy of color. Returns false (nothing recorded) when
    // unavailable or an argument is invalid; FFX errors latch.
    // REBIND descriptor heaps / root signature / PSO afterwards.
    bool dispatch_eye(ID3D12GraphicsCommandList* cmd, int eye, ID3D12Resource* color,
                      D3D12_RESOURCE_STATES color_state, ID3D12Resource* output,
                      D3D12_RESOURCE_STATES output_state, const EyeInputs& in, bool reset);
    // Whether the last dispatch of this eye ran as a reset (output = current).
    bool last_dispatch_was_reset(int eye) const;

    // Makes the next dispatch of eye (0/1, or -1 = both) a reset.
    void request_reset(int eye = -1);

    // Destroys both contexts (GPU idle required, see header). Keeps the DLL
    // loaded and the error latch; ensure() creates them again.
    void shutdown();

    // HDR luminance range (nits) passed with PQ / scRGB input, with every
    // dispatch (no context recreation). Default kDefaultMinNits..kDefaultMaxNits.
    static constexpr float kDefaultMinNits = 0.0001f;
    static constexpr float kDefaultMaxNits = 1000.0f;
    void set_luminance_range(float min_nits, float max_nits);
    // FSR's debug view in the generated output (FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW).
    void set_debug_view(bool on);

    // FFX memory query of the eye's context (bytes, 0 = no context).
    uint64_t context_memory_bytes(int eye) const;
    // What both contexts were expected to take when they were last created
    // (bytes; the provider's own estimate, else a fit of measured sizes), and
    // the video memory headroom (budget - usage) at that moment, 0 when DXGI
    // gave none. ensure() logs both and warns when the headroom was smaller;
    // it creates the contexts either way (the budget is advisory: an engine
    // that fills it with streamed textures gives memory back under pressure).
    uint64_t estimated_memory_bytes() const;
    uint64_t headroom_at_create_bytes() const;
    // Frame ID the next dispatch of eye will use (rises by exactly one per
    // dispatch, back to 0 when the contexts are recreated).
    uint64_t next_frame_id(int eye) const;

    struct Stats {
        uint64_t dispatches[2]{};
        uint64_t resets[2]{};
        uint32_t creates{0};      // successful context (re)creations, both eyes = 1
        double last_create_ms{0}; // CPU time of the last ensure() that created contexts
    };
    Stats stats() const;

private:
    struct Impl; // FFX structs and function table, kept out of this header

    mutable std::mutex m_mtx{};
    std::unique_ptr<Impl> m_impl;
};

} // namespace vrmod::flat3d::framegen
