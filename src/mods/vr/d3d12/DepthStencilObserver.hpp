#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <d3d12.h>
#include <wrl.h>

#include <hooks/D3D12Hook.hpp>

#include "DepthShape.hpp"

namespace d3d12 {
// API-level scene-depth capture that rides the D3D12Hook depth-stencil observer.
// It watches DSV creation and resource barriers, adopts the depth resource that
// matches the presentation extent (or, in a game that upscales, the same shape
// at its render resolution - DepthShape.hpp), and makes a self-contained shader-readable
// copy inside the game's own command list (state restored before the original
// barrier runs). No engine hook, so it sees depth allocated at any time
// (including at load) and is safe on titles where the engine render-target pool
// path is unsafe. Feeds Flat3D's "DSV Observer" depth source.
//
// Extracted from the former DIBR depth-capture path; the synthesis/reprojection
// half was dropped along with DIBR.
class DepthStencilCaptureObserver : public D3D12DepthStencilObserver {
public:
    DepthStencilCaptureObserver() = default;
    ~DepthStencilCaptureObserver() override;

    DepthStencilCaptureObserver(const DepthStencilCaptureObserver&) = delete;
    DepthStencilCaptureObserver& operator=(const DepthStencilCaptureObserver&) = delete;

    void reset();

    std::string depth_trace_summary() const;
    Microsoft::WRL::ComPtr<ID3D12Resource> captured_depth_snapshot() const;
    bool has_captured_depth() const;
    // Bumped by every verified capture (0 after a reset / resize). A consumer
    // that sees it unchanged since its previous frame holds an older snapshot.
    uint64_t captured_depth_generation() const;
    // Opening windows were seen, so snapshots hold the depth written THIS frame;
    // closing-window snapshots hold the previous frame's depth.
    bool captures_same_frame_depth() const {
        return m_opening_capture_seen.load(std::memory_order_acquire);
    }
    // Same-frame (opening-window) captures refresh the normal snapshot at most
    // this many times between consumer re-arms (each is a full depth copy): with
    // more windows per frame the snapshot holds an earlier one, not the last.
    static constexpr uint32_t kOpeningCapturesPerFrame = 4;
    // Two-window mode (Native Stereo Fix frame generation): the snapshot has to
    // be the frame's LAST window (the right eye's) even in a frame whose
    // windows cannot be split between the two scene passes, and such frames
    // take a window or two more than usual (Hogwarts Legacy: 4, at times 5).
    // The first pass's windows cost nothing once the split is known.
    static constexpr uint32_t kOpeningCapturesPerFrameTwoWindow = 8;
    uint32_t opening_captures_per_frame() const {
        return m_two_window.load(std::memory_order_acquire) ? kOpeningCapturesPerFrameTwoWindow
                                                            : kOpeningCapturesPerFrame;
    }

    // Match a DSV/RDG candidate against the presentation source extent: exactly
    // it, or half its width; when no such depth exists (the game upscales: DLSS,
    // TSR, FSR, a screen percentage) the same shape at a render resolution - see
    // DepthShape.hpp. eye_width: one view's width when the source holds two
    // views side by side, 0 when it is a single view.
    void set_depth_trace_expected_extent(uint32_t width, uint32_t height, uint32_t eye_width);
    void set_ue5_rdg_depth_capture_enabled(bool enabled);
    // A producer can present several matching depth transitions inside one
    // frame. Capture only the next verified window; the consumer re-arms this
    // after it has used the snapshot for a frame.
    void request_ue5_rdg_depth_capture();

    // Two-window capture (Flat3D frame generation, Native Stereo Fix). That
    // layout renders the pair as two full scene passes per frame - the primary
    // (left eye) first, then the capture pass (right eye) - and both take the
    // same pooled scene depth, so the normal snapshot ends up holding the RIGHT
    // eye. With this on, the same-frame (opening) depth windows of each frame
    // are counted; both passes run the same renderer, so a frame with 2k windows
    // is split at k, using the count of the previous frame that had any: the
    // last window of the first half (the left pass's finished depth) is copied
    // into the FIRST snapshot, the windows of the second half into the normal
    // snapshot (last one wins = the right eye). A frame is split only when its
    // reference count is even; the consumer trusts the split only when the
    // frame it reads had exactly 2k windows (two_window_frame()). Frame
    // boundaries are the consumer's re-arms (request_ue5_rdg_depth_capture,
    // once per present). Off (default): nothing is counted or copied extra.
    void set_two_window_capture(bool enabled);
    bool two_window_capture() const { return m_two_window.load(std::memory_order_acquire); }
    struct TwoWindowFrame {
        uint32_t windows{0};          // opening windows counted since the last re-arm
        uint32_t split{0};            // windows per pass used for them (0 = no split known)
        uint64_t first_generation{0}; // bumped by every first-half copy (0 after a reset / resize)
        uint64_t generation{0};       // captured_depth_generation()
        bool verified() const { return split != 0 && windows == split * 2; }
    };
    // The frame recorded since the last re-arm (read it BEFORE re-arming).
    TwoWindowFrame two_window_frame() const;
    // The first-pass (left eye) copy of the two-window mode, null until one was made.
    Microsoft::WRL::ComPtr<ID3D12Resource> captured_first_depth_snapshot() const;

