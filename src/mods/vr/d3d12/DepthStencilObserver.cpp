// DepthStencilCaptureObserver — API-level scene-depth capture for Flat3D's
// "DSV Observer" depth source. Extracted verbatim from the former DIBR
// depth-capture path (the DIBR synthesis half was dropped). Watches DSV
// creation and resource barriers via the D3D12Hook observer and makes a
// self-contained shader-readable copy of the matching scene depth.

#include "DepthStencilObserver.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include <spdlog/spdlog.h>

namespace {
uint32_t dsv_array_slice(const D3D12_DEPTH_STENCIL_VIEW_DESC* desc) {
    if (desc == nullptr) {
        return 0;
    }

    switch (desc->ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
        return desc->Texture2DArray.FirstArraySlice;
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
        return desc->Texture2DMSArray.FirstArraySlice;
    default:
        return 0;
    }
}

constexpr auto CAPTURED_DEPTH_SHADER_READ =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// UE commonly finishes depth in more than one write pass (prepass + base pass).
// Each opening-window capture is a full depth copy, so bound the refreshes
// between consumer re-arms; the last one before Present wins.
} // namespace

namespace d3d12 {
DepthStencilCaptureObserver::~DepthStencilCaptureObserver() {
    reset();
}

void DepthStencilCaptureObserver::reset() {
    {
        std::scoped_lock _{m_capture_mutex};
        // reset() only runs after the owning component has drained any consumer
        // (or at destruction), so the retired copies can be freed here.
        m_captured_depth.Reset();
        m_retired_captured_depths.clear();
        m_captured_depth_width = 0;
        m_captured_depth_height = 0;
        m_captured_depth_format = DXGI_FORMAT_UNKNOWN;
        m_captured_depth_generation = 0;
        m_capture_success_logged = false;
        m_capture_failure_logged = false;
        m_capture_failure_reason.clear();
        m_first_depth.Reset();
        m_first_depth_width = 0;
        m_first_depth_height = 0;
        m_first_depth_format = DXGI_FORMAT_UNKNOWN;
        m_first_depth_generation = 0;
        m_tw_windows.store(0, std::memory_order_release);
        m_tw_split.store(0, std::memory_order_release);
        m_tw_reference = 0;
        m_two_window_logged = false;
    }
    m_two_window.store(false, std::memory_order_release);
    m_capture_opening_budget.store(0, std::memory_order_release);
    m_opening_capture_seen.store(false, std::memory_order_release);
    {
        std::scoped_lock _{m_trace_mutex};
        m_traced_depth_resources.clear();
        m_depth_trace_summary = "waiting for a DSV candidate";
        m_depth_trace_expected_width = 0;
        m_depth_trace_expected_height = 0;
        m_depth_trace_expected_eye_width = 0;
        m_adoption = {};
        m_picker.reset();
        for (auto& k : m_picker_logged) {
            k = 0;
        }
        m_picker_logs = 0;
        m_picker_hint_logged = false;
        m_adopted_shape = depth_shape::Shape::NONE;
        m_adopted_width = 0;
        m_adopted_height = 0;
        m_shape_change_logs = 0;
        m_barrier_discovery_logged = false;
    }
    m_depth_trace_candidate.store(0, std::memory_order_release);
    m_depth_trace_candidate_array_slice.store(0, std::memory_order_release);
    m_depth_trace_last_state.store(D3D12_RESOURCE_STATE_COMMON, std::memory_order_release);
    m_ue5_rdg_depth_capture_enabled.store(false, std::memory_order_release);
    m_ue5_rdg_depth_capture_requested.store(false, std::memory_order_release);
}

std::string DepthStencilCaptureObserver::depth_trace_summary() const {
    std::scoped_lock _{m_trace_mutex};
    return m_depth_trace_summary;
}

void DepthStencilCaptureObserver::set_depth_trace_expected_extent(uint32_t width, uint32_t height, uint32_t eye_width) {
    if (width == 0 || height == 0) {
        return;
    }

    bool changed{};
    {
        std::scoped_lock _{m_trace_mutex};
        if (m_depth_trace_expected_width == width && m_depth_trace_expected_height == height &&
            m_depth_trace_expected_eye_width == eye_width) {
            return;
        }

        m_depth_trace_expected_width = width;
        m_depth_trace_expected_height = height;
        m_depth_trace_expected_eye_width = eye_width;
        // A new extent re-learns which shape (exact or render resolution) and
        // which render-resolution size this game's scene depth has.
        m_adoption = {};
        m_adopted_shape = depth_shape::Shape::NONE;
        m_adopted_width = 0;
        m_adopted_height = 0;
        m_barrier_discovery_logged = false;
        refresh_depth_trace_candidate_locked();
        changed = true;
    }

    if (changed) {
        // A resize invalidates both the selected DSV shape and the persistent
        // copy. Do not reuse a previous map's depth after a resize.
        std::scoped_lock _{m_capture_mutex};
        retire_captured_depth_locked();
        m_captured_depth_width = 0;
        m_captured_depth_height = 0;
        m_captured_depth_format = DXGI_FORMAT_UNKNOWN;
        m_captured_depth_generation = 0;
        m_capture_success_logged = false;
        m_capture_failure_logged = false;
        m_capture_failure_reason.clear();
        reset_two_window_locked();
        m_ue5_rdg_depth_capture_requested.store(
            m_ue5_rdg_depth_capture_enabled.load(std::memory_order_acquire),
            std::memory_order_release);
        // A new map/mode can change the depth transition shape; re-learn
        // whether same-frame opening windows exist for this source.
        m_capture_opening_budget.store(0, std::memory_order_release);
        m_opening_capture_seen.store(false, std::memory_order_release);
        SPDLOG_INFO("[DepthObserver][RDG trace] presentation source is {}x{} (eye width {}); accepting matching "
                    "full-size or per-eye DSV depth, or the same shape at a render resolution (DLSS, TSR, FSR, "
                    "screen percentage) when no display-size depth takes a depth window for {} frames",
                    width, height, eye_width, depth_shape::AdoptionPolicy::kExactGraceFrames);
    }
}

void DepthStencilCaptureObserver::set_ue5_rdg_depth_capture_enabled(bool enabled) {
    const auto previous = m_ue5_rdg_depth_capture_enabled.exchange(enabled, std::memory_order_acq_rel);
    if (previous == enabled) {
        return;
    }

    if (!enabled) {
        m_ue5_rdg_depth_capture_requested.store(false, std::memory_order_release);
        m_capture_opening_budget.store(0, std::memory_order_release);
        m_opening_capture_seen.store(false, std::memory_order_release);
        std::scoped_lock _{m_capture_mutex};
        retire_captured_depth_locked();
        m_captured_depth_width = 0;
        m_captured_depth_height = 0;
        m_captured_depth_format = DXGI_FORMAT_UNKNOWN;
        m_captured_depth_generation = 0;
        m_capture_success_logged = false;
        m_capture_failure_logged = false;
        m_capture_failure_reason.clear();
        reset_two_window_locked();
        SPDLOG_INFO("[DepthObserver][DSV/RDG capture] disabled; released the owned depth copy");
        return;
    }

    m_ue5_rdg_depth_capture_requested.store(true, std::memory_order_release);
    m_capture_opening_budget.store(opening_captures_per_frame(), std::memory_order_release);
    SPDLOG_INFO("[DepthObserver][DSV/RDG capture] enabled; pacing capture to one verified depth copy per re-arm");
}

void DepthStencilCaptureObserver::request_ue5_rdg_depth_capture() {
    if (m_ue5_rdg_depth_capture_enabled.load(std::memory_order_acquire)) {
        if (m_two_window.load(std::memory_order_acquire)) {
            // Frame boundary: the windows counted since the last re-arm become the
            // reference for the next frame's split. Present-only frames (no scene
            // rendered) count none and leave the reference alone.
            const auto windows = m_tw_windows.exchange(0, std::memory_order_acq_rel);
            if (windows != 0 && windows != m_tw_reference) {
                // The first changes one by one, then at most a line a second:
                // the count can flip every frame while the camera moves.
                const auto now = std::chrono::steady_clock::now();
                if (m_tw_change_logs < 12 || now - m_tw_change_logged_at >= std::chrono::seconds(1)) {
                    std::string trace{};
                    for (uint32_t i = 0; i < windows && i < kTwTraceWindows; ++i) {
                        char entry[48]{};
                        std::snprintf(entry, sizeof(entry), "%s0x%llX>0x%X", i == 0 ? "" : " ",
                                      (unsigned long long)m_tw_trace_resource[i].load(std::memory_order_relaxed),
                                      m_tw_trace_state[i].load(std::memory_order_relaxed));
                        trace += entry;
                    }
                    SPDLOG_INFO("[DepthObserver][two-window] {} same-frame depth windows per frame (was {}){} | "
                                "windows (resource>read state): {} | {} other changes since the last line",
                                windows, m_tw_reference,
                                (windows % 2) == 0 ? "; splitting them between the two scene passes"
                                                   : "; odd count - no split (the passes differ)",
                                trace, m_tw_changes_unlogged);
                    ++m_tw_change_logs;
                    m_tw_changes_unlogged = 0;
                    m_tw_change_logged_at = now;
                } else {
                    ++m_tw_changes_unlogged;
                }
                m_tw_reference = windows;
            }
            const auto split = (m_tw_reference >= 2 && (m_tw_reference % 2) == 0) ? m_tw_reference / 2 : 0u;
            m_tw_split.store(split, std::memory_order_release);
        }
        {
            // Per frame: did the consumer get a new depth copy, and if not, why.
            // A frame with no copy leaves the consumer on the previous frame's
            // depth (the other eye's under Alternating / Synchronized Sequential).
            const auto captures = m_f_captures.exchange(0, std::memory_order_acq_rel);
            m_stat_late += m_f_late.exchange(0, std::memory_order_acq_rel);
            m_frame_captured_resource.store(0, std::memory_order_release);
            const auto windows = m_f_windows.exchange(0, std::memory_order_acq_rel);
            const auto not_upscaler = m_f_not_upscaler.exchange(0, std::memory_order_acq_rel);
            const auto fewer = m_f_fewer_windows.exchange(0, std::memory_order_acq_rel);
            const auto shape = m_f_shape_refused.exchange(0, std::memory_order_acq_rel);
            const auto budget = m_f_over_budget.exchange(0, std::memory_order_acq_rel);
            ++m_stat_frames;
            m_stat_copies += captures;
            if (captures != 0) {
                ++m_stat_captured;
                m_stat_multi += captures > 1 ? 1 : 0;
            } else if (windows == 0) {
                ++m_stat_no_window;
            } else if (not_upscaler != 0) {
                ++m_stat_not_upscaler;
            } else if (fewer != 0) {
                ++m_stat_fewer_windows;
            } else if (shape != 0) {
                ++m_stat_shape;
            } else if (budget != 0) {
                ++m_stat_budget;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - m_stat_logged >= std::chrono::seconds(5)) {
                m_stat_logged = now;
                if (m_stat_captured != 0 && (m_stat_captured != m_stat_frames || m_stat_late != 0)) {
                    SPDLOG_INFO("[DepthObserver][frames] frames={} with a new depth copy={} (more than one copy={}, copies={}, "
                                "taken at the upscaler={}) "
                                "without={} (no depth window={} refused as not the upscaler's input={} refused for fewer "
                                "windows={} refused by shape={} over the capture budget={}) resource switches={}",
                                m_stat_frames, m_stat_captured, m_stat_multi, m_stat_copies, m_stat_late,
                                m_stat_frames - m_stat_captured, m_stat_no_window, m_stat_not_upscaler,
                                m_stat_fewer_windows, m_stat_shape, m_stat_budget,
                                m_stat_switches.load(std::memory_order_relaxed));
                }
                m_stat_frames = m_stat_captured = m_stat_multi = m_stat_copies = m_stat_late = 0;
                m_stat_no_window = m_stat_not_upscaler = m_stat_fewer_windows = m_stat_shape = m_stat_budget = 0;
                m_stat_switches.store(0, std::memory_order_relaxed);
            }
        }
        {
            std::scoped_lock _{m_trace_mutex};
            m_adoption.end_frame();
            m_picker.end_frame();
        }
        m_ue5_rdg_depth_capture_requested.store(true, std::memory_order_release);
        m_capture_opening_budget.store(opening_captures_per_frame(), std::memory_order_release);
    }
}

void DepthStencilCaptureObserver::set_two_window_capture(bool enabled) {
    const auto previous = m_two_window.exchange(enabled, std::memory_order_acq_rel);
    if (previous == enabled) {
        return;
    }
    {
        std::scoped_lock _{m_capture_mutex};
        reset_two_window_locked();
    }
    SPDLOG_INFO("[DepthObserver][two-window] {}", enabled
        ? "on: counting same-frame depth windows to split the two scene passes (Native Stereo Fix)"
        : "off");
}

void DepthStencilCaptureObserver::reset_two_window_locked() {
    if (m_first_depth != nullptr) {
        // A consumer may still sample it (see m_retired_captured_depths).
        m_retired_captured_depths.emplace_back(std::move(m_first_depth));
    }
    m_first_depth_width = 0;
    m_first_depth_height = 0;
    m_first_depth_format = DXGI_FORMAT_UNKNOWN;
    m_first_depth_generation = 0;
    m_tw_windows.store(0, std::memory_order_release);
    m_tw_split.store(0, std::memory_order_release);
    m_tw_reference = 0;
    m_tw_change_logs = 0;
    m_tw_changes_unlogged = 0;
}

DepthStencilCaptureObserver::TwoWindowFrame DepthStencilCaptureObserver::two_window_frame() const {
    TwoWindowFrame f{};
    f.windows = m_tw_windows.load(std::memory_order_acquire);
    f.split = m_tw_split.load(std::memory_order_acquire);
    std::scoped_lock _{m_capture_mutex};
    f.first_generation = m_first_depth_generation;
    f.generation = m_captured_depth_generation;
    return f;
}

Microsoft::WRL::ComPtr<ID3D12Resource> DepthStencilCaptureObserver::captured_first_depth_snapshot() const {
    std::scoped_lock _{m_capture_mutex};
    return m_first_depth;
}

void DepthStencilCaptureObserver::retire_captured_depth_locked() {
    if (m_captured_depth != nullptr) {
        m_retired_captured_depths.emplace_back(std::move(m_captured_depth));
    }
}

Microsoft::WRL::ComPtr<ID3D12Resource> DepthStencilCaptureObserver::captured_depth_snapshot() const {
    std::scoped_lock _{m_capture_mutex};
    return m_captured_depth;
}

bool DepthStencilCaptureObserver::has_captured_depth() const {
    std::scoped_lock _{m_capture_mutex};
    return m_captured_depth != nullptr;
}

uint64_t DepthStencilCaptureObserver::captured_depth_generation() const {
    std::scoped_lock _{m_capture_mutex};
    return m_captured_depth_generation;
}

void DepthStencilCaptureObserver::refresh_depth_trace_candidate_locked() {
    // Once a live barrier has identified the rotating RDG depth pool, its
    // transition is more authoritative than later descriptor creation. Keep
    // the UI summary stable and let the barrier callback follow the active
    // resource internally.
    if (m_barrier_discovery_logged) {
        return;
    }

    uintptr_t selected{};
    const DepthTraceCandidate* selected_candidate{};
    enum class MatchKind : uint8_t {
        None,
        Fallback,
        Scaled,
        Eye,
        Full,
    } match_kind{MatchKind::None};
    uint64_t fallback_area{};
    uint64_t scaled_area{};

    for (const auto& [resource, candidate] : m_traced_depth_resources) {
        if (candidate.sample_count != 1 ||
            depth_srv_format(candidate.resource_format) == DXGI_FORMAT_UNKNOWN) {
            continue;
        }

        const auto shape = classify_locked(candidate.width, candidate.height);
        if (shape == depth_shape::Shape::FULL) {
            selected = resource;
            selected_candidate = &candidate;
            match_kind = MatchKind::Full;
            break;
        }

        // UE5.4+ RDG commonly keeps SceneDepthZ as a two-slice texture array:
        // the scene colour is packed stereo, but each DSV is one eye wide.
        // That is the intended depth source, not an arbitrary fallback.
        if (shape == depth_shape::Shape::EYE && candidate.array_size >= 1) {
            if (match_kind != MatchKind::Eye || candidate.array_size > selected_candidate->array_size) {
                selected = resource;
                selected_candidate = &candidate;
                match_kind = MatchKind::Eye;
            }
            continue;
        }

        const auto area = candidate.width * candidate.height;
        // Render-resolution depth (the game upscales): the largest such shape.
        // Its capture windows still go through the adoption policy.
        if (depth_shape::is_scaled(shape)) {
            if (match_kind < MatchKind::Scaled || (match_kind == MatchKind::Scaled && area > scaled_area)) {
                scaled_area = area;
                selected = resource;
                selected_candidate = &candidate;
                match_kind = MatchKind::Scaled;
            }
            continue;
        }

        if (match_kind == MatchKind::None && area > fallback_area) {
            fallback_area = area;
            selected = resource;
            selected_candidate = &candidate;
            match_kind = MatchKind::Fallback;
        }
    }

    const auto previous = m_depth_trace_candidate.exchange(selected, std::memory_order_acq_rel);
    if (selected == 0) {
        m_depth_trace_summary = "no exact DSV match for scene " +
            std::to_string(m_depth_trace_expected_width) + "x" +
            std::to_string(m_depth_trace_expected_height);
        return;
    }

    if (selected != previous && selected_candidate != nullptr) {
        m_depth_trace_candidate_array_slice.store(selected_candidate->array_slice, std::memory_order_release);
        m_ue5_rdg_depth_capture_requested.store(
            m_ue5_rdg_depth_capture_enabled.load(std::memory_order_acquire),
            std::memory_order_release);
        std::ostringstream summary{};
        summary << "selected DSV 0x" << std::hex << std::uppercase << selected << std::dec
                << " for scene " << m_depth_trace_expected_width << "x" << m_depth_trace_expected_height
                << (match_kind == MatchKind::Full ? " (full-size exact)" :
                    match_kind == MatchKind::Eye ? " (per-eye exact)" :
                    match_kind == MatchKind::Scaled ? " (render resolution)" :
                    " (largest fallback; not adoptable yet)")
                << " candidate=" << selected_candidate->width << "x" << selected_candidate->height
                << " format=" << static_cast<uint32_t>(selected_candidate->resource_format)
                << " view_format=" << static_cast<uint32_t>(selected_candidate->view_format)
                << " array=" << selected_candidate->array_size
                << " slice=" << selected_candidate->array_slice
                << "; waiting for final resource state";
        m_depth_trace_summary = summary.str();
        m_depth_trace_last_state.store(D3D12_RESOURCE_STATE_COMMON, std::memory_order_release);
        SPDLOG_INFO("[DepthObserver][RDG trace] {}", m_depth_trace_summary);
    }
}

depth_shape::Shape DepthStencilCaptureObserver::classify_locked(uint64_t width, uint32_t height) const {
    return depth_shape::classify(width, height, m_depth_trace_expected_width, m_depth_trace_expected_height,
                                 m_depth_trace_expected_eye_width);
}

bool DepthStencilCaptureObserver::is_trace_candidate_compatible_locked(uintptr_t resource) const {
    const auto it = m_traced_depth_resources.find(resource);
    if (it == m_traced_depth_resources.end() ||
        it->second.sample_count != 1 ||
        depth_srv_format(it->second.resource_format) == DXGI_FORMAT_UNKNOWN ||
        m_depth_trace_expected_width == 0 ||
        m_depth_trace_expected_height == 0) {
        return false;
    }

    return classify_locked(it->second.width, it->second.height) != depth_shape::Shape::NONE;
}

bool DepthStencilCaptureObserver::accept_candidate_window_locked(uintptr_t resource) {
    if (!is_trace_candidate_compatible_locked(resource)) {
        return false;
    }
    const auto& candidate = m_traced_depth_resources.find(resource)->second;
    m_f_windows.fetch_add(1, std::memory_order_relaxed);
    if (!m_adoption.on_window(classify_locked(candidate.width, candidate.height), candidate.width,
                              candidate.height)) {
        m_f_shape_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return pick_scene_depth_locked(resource, candidate.width, candidate.height);
}

bool DepthStencilCaptureObserver::pick_scene_depth_locked(uintptr_t resource, uint64_t width, uint32_t height) {
    using Verdict = depth_shape::SceneDepthPicker::Verdict;
    const auto verdict = m_picker.on_window(resource);
    if (verdict == Verdict::ACCEPT) {
        return true;
    }
    (verdict == Verdict::NOT_UPSCALER_INPUT ? m_f_not_upscaler : m_f_fewer_windows)
        .fetch_add(1, std::memory_order_relaxed);
    // One line per refused resource (a handful at most: the log names them all).
    bool logged = false;
    for (const auto k : m_picker_logged) {
        logged = logged || k == resource;
    }
    if (!logged && m_picker_logs < std::size(m_picker_logged)) {
        m_picker_logged[m_picker_logs++] = resource;
        if (verdict == Verdict::NOT_UPSCALER_INPUT) {
            SPDLOG_INFO("[DepthObserver][scene-depth] ignoring depth 0x{:X} ({}x{}): same shape as the scene depth, but "
                        "the game's upscaler takes 0x{:X} as its depth input (a side target such as CustomDepth)",
                        resource, width, height, m_picker.hinted_resource());
        } else {
            SPDLOG_INFO("[DepthObserver][scene-depth] ignoring depth 0x{:X} ({}x{}): same shape as the scene depth, but "
                        "it takes fewer depth windows per frame than another one (a side target such as CustomDepth)",
                        resource, width, height);
        }
    }
    return false;
}

void DepthStencilCaptureObserver::note_scene_depth_hint(ID3D12Resource* resource,
                                                        ID3D12GraphicsCommandList* command_list) {
    if (resource == nullptr || !m_ue5_rdg_depth_capture_enabled.load(std::memory_order_acquire)) {
        return;
    }
    const auto key = reinterpret_cast<uintptr_t>(resource);
    bool log_first = false;
    {
        std::scoped_lock _{m_trace_mutex};
        m_picker.hint(key);
        if (!m_picker_hint_logged) {
            m_picker_hint_logged = true;
            log_first = true;
        }
    }
    if (log_first) {
        SPDLOG_INFO("[DepthObserver][scene-depth] the game's upscaler takes depth 0x{:X} as its input: while that "
                    "resource has depth windows, other depth targets of the same shape are ignored",
                    key);
    }

    // The frame's depth windows gave no copy (the picker refused them: this
    // resource was not the upscaler's input lately - a game that rotates its
    // scene depth through a large pool - or the frame had none). The upscaler
    // is reading the scene depth right now, shader-readable, on this command
    // list: copy it here, so the consumer never falls back to the previous
    // frame's depth (the other eye's under Alternating / Synchronized
    // Sequential, where frame generation then drops the frame).
    //   Only a frame with NO copy takes this: a title whose windows work keeps
    //   exactly the copies it had. Same-frame titles only, and not in two-window
    //   mode (its copies are numbered by window).
    if (command_list == nullptr || !m_opening_capture_seen.load(std::memory_order_acquire) ||
        m_two_window.load(std::memory_order_acquire) ||
        m_frame_captured_resource.load(std::memory_order_acquire) != 0) {
        return;
    }
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || desc.MipLevels != 1 ||
        desc.DepthOrArraySize == 0 || depth_srv_format(desc.Format) == DXGI_FORMAT_UNKNOWN) {
        return;
    }
    {
        std::scoped_lock _{m_trace_mutex};
        if (classify_locked(desc.Width, desc.Height) == depth_shape::Shape::NONE) {
            return;
        }
    }
    bool captured{};
    {
        std::scoped_lock _{m_capture_mutex};
        captured = capture_depth_before_restore_locked(command_list, resource,
                                                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, 0,
                                                       D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, false);
    }
    if (captured) {
        m_frame_captured_resource.store(key, std::memory_order_release);
        m_f_captures.fetch_add(1, std::memory_order_relaxed);
        m_f_late.fetch_add(1, std::memory_order_relaxed);
        if (m_stat_last_resource.exchange(key, std::memory_order_relaxed) != key) {
            m_stat_switches.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

bool DepthStencilCaptureObserver::note_adopted_shape_locked(depth_shape::Shape shape, uint64_t width,
                                                            uint32_t height, std::string& log_line) {
    if (shape == m_adopted_shape && width == m_adopted_width && height == m_adopted_height) {
        return false;
    }
    const auto previous = m_adopted_shape;
    m_adopted_shape = shape;
    m_adopted_width = width;
    m_adopted_height = height;

    // A title that alternates between two shapes would log every change.
    constexpr uint32_t kShapeLogLimit = 16;
    if (m_shape_change_logs >= kShapeLogLimit) {
        return true;
    }
    ++m_shape_change_logs;

    std::ostringstream line{};
    line << "capturing " << width << "x" << height << " depth (" << depth_shape::name(shape) << ") for scene "
         << m_depth_trace_expected_width << "x" << m_depth_trace_expected_height;
    if (depth_shape::is_scaled(shape)) {
        line << ": no display-size depth took a depth window for "
             << depth_shape::AdoptionPolicy::kExactGraceFrames
             << " frames, so this game renders its scene depth at a render resolution (upscaling)";
    }
    if (previous != depth_shape::Shape::NONE) {
        line << " (was " << depth_shape::name(previous) << ")";
    }
    if (m_shape_change_logs == kShapeLogLimit) {
        line << "; further shape changes are not logged";
    }
    log_line = line.str();
    return true;
}

bool DepthStencilCaptureObserver::try_adopt_depth_candidate_from_barrier(
    ID3D12Resource* resource,
    UINT transition_subresource,
    uint32_t& selected_array_slice)
{
    if (resource == nullptr) {
        return false;
    }

    const auto resource_desc = resource->GetDesc();
    if (resource_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        resource_desc.Width == 0 || resource_desc.Height == 0 ||
        resource_desc.SampleDesc.Count != 1 || resource_desc.MipLevels != 1 ||
        resource_desc.DepthOrArraySize == 0 ||
        depth_srv_format(resource_desc.Format) == DXGI_FORMAT_UNKNOWN ||
        (resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) {
        return false;
    }

    uint32_t array_slice{};
    if (transition_subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
        const auto plane_zero_subresource_count =
            static_cast<UINT>(resource_desc.MipLevels) * resource_desc.DepthOrArraySize;
        if (transition_subresource >= plane_zero_subresource_count) {
            return false;
        }

        array_slice = transition_subresource / resource_desc.MipLevels;
        // The consumer samples the left-eye scene color. Wait for the matching
        // left depth slice instead of silently pairing it with the right eye.
        if (array_slice != 0) {
            return false;
        }
    }

    const auto resource_key = reinterpret_cast<uintptr_t>(resource);
    bool log_discovery{};
    std::string summary{};
    std::string shape_change{};
    {
        std::scoped_lock _{m_trace_mutex};
        if (m_depth_trace_expected_width == 0 || m_depth_trace_expected_height == 0) {
            return false;
        }

        // Exact (display-size) shapes as always; a render-resolution shape only
        // when the adoption policy lets it (no exact depth lately, the largest).
        const auto shape = classify_locked(resource_desc.Width, resource_desc.Height);
        if (shape == depth_shape::Shape::NONE) {
            return false;
        }
        m_f_windows.fetch_add(1, std::memory_order_relaxed);
        if (!m_adoption.on_window(shape, resource_desc.Width, resource_desc.Height)) {
            m_f_shape_refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Several depth targets can share the shape: only the scene depth.
        if (!pick_scene_depth_locked(resource_key, resource_desc.Width, resource_desc.Height)) {
            return false;
        }
        const char* const shape_text = depth_shape::name(shape);

        auto& candidate = m_traced_depth_resources[resource_key];
        candidate = DepthTraceCandidate{
            .resource = resource_key,
            .width = resource_desc.Width,
            .height = resource_desc.Height,
            .resource_format = resource_desc.Format,
            .flags = resource_desc.Flags,
            .sample_count = resource_desc.SampleDesc.Count,
            .view_format = DXGI_FORMAT_UNKNOWN,
            .array_size = resource_desc.DepthOrArraySize,
            .array_slice = array_slice,
        };

        m_depth_trace_candidate.store(resource_key, std::memory_order_release);
        m_depth_trace_candidate_array_slice.store(array_slice, std::memory_order_release);
        m_depth_trace_last_state.store(
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            std::memory_order_release);

        if (!m_barrier_discovery_logged) {
            std::ostringstream stream{};
            stream << "adopted live barrier depth 0x" << std::hex << std::uppercase
                   << resource_key << std::dec
                   << " for scene " << m_depth_trace_expected_width << "x"
                   << m_depth_trace_expected_height
                   << " (" << shape_text << ")"
                   << " candidate=" << resource_desc.Width << "x"
                   << resource_desc.Height
                   << " format=" << static_cast<uint32_t>(resource_desc.Format)
                   << " array=" << resource_desc.DepthOrArraySize
                   << " slice=" << array_slice
                   << "; discovered from a depth read/write window";
            summary = stream.str();
            m_barrier_discovery_logged = true;
            log_discovery = true;
        }

        const bool shape_changed =
            note_adopted_shape_locked(shape, resource_desc.Width, resource_desc.Height, shape_change);
        if (shape_changed || log_discovery) {
            m_depth_trace_summary =
                "live barrier depth pool active for scene " +
                std::to_string(m_depth_trace_expected_width) + "x" +
                std::to_string(m_depth_trace_expected_height) + ": " +
                std::to_string(resource_desc.Width) + "x" + std::to_string(resource_desc.Height) +
                " (" + shape_text + "); following the current RDG resource";
        }
    }

    selected_array_slice = array_slice;
    if (log_discovery) {
        SPDLOG_INFO("[DepthObserver][barrier discovery] {}", summary);
    }
    if (!shape_change.empty()) {
        SPDLOG_INFO("[DepthObserver][shape] {}", shape_change);
    }
    return true;
}

void DepthStencilCaptureObserver::on_depth_stencil_view_created(
    ID3D12Resource* resource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
    if (resource == nullptr || descriptor.ptr == 0) {
        return;
    }

    const auto resource_desc = resource->GetDesc();
    if (resource_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        resource_desc.Width == 0 || resource_desc.Height == 0) {
        return;
    }

    const auto resource_key = reinterpret_cast<uintptr_t>(resource);
    std::scoped_lock _{m_trace_mutex};
    const auto view_slice = dsv_array_slice(desc);
    if (const auto existing = m_traced_depth_resources.find(resource_key); existing != m_traced_depth_resources.end()) {
        existing->second.array_slice = (std::min)(existing->second.array_slice, view_slice);
        if (m_depth_trace_candidate.load(std::memory_order_acquire) == resource_key) {
            m_depth_trace_candidate_array_slice.store(existing->second.array_slice, std::memory_order_release);
        }
        return;
    }

    m_traced_depth_resources.emplace(
        resource_key,
        DepthTraceCandidate{
            .resource = resource_key,
            .width = resource_desc.Width,
            .height = resource_desc.Height,
            .resource_format = resource_desc.Format,
            .flags = resource_desc.Flags,
            .sample_count = resource_desc.SampleDesc.Count,
            .view_format = desc != nullptr ? desc->Format : DXGI_FORMAT_UNKNOWN,
            .array_size = resource_desc.DepthOrArraySize,
            .array_slice = view_slice,
        });
    refresh_depth_trace_candidate_locked();

    // The DSV hook sees every shadow, reflection and scene-capture target.
    // Only announce candidates that could actually match the presentation
    // source; this keeps a moving camera from turning the diagnostic into a
    // stream of unrelated texture sizes.
    if (!is_trace_candidate_compatible_locked(resource_key)) {
        return;
    }

    std::ostringstream summary{};
    summary << "DSV 0x" << std::hex << std::uppercase << resource_key << std::dec
            << " " << resource_desc.Width << "x" << resource_desc.Height
            << " format=" << static_cast<uint32_t>(resource_desc.Format)
            << " flags=0x" << std::hex << std::uppercase << resource_desc.Flags << std::dec
            << " samples=" << resource_desc.SampleDesc.Count
            << " array=" << resource_desc.DepthOrArraySize;
    if (desc != nullptr) {
        summary << " view_format=" << static_cast<uint32_t>(desc->Format)
                << " view_dimension=" << static_cast<uint32_t>(desc->ViewDimension)
                << " slice=" << view_slice;
    }

    const auto trace = summary.str();
    m_depth_trace_summary = trace;
    SPDLOG_INFO("[DepthObserver][RDG trace] {} handle=0x{:X}", trace, descriptor.ptr);
}

bool DepthStencilCaptureObserver::ensure_captured_depth_locked(
    ID3D12Device* device,
    const D3D12_RESOURCE_DESC& source_desc,
    std::string& reason)
{
    if (device == nullptr || source_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        source_desc.Width == 0 || source_desc.Height == 0 ||
        source_desc.Width > 32768 || source_desc.Height > 32768 ||
        source_desc.SampleDesc.Count != 1 || source_desc.DepthOrArraySize == 0 ||
        source_desc.MipLevels != 1 || depth_srv_format(source_desc.Format) == DXGI_FORMAT_UNKNOWN) {
        reason = "selected DSV resource is not a single-mip non-MSAA shader-readable depth texture";
        return false;
    }

    if (m_captured_depth != nullptr &&
        m_captured_depth_width == source_desc.Width &&
        m_captured_depth_height == source_desc.Height &&
        m_captured_depth_format == source_desc.Format) {
        return true;
    }

    retire_captured_depth_locked();
    m_captured_depth_width = 0;
    m_captured_depth_height = 0;
    m_captured_depth_format = DXGI_FORMAT_UNKNOWN;
    m_captured_depth_generation = 0;

    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;

    // CopyResource only needs a compatible typeless texture. Removing the
    // depth-stencil flag lets the persistent copy expose an SRV later, while
    // the game-owned source keeps its original DSV and state untouched.
    auto destination_desc = source_desc;
    // The source may be a two-eye texture array. The observer needs one selected eye
    // as a normal Texture2D, so its persistent copy always owns one slice.
    destination_desc.DepthOrArraySize = 1;
    destination_desc.Flags &= ~(
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    destination_desc.Alignment = 0;

    ComPtr captured{};
    const auto create_result = device->CreateCommittedResource(
            &heap_props,
            D3D12_HEAP_FLAG_NONE,
            &destination_desc,
            CAPTURED_DEPTH_SHADER_READ,
            nullptr,
            IID_PPV_ARGS(&captured));
    if (FAILED(create_result)) {
        char text[64]{};
        sprintf_s(text, "CreateCommittedResource failed 0x%08X", static_cast<uint32_t>(create_result));
        reason = text;
        return false;
    }

    captured->SetName(L"Flat3D DSV/RDG Depth Copy");
    m_captured_depth = std::move(captured);
    m_captured_depth_width = source_desc.Width;
    m_captured_depth_height = source_desc.Height;
    m_captured_depth_format = source_desc.Format;
    return true;
}

// Same as ensure_captured_depth_locked, for the two-window mode's first-pass copy.
bool DepthStencilCaptureObserver::ensure_first_depth_locked(
    ID3D12Device* device,
    const D3D12_RESOURCE_DESC& source_desc,
    std::string& reason)
{
    if (device == nullptr || source_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        source_desc.Width == 0 || source_desc.Height == 0 ||
        source_desc.Width > 32768 || source_desc.Height > 32768 ||
        source_desc.SampleDesc.Count != 1 || source_desc.DepthOrArraySize == 0 ||
        source_desc.MipLevels != 1 || depth_srv_format(source_desc.Format) == DXGI_FORMAT_UNKNOWN) {
        reason = "selected DSV resource is not a single-mip non-MSAA shader-readable depth texture";
        return false;
    }

    if (m_first_depth != nullptr &&
        m_first_depth_width == source_desc.Width &&
        m_first_depth_height == source_desc.Height &&
        m_first_depth_format == source_desc.Format) {
        return true;
    }

    if (m_first_depth != nullptr) {
        m_retired_captured_depths.emplace_back(std::move(m_first_depth));
    }
    m_first_depth_width = 0;
    m_first_depth_height = 0;
    m_first_depth_format = DXGI_FORMAT_UNKNOWN;
    m_first_depth_generation = 0;

    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;

    auto destination_desc = source_desc;
    destination_desc.DepthOrArraySize = 1;
    destination_desc.Flags &= ~(
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    destination_desc.Alignment = 0;

    ComPtr captured{};
    const auto create_result = device->CreateCommittedResource(
            &heap_props,
            D3D12_HEAP_FLAG_NONE,
            &destination_desc,
            CAPTURED_DEPTH_SHADER_READ,
            nullptr,
            IID_PPV_ARGS(&captured));
    if (FAILED(create_result)) {
        char text[64]{};
        sprintf_s(text, "CreateCommittedResource failed 0x%08X", static_cast<uint32_t>(create_result));
        reason = text;
        return false;
    }

    captured->SetName(L"Flat3D DSV/RDG Depth Copy (first pass)");
    m_first_depth = std::move(captured);
    m_first_depth_width = source_desc.Width;
    m_first_depth_height = source_desc.Height;
    m_first_depth_format = source_desc.Format;
    return true;
}

bool DepthStencilCaptureObserver::capture_depth_before_restore_locked(
    ID3D12GraphicsCommandList* command_list,
    ID3D12Resource* source,
    D3D12_RESOURCE_STATES source_state,
    uint32_t source_array_slice,
    UINT source_transition_subresource,
    bool into_first)
{
    // Same read-window predicate as on_resource_barriers: UE5 RDG hands us a
    // bare NPSR state while UE4 closes its window from the combined
    // DEPTH_READ | PSR | NPSR read mask. Both transition cleanly through
    // COPY_SOURCE and restore symmetrically.
    constexpr auto capture_shader_read_bits =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr auto capture_read_only_bits = capture_shader_read_bits |
        D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_COPY_SOURCE;
    // An opening-window capture arrives with the source still in DEPTH_WRITE
    // (the engine's write pass just ended); the same COPY_SOURCE round trip
    // restores it before the original DEPTH_WRITE -> read barrier runs.
    const auto source_is_depth_write = source_state == D3D12_RESOURCE_STATE_DEPTH_WRITE;
    if (command_list == nullptr || source == nullptr ||
        (!source_is_depth_write &&
            ((source_state & capture_shader_read_bits) == 0 ||
                (source_state & ~capture_read_only_bits) != 0))) {
        m_capture_failure_reason = "capture callback did not receive the expected shader-read or depth-write command-list state";
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D12Device> device{};
    const auto device_result = source->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(device_result) || device == nullptr) {
        char text[64]{};
        sprintf_s(text, "ID3D12Resource::GetDevice failed 0x%08X", static_cast<uint32_t>(device_result));
        m_capture_failure_reason = text;
        return false;
    }

    const auto source_desc = source->GetDesc();
    if (source_array_slice >= source_desc.DepthOrArraySize) {
        m_capture_failure_reason = "selected DSV array slice is outside the source resource";
        return false;
    }

    // The RDG depth capture only supports plane zero and one mip. Keep the
    // D3D12 subresource calculation explicit so this code does not depend on
    // D3DX helper headers being available in the injected build.
    const auto source_subresource = static_cast<UINT>(source_array_slice * source_desc.MipLevels);
    if (source_transition_subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
        source_transition_subresource != source_subresource)
    {
        m_capture_failure_reason = "selected DSV slice did not match the engine transition subresource";
        return false;
    }

    std::string allocation_reason{};
    if (into_first ? !ensure_first_depth_locked(device.Get(), source_desc, allocation_reason)
                   : !ensure_captured_depth_locked(device.Get(), source_desc, allocation_reason)) {
        m_capture_failure_reason = std::move(allocation_reason);
        return false;
    }
    ID3D12Resource* const destination = into_first ? m_first_depth.Get() : m_captured_depth.Get();

    // This is recorded immediately before the engine's NPSR -> DEPTH_WRITE
    // transition. UE5.7 can transition one array slice at a time, so preserve
    // the original subresource exactly instead of changing both eyes' state.
    // The source state is restored before the original barrier runs.
    D3D12_RESOURCE_BARRIER barriers[2]{};
    for (auto& barrier : barriers) {
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    }
    barriers[0].Transition.pResource = source;
    barriers[0].Transition.Subresource = source_transition_subresource;
    barriers[0].Transition.StateBefore = source_state;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[1].Transition.pResource = destination;
    barriers[1].Transition.Subresource = 0;
    barriers[1].Transition.StateBefore = CAPTURED_DEPTH_SHADER_READ;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    command_list->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);

    D3D12_TEXTURE_COPY_LOCATION source_location{};
    source_location.pResource = source;
    source_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source_location.SubresourceIndex = source_subresource;
    D3D12_TEXTURE_COPY_LOCATION destination_location{};
    destination_location.pResource = destination;
    destination_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination_location.SubresourceIndex = 0;
    command_list->CopyTextureRegion(&destination_location, 0, 0, 0, &source_location, nullptr);

    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.StateAfter = source_state;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.StateAfter = CAPTURED_DEPTH_SHADER_READ;
    command_list->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);

    if (into_first) {
        ++m_first_depth_generation;
    } else {
        ++m_captured_depth_generation;
    }
    return true;
}

void DepthStencilCaptureObserver::on_resource_barriers(
    ID3D12GraphicsCommandList* command_list,
    UINT count,
    const D3D12_RESOURCE_BARRIER* barriers)
{
    if (barriers == nullptr) {
        return;
    }

    // ResourceBarrier is a renderer hot path. The ordinary path remains an
    // atomic pointer comparison. If injection happened after SceneDepthZ's DSV
    // was created, inspect only the shader-read -> DEPTH_WRITE window requested
    // requested and recover the already-live depth resource from that barrier.
    auto candidate = m_depth_trace_candidate.load(std::memory_order_acquire);
    const auto capture_enabled = m_ue5_rdg_depth_capture_enabled.load(std::memory_order_acquire);
    if (candidate == 0 && !capture_enabled) {
        return;
    }

    auto candidate_slice = m_depth_trace_candidate_array_slice.load(std::memory_order_acquire);

    for (UINT i = 0; i < count; ++i) {
        const auto& barrier = barriers[i];
        if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            continue;
        }

        const auto before = barrier.Transition.StateBefore;
        const auto after = static_cast<uint32_t>(barrier.Transition.StateAfter);
        // UE5's RDG closes the depth read window with a bare NPSR ->
        // DEPTH_WRITE transition, but UE4's RHI transitions the combined
        // read mask (DEPTH_READ | PSR | NPSR) back to DEPTH_WRITE instead.
        // Accept any read-only mask that includes a shader-resource bit so
        // load-time-allocated UE4 depth (whose DSV predates this observer)
        // can still be adopted and captured from its live barriers.
        constexpr auto capture_window_shader_read_bits =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        constexpr auto capture_window_read_only_bits = capture_window_shader_read_bits |
            D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_COPY_SOURCE;
        const auto closing_capture_window =
            (before & capture_window_shader_read_bits) != 0 &&
            (before & ~capture_window_read_only_bits) == 0 &&
            barrier.Transition.StateAfter == D3D12_RESOURCE_STATE_DEPTH_WRITE;
        // DEPTH_WRITE -> shader-read opens the frame's read window: the depth
        // the engine JUST wrote. The closing window above only sees the
        // previous frame's depth (about to be overwritten), which lags the
        // color by one frame and ghosts near geometry under camera motion.
        // Once an opening capture has succeeded, the closing window is
        // skipped — it would only re-copy the same completed depth a frame
        // late.
        const auto opening_capture_window =
            before == D3D12_RESOURCE_STATE_DEPTH_WRITE &&
            (barrier.Transition.StateAfter & capture_window_shader_read_bits) != 0 &&
            (static_cast<uint32_t>(barrier.Transition.StateAfter) &
                ~static_cast<uint32_t>(capture_window_read_only_bits)) == 0;
        const auto capture_window =
            opening_capture_window ||
            (closing_capture_window && !m_opening_capture_seen.load(std::memory_order_acquire));

        const auto resource_key = reinterpret_cast<uintptr_t>(barrier.Transition.pResource);
        if (resource_key != candidate) {
            if (!capture_enabled || !capture_window ||
                !m_ue5_rdg_depth_capture_requested.load(std::memory_order_acquire) ||
                !try_adopt_depth_candidate_from_barrier(
                    barrier.Transition.pResource,
                    barrier.Transition.Subresource,
                    candidate_slice)) {
                continue;
            }

            candidate = resource_key;
        } else if (capture_enabled && capture_window) {
            // Fallback DSVs are retained only for diagnostics. Revalidate the
            // selected resource under the map lock before any game-state copy;
            // a render-resolution shape also has to pass the adoption policy.
            std::string shape_change{};
            {
                std::scoped_lock _{m_trace_mutex};
                if (!accept_candidate_window_locked(resource_key)) {
                    continue;
                }
                const auto& selected = m_traced_depth_resources.find(resource_key)->second;
                note_adopted_shape_locked(classify_locked(selected.width, selected.height), selected.width,
                                          selected.height, shape_change);
            }
            if (!shape_change.empty()) {
                SPDLOG_INFO("[DepthObserver][shape] {}", shape_change);
            }
        }

        const auto previous = m_depth_trace_last_state.exchange(after, std::memory_order_acq_rel);
        if (capture_enabled && capture_window) {
            const auto source_desc = barrier.Transition.pResource->GetDesc();
            if (candidate_slice >= source_desc.DepthOrArraySize) {
                continue;
            }

            const auto selected_subresource = static_cast<UINT>(candidate_slice * source_desc.MipLevels);
            if (barrier.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
                barrier.Transition.Subresource != selected_subresource)
            {
                // The selected eye was not the one the engine is about to
                // overwrite. Leave its state entirely to the game.
                continue;
            }

            bool into_first = false;
            if (opening_capture_window) {
                // Two-window mode: number the frame's same-frame windows; with a
                // known split, the last window of the first scene pass goes into
                // the first-pass copy, the earlier ones of that pass are skipped,
                // and the second pass's windows refresh the normal copy below.
                if (m_two_window.load(std::memory_order_acquire)) {
                    const auto index = m_tw_windows.fetch_add(1, std::memory_order_acq_rel);
                    if (index < kTwTraceWindows) {
                        m_tw_trace_resource[index].store(resource_key, std::memory_order_relaxed);
                        m_tw_trace_state[index].store(after, std::memory_order_relaxed);
                    }
                    const auto split = m_tw_split.load(std::memory_order_acquire);
                    if (split != 0 && index + 1 < split) {
                        continue;
                    }
                    into_first = split != 0 && index + 1 == split;
                }
                // Same-frame refreshes are bounded per consumer re-arm; the
                // last depth-write pass before Present wins. (The first-pass copy
                // is one per frame by construction.)
                auto budget = m_capture_opening_budget.load(std::memory_order_acquire);
                bool acquired = into_first;
                while (!acquired && budget != 0 &&
                    !(acquired = m_capture_opening_budget.compare_exchange_weak(
                        budget, budget - 1, std::memory_order_acq_rel))) {
                }
                if (!acquired) {
                    m_f_over_budget.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            } else if (!m_ue5_rdg_depth_capture_requested.exchange(false, std::memory_order_acq_rel)) {
                // UE5.7 can cycle the same RDG depth resource through several
                // shader-read/write windows before Present. Each capture is a
                // full depth copy plus four barriers, so keep only the next
                // window the consumer explicitly requested.
                continue;
            }

            bool captured{};
            uint64_t generation{};
            bool log_success{};
            bool log_failure{};
            std::string capture_failure{};
            {
                std::scoped_lock _{m_capture_mutex};
                captured = capture_depth_before_restore_locked(
                    command_list,
                    barrier.Transition.pResource,
                    before,
                    candidate_slice,
                    barrier.Transition.Subresource,
                    into_first);
                generation = into_first ? m_first_depth_generation : m_captured_depth_generation;
                if (captured && into_first && !m_two_window_logged) {
                    m_two_window_logged = true;
                    SPDLOG_INFO("[DepthObserver][two-window] first scene pass depth captured (window {} of the frame)",
                                m_tw_split.load(std::memory_order_acquire));
                }
                if (captured && !m_capture_success_logged) {
                    m_capture_success_logged = true;
                    log_success = true;
                } else if (!captured && !m_capture_failure_logged) {
                    m_capture_failure_logged = true;
                    log_failure = true;
                    capture_failure = m_capture_failure_reason;
                }
            }

            if (captured && !into_first) {
                m_frame_captured_resource.store(resource_key, std::memory_order_release);
                m_f_captures.fetch_add(1, std::memory_order_relaxed);
                if (m_stat_last_resource.exchange(resource_key, std::memory_order_relaxed) != resource_key) {
                    m_stat_switches.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (captured) {
                if (opening_capture_window && !m_opening_capture_seen.exchange(true, std::memory_order_acq_rel)) {
                    SPDLOG_INFO(
                        "[DepthObserver][DSV/RDG capture] opening windows available; capturing same-frame depth after each write pass");
                }

                std::ostringstream summary{};
                summary << "captured verified RDG depth 0x" << std::hex << std::uppercase << candidate << std::dec
                        << " generation=" << generation
                        << (opening_capture_window
                            ? " during DEPTH_WRITE -> shader-read (same-frame)"
                            : " during shader-read -> DEPTH_WRITE (previous frame)")
                        << "; source state restored before the original barrier";
                if (log_success) {
                    {
                        std::scoped_lock _{m_trace_mutex};
                        m_depth_trace_summary = summary.str();
                    }
                    SPDLOG_INFO("[DepthObserver][DSV/RDG capture] {}", summary.str());
                }
            } else if (log_failure) {
                SPDLOG_WARN(
                    "[DepthObserver][DSV/RDG capture] verified depth window could not be copied; reason={}; falling back to the normal scene path",
                    capture_failure);
            }

            // Do not permanently lose the first capture because a resource
            // resize or transient command-list failure made this window
            // unsuitable. A later verified transition may still be valid.
            if (!captured && !opening_capture_window) {
                m_ue5_rdg_depth_capture_requested.store(true, std::memory_order_release);
            }
            continue;
        }

        if (previous == after || capture_enabled) {
            continue;
        }

        const auto shader_readable =
            (barrier.Transition.StateAfter & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) != 0 ||
            (barrier.Transition.StateAfter & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) != 0;
        std::ostringstream summary{};
        summary << "selected DSV 0x" << std::hex << std::uppercase << candidate << std::dec
                << " transition 0x" << std::hex << std::uppercase << barrier.Transition.StateBefore
                << " -> 0x" << barrier.Transition.StateAfter << std::dec
                << (shader_readable ? " (shader-readable; not yet adopted)" : " (not shader-readable)");
        {
            std::scoped_lock _{m_trace_mutex};
            m_depth_trace_summary = summary.str();
        }
        SPDLOG_INFO("[DepthObserver][RDG trace] {}", summary.str());
    }
}

DXGI_FORMAT DepthStencilCaptureObserver::depth_srv_format(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    // UE4's pooled SceneDepthZ is commonly 32F depth + 8 stencil; sample the
    // depth plane the same way the flat3d compositor does.
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}
} // namespace d3d12