    // The game's upscaler (DLSS EvaluateFeature) takes `resource` as its depth
    // input: it is the scene depth. Other depth targets of the same shape (UE's
    // CustomDepth) are then left alone - see depth_shape::SceneDepthPicker. Any
    // thread; identity only, the pointer is never dereferenced.
    // command_list: the list the upscaler's evaluate is recorded on (the
    // resource is shader-readable there). With it, a frame the windows gave
    // no copy for takes its copy here - see the definition.
    void note_scene_depth_hint(ID3D12Resource* resource, ID3D12GraphicsCommandList* command_list = nullptr);

    void on_depth_stencil_view_created(
        ID3D12Resource* resource,
        const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
        D3D12_CPU_DESCRIPTOR_HANDLE descriptor) override;
    void on_resource_barriers(
        ID3D12GraphicsCommandList* command_list,
        UINT count,
        const D3D12_RESOURCE_BARRIER* barriers) override;

private:
    using ComPtr = Microsoft::WRL::ComPtr<ID3D12Resource>;

    static DXGI_FORMAT depth_srv_format(DXGI_FORMAT format);

    bool ensure_captured_depth_locked(ID3D12Device* device, const D3D12_RESOURCE_DESC& source_desc, std::string& reason);
    bool ensure_first_depth_locked(ID3D12Device* device, const D3D12_RESOURCE_DESC& source_desc, std::string& reason);
    void retire_captured_depth_locked();
    void reset_two_window_locked(); // m_capture_mutex held
    depth_shape::Shape classify_locked(uint64_t width, uint32_t height) const;
    bool is_trace_candidate_compatible_locked(uintptr_t resource) const;
    // A capture window of the selected candidate: its shape may be captured now
    // (the adoption policy's verdict, which also records the window, then the
    // scene depth picker's).
    bool accept_candidate_window_locked(uintptr_t resource);
    // The picker's verdict for a capture window of a shape-compatible resource;
    // logs a refused resource once.
    bool pick_scene_depth_locked(uintptr_t resource, uint64_t width, uint32_t height);
    // Records the adopted shape; true when it changed (log_line is then set,
    // unless the change-log limit was reached).
    bool note_adopted_shape_locked(depth_shape::Shape shape, uint64_t width, uint32_t height,
                                   std::string& log_line);
    bool try_adopt_depth_candidate_from_barrier(
        ID3D12Resource* resource,
        UINT transition_subresource,
        uint32_t& selected_array_slice);
    // into_first: the two-window mode's first-pass copy instead of the normal one.
    bool capture_depth_before_restore_locked(
        ID3D12GraphicsCommandList* command_list,
        ID3D12Resource* source,
        D3D12_RESOURCE_STATES source_state,
        uint32_t source_array_slice,
        UINT source_transition_subresource,
        bool into_first = false);
    void refresh_depth_trace_candidate_locked();

    struct DepthTraceCandidate {
        uintptr_t resource{};
        uint64_t width{};
        uint32_t height{};
        DXGI_FORMAT resource_format{DXGI_FORMAT_UNKNOWN};
        D3D12_RESOURCE_FLAGS flags{D3D12_RESOURCE_FLAG_NONE};
        uint32_t sample_count{};
        DXGI_FORMAT view_format{DXGI_FORMAT_UNKNOWN};
        uint16_t array_size{};
        uint32_t array_slice{};
    };

    // Guards the traced-resource map, expected extent, and the trace summary.
    mutable std::mutex m_trace_mutex{};
    std::string m_capture_failure_reason{};
    std::unordered_map<uintptr_t, DepthTraceCandidate> m_traced_depth_resources{};
    std::string m_depth_trace_summary{"waiting for a DSV candidate"};
    uint64_t m_depth_trace_expected_width{};
    uint32_t m_depth_trace_expected_height{};
    uint32_t m_depth_trace_expected_eye_width{};
    // Exact before render-resolution shapes, the largest render-resolution one.
    depth_shape::AdoptionPolicy m_adoption{};
    // Among depth targets of the same shape: the scene depth (upscaler hint, else
    // depth windows per frame). Refused resources are logged once each.
    depth_shape::SceneDepthPicker m_picker{};
    uintptr_t m_picker_logged[8]{};
    uint32_t m_picker_logs{};
    bool m_picker_hint_logged{};
    depth_shape::Shape m_adopted_shape{depth_shape::Shape::NONE};
    uint64_t m_adopted_width{};
    uint32_t m_adopted_height{};
    uint32_t m_shape_change_logs{};
    bool m_barrier_discovery_logged{};
    std::atomic<uintptr_t> m_depth_trace_candidate{};
    std::atomic<uint32_t> m_depth_trace_candidate_array_slice{};
    std::atomic<uint32_t> m_depth_trace_last_state{D3D12_RESOURCE_STATE_COMMON};
    std::atomic<bool> m_ue5_rdg_depth_capture_enabled{false};
    std::atomic<bool> m_ue5_rdg_depth_capture_requested{false};
    // Opening windows (DEPTH_WRITE -> shader-read) snapshot the depth the engine
    // just wrote THIS frame; the closing window (shader-read -> DEPTH_WRITE) only
    // sees the previous frame's depth right before it is overwritten, which lags
    // the color by one frame. Prefer opening windows when the title has them,
    // refreshing up to a small budget per consumer re-arm.
    std::atomic<uint32_t> m_capture_opening_budget{};
    // The resource of this frame's newest copy (0: none since the re-arm).
    std::atomic<uintptr_t> m_frame_captured_resource{};
    // Paced [DepthObserver][frames] line: what each frame (consumer re-arm) got.
    // The f_ counters are per frame (taken at the re-arm), the others per line.
    std::atomic<uint32_t> m_f_captures{};        // copies made
    std::atomic<uint32_t> m_f_late{};            // ...of those, taken at the upscaler's evaluate
    std::atomic<uint32_t> m_f_windows{};         // same-frame depth windows of a scene-shaped depth
    std::atomic<uint32_t> m_f_not_upscaler{};    // ...refused: another resource is the upscaler's input
    std::atomic<uint32_t> m_f_fewer_windows{};   // ...refused: fewer windows than the busiest resource
    std::atomic<uint32_t> m_f_shape_refused{};   // ...refused by the shape adoption policy
    std::atomic<uint32_t> m_f_over_budget{};     // ...accepted but past the per-frame capture budget
    std::atomic<uint32_t> m_stat_switches{};     // captures from a different resource than the one before
    std::atomic<uintptr_t> m_stat_last_resource{};
    uint32_t m_stat_frames{};                    // re-arm thread only, like the rest below
    uint32_t m_stat_captured{};
    uint32_t m_stat_multi{};
    uint32_t m_stat_copies{};
    uint32_t m_stat_late{};
    uint32_t m_stat_no_window{};
    uint32_t m_stat_not_upscaler{};
    uint32_t m_stat_fewer_windows{};
    uint32_t m_stat_shape{};
    uint32_t m_stat_budget{};
    std::chrono::steady_clock::time_point m_stat_logged{};
    std::atomic<bool> m_opening_capture_seen{false};
    mutable std::mutex m_capture_mutex{};
    ComPtr m_captured_depth{};
    // A consumer may still have work in flight sampling the owned copy when a
    // resize or capture toggle replaces it. Retain replaced copies until reset()
    // (called only after the consumer has drained) rather than freeing mid-use.
    std::vector<ComPtr> m_retired_captured_depths{};
    uint64_t m_captured_depth_width{};
    uint32_t m_captured_depth_height{};
    DXGI_FORMAT m_captured_depth_format{DXGI_FORMAT_UNKNOWN};
    uint64_t m_captured_depth_generation{};
    bool m_capture_success_logged{};
    bool m_capture_failure_logged{};

    // Two-window mode (see set_two_window_capture). Window counts are atomics
    // (recording threads add, the consumer's re-arm rotates them); the copy and
    // its bookkeeping live under m_capture_mutex.
    std::atomic<bool> m_two_window{false};
    std::atomic<uint32_t> m_tw_windows{0};   // opening windows since the last re-arm
    std::atomic<uint32_t> m_tw_split{0};     // windows per pass for the frame being recorded
    uint32_t m_tw_reference{0};              // last non-zero frame count (consumer thread only)
    // What the frame's first windows were (resource, read state they opened to),
    // for the count-change line: which pass or target adds a window.
    static constexpr uint32_t kTwTraceWindows = 8;
    std::array<std::atomic<uintptr_t>, kTwTraceWindows> m_tw_trace_resource{};
    std::array<std::atomic<uint32_t>, kTwTraceWindows> m_tw_trace_state{};
    // Count-change log pacing (consumer thread only): a count that flips every
    // frame must not write a line per frame.
    uint32_t m_tw_change_logs{0};
    uint32_t m_tw_changes_unlogged{0};
    std::chrono::steady_clock::time_point m_tw_change_logged_at{};
    ComPtr m_first_depth{};
    uint64_t m_first_depth_width{};
    uint32_t m_first_depth_height{};
    DXGI_FORMAT m_first_depth_format{DXGI_FORMAT_UNKNOWN};
    uint64_t m_first_depth_generation{};
    bool m_two_window_logged{};
};
} // namespace d3d12
