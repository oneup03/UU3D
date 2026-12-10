// Before any header that reaches windows.h: its min/max macros break the
// std::min/std::max calls below. This used to come in by accident, via the SR
// SDK's display.h; SR-lib's facade doesn't include it, so say it explicitly.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <vector>

#include <d3dcompiler.h>
#pragma comment(lib, "d3dcompiler")

#include <wincodec.h>
#include <../../directxtk12-src/Inc/ScreenGrab.h>

#include <spdlog/spdlog.h>
#include <utility/String.hpp>

#include "Flat3DCompositorD3D12.hpp"
#include "Flat3DDxgiFormat.hpp"
#include "Flat3DFrameGen.hpp"
#include "Flat3DFrameGenInputs.hpp"
#include "Flat3DFrameGenScheduler.hpp"

#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
// No SR SDK headers here: everything goes through SR-lib's facade, which keeps
// SRContext's transitive OpenCV includes out of this TU entirely.
#include <SR.hpp>

#include "Flat3DLeiaSRRuntime.hpp"
#endif

namespace vrmod::flat3d {

namespace {
// WIC JPEG encoder option for 3D screenshots ("ImageQuality", 0..1). A failed
// write only costs the quality setting (WIC's default is 0.9 as well).
void __cdecl set_screenshot_jpeg_quality(IPropertyBag2* props) {
    if (props == nullptr) {
        return;
    }
    PROPBAG2 option{};
    option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
    VARIANT value;
    VariantInit(&value);
    value.vt = VT_R4;
    value.fltVal = kScreenshotJpegQuality;
    if (const HRESULT hr = props->Write(1, &option, &value); FAILED(hr)) {
        spdlog::warn("[Flat3D][D3D12] Screenshot: could not set the JPEG quality (hr=0x{:x})", (uint32_t)hr);
    }
}

// Engine resource states between our copies, matching the assumptions the
// HMD submit path makes in D3D12Component.cpp: the double-wide render target
// sits in RENDER_TARGET (copy_left/right calls pass it explicitly), depth in
// ENGINE_SRC_DEPTH.
constexpr auto kEngineSrcColor = D3D12_RESOURCE_STATE_RENDER_TARGET;
constexpr auto kEngineSrcDepth = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

void barrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res,
             D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cmd->ResourceBarrier(1, &b);
}

bool is_srgb_format(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

// The 8-bit BGRA render-target format the 3D screenshot uses: mirrors the
// backbuffer's sRGB-ness (so the repack applies the same encode the display
// does) but is always 8-bit. Rendering into the raw backbuffer format instead
// would force ScreenGrab through a >8-bit WIC conversion (e.g. R10G10B10A2 ->
// 32bppBGRA), which washes the gamma out.
DXGI_FORMAT screenshot_8bit_format(DXGI_FORMAT backbuffer_format) {
    return is_srgb_format(backbuffer_format) ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                             : DXGI_FORMAT_B8G8R8A8_UNORM;
}

// --- frame generation helpers ------------------------------------------------
void framegen_log_sink(framegen::LogLevel level, const char* message) {
    switch (level) {
    case framegen::LogLevel::ERR:
        spdlog::error("{}", message);
        break;
    case framegen::LogLevel::WARN:
        spdlog::warn("{}", message);
        break;
    default:
        spdlog::info("{}", message);
        break;
    }
}

// Format of the frame generation pair textures. FFX reads the scene copy as
// UNORM / FLOAT (an sRGB-typed input breaks generation) and writes the generated
// eye through a UAV (no sRGB UAVs), so sRGB-typed eye formats get their typeless
// family. CopyResource to and from m_eye_tex stays legal (same format group).
DXGI_FORMAT framegen_copy_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    default:
        return f;
    }
}

// Alpha-only fullscreen write: FFX leaves the generated eye's alpha undefined,
// so the shown copy gets alpha = 1 before the overlays blend on top.
const char* const g_framegen_alpha_hlsl = R"(
float4 vs_main(uint id : SV_VertexID) : SV_Position {
    const float2 uv = float2((float)((id << 1) & 2), (float)(id & 2));
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float4 ps_main() : SV_Target {
    return float4(0.0, 0.0, 0.0, 1.0);
}
)";
} // namespace

// Frame generation state, created the first time the provider is loaded.
struct Flat3DCompositorD3D12::FrameGen {
    framegen::Backend backend{};
    framegen::InputResolver resolver{};
    framegen::Scheduler scheduler{2};
    // Native Stereo Fix: the left eye's depth, reprojected from the right eye's
    // when no copy of the first scene pass exists.
    framegen::DepthReprojector reprojector{};

    bool load_attempted{false};
    bool resources{false}; // pair textures, resolver, alpha PSO, timing (per setup())
    bool active{false};    // the last present ran the frame generation path
    bool last_shown_generated{false};
    std::chrono::steady_clock::time_point inactive_since{};

    ComPtr<ID3D12PipelineState> alpha_pso{};

    // GPU time of the frame generation block (resolve + dispatch): one pair of
    // timestamps per ring slot, read back when the slot comes around again.
    ComPtr<ID3D12QueryHeap> ts_heap{};
    ComPtr<ID3D12Resource> ts_readback{};
    bool ts_written[kRing]{};
    uint64_t ts_hz{0};
    double disp_ms_sum{0.0};
    uint32_t disp_samples{0};

    // 5 s window (presents actually shown generated / real, inputs missing).
    std::chrono::steady_clock::time_point window_start{};
    uint32_t shown_gen{0};
    uint32_t shown_real{0};
    uint32_t no_depth{0};
    uint32_t no_camera{0};
    uint32_t dispatch_fail{0};
    uint32_t history_restarts{0};
    uint32_t tier_restarts{0};   // eye restarts because its motion vector tier changed
    uint32_t no_record{0};       // AFR fresh presents without a measured eye record
    uint32_t afr_crosscheck{0};  // AFR shows cancelled by the scene-frame cross-check
    uint32_t tier_count[3][2]{}; // dispatches per MotionTier per eye (5 s window)

    // Native cadence: may the skip run (inputs of both eyes there long enough),
    // the reason it may not (static string), and the 5 s window of present kinds.
    framegen::NativeHealth native_health{};
    const char* native_missing{""};
    uint32_t native_fresh{0};       // scene-fresh presents
    uint32_t native_po{0};          // present-only presents
    uint32_t native_no_records{0};  // engine-frame change without both eyes' draw records
    uint32_t native_held_ui{0};     // present-only presents that bound the held UI copy
    // Native Stereo Fix: the left eye's depth of the last scene-fresh present
    // with inputs (framegen::NsfLeftDepth), fresh presents per kind in the same
    // 5 s window, left-eye reprojections that failed, and the kind / reason last
    // logged (a change logs one line, at most every 2 s).
    framegen::NsfLeftDepth nsf_left{framegen::NsfLeftDepth::NONE};
    uint32_t nsf_left_n[4]{};
    uint32_t nsf_reproj_fail{0};
    framegen::NsfLeftDepth nsf_left_logged{framegen::NsfLeftDepth::NONE};
    const char* nsf_why_logged{nullptr};
    std::chrono::steady_clock::time_point nsf_left_logged_at{};
    framegen::NsfLeftDepth nsf_left_published{framegen::NsfLeftDepth::NONE};
    const char* nsf_why_published{nullptr};

    static const char* nsf_left_tag(framegen::NsfLeftDepth k) {
        switch (k) {
        case framegen::NsfLeftDepth::DSV_SPLIT:
            return "dsv-split";
        case framegen::NsfLeftDepth::DLSS_PAIR:
            return "dlss-pair";
        case framegen::NsfLeftDepth::REPROJECTED:
            return "reproj";
        default:
            return "none";
        }
    }

    static const char* nsf_left_text(framegen::NsfLeftDepth k) {
        switch (k) {
        case framegen::NsfLeftDepth::DSV_SPLIT:
            return "the DSV Observer's copy of the first scene pass";
        case framegen::NsfLeftDepth::DLSS_PAIR:
            return "the first of the frame's two DLSS evaluates";
        case framegen::NsfLeftDepth::REPROJECTED:
            return "the right eye's depth reprojected into the left eye's view";
        default:
            return "not decided yet (needs the right eye's depth and both camera records)";
        }
    }

    // Motion vector tier of each eye's last dispatch (0xff = none yet), the
    // census key last logged per eye, and why the higher tiers were not used
    // at that dispatch (static strings, UI note).
    uint8_t eye_tier[2]{0xff, 0xff};
    uintptr_t census_key[2]{0, 0};
    std::chrono::steady_clock::time_point census_logged[2]{};
    const char* why_dlss[2]{"", ""};
    const char* why_vel[2]{"", ""};
    uint8_t published_tier[2]{0xfe, 0xfe};
    // Video memory (5 s window): over the OS budget -> one warning per episode.
    bool vram_over_logged{false};
    // The HDR luminance range last handed to the backend and logged (nits).
    float lum_range_logged[2]{-1.0f, -1.0f};

    // Coarse state for the status line and the transition log.
    enum class State : uint8_t {
        OFF = 0, PROVING, GENERATING, NO_PAIR, NO_RECORD, NO_DEPTH, NO_CAMERA, DISPATCH_FAIL,
        NATIVE_WAIT, // Native: the skip is not running yet (inputs not ready, see native_missing)
        NATIVE_CADENCE, // Native: skip running, the fresh / present-only alternation is not proven right now
    };
    State state{State::OFF};
    State logged_state{State::OFF};
    std::chrono::steady_clock::time_point last_state_log{};
    const char* depth_name{""};

    static const char* tier_tag(uint8_t t) {
        switch (t) {
        case (uint8_t)framegen::MotionTier::DLSS_INPUTS:
            return "dlss";
        case (uint8_t)framegen::MotionTier::UE_VELOCITY:
            return "ue-velocity";
        case (uint8_t)framegen::MotionTier::CAMERA_ONLY:
            return "camera";
        default:
            return "none";
        }
    }

    static const char* tier_text(uint8_t t) {
        switch (t) {
        case (uint8_t)framegen::MotionTier::DLSS_INPUTS:
            return "DLSS motion vectors";
        case (uint8_t)framegen::MotionTier::UE_VELOCITY:
            return "UE velocity + camera";
        case (uint8_t)framegen::MotionTier::CAMERA_ONLY:
            return "camera only";
        default:
            return "-";
        }
    }

    static const char* state_text(State s) {
        switch (s) {
        case State::PROVING:
            return "waiting for proven frames (two per eye)";
        case State::GENERATING:
            return "generating";
        case State::NO_PAIR:
            return "idle - no proven stereo pair (camera still, menu, or the pair lock is running naive)";
        case State::NO_RECORD:
            return "idle - no measured eye record for this frame (menu, loading, or an eye drawn twice)";
        case State::NO_DEPTH:
            return "idle - no trusted depth for this frame";
        case State::NO_CAMERA:
            return "idle - no camera record for this frame";
        case State::DISPATCH_FAIL:
            return "idle - FSR refused the dispatch (see log)";
        case State::NATIVE_WAIT:
            return "full rate - checking that both eyes have depth, camera and draw records before the game runs at "
                   "half rate";
        case State::NATIVE_CADENCE:
            return "idle - the scene-fresh / present-only alternation is not proven (see the native-fg log line)";
        default:
            return "off";
        }
    }

    // The same states in a few words, for the menu's one status line.
    static const char* state_label(State s) {
        switch (s) {
        case State::PROVING:
            return "Starting";
        case State::GENERATING:
            return "Generating";
        case State::NO_PAIR:
            return "Idle (camera still or menu)";
        case State::NO_RECORD:
            return "Idle (menu or loading)";
        case State::NO_DEPTH:
            return "Idle (no depth for this frame)";
        case State::NO_CAMERA:
            return "Idle (no camera data for this frame)";
        case State::DISPATCH_FAIL:
            return "Idle (FSR error, see log)";
        case State::NATIVE_WAIT:
            return "Starting (checking both eyes)";
        case State::NATIVE_CADENCE:
            return "Idle (frame pacing not steady, see log)";
        default:
            return "Off";
        }
    }
};

Flat3DCompositorD3D12::Flat3DCompositorD3D12() = default;
Flat3DCompositorD3D12::~Flat3DCompositorD3D12() = default;

void Flat3DCompositorD3D12::set_encodings(hdr::Encoding eye, hdr::Encoding output) {
    // A held Synced Sequential stash is in the previous eye encoding.
    if (eye != m_eye_encoding) {
        m_pair_pending_valid = false;
    }
    m_eye_encoding = eye;
    m_output_encoding = output;
    m_colorspace = hdr::to_color_space(output);
    m_eye_colorspace = hdr::to_color_space(eye);
    m_src_srgb = hdr::sdr_eyes_into_hdr_output(eye, output);
}

bool Flat3DCompositorD3D12::setup(ID3D12Device* device, uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT eye_format,
                                  DXGI_FORMAT backbuffer_format, hdr::Encoding eye_encoding,
                                  hdr::Encoding output_encoding) {
    if (m_ready && eye_w == m_eye_w && eye_h == m_eye_h && eye_format == m_eye_format &&
        backbuffer_format == m_backbuffer_format && device == m_device) {
        // Only the encodings changed: every pass reads them per present, and
        // frame generation recreates its contexts on a transfer change, so
        // nothing has to be rebuilt.
        if (eye_encoding != m_eye_encoding || output_encoding != m_output_encoding) {
            spdlog::info("[Flat3D][hdr] D3D12 compositor: eyes {} -> {}, output {} -> {}", hdr::name(m_eye_encoding),
                         hdr::name(eye_encoding), hdr::name(m_output_encoding), hdr::name(output_encoding));
            set_encodings(eye_encoding, output_encoding);
        }
        return true;
    }

    reset();

    if (device == nullptr || eye_w == 0 || eye_h == 0) {
        return false;
    }

    m_device = device;
    m_backbuffer_format = backbuffer_format;
    set_encodings(eye_encoding, output_encoding);

    // Assigned before create_pipelines — the overlay PSO keys on m_eye_format.
    m_eye_w = eye_w;
    m_eye_h = eye_h;
    m_eye_format = eye_format;

    // --- per-eye textures ----------------------------------------------------
    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = eye_w;
    tex_desc.Height = eye_h;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 1;
    tex_desc.Format = eye_format;
    tex_desc.SampleDesc.Count = 1;
    tex_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    tex_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    // Eye size/format changed: drop the synced-pair stash so it is lazily
    // recreated at the new dimensions.
    m_pair_pending.Reset();
    m_pair_pending_valid = false;
    // Same for the frame generation pair textures (none exist while it is off).
    release_framegen_targets();

    for (int i = 0; i < 2; ++i) {
        if (FAILED(device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &tex_desc,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                   IID_PPV_ARGS(&m_eye_tex[i])))) {
            spdlog::error("[Flat3D][D3D12] Failed to create eye texture {}", i);
            reset();
            return false;
        }
    }

    // --- descriptor heaps ----------------------------------------------------
    D3D12_DESCRIPTOR_HEAP_DESC srv_heap_desc{};
    srv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_heap_desc.NumDescriptors = 24; // eye0,1, ui, menu, depth, mask, hud t4, tiledep A/B blocks (7-12), cls (21-23)
    srv_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    if (FAILED(device->CreateDescriptorHeap(&srv_heap_desc, IID_PPV_ARGS(&m_srv_heap)))) {
        spdlog::error("[Flat3D][D3D12] Failed to create SRV heap");
        reset();
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 4; // eye0, eye1, backbuffer (rewritten per frame), coverage(1x1)

    if (FAILED(device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&m_rtv_heap)))) {
        spdlog::error("[Flat3D][D3D12] Failed to create RTV heap");
        reset();
        return false;
    }

    m_srv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    m_rtv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    const auto view_fmt = view_format_for(eye_format);

    for (int i = 0; i < 2; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = view_fmt;
        srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv_desc.Texture2D.MipLevels = 1;

        auto srv_handle = m_srv_heap->GetCPUDescriptorHandleForHeapStart();
        srv_handle.ptr += (size_t)i * m_srv_stride;
        device->CreateShaderResourceView(m_eye_tex[i].Get(), &srv_desc, srv_handle);

        D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
        rtv_desc.Format = view_fmt;
        rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

        auto rtv_handle = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv_handle.ptr += (size_t)i * m_rtv_stride;
        device->CreateRenderTargetView(m_eye_tex[i].Get(), &rtv_desc, rtv_handle);
    }

    // --- full-screen-GUI coverage: 1x1 R32_FLOAT target (RTV slot 3) + one
    // small readback buffer per ring slot. All optional — any failure just
    // leaves the coverage signal off (cursor + pause detection still work).
    {
        D3D12_RESOURCE_DESC cov_desc{};
        cov_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        cov_desc.Width = 1;
        cov_desc.Height = 1;
        cov_desc.DepthOrArraySize = 1;
        cov_desc.MipLevels = 1;
        cov_desc.Format = DXGI_FORMAT_R32_FLOAT;
        cov_desc.SampleDesc.Count = 1;
        cov_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        if (SUCCEEDED(device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &cov_desc,
                                                      D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                                      IID_PPV_ARGS(&m_coverage_rt)))) {
            D3D12_RENDER_TARGET_VIEW_DESC cov_rtv_desc{};
            cov_rtv_desc.Format = DXGI_FORMAT_R32_FLOAT;
            cov_rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            auto cov_rtv = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
            cov_rtv.ptr += (size_t)3 * m_rtv_stride;
            device->CreateRenderTargetView(m_coverage_rt.Get(), &cov_rtv_desc, cov_rtv);

            D3D12_HEAP_PROPERTIES rb_heap{};
            rb_heap.Type = D3D12_HEAP_TYPE_READBACK;

            D3D12_RESOURCE_DESC rb_desc{};
            rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rb_desc.Width = 256; // >= one R32 texel, footprint-aligned
            rb_desc.Height = 1;
            rb_desc.DepthOrArraySize = 1;
            rb_desc.MipLevels = 1;
            rb_desc.SampleDesc.Count = 1;
            rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            for (uint32_t i = 0; i < kRing; ++i) {
                if (FAILED(device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                           IID_PPV_ARGS(&m_coverage_readback[i])))) {
                    m_coverage_rt.Reset();
                    break;
                }
                m_coverage_copied[i] = false;
            }
        }
    }

    if (!create_pipelines(device)) {
        reset();
        return false;
    }

    for (uint32_t i = 0; i < kRing; ++i) {
        if (!m_cmds[i].setup(L"Flat3D compositor commands")) {
            spdlog::error("[Flat3D][D3D12] Failed to set up command ring");
            reset();
            return false;
        }
        m_depth_copied[i] = false;
    }

    m_ready = true;

    spdlog::info("[Flat3D][D3D12] Compositor ready: {}x{} per eye (format {}, colorspace {}; eyes {}, output {})",
                 eye_w, eye_h, (uint32_t)eye_format, (int)m_colorspace, hdr::name(m_eye_encoding),
                 hdr::name(m_output_encoding));

    return true;
}

bool Flat3DCompositorD3D12::create_pipelines(ID3D12Device* device) {
    // Root signature: [0] 16 root constants (b0), [1] SRV table (t0..t2),
    // static linear-clamp sampler (s0).
    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 5; // widest consumer: overlay pass t0..t4 (t4 = hud tile-depth)
    srv_range.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = 36; // max(RepackConstants=12, OverlayConstants=28, HudClassifyConstants=36)
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; // b1: HUD anchors
    params[2].Descriptor.ShaderRegister = 1;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 3;
    rs_desc.pParameters = params;
    rs_desc.NumStaticSamplers = 1;
    rs_desc.pStaticSamplers = &sampler;

    Microsoft::WRL::ComPtr<ID3DBlob> rs_blob{};
    Microsoft::WRL::ComPtr<ID3DBlob> rs_err{};

    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &rs_err))) {
        spdlog::error("[Flat3D][D3D12] Root signature serialize failed: {}",
                      rs_err != nullptr ? (const char*)rs_err->GetBufferPointer() : "?");
        return false;
    }

    if (FAILED(device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                           IID_PPV_ARGS(&m_root_sig)))) {
        spdlog::error("[Flat3D][D3D12] CreateRootSignature failed");
        return false;
    }

    // Shaders (shared HLSL, fxc at runtime like the D3D11 side).
    auto compile = [&](const char* src, const char* entry, const char* target, Microsoft::WRL::ComPtr<ID3DBlob>& out) {
        Microsoft::WRL::ComPtr<ID3DBlob> err{};
        if (FAILED(D3DCompile(src, strlen(src), "flat3d12", nullptr, nullptr, entry, target, 0, 0, &out, &err))) {
            spdlog::error("[Flat3D][D3D12] Shader compile failed ({}): {}", entry,
                          err != nullptr ? (const char*)err->GetBufferPointer() : "?");
            return false;
        }
        return true;
    };

    Microsoft::WRL::ComPtr<ID3DBlob> repack_vs{}, repack_ps{}, overlay_vs{}, overlay_ps{}, classify_vs{}, classify_ps{},
        huddepth_vs{}, huddepth_ps{};

    if (!compile(g_flat3d_repack_hlsl, "vs_main", "vs_5_0", repack_vs) ||
        !compile(g_flat3d_repack_hlsl, "ps_main", "ps_5_0", repack_ps) ||
        !compile(g_flat3d_overlay_hlsl, "vs_main", "vs_5_0", overlay_vs) ||
        !compile(g_flat3d_overlay_hlsl, "ps_main", "ps_5_0", overlay_ps) ||
        !compile(g_flat3d_hudclass_hlsl, "vs_main", "vs_5_0", classify_vs) ||
        !compile(g_flat3d_hudclass_hlsl, "ps_main", "ps_5_0", classify_ps) ||
        !compile(g_flat3d_huddepth_hlsl, "vs_main", "vs_5_0", huddepth_vs) ||
        !compile(g_flat3d_huddepth_hlsl, "ps_main", "ps_5_0", huddepth_ps)) {
        return false;
    }

    auto make_pso = [&](ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rtv_format, bool premult_blend,
                        Microsoft::WRL::ComPtr<ID3D12PipelineState>& out) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = m_root_sig.Get();
        pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (premult_blend) {
            auto& rt = pso.BlendState.RenderTarget[0];
            rt.BlendEnable = TRUE;
            rt.SrcBlend = D3D12_BLEND_ONE;
            rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = view_format_for(rtv_format);
        pso.SampleDesc.Count = 1;

        if (FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&out)))) {
            spdlog::error("[Flat3D][D3D12] CreateGraphicsPipelineState failed (rtv format {})", (uint32_t)rtv_format);
            return false;
        }
        return true;
    };

    if (!make_pso(repack_vs.Get(), repack_ps.Get(), m_backbuffer_format, false, m_repack_pso)) {
        return false;
    }

    // SbS-build PSO (LeiaSR weaver input): the repack shader targeting the
    // eye format — applies eye swap + SDR color correction to the weave.
    if (!make_pso(repack_vs.Get(), repack_ps.Get(), m_eye_format, false, m_sbs_pso)) {
        return false;
    }

    // Screenshot PSO: repack shader into an 8-bit RTV mirroring the backbuffer's
    // sRGB-ness (see screenshot_8bit_format) — the display's exact color, but
    // 8-bit so ScreenGrab doesn't wash it through a >8-bit WIC conversion.
    if (!make_pso(repack_vs.Get(), repack_ps.Get(), screenshot_8bit_format(m_backbuffer_format), false,
                  m_screenshot_pso)) {
        return false;
    }

    // Overlay PSO renders INTO the eye textures.
    if (!make_pso(overlay_vs.Get(), overlay_ps.Get(), m_eye_format, true, m_overlay_pso)) {
        return false;
    }

    // HUD world/static classification (tiny RGBA8 mask: r=class, g=anim, b=occ).
    if (!make_pso(classify_vs.Get(), classify_ps.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, false, m_classify_pso)) {
        return false;
    }

    // HUD per-tile depth pre-pass (mode 1): resolve + min-z-flood into R32F.
    if (!make_pso(huddepth_vs.Get(), huddepth_ps.Get(), DXGI_FORMAT_R32_FLOAT, false, m_huddepth_pso)) {
        return false;
    }

    // Full-screen-GUI coverage reduction (1x1 R32_FLOAT). Optional — on failure
    // the coverage signal is simply absent (cursor + pause detection remain).
    Microsoft::WRL::ComPtr<ID3DBlob> coverage_vs{}, coverage_ps{};
    if (compile(g_flat3d_coverage_hlsl, "vs_main", "vs_5_0", coverage_vs) &&
        compile(g_flat3d_coverage_hlsl, "ps_main", "ps_5_0", coverage_ps)) {
        make_pso(coverage_vs.Get(), coverage_ps.Get(), DXGI_FORMAT_R32_FLOAT, false, m_coverage_pso);
    }

    return true;
}

void Flat3DCompositorD3D12::record_overlays(ID3D12GraphicsCommandList* cmd, bool have_ui, bool have_menu,
                                            const Flat3DFrameParams& params, uint32_t eye_refresh_mask) {
    // A 3D-screenshot capture hides only the UEVR menu (layer 3) so it doesn't
    // land in the saved pair; the game HUD, crosshair and stereo cursor stay.
    // See begin_screenshot().
    const bool want_ui = params.ui_enabled && have_ui;
    const bool want_game_crosshair = params.crosshair_mode == 1 && have_ui;
    const bool want_laser = params.crosshair_mode == 2;
    const bool want_menu = !m_ss_active && have_menu;
    const bool want_cursor = params.cursor_enabled;

    // Effective mode computed in composite (depth SRV + classification state).
    const int32_t hud_mode = m_hud_mode_effective;

    if (!want_ui && !want_game_crosshair && !want_laser && !want_menu && !want_cursor) {
        return;
    }

    cmd->SetPipelineState(m_overlay_pso.Get());

    D3D12_VIEWPORT viewport{};
    viewport.Width = (float)m_eye_w;
    viewport.Height = (float)m_eye_h;
    viewport.MaxDepth = 1.0f;
    cmd->RSSetViewports(1, &viewport);

    D3D12_RECT scissor{0, 0, (LONG)m_eye_w, (LONG)m_eye_h};
    cmd->RSSetScissorRects(1, &scissor);

    // t0 = UI (heap slot 2).
    auto ui_table = m_srv_heap->GetGPUDescriptorHandleForHeapStart();
    ui_table.ptr += (size_t)2 * m_srv_stride;
    cmd->SetGraphicsRootDescriptorTable(1, ui_table);

    // The overlays (8-bit sRGB UI, menu, cursor) are converted into the EYE
    // space: an HDR eye gets them at paper white.
    const int32_t eye_space = (int32_t)m_eye_colorspace;

    const auto argb = params.crosshair_color_argb;
    const float laser[4] = {
        ((argb >> 16) & 0xFF) / 255.0f,
        ((argb >> 8) & 0xFF) / 255.0f,
        (argb & 0xFF) / 255.0f,
        ((argb >> 24) & 0xFF) / 255.0f,
    };

    for (int eye = 0; eye < 2; ++eye) {
        // Bake overlays ONLY into eyes whose scene content was refreshed this
        // present. The eye caches are persistent under AFR/pair-lock; a fresh
        // scene copy washes out the previous bake, but re-drawing the
        // translucent UI onto an eye that was NOT re-copied blends it on top of
        // its own previous bake — opacity ratchets between presents, which
        // reads as HUD flicker/shimmer (AHUD + Synced Sequential).
        if ((eye_refresh_mask & (1u << eye)) == 0) {
            continue;
        }
        const float dir = (eye == 0) ? 1.0f : -1.0f;

        auto rtv = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += (size_t)eye * m_rtv_stride;
        cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

        const float ui_shift_uv = dir * params.ui_shift_px / (float)m_eye_w;
        const float ch_shift_uv = dir * params.crosshair_shift_px / (float)m_eye_w;
        const float menu_shift_uv = dir * params.menu_shift_px / (float)m_eye_w;

        // Geometry-depth cursor: only when selected AND scene depth is bound; the
        // shader then samples depth under the tip and shifts the arrow itself.
        const int32_t cursor_geo = (params.cursor_depth_mode == 1 && m_have_depth_srv) ? 1 : 0;

        auto draw_layer = [&](int32_t layer, float shift_uv, float scale, float center_x, float center_y) {
            OverlayConstants oc{};
            // Central aspect crop of the GAME-UI texture only (layers 0/1): the
            // game constrains its HUD to a central slice matching the eye aspect,
            // so sample that slice instead of the whole (wider/taller) target.
            // Other layers (menu, cursor) are authored at eye aspect => no crop.
            // Native Render + Upscale: the game HUD (0/1) AND the UEVR menu (3)
            // draw at the perceived half width into the TOP-LEFT of a full-width
            // target — sample that top-left region (anchor 0), not the centre.
            const bool topleft = params.ui_topleft_crop && (layer == 0 || layer == 1 || layer == 3);
            const bool crop_layer = (layer == 0 || layer == 1) || topleft;
            // The menu (3) has its own factors: its texture is the whole
            // output's size regardless of the game's UI target.
            const float crop_x = !crop_layer ? 1.0f : (layer == 3 ? params.menu_crop_x : params.ui_crop_x);
            const float crop_y = !crop_layer ? 1.0f : (layer == 3 ? params.menu_crop_y : params.ui_crop_y);
            // The UI's center within the target: central (0.5) normally, or the
            // centre of the TOP-LEFT crop region (crop/2) under Native Render +
            // Upscale. Everything else — the fit-squish `scale`, the vertical
            // scene_scale, and the per-eye depth shift — is applied about that
            // centre, so the GUI still stays on-screen and squishes at depth.
            // (For central, crop*0.5 collapses to 0.5 => identical to before.)
            const float ui_cx = topleft ? crop_x * 0.5f : 0.5f;
            const float ui_cy = topleft ? crop_y * 0.5f : 0.5f;
            oc.uv_scale[0] = crop_x / scale;
            oc.uv_scale[1] = crop_y * params.scene_scale;
            oc.uv_offset[0] = ui_cx - crop_x * (0.5f + shift_uv) / scale;
            oc.uv_offset[1] = ui_cy - 0.5f * crop_y * params.scene_scale;
            oc.color[0] = laser[0];
            oc.color[1] = laser[1];
            oc.color[2] = laser[2];
            oc.color[3] = laser[3];
            oc.layer = layer;
            oc.ui_invert_alpha = params.ui_invert_alpha; // shader applies it only to game-UI layers (0/1)
            oc.ui_color_gate = params.ui_color_gate;     // zero alpha on colourless pixels (invert-0.5 tint fix)
            oc.colorspace = eye_space;
            oc.paper_white = params.paper_white_nits;
            oc.region_radius_uv = (layer == 2 || layer == 4) ? 0.0f
                                : (want_game_crosshair ? params.crosshair_region_radius : 0.0f);
            oc.region_center[0] = center_x;
            oc.region_center[1] = center_y;
            oc.dot_radius_px = (layer == 4) ? params.cursor_size_px : params.crosshair_size_px;
            oc.eye_width_px = (float)m_eye_w;
            oc.eye_height_px = (float)m_eye_h;
            // Low 4 bits = mode; bits 4..7 = x-dilation tiles, bits 8..11 = y,
            // bit 12 = the SAMPLED eye (set = right).
            // Fraction-of-screen-WIDTH radius -> MASK TILES per axis (grid 64x36),
            // with the central UI crop folded in so the neighbourhood keeps a
            // fixed on-screen shape: x needs *crop_x, y needs *crop_y.
            const int32_t base_mode = (layer == 0) ? ((hud_mode == 1 && params.hud_debug) ? 3 : hud_mode) : 0;
            const int32_t tiles_x = std::clamp(
                (int32_t)std::lround(params.hud_icon_radius * 64.0f * params.ui_crop_x), 1, 8);
            const int32_t tiles_y = std::clamp(
                (int32_t)std::lround(params.hud_icon_radius * 36.0f * params.ui_crop_y), 1, 15);
            // Which eye the bound scene_depth belongs to. Packed rather than
            // given its own float because the block is full and 28 dwords is a
            // 16-byte multiple the D3D11 cbuffer depends on. This is NOT `dir`:
            // that is the eye being DRAWN, and the overlay pass runs once per
            // eye against this one buffer.
            // Bit 12 = sampled eye, bit 13 = the eye being DRAWN (which is what
            // hud_k_px/hud_bias_px are signed for). AimShiftUV needs both to
            // re-sign those constants onto the buffer it is actually reading.
            const int32_t aim_bit = (m_depth_sampled_dir < 0.0f ? (1 << 12) : 0)
                                  | (dir < 0.0f ? (1 << 13) : 0);
            oc.hud_mode = base_mode | (tiles_x << 4) | (tiles_y << 8) | aim_bit;
            // Vertical stem reach (depth-adaptive only): signed extra dilation
            // tiles (>0 down, <0 up), capped so the loop stays bounded.
            oc.hud_stem_reach = (layer == 0 && hud_mode == 1)
                ? std::clamp((int32_t)std::lround(params.hud_stem_reach * 64.0f), -16, 16)
                : 0;
            oc.hud_k_px = dir * params.hud_k_px / params.scene_scale;
            oc.hud_bias_px = dir * params.scene_shift_px / params.scene_scale;
            oc.hud_inv_conv_uu = params.hud_inv_conv_uu;
            oc.hud_nearz_uu = params.hud_nearz_uu;
            oc.hud_depth_uscale = m_hud_depth_uscale;
            oc.hud_flat_shift_uv = dir * params.ui_shift_px / (float)m_eye_w;
            oc.cursor_depth = (layer == 4) ? cursor_geo : 0;

            static_assert(sizeof(OverlayConstants) == 28 * sizeof(uint32_t), "overlay root constant size");
            cmd->SetGraphicsRoot32BitConstants(0, 28, &oc, 0);
            cmd->DrawInstanced(3, 1, 0, 0);
        };

        if (want_ui) {
            // Depth modes ride the same flat transform (fit-scale included);
            // the shader adds only the per-pixel DELTA from the flat shift.
            draw_layer(0, ui_shift_uv, params.ui_scale, 0.5f + ch_shift_uv, params.crosshair_region_center_y);
        }
        if (want_game_crosshair) {
            draw_layer(1, ch_shift_uv, params.ui_scale, 0.5f + ch_shift_uv, params.crosshair_region_center_y);
        }
        if (want_laser) {
            draw_layer(2, ch_shift_uv, 1.0f, 0.5f + ch_shift_uv, 0.5f);
        }
        if (want_menu) {
            // The UEVR menu at its own depth.
            draw_layer(3, menu_shift_uv, params.menu_scale, 0.5f + ch_shift_uv, 0.5f);
        }
        if (want_cursor) {
            // Topmost: the stereo cursor, riding the UI layer's transform
            // (fit-scale horizontally, crop-map compensation vertically) so
            // it stays over the element it points at. Geometry mode passes the
            // MONO tip (no GUI parallax) — the shader adds the per-eye depth shift.
            const float cur_x = params.ui_scale * (params.cursor_uv[0] - 0.5f) + 0.5f
                              + (cursor_geo ? 0.0f : ui_shift_uv);
            const float cur_y = (params.cursor_uv[1] - 0.5f) / params.scene_scale + 0.5f;
            draw_layer(4, ui_shift_uv, 1.0f, cur_x, cur_y);
        }
    }
}

uint32_t Flat3DCompositorD3D12::ingest_scene(ID3D12GraphicsCommandList* cmd, ID3D12Resource* double_wide,
                                             ID3D12Resource* right_eye_src, const Flat3DFrameParams& params,
                                             ID3D12Resource* const (&targets)[2],
                                             D3D12_RESOURCE_STATES target_state) {
    // Under extreme compat the "double-wide" IS the real backbuffer (PRESENT
    // state at this point); otherwise the engine RT sits in RENDER_TARGET.
    const auto src_state = params.extreme_backbuffer_src ? D3D12_RESOURCE_STATE_PRESENT : kEngineSrcColor;
    // The AFW-warped second eye arrives in ALL_SHADER_RESOURCE (the plugin leaves it
    // there after EvaluateFrameWarp); the native-stereo-fix scene-capture is in
    // RENDER_TARGET (kEngineSrcColor).
    const auto second_src_state = params.warp_frame
        ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
        : kEngineSrcColor;

    barrier(cmd, double_wide, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);

    if (right_eye_src != nullptr) {
        barrier(cmd, right_eye_src, second_src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }

    // The second eye's own texture is copied into the pair only within one
    // format family: CopyTextureRegion across families (an 8-bit capture next
    // to a 10-bit stereo target) is invalid. Such a copy is not issued - the eye
    // keeps its last image - and counted (take_second_eye_format_failure).
    const DXGI_FORMAT second_format = right_eye_src != nullptr ? right_eye_src->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT pair_format = targets[0] != nullptr ? targets[0]->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
    const bool second_mismatch = right_eye_src != nullptr && copy_families_differ(second_format, pair_format);
    bool second_copied = false;     // this present copied (or skipped) the second eye
    uint32_t second_skipped = 0;    // eyes whose copy was not issued

    const auto copy_half = [&](int eye) {
        // Native-stereo-fix titles: only the LEFT half of the double-wide is
        // written by the engine; the RIGHT eye is rendered into the dedicated
        // scene-capture target (same consumption as the HMD submit path).
        // AFW: the engine renders ONE eye into the LEFT half; the OTHER eye is the
        // discrete warped texture (right_eye_src), a full-frame copy.
        const int fresh_eye = params.afr_left_eye ? 0 : 1;
        const bool use_capture =
            right_eye_src != nullptr &&
            ((eye == 1 && params.native_stereo_layout) ||
             (params.warp_frame && eye != fresh_eye));

        if (use_capture) {
            second_copied = true;
            if (second_mismatch) {
                barrier(cmd, targets[eye], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target_state);
                second_skipped |= 1u << eye;
                return;
            }
        }

        barrier(cmd, targets[eye], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);

        // AFR / synced sequential / AFW: the engine renders ONE view per frame and
        // it always lands in the LEFT half of the double-wide (same source
        // box the HMD AFR submit paths use) — regardless of which eye it is.
        const bool left_half_src = params.native_stereo_layout || params.afr_frame || params.warp_frame;

        D3D12_BOX box{};
        box.left = (eye == 0 || left_half_src) ? 0 : m_eye_w;
        box.right = (eye == 0 || left_half_src) ? m_eye_w : m_eye_w * 2;
        box.top = 0;
        box.bottom = m_eye_h;
        box.front = 0;
        box.back = 1;

        if (use_capture) {
            const auto sc_desc = right_eye_src->GetDesc();
            box.left = 0;
            box.right = std::min<UINT>(m_eye_w, (UINT)sc_desc.Width);
            box.bottom = std::min<UINT>(m_eye_h, sc_desc.Height);
        }

        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = use_capture ? right_eye_src : double_wide;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = targets[eye];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);

        // Eyes that get overlay draws go to RENDER_TARGET; others back to PSR.
        barrier(cmd, targets[eye], D3D12_RESOURCE_STATE_COPY_DEST, target_state);
    };

    // Both eyes go through RENDER_TARGET so overlay recording is uniform;
    // AFR frames still refresh only the fresh eye's contents. The mask records
    // which eyes actually got new scene content this present — overlays bake
    // only into those (see record_overlays).
    uint32_t eye_refresh_mask = 0b11;

    if (params.afr_frame) {
        const int fresh = params.afr_left_eye ? 0 : 1;
        const int other = 1 - fresh;
        // Synced Sequential pair lock: publish only complete pairs. On the
        // pair's FIRST present, stash the fresh eye and keep showing the
        // previous complete pair; on the second (same engine frame — the forced
        // same-state draw) publish both halves together. No fresh@T + stale@T-1
        // mismatch ever reaches the screen (judder + animated-HUD shimmer; an
        // HMD runtime would hide it via reprojection, a monitor shows it raw).
        // Anti-freeze: if a stash is already held, always publish — a missed
        // pair-second signal degrades to plain AFR instead of freezing.
        if (!params.afr_synced_pair) {
            m_pair_pending_valid = false; // left synced mode: a stale stash must never publish
        }
        const bool publish = !params.afr_synced_pair || params.afr_pair_second || m_pair_pending_valid;

        if (!publish) {
            if (m_pair_pending == nullptr && targets[0] != nullptr) {
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                auto pd = targets[0]->GetDesc();
                pd.Flags = D3D12_RESOURCE_FLAG_NONE;
                if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &pd,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_pair_pending)))) {
                    m_pair_pending.Reset();
                }
            }

            if (m_pair_pending != nullptr) {
                // AFR sources always render into the LEFT half (see copy_half).
                D3D12_BOX box{};
                box.right = m_eye_w;
                box.bottom = m_eye_h;
                box.back = 1;

                D3D12_TEXTURE_COPY_LOCATION src{};
                src.pResource = double_wide;
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

                D3D12_TEXTURE_COPY_LOCATION dst{};
                dst.pResource = m_pair_pending.Get();
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

                cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                m_pair_pending_valid = true;
                m_pair_pending_eye = fresh;
                eye_refresh_mask = 0; // held pair: both eyes keep their composited image

                // Neither eye cache was touched; both still need RENDER_TARGET
                // for the (uniform) overlay pass.
                barrier(cmd, targets[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target_state);
                barrier(cmd, targets[1], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target_state);
            } else {
                copy_half(fresh); // allocation failed: fall back to plain AFR
                eye_refresh_mask = 1u << fresh;
                barrier(cmd, targets[other], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target_state);
            }
        } else {
            // Publish the stashed first half into ITS eye slot (recorded at
            // stash time — the pair boundary is not a stable parity, so never
            // assume the stash is simply the complement of the current eye).
            if (m_pair_pending_valid && m_pair_pending != nullptr && m_pair_pending_eye != fresh) {
                barrier(cmd, targets[m_pair_pending_eye], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                barrier(cmd, m_pair_pending.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                cmd->CopyResource(targets[m_pair_pending_eye], m_pair_pending.Get());
                barrier(cmd, m_pair_pending.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                barrier(cmd, targets[m_pair_pending_eye], D3D12_RESOURCE_STATE_COPY_DEST, target_state);
                m_pair_pending_valid = false;
                copy_half(fresh);
                eye_refresh_mask = 0b11; // both halves republished together
            } else {
                m_pair_pending_valid = false;
                copy_half(fresh);
                eye_refresh_mask = 1u << fresh;
                barrier(cmd, targets[other], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target_state);
            }
        }
    } else {
        m_pair_pending_valid = false; // native/warp frame: any held stash is stale
        copy_half(0);
        copy_half(1);
    }

    barrier(cmd, double_wide, D3D12_RESOURCE_STATE_COPY_SOURCE, src_state);

    if (right_eye_src != nullptr) {
        barrier(cmd, right_eye_src, D3D12_RESOURCE_STATE_COPY_SOURCE, second_src_state);
    }

    if (second_copied && m_second_eye_streak.on_copy(second_skipped != 0)) {
        m_second_eye_failed = true;
        m_second_eye_mismatch = SecondEyeMismatch{second_format, pair_format, params.warp_frame};
    }

    // A skipped eye kept its last image: no overlay bake, no fresh scene frame.
    return eye_refresh_mask & ~second_skipped;
}

Flat3DCompositorD3D12::UiInputs Flat3DCompositorD3D12::bind_ui_inputs(ID3D12GraphicsCommandList* cmd, uint32_t slot,
                                                                      ID3D12Resource* ui_tex, ID3D12Resource* menu_tex,
                                                                      ID3D12Resource* scene_depth,
                                                                      const Flat3DFrameParams& params) {
    bool have_ui = false;

    if (ui_tex != nullptr) {
        const auto ui_desc = ui_tex->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = view_format_for(ui_desc.Format);
        srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv_desc.Texture2D.MipLevels = 1;

        auto handle = m_srv_heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += (size_t)2 * m_srv_stride;
        m_device->CreateShaderResourceView(ui_tex, &srv_desc, handle);
        have_ui = true;
        // Engine leaves the UI target in a shader-readable state; sampled as-is.
    }

    // --- HUD depth-mode resources -------------------------------------------
    m_have_depth_srv = false;
    m_hud_depth_uscale = 1.0f;
    m_depth_sampled_dir = 1.0f;

    if ((params.hud_depth_mode == 1 || params.cursor_depth_mode == 1) && scene_depth != nullptr) {
        const auto sd_desc = scene_depth->GetDesc();
        DXGI_FORMAT srv_fmt = DXGI_FORMAT_UNKNOWN;

        switch (sd_desc.Format) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            srv_fmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            break;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            srv_fmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            break;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT:
            srv_fmt = DXGI_FORMAT_R32_FLOAT;
            break;
        default:
            break;
        }

        if (srv_fmt != DXGI_FORMAT_UNKNOWN) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd_srv{};
            sd_srv.Format = srv_fmt;
            sd_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd_srv.Texture2D.MipLevels = 1;

            auto handle = m_srv_heap->GetCPUDescriptorHandleForHeapStart();
            handle.ptr += (size_t)4 * m_srv_stride;
            m_device->CreateShaderResourceView(scene_depth, &sd_srv, handle);
            m_have_depth_srv = true;
            // Double-wide depth: sample the LEFT view's half. kEngineSrcDepth
            // already includes PIXEL_SHADER_RESOURCE — no barrier needed.
            const bool dw = depth_is_double_wide(sd_desc.Width, sd_desc.Height, m_eye_w, m_eye_h);
            m_hud_depth_uscale = dw ? 0.5f : 1.0f;
            // Which eye this buffer is, for the shader-side lateral correction.
            m_depth_sampled_dir = sampled_eye_dir(params, dw);
        }
    }

    // Anchor constants (b1) — bound every frame (empty when the mode is off)
    // since the overlay shader declares the buffer unconditionally.
    if (m_anchor_cb[slot] == nullptr) {
        D3D12_HEAP_PROPERTIES up_heap{};
        up_heap.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC buf_desc{};
        buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf_desc.Width = (sizeof(HudAnchorConstants) + 255) & ~255ull;
        buf_desc.Height = 1;
        buf_desc.DepthOrArraySize = 1;
        buf_desc.MipLevels = 1;
        buf_desc.SampleDesc.Count = 1;
        buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if (SUCCEEDED(m_device->CreateCommittedResource(&up_heap, D3D12_HEAP_FLAG_NONE, &buf_desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&m_anchor_cb[slot])))) {
            void* mapped = nullptr;
            const D3D12_RANGE no_read{0, 0};
            if (SUCCEEDED(m_anchor_cb[slot]->Map(0, &no_read, &mapped))) {
                m_anchor_cb_ptr[slot] = (uint8_t*)mapped;
            }
        }
    }

    if (m_anchor_cb_ptr[slot] != nullptr) {
        HudAnchorConstants ac{};
        ac.count = (int32_t)params.anchor_count;
        ac.radius_uv = params.hud_marker_radius;
        ac.feather_uv = params.hud_marker_radius * 0.35f;

        for (uint32_t i = 0; i < params.anchor_count && i < Flat3DFrameParams::kMaxHudAnchors; ++i) {
            ac.anchors[i][0] = params.anchors[i][0];
            ac.anchors[i][1] = params.anchors[i][1];
            ac.anchors[i][2] = params.anchors[i][2];
        }

        memcpy(m_anchor_cb_ptr[slot], &ac, sizeof(ac));
        cmd->SetGraphicsRootConstantBufferView(2, m_anchor_cb[slot]->GetGPUVirtualAddress());
    }

    bool have_menu = false;

    if (menu_tex != nullptr) {
        const auto menu_desc = menu_tex->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = view_format_for(menu_desc.Format);
        srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv_desc.Texture2D.MipLevels = 1;

        auto handle = m_srv_heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += (size_t)3 * m_srv_stride;
        m_device->CreateShaderResourceView(menu_tex, &srv_desc, handle);
        have_menu = true;
        // The Framework leaves its IMGUI RT in PIXEL_SHADER_RESOURCE between
        // frames (this frame's menu is drawn AFTER the composite — the layer
        // holds last frame's menu, same one-frame latency the HMD overlay
        // path has).
    }

    return {have_ui, have_menu};
}

void Flat3DCompositorD3D12::classify_hud(ID3D12GraphicsCommandList* cmd, ID3D12Resource* ui_tex,
                                         ID3D12Resource* scene_depth, const Flat3DFrameParams& params) {
    // --- HUD world/static classification (mode 1) -----------------------------
    // Tiny mask ping-pong: classify against last frame's UI copy, then
    // snapshot the current UI as next frame's reference (BEFORE the
    // post-composite UI clear below).
    bool classification_ok = false;
    ++m_hud_classify_serial;

    if (params.hud_depth_mode == 1 && m_have_depth_srv && ui_tex != nullptr && m_classify_pso != nullptr) {
        if (m_hud_mask[0] == nullptr) {
            D3D12_HEAP_PROPERTIES props{};
            props.Type = D3D12_HEAP_TYPE_DEFAULT;

            D3D12_RESOURCE_DESC mask_desc{};
            mask_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            mask_desc.Width = kHudMaskW;
            mask_desc.Height = kHudMaskH;
            mask_desc.DepthOrArraySize = 1;
            mask_desc.MipLevels = 1;
            mask_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            mask_desc.SampleDesc.Count = 1;
            mask_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

            D3D12_CLEAR_VALUE clear_value{};
            clear_value.Format = DXGI_FORMAT_R8G8B8A8_UNORM;

            bool ok = true;
            for (int i = 0; i < 2 && ok; ++i) {
                ok = SUCCEEDED(m_device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &mask_desc,
                                                                 D3D12_RESOURCE_STATE_RENDER_TARGET, &clear_value,
                                                                 IID_PPV_ARGS(&m_hud_mask[i])));
            }

            if (ok && m_hud_mask_rtv_heap == nullptr) {
                D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
                heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
                heap_desc.NumDescriptors = 2;
                ok = SUCCEEDED(m_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_hud_mask_rtv_heap)));
            }

            if (ok) {
                for (int i = 0; i < 2; ++i) {
                    auto rtv = m_hud_mask_rtv_heap->GetCPUDescriptorHandleForHeapStart();
                    rtv.ptr += (size_t)i * m_rtv_stride;
                    m_device->CreateRenderTargetView(m_hud_mask[i].Get(), nullptr, rtv);
                    const float zero_clear[4]{};
                    cmd->ClearRenderTargetView(rtv, zero_clear, 0, nullptr);
                    barrier(cmd, m_hud_mask[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }
            } else {
                m_hud_mask[0].Reset();
                m_hud_mask[1].Reset();
            }
        }

        const auto full_ui_desc = ui_tex->GetDesc();

        if (m_hud_mask[0] != nullptr &&
            (m_hud_prev_ui == nullptr || m_hud_prev_w != full_ui_desc.Width || m_hud_prev_h != full_ui_desc.Height ||
             m_hud_prev_fmt != full_ui_desc.Format)) {
            m_hud_prev_ui.Reset();
            m_hud_prev_valid = false;

            D3D12_HEAP_PROPERTIES props{};
            props.Type = D3D12_HEAP_TYPE_DEFAULT;

            auto prev_desc = full_ui_desc;
            prev_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

            if (SUCCEEDED(m_device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &prev_desc,
                                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                            IID_PPV_ARGS(&m_hud_prev_ui)))) {
                m_hud_prev_w = full_ui_desc.Width;
                m_hud_prev_h = (uint32_t)full_ui_desc.Height;
                m_hud_prev_fmt = full_ui_desc.Format;
            }
        }

        if (m_hud_mask[0] != nullptr && m_hud_prev_ui != nullptr) {
            const int old_idx = m_mask_idx;
            const int new_idx = 1 - m_mask_idx;

            // SRVs: slot 5 = mask consumed by the overlay pass this frame;
            // slots 21..23 feed the classify pass (t0 cur, t1 prev, t2 old).
            D3D12_SHADER_RESOURCE_VIEW_DESC mask_srv{};
            mask_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            mask_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            mask_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            mask_srv.Texture2D.MipLevels = 1;

            D3D12_SHADER_RESOURCE_VIEW_DESC ui_srv_desc{};
            ui_srv_desc.Format = view_format_for(full_ui_desc.Format);
            ui_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            ui_srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            ui_srv_desc.Texture2D.MipLevels = 1;

            const auto heap_start = m_srv_heap->GetCPUDescriptorHandleForHeapStart();
            const auto at = [&](size_t i) {
                auto h = heap_start;
                h.ptr += i * m_srv_stride;
                return h;
            };

            m_device->CreateShaderResourceView(m_hud_mask[new_idx].Get(), &mask_srv, at(5));
            m_device->CreateShaderResourceView(ui_tex, &ui_srv_desc, at(21));
            m_device->CreateShaderResourceView(m_hud_prev_ui.Get(), &ui_srv_desc, at(22));
            m_device->CreateShaderResourceView(m_hud_mask[old_idx].Get(), &mask_srv, at(23));

            // Classify into mask[new].
            barrier(cmd, m_hud_mask[new_idx].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_RENDER_TARGET);

            auto mask_rtv = m_hud_mask_rtv_heap->GetCPUDescriptorHandleForHeapStart();
            mask_rtv.ptr += (size_t)new_idx * m_rtv_stride;
            cmd->OMSetRenderTargets(1, &mask_rtv, FALSE, nullptr);

            D3D12_VIEWPORT vp{};
            vp.Width = (float)kHudMaskW;
            vp.Height = (float)kHudMaskH;
            vp.MaxDepth = 1.0f;
            cmd->RSSetViewports(1, &vp);
            D3D12_RECT sc{0, 0, (LONG)kHudMaskW, (LONG)kHudMaskH};
            cmd->RSSetScissorRects(1, &sc);

            cmd->SetPipelineState(m_classify_pso.Get());

            // The classify pass runs in UI-TARGET uv, but flow and the user's
            // region settings are authored in SCREEN (eye) uv. The overlay reads
            // a central crop of the UI, so map screen->UI: extent *= crop; an
            // off-centre position re-centres about 0.5.
            const float cropx = params.ui_crop_x;
            const float cropy = params.ui_crop_y;

            HudClassifyConstants cc{};
            cc.flow_uv[0] = params.hud_flow_du * cropx;
            cc.flow_uv[1] = params.hud_flow_dv * cropy;
            cc.blend_alpha = 0.15f;
            cc.flow_valid = (params.hud_flow_valid && m_hud_prev_valid) ? 1 : 0;
            cc.translating = (params.hud_translating && m_hud_prev_valid) ? 1 : 0;
            cc.inv_mask_size[0] = 1.0f / (float)kHudMaskW;
            cc.inv_mask_size[1] = 1.0f / (float)kHudMaskH;
            cc.trans_d0_gate = params.hud_trans_gate;
            cc.rot_move_gate = params.hud_rot_gate;
            cc.occ_gate = params.hud_occ_gate;
            cc.halo_tiles = (float)params.hud_halo_tiles;
            cc.occ_safe_hw = params.hud_occ_safe_hw * cropx;
            cc.occ_safe_hh = params.hud_occ_safe_hh * cropy;
            cc.fill_radius = params.hud_fill_radius;
            cc.fill_gate = params.hud_fill_gate;
            cc.excl_count = params.hud_excl_count;
            // Screen position -> UI uv: org + v * crop (the crop is central, or
            // anchored at the target's origin under packed-native output).
            for (int e = 0; e < 4; ++e) {
                cc.excl[e][0] = params.ui_org_x + params.hud_excl[e][0] * cropx;
                cc.excl[e][1] = params.ui_org_y + params.hud_excl[e][1] * cropy;
                cc.excl[e][2] = params.hud_excl[e][2] * cropx;
                cc.excl[e][3] = params.hud_excl[e][3] * cropy;
            }
            cc.safe_center[0] = params.ui_org_x + 0.5f * cropx;
            cc.safe_center[1] = params.ui_org_y + 0.5f * cropy;

            cc.ui_invert_alpha = params.ui_invert_alpha;
            cc.ui_color_gate = params.ui_color_gate;

            static_assert(sizeof(HudClassifyConstants) == 36 * sizeof(uint32_t), "classify constant size");
            cmd->SetGraphicsRoot32BitConstants(0, 36, &cc, 0); // the whole block (through safe_center)

            auto cls_table = m_srv_heap->GetGPUDescriptorHandleForHeapStart();
            cls_table.ptr += (size_t)21 * m_srv_stride;
            cmd->SetGraphicsRootDescriptorTable(1, cls_table);

            cmd->DrawInstanced(3, 1, 0, 0);

            barrier(cmd, m_hud_mask[new_idx].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

            // Snapshot cur UI as next frame's reference (pre-clear).
            snapshot_ui(cmd, ui_tex);

            m_mask_idx = new_idx;
            classification_ok = true;
        }
    }

    // --- HUD per-tile depth pre-pass (mode 1) --------------------------------
    // Resolve + min-z-flood one nearest-surface inv-z per world tile into a
    // 64x36 R32_FLOAT texture (ping-pong), sampled by the overlay PS at t4.
    if (params.hud_depth_mode == 1 && m_have_depth_srv && classification_ok &&
        m_huddepth_pso != nullptr && scene_depth != nullptr) {
        // Lazy-create the two tile-depth targets + their RTV heap (mirrors the
        // mask-texture lazy-create above).
        if (m_huddepth_tex[0] == nullptr) {
            D3D12_HEAP_PROPERTIES props{};
            props.Type = D3D12_HEAP_TYPE_DEFAULT;

            D3D12_RESOURCE_DESC td_desc{};
            td_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td_desc.Width = kHudMaskW;
            td_desc.Height = kHudMaskH;
            td_desc.DepthOrArraySize = 1;
            td_desc.MipLevels = 1;
            td_desc.Format = DXGI_FORMAT_R32_FLOAT;
            td_desc.SampleDesc.Count = 1;
            td_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

            D3D12_CLEAR_VALUE clear_value{};
            clear_value.Format = DXGI_FORMAT_R32_FLOAT;

            bool ok = true;
            for (int i = 0; i < 2 && ok; ++i) {
                ok = SUCCEEDED(m_device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &td_desc,
                                                                 D3D12_RESOURCE_STATE_RENDER_TARGET, &clear_value,
                                                                 IID_PPV_ARGS(&m_huddepth_tex[i])));
            }

            if (ok && m_huddepth_rtv_heap == nullptr) {
                D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
                heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
                heap_desc.NumDescriptors = 2;
                ok = SUCCEEDED(m_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_huddepth_rtv_heap)));
            }

            if (ok) {
                for (int i = 0; i < 2; ++i) {
                    auto rtv = m_huddepth_rtv_heap->GetCPUDescriptorHandleForHeapStart();
                    rtv.ptr += (size_t)i * m_rtv_stride;
                    m_device->CreateRenderTargetView(m_huddepth_tex[i].Get(), nullptr, rtv);
                    const float zero_clear[4]{};
                    cmd->ClearRenderTargetView(rtv, zero_clear, 0, nullptr);
                    barrier(cmd, m_huddepth_tex[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }
            } else {
                m_huddepth_tex[0].Reset();
                m_huddepth_tex[1].Reset();
            }
        }

        if (m_huddepth_tex[0] != nullptr) {
            const auto heap_start = m_srv_heap->GetCPUDescriptorHandleForHeapStart();
            const auto at = [&](size_t i) {
                auto h = heap_start;
                h.ptr += i * m_srv_stride;
                return h;
            };

            // scene_depth SRV format: same derivation as the slot-4 depth SRV.
            const auto sd_desc = scene_depth->GetDesc();
            DXGI_FORMAT sd_fmt = DXGI_FORMAT_R32_FLOAT;
            switch (sd_desc.Format) {
            case DXGI_FORMAT_R32G8X24_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                sd_fmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
                break;
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_D24_UNORM_S8_UINT:
                sd_fmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                break;
            default:
                sd_fmt = DXGI_FORMAT_R32_FLOAT;
                break;
            }

            D3D12_SHADER_RESOURCE_VIEW_DESC mask_srv{};
            mask_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            mask_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            mask_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            mask_srv.Texture2D.MipLevels = 1;

            D3D12_SHADER_RESOURCE_VIEW_DESC sd_srv{};
            sd_srv.Format = sd_fmt;
            sd_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd_srv.Texture2D.MipLevels = 1;

            D3D12_SHADER_RESOURCE_VIEW_DESC td_srv{};
            td_srv.Format = DXGI_FORMAT_R32_FLOAT;
            td_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            td_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            td_srv.Texture2D.MipLevels = 1;

            // Persistent tile-depth SRVs (block A[2] = slot 9 = td0,
            // block B[2] = slot 12 = td1) — the textures never change.
            if (!m_huddepth_srv_made) {
                m_device->CreateShaderResourceView(m_huddepth_tex[0].Get(), &td_srv, at(9));
                m_device->CreateShaderResourceView(m_huddepth_tex[1].Get(), &td_srv, at(12));
                m_huddepth_srv_made = true;
            }

            // Per-frame block inputs: block A/B = [mask, scene_depth] at 7,8 / 10,11.
            m_device->CreateShaderResourceView(m_hud_mask[m_mask_idx].Get(), &mask_srv, at(7));
            m_device->CreateShaderResourceView(scene_depth, &sd_srv, at(8));
            m_device->CreateShaderResourceView(m_hud_mask[m_mask_idx].Get(), &mask_srv, at(10));
            m_device->CreateShaderResourceView(scene_depth, &sd_srv, at(11));

            cmd->SetPipelineState(m_huddepth_pso.Get());

            D3D12_VIEWPORT vp{};
            vp.Width = (float)kHudMaskW;
            vp.Height = (float)kHudMaskH;
            vp.MaxDepth = 1.0f;
            cmd->RSSetViewports(1, &vp);
            D3D12_RECT sc{0, 0, (LONG)kHudMaskW, (LONG)kHudMaskH};
            cmd->RSSetScissorRects(1, &sc);

            HudDepthConstants dc{};
            dc.mask_thr = 0.2f;
            dc.inv_mask_size[0] = 1.0f / (float)kHudMaskW;
            dc.inv_mask_size[1] = 1.0f / (float)kHudMaskH;
            dc.hud_depth_uscale = m_hud_depth_uscale;
            dc.hud_nearz_uu = params.hud_nearz_uu;
            dc.aspect_xy = (float)m_eye_h / (float)m_eye_w; // eye_h/eye_w
            dc.ui_crop_x = params.ui_crop_x;
            dc.ui_crop_y = params.ui_crop_y;
            dc.ui_org_x = params.ui_org_x;
            dc.ui_org_y = params.ui_org_y;
            // Lateral eye-offset correction for the PER-EYE depth buffer. This
            // pre-pass runs ONCE (not per eye), so the only direction in play is
            // the sampled buffer's - fold it straight into the coefficient.
            const float aim_uv_scale = m_eye_w > 0
                ? m_depth_sampled_dir / (float)m_eye_w / std::max(params.scene_scale, 1e-3f)
                : 0.0f;
            dc.hud_aim_k_uv = params.hud_k_px * aim_uv_scale;
            dc.hud_aim_bias_uv = params.scene_shift_px * aim_uv_scale;
            dc.hud_inv_conv_uu = params.hud_inv_conv_uu;

            const auto gpu_start = m_srv_heap->GetGPUDescriptorHandleForHeapStart();

            // The depth buffer alternates eyes in AFR / Synced Sequential: only
            // the anchor eye's presents resolve - and of those only the ones
            // whose UI matches the depth's world state - the others carry the
            // last final tile depth (td0) through the floods (HudDepthEyeAnchor).
            const bool resolve = m_huddepth_anchor.resolve_now(m_depth_sampled_dir, m_hud_classify_serial,
                                                               !params.hud_ui_ahead_of_depth);

            // Resolve (k=0) then kHudDepthDiffusePasses min-z floods, ping-pong.
            // A carry present skips k=0: its first flood reads td0 as it stands.
            for (uint32_t k = resolve ? 0u : 1u; k <= kHudDepthDiffusePasses; ++k) {
                const int write_idx = (k % 2 == 0) ? 0 : 1;
                const int read_src = (k == 0) ? 0 : (int)((k - 1) % 2); // previous write
                const size_t base_slot = (read_src == 0) ? 7 : 10;      // block A / block B

                dc.pass_idx = (!resolve && k == 1) ? -1 : (int32_t)k;
                cmd->SetGraphicsRoot32BitConstants(0, 14, &dc, 0); // through ui_org (dwords 12..13)

                barrier(cmd, m_huddepth_tex[write_idx].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_RENDER_TARGET);

                auto rtv = m_huddepth_rtv_heap->GetCPUDescriptorHandleForHeapStart();
                rtv.ptr += (size_t)write_idx * m_rtv_stride;
                cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

                auto table = gpu_start;
                table.ptr += base_slot * m_srv_stride;
                cmd->SetGraphicsRootDescriptorTable(1, table);

                cmd->DrawInstanced(3, 1, 0, 0);

                barrier(cmd, m_huddepth_tex[write_idx].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }

            // Overlay t4 = final tile-depth (td0; kHudDepthDiffusePasses is even),
            // published at slot 6 for record_overlays' t0..t4 table.
            m_device->CreateShaderResourceView(m_huddepth_tex[0].Get(), &td_srv, at(6));
        }
    }

    m_hud_mode_effective = params.hud_depth_mode;
    if (m_hud_mode_effective == 1 && (!m_have_depth_srv || !classification_ok)) {
        m_hud_mode_effective = 0;
    }
}

bool Flat3DCompositorD3D12::snapshot_ui(ID3D12GraphicsCommandList* cmd, ID3D12Resource* ui_tex) {
    if (ui_tex == nullptr) {
        return false;
    }

    // Same allocation rule as the HUD classification (it shares this copy).
    const auto ui_desc = ui_tex->GetDesc();
    if (m_hud_prev_ui == nullptr || m_hud_prev_w != ui_desc.Width || m_hud_prev_h != ui_desc.Height ||
        m_hud_prev_fmt != ui_desc.Format) {
        m_hud_prev_ui.Reset();
        m_hud_prev_valid = false;
        m_ui_hold_valid = false;

        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_DEFAULT;

        auto prev_desc = ui_desc;
        prev_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        if (FAILED(m_device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &prev_desc,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&m_hud_prev_ui)))) {
            m_hud_prev_ui.Reset();
            return false;
        }
        m_hud_prev_w = ui_desc.Width;
        m_hud_prev_h = (uint32_t)ui_desc.Height;
        m_hud_prev_fmt = ui_desc.Format;
    }

    constexpr auto kUiState =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barrier(cmd, ui_tex, kUiState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cmd, m_hud_prev_ui.Get(),
            m_hud_prev_valid ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->CopyResource(m_hud_prev_ui.Get(), ui_tex);
    barrier(cmd, m_hud_prev_ui.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(cmd, ui_tex, D3D12_RESOURCE_STATE_COPY_SOURCE, kUiState);

    m_hud_prev_valid = true;
    return true;
}

void Flat3DCompositorD3D12::coverage(ID3D12GraphicsCommandList* cmd, uint32_t slot, ID3D12Resource* ui_tex,
                                     const Flat3DFrameParams& params) {
    // --- Full-screen-GUI coverage reduction (independent of HUD mode) --------
    // Average the UI's alpha coverage to the 1x1 target and copy it into this
    // slot's readback (harvested at the top of a later composite). The UI SRV
    // (heap slot 2) is still valid here, before the post-composite UI clear.
    if (!m_coverage_disabled && m_coverage_pso != nullptr && m_coverage_rt != nullptr &&
        m_coverage_readback[slot] != nullptr && ui_tex != nullptr) {
        barrier(cmd, m_coverage_rt.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);

        auto cov_rtv = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        cov_rtv.ptr += (size_t)3 * m_rtv_stride;
        cmd->OMSetRenderTargets(1, &cov_rtv, FALSE, nullptr);

        D3D12_VIEWPORT cov_vp{};
        cov_vp.Width = 1.0f;
        cov_vp.Height = 1.0f;
        cov_vp.MaxDepth = 1.0f;
        cmd->RSSetViewports(1, &cov_vp);
        D3D12_RECT cov_sc{0, 0, 1, 1};
        cmd->RSSetScissorRects(1, &cov_sc);

        cmd->SetPipelineState(m_coverage_pso.Get());
        // Undo inverted alpha + colour gate; measure the part of the UI target
        // the eye shows (a full-screen menu fills only that part of it).
        const float cov_consts[6]{params.ui_invert_alpha, params.ui_color_gate, params.ui_org_x,
                                  params.ui_org_y,        params.ui_crop_x,     params.ui_crop_y};
        cmd->SetGraphicsRoot32BitConstants(0, 6, cov_consts, 0);
        auto ui_table = m_srv_heap->GetGPUDescriptorHandleForHeapStart(); // t0 = UI (slot 2)
        ui_table.ptr += (size_t)2 * m_srv_stride;
        cmd->SetGraphicsRootDescriptorTable(1, ui_table);
        cmd->DrawInstanced(3, 1, 0, 0);

        barrier(cmd, m_coverage_rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);

        D3D12_TEXTURE_COPY_LOCATION cov_src{};
        cov_src.pResource = m_coverage_rt.Get();
        cov_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cov_src.SubresourceIndex = 0;

        D3D12_TEXTURE_COPY_LOCATION cov_dst{};
        cov_dst.pResource = m_coverage_readback[slot].Get();
        cov_dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        cov_dst.PlacedFootprint.Offset = 0;
        cov_dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
        cov_dst.PlacedFootprint.Footprint.Width = 1;
        cov_dst.PlacedFootprint.Footprint.Height = 1;
        cov_dst.PlacedFootprint.Footprint.Depth = 1;
        cov_dst.PlacedFootprint.Footprint.RowPitch = 256; // D3D12 min copy alignment

        cmd->CopyTextureRegion(&cov_dst, 0, 0, 0, &cov_src, nullptr);
        m_coverage_copied[slot] = true;
    }
}

void Flat3DCompositorD3D12::clear_ui(ID3D12GraphicsCommandList* cmd, ID3D12Resource* ui_tex,
                                     const Flat3DFrameParams& params) {
    // Clear the redirected UI target after consuming it — Slate only draws
    // deltas on top, so without this the HUD accumulates ghost trails and a
    // fresh target shows uninitialized VRAM (the HMD paths do the same
    // post-submit clear). The engine keeps it in shader-readable state.
    if (ui_tex != nullptr) {
        constexpr auto kEngineUiState =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

        const auto ui_desc = ui_tex->GetDesc();
        D3D12_RENDER_TARGET_VIEW_DESC ui_rtv_desc{};
        ui_rtv_desc.Format = view_format_for(ui_desc.Format);
        ui_rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

        // Scratch RTV slot 2 — the repack pass rewrites it with the backbuffer below.
        auto ui_rtv = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        ui_rtv.ptr += (size_t)2 * m_rtv_stride;
        m_device->CreateRenderTargetView(ui_tex, &ui_rtv_desc, ui_rtv);

        barrier(cmd, ui_tex, kEngineUiState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        // Clear empty UI regions to alpha = ui_invert_alpha (NOT 0). Slate only
        // draws real content on top (with a=0 for titles like FF7 Rebirth), so
        // this is what lets the UI_InvertAlpha shader (1-a) tell drawn content
        // (a=0 -> opaque) from untouched empty screen (a=ui_invert_alpha ->
        // transparent). Matches the VR path's clear_rt. Alpha 0 here made every
        // empty pixel opaque black under invert, blacking out the geometry.
        const float ui_clear[4]{0.0f, 0.0f, 0.0f, params.ui_invert_alpha};
        cmd->ClearRenderTargetView(ui_rtv, ui_clear, 0, nullptr);
        barrier(cmd, ui_tex, D3D12_RESOURCE_STATE_RENDER_TARGET, kEngineUiState);
    }
}

void Flat3DCompositorD3D12::output_pair(ID3D12GraphicsCommandList* cmd, ID3D12Resource* backbuffer,
                                        uint32_t out_w, uint32_t out_h, HWND hwnd,
                                        const Flat3DFrameParams& params) {
    // Eyes back to PSR for the repack / SbS-build sampling.
    for (int eye = 0; eye < 2; ++eye) {
        barrier(cmd, m_eye_tex[eye].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    // --- 3a. LeiaSR: build SbS from the eyes and weave into the backbuffer ---
    bool leia_done = false;
    if (params.mode == (int32_t)Flat3DOutputMode::LEIA_SR) {
        // The experimental HDR weave, only with HDR eyes and
        // an HDR backbuffer. A failure there fails it for the session and this
        // present weaves SDR instead; the weaver merely being unavailable (no
        // SR runtime) is not a failure and falls through to the SbS repack.
        bool hdr_tried = false;
        if (leia_hdr_wanted() && ensure_leia_hdr(out_w, out_h)) {
            hdr_tried = true;
            build_sbs_hdr(cmd, params);
            leia_done = weave_leiasr(cmd, backbuffer, out_w, out_h, hwnd, params, true);
        }
        if (!leia_done && (!hdr_tried || m_leia_hdr_failed)) {
            build_sbs(cmd, params, out_w, out_h);
            leia_done = weave_leiasr(cmd, backbuffer, out_w, out_h, hwnd, params, false);
        }
    }

    // The lens preference tracks whether we actually wove, not the requested
    // mode: a LeiaSR frame that fell back to SbS must not leave the panel
    // lensed either. Idempotent, so this costs nothing on unchanged frames.
    set_leiasr_lens(leia_done);

    // --- 3b. Repack into the real backbuffer --------------------------------
    if (!leia_done) {
        D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
        rtv_desc.Format = view_format_for(m_backbuffer_format);
        rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

        auto bb_rtv = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        bb_rtv.ptr += (size_t)2 * m_rtv_stride;
        m_device->CreateRenderTargetView(backbuffer, &rtv_desc, bb_rtv);

        barrier(cmd, backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);

        cmd->SetPipelineState(m_repack_pso.Get());
        cmd->OMSetRenderTargets(1, &bb_rtv, FALSE, nullptr);

        D3D12_VIEWPORT viewport{};
        viewport.Width = (float)out_w;
        viewport.Height = (float)out_h;
        viewport.MaxDepth = 1.0f;
        cmd->RSSetViewports(1, &viewport);

        D3D12_RECT scissor{0, 0, (LONG)out_w, (LONG)out_h};
        cmd->RSSetScissorRects(1, &scissor);

        RepackConstants constants{};
        constants.out_size[0] = (int32_t)out_w;
        constants.out_size[1] = (int32_t)out_h;
        constants.mode = params.mode;
        constants.eye_swap = params.eye_swap ? 1 : 0;
        constants.colorspace = (int32_t)m_colorspace;
        constants.paper_white = params.paper_white_nits;
        constants.eye_colorspace = (int32_t)m_eye_colorspace;
        // Ghost reduction for the panel/glasses (SDR eyes and output only; the
        // shader gates on both spaces). On the LeiaSR path this is ACT headroom
        // instead — see build_sbs.
        constants.ghost_contrast = params.ghost_contrast;
        constants.ghost_lift = params.ghost_lift;
        constants.scene_shift_uv = params.scene_shift_px / (float)m_eye_w;
        constants.scene_scale = params.scene_scale;

        static_assert(sizeof(RepackConstants) == 12 * sizeof(uint32_t), "repack root constant size");
        cmd->SetGraphicsRoot32BitConstants(0, 12, &constants, 0);

        auto eye_table = m_srv_heap->GetGPUDescriptorHandleForHeapStart(); // t0 = eye0, t1 = eye1
        cmd->SetGraphicsRootDescriptorTable(1, eye_table);

        cmd->DrawInstanced(3, 1, 0, 0);

        barrier(cmd, backbuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    }
}

bool Flat3DCompositorD3D12::composite(ID3D12Resource* double_wide,
                                      ID3D12Resource* right_eye_src,
                                      ID3D12Resource* ui_tex,
                                      ID3D12Resource* menu_tex,
                                      ID3D12Resource* backbuffer,
                                      uint32_t out_w, uint32_t out_h,
                                      const Flat3DFrameParams& params,
                                      ID3D12Resource* scene_depth, float nearz_uu,
                                      float* out_center_uu, float* out_nearest_uu,
                                      float* out_ui_coverage,
                                      HWND hwnd,
                                      D3D12_RESOURCE_STATES scene_depth_state,
                                      const FrameGenInput* framegen) {
    if (out_center_uu != nullptr) *out_center_uu = m_center_ema_uu;
    if (out_nearest_uu != nullptr) *out_nearest_uu = -1.0f;
    if (out_ui_coverage != nullptr) *out_ui_coverage = m_coverage_ema;

    // Even Frame Pacing: nothing to defer unless this composite completes as a
    // Native frame generation present (set below).
    m_pace = {};
    m_raw_burst_this_present = -1;
    m_pace_gpu_slot = -1;

    if (!m_ready || double_wide == nullptr || backbuffer == nullptr) {
        return false;
    }

    const auto slot = (uint32_t)(m_frame % kRing);
    auto& ctx = m_cmds[slot];

    // Waiting the fence here guarantees this slot's depth readback buffer is
    // idle — harvest it BEFORE re-recording.
    ctx.wait(INFINITE);

    if (m_depth_copied[slot]) {
        read_depth_slot(slot, nearz_uu, out_center_uu, out_nearest_uu);
        m_depth_copied[slot] = false;
    }

    // Full-screen-GUI coverage: harvest this slot's readback (a couple frames
    // old — the fence wait above guarantees it's idle) and EMA-smooth.
    if (m_coverage_copied[slot] && m_coverage_readback[slot] != nullptr) {
        void* data = nullptr;
        const D3D12_RANGE read_range{0, sizeof(float)};
        if (SUCCEEDED(m_coverage_readback[slot]->Map(0, &read_range, &data)) && data != nullptr) {
            const float cov = *(const float*)data;
            const D3D12_RANGE no_write{0, 0};
            m_coverage_readback[slot]->Unmap(0, &no_write);
            if (cov >= 0.0f && cov <= 1.0f) {
                m_coverage_ema += (cov - m_coverage_ema) * 0.25f;
            }
        }
        m_coverage_copied[slot] = false;
    }
    if (out_ui_coverage != nullptr) {
        *out_ui_coverage = m_coverage_ema;
    }

    // Even Frame Pacing: when the GPU finished this slot's last Native frame
    // generation present (idle since the fence wait above).
    pace_gpu_harvest(slot);

    auto* cmd = ctx.cmd_list.Get();

    // --- 1. Refresh eye cache from the double-wide --------------------------
    // Frame generation off: the scene lands straight in the present pair
    // (m_eye_tex), left in RENDER_TARGET for the overlay pass. Armed, the ingest
    // targets the HUD-less m_scene_tex instead, the dispatch fills m_gen_tex and
    // assemble_present_pair() copies the shown pair into m_eye_tex.
    const bool framegen_ran = framegen_begin(framegen, slot);
    uint32_t framegen_alpha_mask = 0;
    uint32_t eye_refresh_mask = 0;
    PresentKind present_kind = PresentKind::REAL;
    PaceInfo pace{};
    if (framegen_ran) {
        eye_refresh_mask = framegen_present(cmd, slot, double_wide, right_eye_src, params, *framegen,
                                            framegen_alpha_mask, present_kind);
        // Even Frame Pacing: generation is active on the Native cadence while the
        // skip runs and the last scene-fresh present generated (the state a
        // present-only present inherits from it); the debug views are not paced.
        pace.kind = present_kind;
        pace.generating = framegen->native && framegen->cadence_on && framegen->debug_show == 0 &&
                          m_fg != nullptr && m_fg->state == FrameGen::State::GENERATING;
        pace.enabled = framegen->even_pacing;
        // The one-eye-per-tick cadences are only measured: which present of the
        // pair this is (Alternating: the eye drawn; Synchronized Sequential: the
        // pair's first / second present).
        if (!framegen->native) {
            pace.phase = framegen->afr ? (params.afr_left_eye ? 0 : 1) : (params.afr_pair_second ? 1 : 0);
        }
    } else {
        ID3D12Resource* const eye_targets[2]{m_eye_tex[0].Get(), m_eye_tex[1].Get()};
        eye_refresh_mask = ingest_scene(cmd, double_wide, right_eye_src, params, eye_targets,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET);
    }

    if (m_raw_dump_active) {
        record_raw_eye_dump(cmd, right_eye_src, params, eye_refresh_mask, framegen_ran);
    }

    // NOTE on overlays under AFR: the stale eye keeps last frame's UI baked
    // in (it holds a fully-composited image). This matches how the stale eye
    // works for the scene itself.

    // --- 2. UI SRV (heap slot 2, rewritten per frame) + overlays -------------
    // (Also the rebind after the frame generation dispatch, which changes the
    // descriptor heaps, root signatures and pipeline state.)
    ID3D12DescriptorHeap* heaps[] = {m_srv_heap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetGraphicsRootSignature(m_root_sig.Get());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    if (framegen_alpha_mask != 0) {
        framegen_force_alpha(cmd, framegen_alpha_mask);
    }

    // Native frame generation, present-only present (the engine skipped this
    // tick / draw): canvas / AHUD UI was not redrawn, so the UI layer is the copy
    // held from the last scene-fresh present, and HUD classification + coverage
    // are skipped (their inputs did not change). Slate may have drawn into the
    // live target meanwhile; that cannot be told apart from a partial frame, so
    // it is held too (and cleared below as always).
    const bool present_only = present_kind == PresentKind::PRESENT_ONLY;
    ID3D12Resource* const ui_layer = present_only ? (m_ui_hold_valid ? m_hud_prev_ui.Get() : nullptr) : ui_tex;
    const auto ui = bind_ui_inputs(cmd, slot, ui_layer, menu_tex, scene_depth, params);
    if (!present_only) {
        classify_hud(cmd, ui_tex, scene_depth, params);
        // Native frame generation: keep this UI for the present-only present
        // after it (mode 1's classification already made the same copy).
        if (framegen_ran && framegen->native) {
            m_ui_hold_valid = ui_tex != nullptr && (m_hud_mode_effective == 1 || snapshot_ui(cmd, ui_tex));
        }
    } else if (m_fg != nullptr && m_ui_hold_valid) {
        ++m_fg->native_held_ui;
    }

    // 3D-screenshot capture: record which eyes are refreshed this present
    // (record_overlays below hides the UEVR menu while m_ss_active).
    if (m_ss_active) {
        m_ss_captured_mask |= eye_refresh_mask;
        ++m_ss_frames;
    }

    record_overlays(cmd, ui.have_ui, ui.have_menu, params, eye_refresh_mask);

    if (!present_only) {
        coverage(cmd, slot, ui_tex, params);
    }
    clear_ui(cmd, ui_tex, params);
    output_pair(cmd, backbuffer, out_w, out_h, hwnd, params);

    // TEMPORARY (brightness flicker hunt): the raw eye dump's burst - this
    // present's final backbuffer and both eye caches as shown.
    if (m_raw_dump_active && m_raw_burst_n < kRawBurstPresents) {
        record_raw_eye_burst(cmd, backbuffer, params, eye_refresh_mask, framegen_ran, framegen_alpha_mask,
                             present_kind, ui.have_ui, ui.have_menu, present_only && ui_layer != nullptr);
    }

    // --- 4. Optional SceneDepthZ stripe readback -----------------------------
    if (params.want_depth && !m_depth_disabled && scene_depth != nullptr && nearz_uu > 0.0f) {
        const auto sd_desc = scene_depth->GetDesc();

        const bool is_r32 = sd_desc.Format == DXGI_FORMAT_R32_TYPELESS || sd_desc.Format == DXGI_FORMAT_R32_FLOAT ||
                            sd_desc.Format == DXGI_FORMAT_D32_FLOAT;
        const bool is_r24g8 = sd_desc.Format == DXGI_FORMAT_R24G8_TYPELESS || sd_desc.Format == DXGI_FORMAT_D24_UNORM_S8_UINT;
        // D32 + S8 planar family (e.g. Gotham Knights): depth plane is a
        // 32-bit float in an 8-byte texel (R32_FLOAT_X8X24 footprint).
        const bool is_d32s8 = sd_desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                              sd_desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;

        if (is_r32 || is_r24g8 || is_d32s8) {
            // Render-resolution depth keeps the double-wide shape at a smaller size.
            const bool depth_dw = depth_is_double_wide(sd_desc.Width, sd_desc.Height, m_eye_w, m_eye_h);
            const uint32_t d_eye_w = depth_dw ? (uint32_t)(sd_desc.Width / 2) : (uint32_t)sd_desc.Width;
            const uint32_t d_eye_h = sd_desc.Height;
            const uint32_t roi_x0 = (uint32_t)(d_eye_w * 0.08f);
            const uint32_t roi_w = (uint32_t)(d_eye_w * 0.92f) - roi_x0;
            const uint32_t roi_y0 = (uint32_t)(d_eye_h * 0.05f);
            const uint32_t roi_y1 = (uint32_t)(d_eye_h * 0.95f);

            // All supported layouts read 4 bytes per texel: planar depth
            // (D32S8) copies plane 0 only, which is tightly packed 32-bit.
            const uint32_t row_pitch = (roi_w * 4 + 255) & ~255u;

            if (m_depth_readback[slot] == nullptr || m_depth_roi_w != roi_w || m_depth_format != sd_desc.Format) {
                for (uint32_t i = 0; i < kRing; ++i) {
                    m_depth_readback[i].Reset();
                    m_depth_copied[i] = false;
                }

                D3D12_HEAP_PROPERTIES rb_heap{};
                rb_heap.Type = D3D12_HEAP_TYPE_READBACK;

                D3D12_RESOURCE_DESC rb_desc{};
                rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rb_desc.Width = (uint64_t)row_pitch * kDepthStripes * kStripeRows;
                rb_desc.Height = 1;
                rb_desc.DepthOrArraySize = 1;
                rb_desc.MipLevels = 1;
                rb_desc.SampleDesc.Count = 1;
                rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

                bool ok = true;
                for (uint32_t i = 0; i < kRing; ++i) {
                    if (FAILED(m_device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                 IID_PPV_ARGS(&m_depth_readback[i])))) {
                        ok = false;
                        break;
                    }
                }

                if (ok) {
                    m_depth_roi_w = roi_w;
                    m_depth_row_pitch = row_pitch;
                    m_depth_format = sd_desc.Format;
                } else {
                    spdlog::error("[Flat3D][D3D12] Failed to create depth readback buffers");
                    for (uint32_t i = 0; i < kRing; ++i) {
                        m_depth_readback[i].Reset();
                    }
                }
            }

            if (m_depth_readback[slot] != nullptr) {
                // Record the stereo state THIS capture is taken under, so the
                // readback (a few frames later, possibly at a different
                // convergence) corrects the sample column with the right
                // numbers. hud_k_px is in OUTPUT eye pixels; rescale it to
                // depth-buffer texels.
                const float aim_px_scale = m_eye_w > 0
                    ? (float)d_eye_w / (float)m_eye_w / std::max(params.scene_scale, 1e-3f)
                    : 0.0f;
                m_depth_aim[slot].k_px = params.hud_k_px * aim_px_scale;
                m_depth_aim[slot].bias_px = params.scene_shift_px * aim_px_scale;
                m_depth_aim[slot].inv_conv_uu = params.hud_inv_conv_uu;
                m_depth_aim[slot].eye_w = (float)d_eye_w;
                m_depth_aim[slot].dir = sampled_eye_dir(params, depth_dw);

                barrier(cmd, scene_depth, scene_depth_state, D3D12_RESOURCE_STATE_COPY_SOURCE);

                for (uint32_t s = 0; s < kDepthStripes; ++s) {
                    const float frac = ((float)s + 0.5f) / (float)kDepthStripes;
                    const uint32_t y = roi_y0 + (uint32_t)((roi_y1 - roi_y0 - kStripeRows) * frac);

                    D3D12_BOX box{};
                    box.left = roi_x0;
                    box.right = roi_x0 + roi_w;
                    box.top = y;
                    box.bottom = y + kStripeRows;
                    box.front = 0;
                    box.back = 1;

                    D3D12_TEXTURE_COPY_LOCATION src{};
                    src.pResource = scene_depth;
                    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    src.SubresourceIndex = 0; // depth plane

                    D3D12_TEXTURE_COPY_LOCATION dst{};
                    dst.pResource = m_depth_readback[slot].Get();
                    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    dst.PlacedFootprint.Offset = (uint64_t)s * kStripeRows * row_pitch;
                    // Planar D32S8: the depth PLANE's buffer footprint is
                    // R32_TYPELESS (the interleaved X8X24 formats are invalid
                    // as buffer footprints and poison the command list).
                    dst.PlacedFootprint.Footprint.Format = is_d32s8 ? DXGI_FORMAT_R32_TYPELESS
                                                         : is_r32  ? DXGI_FORMAT_R32_FLOAT
                                                                   : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                    dst.PlacedFootprint.Footprint.Width = roi_w;
                    dst.PlacedFootprint.Footprint.Height = kStripeRows;
                    dst.PlacedFootprint.Footprint.Depth = 1;
                    dst.PlacedFootprint.Footprint.RowPitch = row_pitch;

                    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                }

                barrier(cmd, scene_depth, D3D12_RESOURCE_STATE_COPY_SOURCE, scene_depth_state);
                m_depth_copied[slot] = true;
            }
        } else if (!m_depth_format_warned) {
            m_depth_format_warned = true;
            spdlog::warn("[Flat3D][D3D12] SceneDepthZ format {} unsupported for depth sampling", (uint32_t)sd_desc.Format);
        }
    }

    // Frame pacing: a frame generation present marks when the GPU finishes it
    // (the last command of the list) - the Native cadence for Even Frame
    // Pacing, the other cadences for the spacing in the log. Nothing on a
    // present without frame generation.
    if (framegen_ran && framegen != nullptr) {
        pace_gpu_record(cmd, slot, framegen->queue);
    }

    ctx.has_commands = true;
    ctx.execute();

    if (m_pace_gpu_slot >= 0 && ctx.last_close_failed) {
        m_pace_gpu[slot].written = false;
        m_pace_gpu_slot = -1;
    }

    // Resilience: if a frame containing the depth readback failed to close,
    // permanently disable depth sampling for the session (auto-convergence /
    // adaptive crosshair degrade) rather than losing the composite entirely.
    if (ctx.last_close_failed && m_depth_copied[slot]) {
        m_depth_disabled = true;
        m_depth_copied[slot] = false;
        spdlog::error("[Flat3D][D3D12] depth readback invalidated the command list — disabling depth sampling "
                      "(auto-convergence / adaptive crosshair will use fallbacks)");
    }

    if (ctx.last_close_failed && m_coverage_copied[slot]) {
        m_coverage_disabled = true;
        m_coverage_copied[slot] = false;
        spdlog::error("[Flat3D][D3D12] coverage readback invalidated the command list — disabling "
                      "full-screen-GUI coverage detection");
    }

    if (m_fg != nullptr) {
        if (framegen_ran && ctx.last_close_failed) {
            // Same resilience rule as the readbacks: never lose the composite to
            // frame generation work. The plain path takes over from the next present.
            m_fg->ts_written[slot] = false;
            m_fg->inactive_since = std::chrono::steady_clock::now();
            m_fg_backend.store((uint8_t)FrameGenBackend::FAILED, std::memory_order_release);
            {
                std::scoped_lock lock{m_fg_status_mtx};
                m_fg_status.backend = "disabled: the command list with frame generation work failed to close";
            }
            spdlog::error("[Flat3D][framegen] the command list with frame generation work failed to close - "
                          "frame generation disabled for this session");
        }

        if (framegen != nullptr) {
            framegen_publish(*framegen);
        }

        // Motion captures recorded from here on belong to the next present; idle
        // copies (frame generation off for a while) are released.
        framegen::advance_present_serial();
        const auto serial = framegen::present_serial();
        framegen::dlss_mv_ring().trim(serial);
        framegen::velocity_ring().trim(serial);
        framegen::dlss_depth_pairs().trim(serial);
    }

    // Submitted: the caller may now defer this present (framegen_pacing_defer).
    // Not after a command list that failed to close (nothing of it is shown).
    if (!ctx.last_close_failed) {
        m_pace = pace;
    }

    ++m_frame;

    return true;
}

double Flat3DCompositorD3D12::framegen_pacing_defer(double now_s) const {
    return m_pacer.defer_for(now_s, m_pace.kind, m_pace.generating, m_pace.enabled);
}

uint64_t Flat3DCompositorD3D12::framegen_pacing_presented(double now_s, double held_s, bool deferred) {
    m_pacer.on_present(now_s, m_pace.kind, m_pace.generating, held_s, deferred);
    const uint64_t seq = m_pacer.last_seq();

    // The timestamp this present recorded (if any) learns what it was: read back
    // a few presents later, it is matched to this present by its sequence number.
    if (m_pace_gpu_slot >= 0 && m_pace_gpu_slot < (int)kRing) {
        auto& g = m_pace_gpu[m_pace_gpu_slot];
        if (g.written) {
            g.kind = m_pace.kind;
            g.generating = m_pace.generating;
            g.t_present_s = now_s;
            g.seq = seq;
            g.deferred = deferred;
            g.phase = m_pace.phase;
            g.fed = true;
        }
    }
    m_pace_gpu_slot = -1;
    m_pace = {};
    return seq;
}

void Flat3DCompositorD3D12::framegen_pacing_deferred_result(uint64_t seq, double t_call_s, double t_return_s,
                                                            double t_queue_idle_s, bool flushed,
                                                            uint8_t flushed_by) {
    m_pacer.on_deferred_done(flushed);
    if (flushed) {
        ++m_pace_late_by[flushed_by < 5 ? flushed_by : 4];
    }
    auto& d = m_pace_deferred[seq % kPaceDeferredSlots];
    d.valid = true;
    d.seq = seq;
    d.t_call_s = t_call_s;
    // The queue idle time is measured after the Present returned; never earlier.
    d.t_shown_s = (std::max)(t_queue_idle_s, t_return_s);
}

namespace {
double pace_steady_seconds(std::chrono::steady_clock::time_point t) {
    // The pacer's time base (D3D12Component_Flat3D.cpp: flat3d_steady_seconds).
    return std::chrono::duration<double>(t.time_since_epoch()).count();
}
} // namespace

void Flat3DCompositorD3D12::pace_gpu_record(ID3D12GraphicsCommandList* cmd, uint32_t slot,
                                            ID3D12CommandQueue* queue) {
    if (m_pace_ts_failed || m_device == nullptr) {
        return;
    }

    // Created on the first Native frame generation present.
    if (m_pace_ts_heap == nullptr || m_pace_ts_readback == nullptr) {
        const char* why = nullptr;
        UINT64 hz = 0;
        if (queue == nullptr) {
            why = "no command queue";
        } else if (FAILED(queue->GetTimestampFrequency(&hz)) || hz == 0) {
            why = "GetTimestampFrequency failed";
        } else {
            D3D12_QUERY_HEAP_DESC qd{};
            qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qd.Count = kRing;

            D3D12_HEAP_PROPERTIES rb_heap{};
            rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rb{};
            rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rb.Width = kRing * sizeof(uint64_t);
            rb.Height = 1;
            rb.DepthOrArraySize = 1;
            rb.MipLevels = 1;
            rb.SampleDesc.Count = 1;
            rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            if (FAILED(m_device->CreateQueryHeap(&qd, IID_PPV_ARGS(&m_pace_ts_heap)))) {
                why = "query heap creation failed";
            } else if (FAILED(m_device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                IID_PPV_ARGS(&m_pace_ts_readback)))) {
                why = "readback buffer creation failed";
            }
        }
        if (why != nullptr) {
            m_pace_ts_failed = true;
            m_pace_ts_heap.Reset();
            m_pace_ts_readback.Reset();
            spdlog::warn("[Flat3D][pace] GPU timestamps unavailable ({}) - pacing on present times only", why);
            return;
        }
        m_pace_ts_hz = hz;
        for (auto& g : m_pace_gpu) {
            g = {};
        }
    }

    // Clock calibration (GPU ticks -> steady_clock seconds): at first use and
    // every 2 s. GetClockCalibration gives the GPU tick and the QPC value of the
    // same instant; sampling QPC and steady_clock right after maps that QPC
    // value into steady_clock seconds. A failed refresh keeps the old one.
    const double now_s = pace_steady_seconds(std::chrono::steady_clock::now());
    if (queue != nullptr && (m_pace_cal_tried_s < 0.0 || now_s - m_pace_cal_tried_s >= 2.0)) {
        m_pace_cal_tried_s = now_s;
        UINT64 gpu_ticks = 0;
        UINT64 cpu_qpc = 0;
        LARGE_INTEGER qpc_freq{};
        if (SUCCEEDED(queue->GetClockCalibration(&gpu_ticks, &cpu_qpc)) && QueryPerformanceFrequency(&qpc_freq) &&
            qpc_freq.QuadPart > 0) {
            LARGE_INTEGER qpc_now{};
            QueryPerformanceCounter(&qpc_now);
            const double steady_now_s = pace_steady_seconds(std::chrono::steady_clock::now());
            m_pace_cal_gpu_ticks = gpu_ticks;
            m_pace_cal_cpu_s = steady_now_s - (double)((int64_t)qpc_now.QuadPart - (int64_t)cpu_qpc) /
                                                  (double)qpc_freq.QuadPart;
            m_pace_cal_valid = true;
        }
    }

    cmd->EndQuery(m_pace_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot);
    cmd->ResolveQueryData(m_pace_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot, 1, m_pace_ts_readback.Get(),
                          (UINT64)slot * sizeof(uint64_t));
    m_pace_gpu[slot] = {};
    m_pace_gpu[slot].written = true;
    m_pace_gpu_slot = (int)slot;
}

void Flat3DCompositorD3D12::pace_gpu_harvest(uint32_t slot) {
    auto& g = m_pace_gpu[slot];
    if (!g.written) {
        return;
    }
    const PaceGpuSlot s = g;
    g = {};

    // A deferred present: its command list finished long before its Present
    // was called, so its timestamp says nothing about when it was shown. Its
    // DeferredPresent result does, fed here so the pacer still gets presents in
    // sequence order. No result (lost): a gap in the sequence.
    if (s.fed && s.deferred) {
        auto& d = m_pace_deferred[s.seq % kPaceDeferredSlots];
        if (d.valid && d.seq == s.seq) {
            m_pacer.on_deferred_shown(s.seq, d.t_call_s, d.t_shown_s);
        }
        if (d.seq <= s.seq) {
            d = {}; // used, or a stale one of an older present
        }
        return;
    }

    if (m_pace_ts_readback == nullptr || m_pace_ts_hz == 0) {
        return;
    }

    uint64_t ticks = 0;
    bool have = false;
    void* data = nullptr;
    const D3D12_RANGE range{(SIZE_T)slot * sizeof(uint64_t), (SIZE_T)(slot + 1) * sizeof(uint64_t)};
    if (SUCCEEDED(m_pace_ts_readback->Map(0, &range, &data)) && data != nullptr) {
        ticks = *(const uint64_t*)((const uint8_t*)data + (size_t)slot * sizeof(uint64_t));
        have = true;
        const D3D12_RANGE no_write{0, 0};
        m_pace_ts_readback->Unmap(0, &no_write);
    }

    if (!have || !s.fed || !m_pace_cal_valid) {
        return;
    }

    const double t_gpu_done_s =
        m_pace_cal_cpu_s + (double)(int64_t)(ticks - m_pace_cal_gpu_ticks) / (double)m_pace_ts_hz;
    if (s.phase >= 0) {
        m_phase_spacing.on_shown(s.seq, s.phase, s.t_present_s, t_gpu_done_s);
    } else {
        m_pacer.on_gpu_done(s.seq, s.kind, s.generating, s.t_present_s, t_gpu_done_s);
    }
}

void Flat3DCompositorD3D12::pace_gpu_release() {
    m_pace_ts_heap.Reset();
    m_pace_ts_readback.Reset();
    for (auto& g : m_pace_gpu) {
        g = {};
    }
    for (auto& d : m_pace_deferred) {
        d = {};
    }
    m_pace_gpu_slot = -1;
    m_pace_ts_hz = 0;
    m_pace_cal_valid = false;
    m_pace_cal_gpu_ticks = 0;
    m_pace_cal_cpu_s = 0.0;
    m_pace_cal_tried_s = -1.0;
}

bool Flat3DCompositorD3D12::ensure_framegen_targets() {
    if (m_scene_tex[0] != nullptr && m_scene_tex[1] != nullptr && m_gen_tex[0] != nullptr && m_gen_tex[1] != nullptr) {
        return true;
    }

    if (m_device == nullptr || m_eye_tex[0] == nullptr) {
        return false;
    }

    release_framegen_targets();

    // Eye size and format family of the present pair. The scene copy is only a
    // copy destination / FSR color input (shader read); the generated eye is the
    // FSR output and needs UAV access. sRGB-typed eye formats use the typeless
    // family (framegen_copy_format).
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto scene_desc = m_eye_tex[0]->GetDesc();
    scene_desc.Format = framegen_copy_format(scene_desc.Format);
    scene_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    auto gen_desc = scene_desc;
    gen_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    bool ok = true;
    for (int i = 0; i < 2 && ok; ++i) {
        ok = SUCCEEDED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &scene_desc,
                                                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                         IID_PPV_ARGS(&m_scene_tex[i]))) &&
             SUCCEEDED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &gen_desc,
                                                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                         IID_PPV_ARGS(&m_gen_tex[i])));
        if (ok) {
            m_scene_tex[i]->SetName(i == 0 ? L"Flat3D FrameGen scene L" : L"Flat3D FrameGen scene R");
            m_gen_tex[i]->SetName(i == 0 ? L"Flat3D FrameGen generated L" : L"Flat3D FrameGen generated R");
        }
    }

    if (!ok) {
        spdlog::error("[Flat3D][D3D12] Failed to create frame generation eye textures");
        release_framegen_targets();
        return false;
    }

    return true;
}

void Flat3DCompositorD3D12::release_framegen_targets() {
    for (int i = 0; i < 2; ++i) {
        m_scene_tex[i].Reset();
        m_gen_tex[i].Reset();
        m_scene_frame[i] = -1;
    }
}

uint32_t Flat3DCompositorD3D12::assemble_present_pair(ID3D12GraphicsCommandList* cmd,
                                                      ID3D12Resource* const (&src)[2]) {
    uint32_t mask = 0;

    for (int eye = 0; eye < 2; ++eye) {
        auto* const dst = m_eye_tex[eye].Get();

        if (src[eye] == nullptr || src[eye] == dst) {
            barrier(cmd, dst, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            continue;
        }

        barrier(cmd, src[eye], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(cmd, dst, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyResource(dst, src[eye]);
        barrier(cmd, dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        barrier(cmd, src[eye], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        mask |= 1u << eye;
    }

    return mask;
}

// --- frame generation --------------------------------------------------------

void Flat3DCompositorD3D12::framegen_load(const wchar_t* dll_dir) {
    if (m_fg == nullptr) {
        framegen::set_log_sink(&framegen_log_sink);
        m_fg = std::make_unique<FrameGen>();
    }

    if (m_fg->load_attempted) {
        return;
    }

    m_fg->load_attempted = true;
    const bool ok = m_fg->backend.load(dll_dir);
    m_fg_backend.store((uint8_t)(ok ? FrameGenBackend::READY : FrameGenBackend::FAILED), std::memory_order_release);

    std::scoped_lock lock{m_fg_status_mtx};
    m_fg_status.backend = m_fg->backend.status();
}

Flat3DCompositorD3D12::FrameGenStatus Flat3DCompositorD3D12::framegen_status() const {
    std::scoped_lock lock{m_fg_status_mtx};
    return m_fg_status;
}

void Flat3DCompositorD3D12::wait_ring_idle() {
    for (auto& ctx : m_cmds) {
        ctx.wait(2000);
    }
}

void Flat3DCompositorD3D12::framegen_release() {
    release_framegen_targets();

    if (m_fg == nullptr) {
        return;
    }

    auto& fg = *m_fg;
    fg.backend.shutdown();
    fg.resolver.shutdown();
    fg.reprojector.shutdown();
    fg.alpha_pso.Reset();
    fg.ts_heap.Reset();
    fg.ts_readback.Reset();
    for (auto& w : fg.ts_written) {
        w = false;
    }
    fg.resources = false;
    fg.active = false;
    fg.last_shown_generated = false;
    fg.state = FrameGen::State::OFF;
    fg.eye_tier[0] = fg.eye_tier[1] = 0xff;
    fg.scheduler.request_reset();
}

void Flat3DCompositorD3D12::framegen_harvest_timestamps(uint32_t slot) {
    auto& fg = *m_fg;

    if (!fg.ts_written[slot]) {
        return;
    }

    fg.ts_written[slot] = false;

    if (fg.ts_readback == nullptr || fg.ts_hz == 0) {
        return;
    }

    void* data = nullptr;
    const D3D12_RANGE range{(SIZE_T)slot * 16, (SIZE_T)slot * 16 + 16};
    if (SUCCEEDED(fg.ts_readback->Map(0, &range, &data)) && data != nullptr) {
        const auto* t = (const uint64_t*)((const uint8_t*)data + (size_t)slot * 16);
        if (t[1] > t[0]) {
            const double ms = (double)(t[1] - t[0]) * 1000.0 / (double)fg.ts_hz;
            if (ms < 1000.0) {
                fg.disp_ms_sum += ms;
                ++fg.disp_samples;
            }
        }
        const D3D12_RANGE no_write{0, 0};
        fg.ts_readback->Unmap(0, &no_write);
    }
}

bool Flat3DCompositorD3D12::framegen_begin(const FrameGenInput* in, uint32_t slot) {
    if (m_fg == nullptr) {
        return false; // frame generation never loaded: the plain path, nothing touched
    }

    auto& fg = *m_fg;
    framegen_harvest_timestamps(slot);

    const auto now = std::chrono::steady_clock::now();
    const auto disable = [&](const std::string& why) {
        m_fg_backend.store((uint8_t)FrameGenBackend::FAILED, std::memory_order_release);
        fg.inactive_since = now;
        {
            std::scoped_lock lock{m_fg_status_mtx};
            m_fg_status.backend = why;
        }
        spdlog::error("[Flat3D][framegen] disabled for this session: {}", why);
    };

    // An FFX error latches the session inside the backend: publish it so the
    // arming predicate (and with it the pacing) lets go.
    if (framegen_backend() == FrameGenBackend::READY && fg.load_attempted && !fg.backend.available()) {
        disable(fg.backend.status());
    }

    // A 3D screenshot captures the real pair (and frame generation is disarmed
    // for it anyway; this covers the present the capture begins on).
    const bool want = in != nullptr && in->armed && !m_ss_active && framegen_backend() == FrameGenBackend::READY;

    if (!want) {
        if (fg.active) {
            // Armed -> plain path: histories are void, and the scene pair goes
            // stale while the plain path refreshes m_eye_tex directly.
            fg.active = false;
            fg.inactive_since = now;
            fg.last_shown_generated = false;
            fg.state = FrameGen::State::OFF;
            fg.eye_tier[0] = fg.eye_tier[1] = 0xff;
            m_scene_frame[0] = -1;
            m_scene_frame[1] = -1;
            fg.scheduler.request_reset();
            fg.resolver.reset_eye(-1);
            fg.backend.request_reset(-1);
        }

        // Native: the skip stops with the disarm (VR's predicate also reads the
        // armed state; this makes a re-arm measure the inputs again).
        if (fg.native_health.ready() || m_fg_native_ready.load(std::memory_order_relaxed)) {
            fg.native_health.reset();
            m_fg_native_ready.store(false, std::memory_order_release);
        }
        m_ui_hold_valid = false;

        // Disarmed for a while (option off, method switch, latched error): hand
        // the memory back. The GPU-idle wait happens once.
        if (fg.resources && now - fg.inactive_since >= std::chrono::seconds(5)) {
            wait_ring_idle();
            framegen_release();
            spdlog::info("[Flat3D][framegen] disarmed for 5 s - released the frame generation resources");
        }

        return false;
    }

    if (!fg.resources) {
        // Everything below is created for the current eye size / format; the
        // pair stash may be replaced, so nothing in flight may reference it.
        wait_ring_idle();

        if (!fg.resolver.init(m_device)) {
            disable(std::string{"input resolve pass: "} + fg.resolver.status());
            return false;
        }

        if (!ensure_framegen_targets()) {
            disable("could not create the frame generation eye textures");
            return false;
        }

        const auto scene_format = m_scene_tex[0]->GetDesc().Format;

        // The stash becomes the FSR color input of the stashed eye, so it must be
        // in the scene copies' format family (differs only for sRGB-typed eyes).
        // GPU idle (above); a held half is dropped once, like a resize does.
        if (m_pair_pending != nullptr && m_pair_pending->GetDesc().Format != scene_format) {
            m_pair_pending.Reset();
            m_pair_pending_valid = false;
        }

        // Alpha fix PSO (optional: without it the generated alpha stays undefined).
        {
            ComPtr<ID3DBlob> vs{}, ps{}, err{};
            const auto len = strlen(g_framegen_alpha_hlsl);
            if (SUCCEEDED(D3DCompile(g_framegen_alpha_hlsl, len, "flat3d12_fg_alpha", nullptr, nullptr, "vs_main",
                                     "vs_5_0", 0, 0, &vs, &err)) &&
                SUCCEEDED(D3DCompile(g_framegen_alpha_hlsl, len, "flat3d12_fg_alpha", nullptr, nullptr, "ps_main",
                                     "ps_5_0", 0, 0, &ps, &err))) {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
                pso.pRootSignature = m_root_sig.Get();
                pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
                pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
                pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALPHA;
                pso.SampleMask = UINT_MAX;
                pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pso.RasterizerState.DepthClipEnable = TRUE;
                pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                pso.NumRenderTargets = 1;
                pso.RTVFormats[0] = view_format_for(m_eye_format);
                pso.SampleDesc.Count = 1;
                if (FAILED(m_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&fg.alpha_pso)))) {
                    fg.alpha_pso.Reset();
                }
            }
            if (fg.alpha_pso == nullptr) {
                spdlog::warn("[Flat3D][framegen] alpha fix pass unavailable - generated eyes keep undefined alpha");
            }
        }

        // GPU timing of the frame generation block (optional).
        fg.ts_hz = in->timestamp_hz;
        if (fg.ts_hz != 0) {
            D3D12_QUERY_HEAP_DESC qd{};
            qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qd.Count = kRing * 2;

            D3D12_HEAP_PROPERTIES rb_heap{};
            rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rb{};
            rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rb.Width = kRing * 16;
            rb.Height = 1;
            rb.DepthOrArraySize = 1;
            rb.MipLevels = 1;
            rb.SampleDesc.Count = 1;
            rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            if (FAILED(m_device->CreateQueryHeap(&qd, IID_PPV_ARGS(&fg.ts_heap))) ||
                FAILED(m_device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb,
                                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&fg.ts_readback)))) {
                fg.ts_heap.Reset();
                fg.ts_readback.Reset();
            }
        }

        m_scene_frame[0] = -1;
        m_scene_frame[1] = -1;
        fg.resources = true;
        spdlog::info("[Flat3D][framegen] pair textures ready: {}x{} per eye, eye format {}, copy format {}", m_eye_w,
                     m_eye_h, (uint32_t)m_eye_format, (uint32_t)scene_format);
    }

    // Transfer of the EYE color FSR interpolates: the eye encoding (SDR eyes
    // stay sRGB-encoded under an HDR swapchain - the repack converts them after
    // the pair is assembled), so only HDR eyes get the HDR context flag. A
    // change recreates the contexts (needs_recreate keys on it).
    const auto transfer = m_eye_colorspace == Flat3DColorSpace::HDR10_PQ ? framegen::ColorTransfer::PQ
                          : m_eye_colorspace == Flat3DColorSpace::SCRGB  ? framegen::ColorTransfer::SCRGB
                                                                         : framegen::ColorTransfer::SRGB;
    const auto scene_format = m_scene_tex[0]->GetDesc().Format;

    if (fg.backend.needs_recreate(m_device, m_eye_w, m_eye_h, scene_format, transfer)) {
        wait_ring_idle(); // ensure() destroys the old contexts
    }

    if (!fg.backend.ensure(m_device, m_eye_w, m_eye_h, scene_format, transfer)) {
        char b[96];
        snprintf(b, sizeof(b), "FSR context creation failed for %ux%u format %u - ", m_eye_w, m_eye_h,
                 (uint32_t)scene_format);
        disable(std::string{b} + fg.backend.status());
        return false;
    }

    fg.backend.set_debug_view(in->debug_view);

    // HDR eyes: the luminance range FSR decodes the transfer with - the engine's
    // own peak, else the display's (hdr::luminance_range), else FSR's default.
    // Read per dispatch: a change needs no context recreation.
    if (transfer != framegen::ColorTransfer::SRGB) {
        const float max_nits = in->hdr_max_nits > 0.0f ? in->hdr_max_nits : framegen::Backend::kDefaultMaxNits;
        const float min_nits = in->hdr_min_nits > 0.0f && in->hdr_min_nits < max_nits
                                   ? in->hdr_min_nits
                                   : framegen::Backend::kDefaultMinNits;
        fg.backend.set_luminance_range(min_nits, max_nits);

        if (min_nits != fg.lum_range_logged[0] || max_nits != fg.lum_range_logged[1]) {
            fg.lum_range_logged[0] = min_nits;
            fg.lum_range_logged[1] = max_nits;
            spdlog::info("[Flat3D][framegen] HDR luminance range {:.4f}..{:.0f} nits ({})", min_nits, max_nits,
                         in->hdr_max_nits > 0.0f ? in->hdr_range_source : "default");
        }
    }

    // The Native Stereo Fix: the depth reprojection pass (the left eye's depth
    // when no copy of the first scene pass exists). A failure is not fatal for
    // the other methods; NSF then reports the missing input unless a first-pass
    // copy is offered.
    if (in->nsf && !fg.reprojector.ready() && !fg.reprojector.init(m_device)) {
        static bool s_warned = false;
        if (!s_warned) {
            s_warned = true;
            spdlog::warn("[Flat3D][framegen] depth reprojection pass unavailable: {} - Native Stereo Fix frame "
                         "generation without a first-pass depth copy cannot dispatch",
                         fg.reprojector.status());
        }
    }

    if (!fg.active) {
        fg.active = true;
        fg.last_shown_generated = false;
        fg.nsf_left = framegen::NsfLeftDepth::NONE;
        fg.nsf_left_logged = framegen::NsfLeftDepth::NONE;
        fg.nsf_why_logged = nullptr;
        fg.state = FrameGen::State::PROVING;
        fg.scheduler.request_reset();
        {
            std::scoped_lock lock{m_fg_status_mtx};
            m_fg_status.provider = fg.backend.provider_version();
            m_fg_status.memory_per_eye = fg.backend.context_memory_bytes(0);
        }
        spdlog::info("[Flat3D][framegen] path on: method={} depth={} provider={} mem_per_eye={} MB", in->method,
                     in->depth_tag, fg.backend.provider_version(), fg.backend.context_memory_bytes(0) >> 20);
    }

    return true;
}

namespace {
// The view's rectangle inside a frame generation depth source. A rectangle the
// source reported (DLSS input depth subrect) wins when it fits. Otherwise
// AFR-family views render into the LEFT half of a double-wide depth buffer
// (same rule as copy_half and the HUD depth sampling): double-wide shaped = at
// least twice the eye width, or twice the eye aspect at any screen percentage;
// anything else is the view itself.
void framegen_depth_view_rect(const D3D12_RESOURCE_DESC& dd, const uint32_t (&rect)[4], uint32_t eye_w, uint32_t eye_h,
                              framegen::DepthSource& ds) {
    if (rect[2] != 0 && rect[3] != 0 && (uint64_t)rect[0] + rect[2] <= dd.Width && rect[1] + rect[3] <= dd.Height) {
        ds.x = rect[0];
        ds.y = rect[1];
        ds.w = rect[2];
        ds.h = rect[3];
        return;
    }

    const bool double_wide = depth_is_double_wide(dd.Width, dd.Height, eye_w, eye_h);
    if (double_wide) {
        ds.x = 0;
        ds.y = 0;
        ds.w = (uint32_t)(dd.Width / 2);
        ds.h = dd.Height;
    }
}

// Motion vector tier for one eye's dispatch (DLSS > UE velocity > camera) and
// why each higher tier was or was not used (static strings).
struct MotionPick {
    framegen::MotionInput input{};
    framegen::MotionCapture keep{}; // holds the copy texture for this dispatch
    const char* dlss_why{""};
    const char* vel_why{""};
};

// eye: Native only (-1 otherwise) - the view whose DLSS capture is used, and the
// half of a both-views UE velocity capture that is cropped.
void framegen_pick_motion(const Flat3DCompositorD3D12::FrameGenInput& in, uint32_t frame, MotionPick& p,
                          int eye = -1) {
    p = MotionPick{};
    // Object span: UE's previous object transform is one ENGINE frame old, the
    // eye's history two under AFR, one under Synced and Native (see
    // Flat3DFrameGenInputs.hpp).
    const float span = in.afr ? 2.0f : 1.0f;

    if (!in.mv_tiers_allowed) {
        p.dlss_why = in.mv_tiers_why_not;
        p.vel_why = in.mv_tiers_why_not;
        return;
    }

    const auto use = [&](framegen::MotionTier tier) {
        p.input.tier = tier;
        p.input.texture = p.keep.texture.Get();
        p.input.state = p.keep.state;
        p.input.srv_format = p.keep.srv_format;
        p.input.x = 0;
        p.input.y = 0;
        p.input.w = p.keep.w;
        p.input.h = p.keep.h;
        p.input.scale[0] = p.keep.scale[0];
        p.input.scale[1] = p.keep.scale[1];
        p.input.object_span = span;
    };

    // Native: the DLSS evaluate of this eye's view (keyed by the view, never by
    // parity); the other methods have one evaluate per frame.
    if (framegen::dlss_mv_ring().find(frame, p.keep, in.native ? eye : -1)) {
        use(framegen::MotionTier::DLSS_INPUTS);
        p.dlss_why = "used";
        p.vel_why = "not needed (DLSS motion vectors)";
        return;
    }

    const auto ds = framegen::dlss_mv_ring().stats();
    p.dlss_why = ds.captures != 0 ? (in.native ? "no DLSS motion vectors of this view for this frame"
                                               : "no DLSS motion vectors for this frame")
               : ds.refused != 0  ? "DLSS motion vectors refused (unsupported format or region)"
                                  : "no DLSS motion vectors seen (DLSS off, or the game does not use it)";

    // Native Stereo Fix: one UE velocity capture per scene pass (view 0 = the
    // primary pass, left eye; view 1 = the capture pass, right eye).
    if (framegen::velocity_ring().find(frame, p.keep, in.nsf ? eye : -1)) {
        use(framegen::MotionTier::UE_VELOCITY);
        // Native double-wide: the capture holds both views; this eye's half.
        if (in.native && !in.nsf && eye >= 0 && p.keep.w >= 2) {
            const uint32_t half = p.keep.w / 2;
            p.input.x = eye == 0 ? 0 : half;
            p.input.w = half;
        }
        p.vel_why = "used";
        return;
    }

    const auto& harvest = framegen::velocity_harvest();
    const auto c = harvest.census();
    p.vel_why = !harvest.enabled()    ? "harvest off (DLSS motion vectors arrived recently)"
              : c.format_matches == 0 ? "no UE velocity target seen (no RGBA16 / RG16 UNORM target went to a compute read)"
              : c.extent_matches == 0 ? "velocity-shaped targets seen, none with the scene extent"
                                      : "no UE velocity capture for this frame";
}
} // namespace

uint32_t Flat3DCompositorD3D12::framegen_present(ID3D12GraphicsCommandList* cmd, uint32_t slot,
                                                 ID3D12Resource* double_wide, ID3D12Resource* right_eye_src,
                                                 const Flat3DFrameParams& params, const FrameGenInput& in,
                                                 uint32_t& alpha_fix_mask, PresentKind& kind) {
    if (in.native) {
        return framegen_present_native(cmd, slot, double_wide, right_eye_src, params, in, alpha_fix_mask, kind);
    }

    auto& fg = *m_fg;
    constexpr auto kRest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    alpha_fix_mask = 0;
    kind = PresentKind::REAL;
    const uint32_t frame = params.presenting_frame;

    // Left the Native cadence while armed (method switch): its skip stops.
    if (fg.native_health.ready() || m_fg_native_ready.load(std::memory_order_relaxed)) {
        fg.native_health.reset();
        m_fg_native_ready.store(false, std::memory_order_release);
    }

    // 1. Ingest into the HUD-less scene pair (rests in PSR). The pair lock is the
    // unchanged ingest_scene(): the pair-first stash still lands in m_pair_pending.
    // AFR refreshes only the fresh eye; the other eye's copy keeps its real
    // previous frame (the cross-check below reads both stamps).
    ID3D12Resource* const scene[2]{m_scene_tex[0].Get(), m_scene_tex[1].Get()};
    const int64_t prev_scene_frame[2]{m_scene_frame[0], m_scene_frame[1]};
    const uint32_t refresh = ingest_scene(cmd, double_wide, right_eye_src, params, scene, kRest);

    for (int e = 0; e < 2; ++e) {
        if ((refresh & (1u << e)) != 0) {
            m_scene_frame[e] = (int64_t)frame;
        }
    }

    // 2. Schedule this present: one dispatch per present in both cadences.
    // fresh_eye is the MEASURED eye (AFR: the per-draw eye record; Synced: the
    // popped pair record), set in VR::build_flat3d_frame_params.
    framegen::PresentInput pin{};
    pin.method = in.afr ? framegen::Method::AFR : framegen::Method::SYNCED;
    pin.armed = true;
    pin.synced_pair = params.afr_synced_pair;
    pin.pair_second = params.afr_pair_second;
    pin.record_valid = params.afr_pair_record_valid;
    pin.new_engine_frame = params.new_engine_frame;
    pin.presenting_frame = frame;
    pin.drop_serial = params.afr_pair_drop_serial;
    pin.fresh_eye = (uint8_t)(params.afr_left_eye ? 0 : 1);
    pin.refresh_mask = refresh;
    const auto d = fg.scheduler.on_present(pin);

    // Motion vector census: one line per change of (tier, reasons) per eye, at
    // most every 2 s (the first one always), so a single log tells which tier
    // engaged and why the higher ones did not.
    const auto log_census = [&](int eye, uint8_t tier, const MotionPick& p) {
        fg.why_dlss[eye] = p.dlss_why;
        fg.why_vel[eye] = p.vel_why;
        const uintptr_t key = (uintptr_t)p.dlss_why * 31u + (uintptr_t)p.vel_why * 7u + tier + 1u;
        const auto now = std::chrono::steady_clock::now();
        if (key != fg.census_key[eye] &&
            (fg.census_key[eye] == 0 || now - fg.census_logged[eye] >= std::chrono::seconds(2))) {
            fg.census_key[eye] = key;
            fg.census_logged[eye] = now;
            spdlog::info("[Flat3D][framegen] mv census: eye={} frame={} cadence={} tier={} | dlss: {} | ue-velocity: {}",
                         eye == 0 ? "L" : "R", frame, in.afr ? "afr" : "synced", FrameGen::tier_tag(tier), p.dlss_why,
                         p.vel_why);
        }
    };

    uint8_t show = d.show_generated;
    bool failed = false;
    int failed_eye = -1;

    // AFR cross-check on the compositor's own scene stamps (independent of the
    // scheduler's bookkeeping): the generated eye's history is its real frame
    // N-2, and the eye shown beside it holds its real frame N-1.
    if (in.afr && show != 0 && d.dispatch != 0) {
        const int e = pin.fresh_eye & 1;
        const int o = 1 - e;
        if (show != (uint8_t)(1u << e) || prev_scene_frame[e] != (int64_t)frame - 2 ||
            m_scene_frame[o] != (int64_t)frame - 1) {
            show = 0;
            ++fg.afr_crosscheck;
            fg.scheduler.on_show_cancelled();
            fg.scheduler.request_reset();
        }
    }

    if (in.afr && params.new_engine_frame && !params.afr_pair_record_valid) {
        ++fg.no_record;
    }

    // 3. Resolve + dispatch. Each resolve sits right next to its dispatch, on the
    // present whose depth belongs to that eye's draw.
    if (d.dispatch != 0) {
        const bool timed = fg.ts_heap != nullptr && fg.ts_readback != nullptr;
        if (timed) {
            cmd->EndQuery(fg.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
        }

        for (int e = 0; e < 2 && !failed; ++e) {
            const uint8_t bit = (uint8_t)(1u << e);
            if ((d.dispatch & bit) == 0) {
                continue;
            }

            // Color: the stash on the stash present (the stashed eye exists only
            // there, COPY_DEST at rest), else this present's scene copy.
            ID3D12Resource* color = nullptr;
            D3D12_RESOURCE_STATES color_state = kRest;
            if (refresh == 0) {
                if (m_pair_pending != nullptr && m_pair_pending_valid && m_pair_pending_eye == e) {
                    color = m_pair_pending.Get();
                    color_state = D3D12_RESOURCE_STATE_COPY_DEST;
                }
            } else if ((refresh & bit) != 0) {
                color = scene[e];
            }

            if (in.depth == nullptr || !in.depth_trusted) {
                ++fg.no_depth;
                fg.state = FrameGen::State::NO_DEPTH;
                failed = true;
                failed_eye = e;
                break;
            }

            if (color == nullptr) {
                ++fg.dispatch_fail;
                fg.state = FrameGen::State::DISPATCH_FAIL;
                failed = true;
                failed_eye = e;
                break;
            }

            framegen::DepthSource ds{};
            ds.texture = in.depth;
            ds.state = in.depth_state;
            ds.reversed_z = true;
            framegen_depth_view_rect(in.depth->GetDesc(), in.depth_rect, m_eye_w, m_eye_h, ds);

            // Motion vector tier for this eye's frame (DLSS > UE velocity > camera).
            MotionPick pick{};
            framegen_pick_motion(in, frame, pick);

            framegen::EyeInputs inputs{};
            if (!fg.resolver.resolve_eye(cmd, e, frame, ds, m_eye_w, m_eye_h, inputs,
                                         pick.input.tier != framegen::MotionTier::CAMERA_ONLY ? &pick.input : nullptr)) {
                ++fg.no_camera;
                fg.state = FrameGen::State::NO_CAMERA;
                failed = true;
                failed_eye = e;
                break;
            }

            // A tier change restarts this eye's history (the vectors' meaning changed).
            const uint8_t tier = (uint8_t)inputs.tier;
            const bool tier_restart = fg.eye_tier[e] != 0xff && fg.eye_tier[e] != tier && (d.reset & bit) == 0;
            log_census(e, tier, pick);

            if (!fg.backend.dispatch_eye(cmd, e, color, color_state, m_gen_tex[e].Get(), kRest, inputs,
                                         (d.reset & bit) != 0 || tier_restart)) {
                fg.resolver.reset_eye(e); // resolved but not dispatched
                ++fg.dispatch_fail;
                fg.state = FrameGen::State::DISPATCH_FAIL;
                failed = true;
                failed_eye = e;
                break;
            }

            fg.eye_tier[e] = tier;
            if (tier < 3) {
                ++fg.tier_count[tier][e];
            }

            // The interpolator restarted this eye on its own (camera jump hint, tier
            // change): what it belongs to must not show generated (Synced: the pair,
            // AFR: this eye).
            if (fg.backend.last_dispatch_was_reset(e) && (d.reset & bit) == 0) {
                fg.scheduler.on_history_restarted(e);
                if (tier_restart) {
                    ++fg.tier_restarts;
                } else {
                    ++fg.history_restarts;
                }
                show = in.afr ? (uint8_t)(show & ~bit) : (uint8_t)0;
            }
        }

        if (timed) {
            cmd->EndQuery(fg.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
            cmd->ResolveQueryData(fg.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, fg.ts_readback.Get(),
                                  (uint64_t)slot * 16);
            fg.ts_written[slot] = !failed; // a refused dispatch recorded no FSR work: not a sample
        }
    }

    if (failed) {
        // AFR: the two eye histories are independent, only the failed one goes.
        if (in.afr && failed_eye >= 0) {
            fg.scheduler.on_dispatch_failed_eye(failed_eye);
        } else {
            fg.scheduler.on_dispatch_failed();
        }
        show = 0;
    } else if (in.afr ? params.new_engine_frame : refresh != 0) {
        fg.state = show != 0            ? FrameGen::State::GENERATING
                 : d.dispatch != 0      ? FrameGen::State::PROVING
                 : in.afr               ? FrameGen::State::NO_RECORD
                                        : FrameGen::State::NO_PAIR;
    }

    // 4. The pair to show. Debug: 2 = real frames only (the real pair every
    // present, today's cadence), 1 = generated frames only (the generated pair
    // is held over the real present that follows it).
    if (in.debug_show == 2) {
        show = 0;
    }

    ID3D12Resource* src[2]{};
    if (show != 0) {
        // Generated eyes from m_gen_tex; AFR: the other eye is its real frame N-1.
        for (int e = 0; e < 2; ++e) {
            src[e] = (show & (1u << e)) != 0 ? m_gen_tex[e].Get() : (m_scene_frame[e] >= 0 ? scene[e] : nullptr);
        }
        alpha_fix_mask = show;
        fg.last_shown_generated = true;
        ++fg.shown_gen;
        kind = PresentKind::GENERATED;
    } else if (in.debug_show == 1 && fg.last_shown_generated) {
        // Hold: m_eye_tex still has the generated pair with its overlays, so a
        // null source with no overlay bake re-presents it bit-identically.
        fg.last_shown_generated = false;
        ++fg.shown_gen;
    } else {
        // The real pair (AFR: fresh + stale, as without frame generation); an eye
        // with no scene copy yet (first armed presents) keeps the image m_eye_tex
        // already holds, without a re-bake.
        for (int e = 0; e < 2; ++e) {
            src[e] = m_scene_frame[e] >= 0 ? scene[e] : nullptr;
        }
        fg.last_shown_generated = false;
        ++fg.shown_real;
    }

    return assemble_present_pair(cmd, src);
}

namespace {
// Native: eye's rectangle inside the shared depth source. A per-view rectangle
// the source reported (DLSS input depth subrect of that view) wins when it fits;
// otherwise a double-wide shaped depth (at least twice the eye width, or twice
// the eye aspect at any screen percentage) holds the left view in its left half
// and the right view in its right half; anything else is the eye itself (the
// single-width depth of one view: NSF).
void framegen_native_depth_rect(const D3D12_RESOURCE_DESC& dd, const uint32_t (&rect)[4], int eye, uint32_t eye_w,
                                uint32_t eye_h, framegen::DepthSource& ds) {
    if (rect[2] != 0 && rect[3] != 0 && (uint64_t)rect[0] + rect[2] <= dd.Width && rect[1] + rect[3] <= dd.Height) {
        ds.x = rect[0];
        ds.y = rect[1];
        ds.w = rect[2];
        ds.h = rect[3];
        return;
    }

    const bool double_wide = depth_is_double_wide(dd.Width, dd.Height, eye_w, eye_h);
    if (double_wide) {
        const uint32_t half = (uint32_t)(dd.Width / 2);
        ds.x = eye == 0 ? 0 : half;
        ds.y = 0;
        ds.w = half;
        ds.h = dd.Height;
    }
}

// Native Stereo Fix: one view's depth (single width). A view rectangle the
// source reported (DLSS input depth subrect) when it fits, the whole texture
// otherwise.
void framegen_fit_view_rect(const D3D12_RESOURCE_DESC& dd, const uint32_t (&rect)[4], framegen::DepthSource& ds) {
    if (rect[2] != 0 && rect[3] != 0 && (uint64_t)rect[0] + rect[2] <= dd.Width && rect[1] + rect[3] <= dd.Height) {
        ds.x = rect[0];
        ds.y = rect[1];
        ds.w = rect[2];
        ds.h = rect[3];
    }
}

// Whether a depth source is double-wide shaped for the eye size (Native needs
// one that holds both views, or one depth per eye).
bool framegen_depth_is_double_wide(const D3D12_RESOURCE_DESC& dd, uint32_t eye_w, uint32_t eye_h) {
    return depth_is_double_wide(dd.Width, dd.Height, eye_w, eye_h);
}
} // namespace

uint32_t Flat3DCompositorD3D12::framegen_present_native(ID3D12GraphicsCommandList* cmd, uint32_t slot,
                                                        ID3D12Resource* double_wide, ID3D12Resource* right_eye_src,
                                                        const Flat3DFrameParams& params, const FrameGenInput& in,
                                                        uint32_t& alpha_fix_mask, PresentKind& kind) {
    auto& fg = *m_fg;
    constexpr auto kRest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    alpha_fix_mask = 0;
    const uint32_t frame = params.presenting_frame;
    ID3D12Resource* const scene[2]{m_scene_tex[0].Get(), m_scene_tex[1].Get()};

    // 1. Scene-fresh vs present-only, from the measured evidence set in
    // VR::build_flat3d_frame_params: an engine-frame change carries the scene
    // (fresh), no change = the engine skipped this tick / draw (present-only).
    // Both eyes' draw records (afr_pair_record_valid) prove a fresh frame. Only a
    // fresh present ingests; a present-only one shows the HUD-less scene cache.
    const bool fresh = params.new_engine_frame;
    uint32_t refresh = 0;
    if (fresh) {
        refresh = ingest_scene(cmd, double_wide, right_eye_src, params, scene, kRest);
        // NSF without its capture target: the right half of the double-wide is
        // not the right eye (the plain path shows that too) - not evidence.
        if (in.nsf && right_eye_src == nullptr) {
            refresh &= 0b01u;
        }
        for (int e = 0; e < 2; ++e) {
            if ((refresh & (1u << e)) != 0) {
                m_scene_frame[e] = (int64_t)frame;
            }
        }
        ++fg.native_fresh;
        if (!params.afr_pair_record_valid) {
            ++fg.native_no_records;
        }
    } else {
        ++fg.native_po;
    }

    // 2. Inputs of both eyes for this frame (the skip's health): draw records,
    // trusted depth, camera records of both eyes. NSF: `depth` is the right
    // eye's; the left eye's is the offered first-pass copy or, failing that, the
    // right eye's reprojected into the left eye's view (pick_nsf_left_depth).
    bool inputs_ok = false;
    bool depth_missing = false;
    framegen::NsfLeftDepth nsf_left = framegen::NsfLeftDepth::NONE;
    if (fresh) {
        const char* missing = "";
        framegen::CameraRecord cam{};
        if (!params.afr_pair_record_valid) {
            missing = "no draw records of both eyes for this frame";
        } else if (refresh != 0b11u) {
            missing = "the right eye's scene-capture target is missing (Native Stereo Fix)";
        } else if (in.depth == nullptr || !in.depth_trusted) {
            missing = in.depth_name;
            depth_missing = true;
        } else if (!in.nsf && !framegen_depth_is_double_wide(in.depth->GetDesc(), m_eye_w, m_eye_h) &&
                   in.depth_rect_eye[1][2] == 0) {
            missing = "the depth source holds one view only (not double-wide)";
        } else if (!framegen::camera_ring().find(frame, 0, cam) || !framegen::camera_ring().find(frame, 1, cam)) {
            missing = "no camera record of both eyes for this frame";
        } else if (in.nsf) {
            framegen::NsfLeftDepthInput li{};
            li.right_ok = true;
            li.dsv_split_ok = in.nsf_left_offer == framegen::NsfLeftDepth::DSV_SPLIT && in.depth_left != nullptr;
            li.dlss_pair_ok = in.nsf_left_offer == framegen::NsfLeftDepth::DLSS_PAIR && in.depth_left != nullptr;
            li.reproject_ok = fg.reprojector.ready();
            nsf_left = framegen::pick_nsf_left_depth(li);
            if (nsf_left == framegen::NsfLeftDepth::NONE) {
                missing = "no left-eye depth: no copy of the first scene pass, and the depth reprojection pass is "
                          "unavailable (see log)";
                depth_missing = true;
            } else {
                inputs_ok = true;
            }
        } else {
            inputs_ok = true;
        }
        fg.native_missing = missing;

        // NSF: which left-eye depth this frame uses (one log line per change,
        // at most every 2 s; the 5 s line counts them).
        if (in.nsf && inputs_ok) {
            fg.nsf_left = nsf_left;
            ++fg.nsf_left_n[(int)nsf_left & 3];
            const char* why = nsf_left == framegen::NsfLeftDepth::REPROJECTED ? in.nsf_left_why : "";
            const auto now = std::chrono::steady_clock::now();
            if ((nsf_left != fg.nsf_left_logged || why != fg.nsf_why_logged) &&
                (fg.nsf_left_logged_at.time_since_epoch().count() == 0 ||
                 now - fg.nsf_left_logged_at >= std::chrono::seconds(2))) {
                fg.nsf_left_logged = nsf_left;
                fg.nsf_why_logged = why;
                fg.nsf_left_logged_at = now;
                spdlog::info("[Flat3D][framegen] NSF depth: right eye = {}; left eye = {}{}{} (dlss_evaluates={} "
                             "dsv_windows={})",
                             in.depth_name, FrameGen::nsf_left_text(nsf_left), why[0] != '\0' ? " - " : "", why,
                             in.nsf_dlss_evaluates, in.nsf_dsv_windows);
            }
        }
    }

    // 3. Schedule.
    framegen::PresentInput pin{};
    pin.method = framegen::Method::NATIVE;
    pin.armed = true;
    pin.cadence_on = in.cadence_on;
    pin.record_valid = params.afr_pair_record_valid;
    pin.new_engine_frame = fresh;
    pin.presenting_frame = frame;
    pin.drop_serial = params.afr_pair_drop_serial;
    pin.refresh_mask = refresh;
    const auto d = fg.scheduler.on_present(pin);

    uint8_t show = d.show_generated;
    bool failed = false;

    // A dispatch without its inputs must not run (the health above also stops
    // the skip after a while).
    if (d.dispatch != 0 && !inputs_ok) {
        if (depth_missing) {
            ++fg.no_depth;
            fg.state = FrameGen::State::NO_DEPTH;
        } else {
            ++fg.no_camera;
            fg.state = FrameGen::State::NO_CAMERA;
        }
        failed = true;
    }

    const auto log_census = [&](int eye, uint8_t tier, const MotionPick& p) {
        fg.why_dlss[eye] = p.dlss_why;
        fg.why_vel[eye] = p.vel_why;
        const uintptr_t key = (uintptr_t)p.dlss_why * 31u + (uintptr_t)p.vel_why * 7u + tier + 1u;
        const auto now = std::chrono::steady_clock::now();
        if (key != fg.census_key[eye] &&
            (fg.census_key[eye] == 0 || now - fg.census_logged[eye] >= std::chrono::seconds(2))) {
            fg.census_key[eye] = key;
            fg.census_logged[eye] = now;
            spdlog::info("[Flat3D][framegen] mv census: eye={} frame={} cadence=native tier={} | dlss: {} | "
                         "ue-velocity: {}",
                         eye == 0 ? "L" : "R", frame, FrameGen::tier_tag(tier), p.dlss_why, p.vel_why);
        }
    };

    // 4. Resolve + dispatch both eyes on this command list (one engine frame of
    // history each: the same eye's previous fresh frame).
    if (d.dispatch != 0 && !failed) {
        const bool timed = fg.ts_heap != nullptr && fg.ts_readback != nullptr;
        if (timed) {
            cmd->EndQuery(fg.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
        }

        // NSF: the right eye first - a reprojected left eye is built from its
        // resolved depth. Both eyes are resolved before either is dispatched.
        const int order[2]{in.nsf ? 1 : 0, in.nsf ? 0 : 1};
        bool right_resolved = false;
        framegen::EyeInputs eye_inputs[2]{};
        MotionPick eye_pick[2]{};
        bool eye_resolved[2]{};
        for (int k = 0; k < 2 && !failed; ++k) {
            const int e = order[k];
            const uint8_t bit = (uint8_t)(1u << e);
            if ((d.dispatch & bit) == 0) {
                continue;
            }

            framegen::DepthSource ds{};
            ds.texture = in.depth;
            ds.state = in.depth_state;
            ds.reversed_z = true;
            if (!in.nsf) {
                framegen_native_depth_rect(in.depth->GetDesc(), in.depth_rect_eye[e], e, m_eye_w, m_eye_h, ds);
            } else if (e == 1) {
                framegen_fit_view_rect(in.depth->GetDesc(), in.depth_rect_eye[1], ds);
            } else if (nsf_left == framegen::NsfLeftDepth::REPROJECTED) {
                // The right eye's normalised depth (resolved above) in the left eye's view.
                constexpr auto kNpsr = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                ID3D12Resource* const right_depth = right_resolved ? fg.resolver.depth_texture(1) : nullptr;
                if (right_depth == nullptr ||
                    !fg.reprojector.reproject(cmd, frame, 1, 0, right_depth, kNpsr, m_eye_w, m_eye_h)) {
                    ++fg.nsf_reproj_fail;
                    ++fg.dispatch_fail;
                    fg.state = FrameGen::State::DISPATCH_FAIL;
                    failed = true;
                    break;
                }
                ds.texture = fg.reprojector.output();
                ds.state = kNpsr;
            } else {
                // The offered copy of the first scene pass (DSV split / DLSS pair).
                ds.texture = in.depth_left;
                ds.state = in.depth_left_state;
                framegen_fit_view_rect(in.depth_left->GetDesc(), in.depth_left_rect, ds);
            }

            // Motion vectors of this eye's view (DLSS per view > UE velocity half >
            // camera). NSF: each eye has its own (the right eye's capture pass:
            // its DLSS evaluate, view 1 of the frame, or its own UE velocity
            // capture); the camera tier when neither exists.
            MotionPick& pick = eye_pick[e];
            framegen_pick_motion(in, frame, pick, e);

            if (!fg.resolver.resolve_eye(cmd, e, frame, ds, m_eye_w, m_eye_h, eye_inputs[e],
                                         pick.input.tier != framegen::MotionTier::CAMERA_ONLY ? &pick.input : nullptr)) {
                ++fg.no_camera;
                fg.state = FrameGen::State::NO_CAMERA;
                failed = true;
                break;
            }
            eye_resolved[e] = true;
            right_resolved = right_resolved || e == 1;
        }

        for (int k = 0; k < 2 && !failed; ++k) {
            const int e = order[k];
            const uint8_t bit = (uint8_t)(1u << e);
            if (!eye_resolved[e]) {
                continue;
            }
            const framegen::EyeInputs& inputs = eye_inputs[e];
            const MotionPick& pick = eye_pick[e];

            const uint8_t tier = (uint8_t)inputs.tier;
            const bool tier_restart = fg.eye_tier[e] != 0xff && fg.eye_tier[e] != tier && (d.reset & bit) == 0;
            log_census(e, tier, pick);

            if (!fg.backend.dispatch_eye(cmd, e, scene[e], kRest, m_gen_tex[e].Get(), kRest, inputs,
                                         (d.reset & bit) != 0 || tier_restart)) {
                fg.resolver.reset_eye(e);
                ++fg.dispatch_fail;
                fg.state = FrameGen::State::DISPATCH_FAIL;
                failed = true;
                break;
            }

            fg.eye_tier[e] = tier;
            if (tier < 3) {
                ++fg.tier_count[tier][e];
            }

            // The interpolator restarted this eye on its own (camera jump, tier
            // change): the pair of this present shows real (both eyes are shown
            // from one time, never one generated beside one real).
            if (fg.backend.last_dispatch_was_reset(e) && (d.reset & bit) == 0) {
                fg.scheduler.on_history_restarted(e);
                if (tier_restart) {
                    ++fg.tier_restarts;
                } else {
                    ++fg.history_restarts;
                }
                show = 0;
            }
        }

        if (timed) {
            cmd->EndQuery(fg.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
            cmd->ResolveQueryData(fg.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, fg.ts_readback.Get(),
                                  (uint64_t)slot * 16);
            fg.ts_written[slot] = !failed;
        }
    }

    if (failed) {
        // The two eyes of a Native pair are one history: both go.
        fg.scheduler.on_dispatch_failed();
        fg.resolver.reset_eye(-1);
        show = 0;
    } else if (fresh) {
        fg.state = !in.cadence_on   ? FrameGen::State::NATIVE_WAIT
                 : show != 0        ? FrameGen::State::GENERATING
                 : d.dispatch != 0  ? FrameGen::State::PROVING
                                    : FrameGen::State::NATIVE_CADENCE;
    }

    // 5. The skip's health (fresh presents only; present-only frames carry no
    // new inputs).
    if (fresh) {
        const bool was = fg.native_health.ready();
        const bool ready = fg.native_health.on_fresh(inputs_ok, show != 0, in.cadence_on);
        if (ready != was) {
            if (ready) {
                spdlog::info("[Flat3D][framegen] native: inputs of both eyes ready - the engine skips every other "
                             "tick / draw now");
            } else {
                spdlog::warn("[Flat3D][framegen] native: {} - back to full rate (needs {} clean frames to retry)",
                             fg.native_health.last_drop_idle() ? "no generated pair for a while" : fg.native_missing,
                             fg.native_health.need());
            }
        }
        m_fg_native_ready.store(ready, std::memory_order_release);
    }

    // 6. The pair to show: the generated pair on a proven fresh present, the real
    // pair (scene cache) otherwise - which is every present-only present.
    // Debug: 2 = real frames only, 1 = generated frames only (held over the
    // present-only present after it).
    if (in.debug_show == 2) {
        show = 0;
    }

    kind = fresh ? PresentKind::REAL : PresentKind::PRESENT_ONLY;
    ID3D12Resource* src[2]{};
    if (show != 0) {
        for (int e = 0; e < 2; ++e) {
            src[e] = m_gen_tex[e].Get();
        }
        alpha_fix_mask = 0b11;
        fg.last_shown_generated = true;
        ++fg.shown_gen;
        kind = PresentKind::GENERATED;
    } else if (in.debug_show == 1 && fg.last_shown_generated && !fresh) {
        // m_eye_tex still holds the generated pair with its overlays: null
        // sources and no overlay bake re-present it bit-identically.
        fg.last_shown_generated = false;
        ++fg.shown_gen;
    } else {
        for (int e = 0; e < 2; ++e) {
            src[e] = m_scene_frame[e] >= 0 ? scene[e] : nullptr;
        }
        fg.last_shown_generated = false;
        ++fg.shown_real;
    }

    return assemble_present_pair(cmd, src);
}

void Flat3DCompositorD3D12::framegen_force_alpha(ID3D12GraphicsCommandList* cmd, uint32_t mask) {
    if (m_fg == nullptr || m_fg->alpha_pso == nullptr || mask == 0) {
        return;
    }

    cmd->SetPipelineState(m_fg->alpha_pso.Get());

    D3D12_VIEWPORT viewport{};
    viewport.Width = (float)m_eye_w;
    viewport.Height = (float)m_eye_h;
    viewport.MaxDepth = 1.0f;
    cmd->RSSetViewports(1, &viewport);

    D3D12_RECT scissor{0, 0, (LONG)m_eye_w, (LONG)m_eye_h};
    cmd->RSSetScissorRects(1, &scissor);

    for (int eye = 0; eye < 2; ++eye) {
        if ((mask & (1u << eye)) == 0) {
            continue;
        }
        auto rtv = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += (size_t)eye * m_rtv_stride;
        cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmd->DrawInstanced(3, 1, 0, 0);
    }
}

void Flat3DCompositorD3D12::framegen_publish(const FrameGenInput& in) {
    auto& fg = *m_fg;
    const auto now = std::chrono::steady_clock::now();

    if (fg.window_start.time_since_epoch().count() == 0) {
        fg.window_start = now;
    }

    bool status_dirty = fg.depth_name != in.depth_name;
    fg.depth_name = in.depth_name;

    // State transitions: at most one line per second (the 5 s line has the rest).
    if (fg.state != fg.logged_state && now - fg.last_state_log >= std::chrono::seconds(1)) {
        fg.logged_state = fg.state;
        fg.last_state_log = now;
        status_dirty = true;
        if (in.nsf) {
            spdlog::info("[Flat3D][framegen] state: {} (depth={} ldepth={})", FrameGen::state_text(fg.state),
                         in.depth_tag, FrameGen::nsf_left_tag(fg.nsf_left));
        } else {
            spdlog::info("[Flat3D][framegen] state: {} (depth={})", FrameGen::state_text(fg.state), in.depth_tag);
        }
    }

    if (now - fg.window_start >= std::chrono::seconds(5)) {
        const auto st = fg.scheduler.consume_stats();
        const double disp_ms = fg.disp_samples != 0 ? fg.disp_ms_sum / (double)fg.disp_samples : 0.0;
        const uint64_t mem = fg.backend.context_memory_bytes(0) + fg.backend.context_memory_bytes(1);

        // Video memory of the adapter: use / budget in the 5 s line, a warning
        // once per episode while the process is over the budget the OS gives it
        // (it pages memory out then: stutter), and the UI line.
        const framegen::VideoMemory vm = framegen::query_video_memory(m_device);
        char vram_tag[48]{"?"};
        {
            std::string vram_text{};
            bool vram_warn = false;
            if (vm.valid) {
                snprintf(vram_tag, sizeof(vram_tag), "%llu/%llu", (unsigned long long)(vm.usage >> 20),
                         (unsigned long long)(vm.budget >> 20));
                char b[224];
                if (vm.usage > vm.budget) {
                    vram_warn = true;
                    snprintf(b, sizeof(b),
                             "Video memory: %.1f of %.1f GB budget in use - over by %llu MB, expect stutter (frame "
                             "generation holds %llu MB; lower the texture quality or the resolution)",
                             (double)vm.usage / 1073741824.0, (double)vm.budget / 1073741824.0,
                             (unsigned long long)((vm.usage - vm.budget) >> 20), (unsigned long long)(mem >> 20));
                } else {
                    snprintf(b, sizeof(b), "Video memory: %.1f of %.1f GB budget in use", (double)vm.usage / 1073741824.0,
                             (double)vm.budget / 1073741824.0);
                }
                vram_text = b;
                if (vram_warn && !fg.vram_over_logged) {
                    spdlog::warn("[Flat3D][framegen] video memory over budget: {} of {} MB in use (frame generation "
                                 "contexts {} MB) - the OS pages memory out, expect stutter",
                                 vm.usage >> 20, vm.budget >> 20, mem >> 20);
                }
                fg.vram_over_logged = vram_warn;
            }
            std::scoped_lock lock{m_fg_status_mtx};
            m_fg_status.vram = std::move(vram_text);
            m_fg_status.vram_warn = vram_warn;
        }

        // mv = the tier of each eye's last dispatch; mv_n = dispatches per tier in
        // the window (dlss / ue-velocity / camera, left+right).
        const auto tier_n = [&](framegen::MotionTier t) {
            return fg.tier_count[(int)t][0] + fg.tier_count[(int)t][1];
        };

        // Native cadence: Even Frame Pacing - the smoothed generated -> real and
        // real -> generated intervals of the Present calls, the average hold (or
        // deferral) per real present in the window, and the option (off /
        // on-waiting = not enough stable pairs yet / on-deferred = the Present
        // made from the hook's worker / on-unavailable = the hook refused, not
        // paced); then
        // the same two intervals between the times the presents can reach the
        // display (the later of the Present call and the GPU finishing the
        // present's command list; a deferred present: its queue fence) and the
        // GPU lag (GPU done after the Present call) of the generated / real
        // present ("shown=n/a" until one is measured, or without GPU timestamps),
        // and the deferred presents of the window and how many of them the
        // engine's next Present flushed early (late). Measured with the option
        // off too.
        std::string pace_tag{};
        std::string pace_text{};
        {
            const auto pw = m_pacer.consume_window();
            if (in.native) {
                const double g2r = m_pacer.gen_to_real() * 1000.0;
                const double r2g = m_pacer.real_to_gen() * 1000.0;
                const double hold = pw.avg_hold_s() * 1000.0;
                const bool waiting = in.even_pacing && !m_pacer.ready();
                const char* mode = !in.even_pacing     ? "off"
                                 : waiting             ? "on-waiting"
                                 : m_pace_available     ? "on-deferred"
                                                        : "on-unavailable";
                const bool gpu = m_pacer.has_gpu();
                const double gpu_g2r = m_pacer.gpu_gen_to_real() * 1000.0;
                const double gpu_r2g = m_pacer.gpu_real_to_gen() * 1000.0;
                char b[512];
                char g[160];
                if (gpu) {
                    snprintf(g, sizeof(g), " shown=gen>real:%.1fms,real>gen:%.1fms,gpu_lag:%.1f/%.1fms", gpu_g2r,
                             gpu_r2g, m_pacer.lag_gen() * 1000.0, m_pacer.lag_real() * 1000.0);
                } else {
                    snprintf(g, sizeof(g), " shown=n/a");
                }
                // late(...): what made them late - the engine's next Present, a
                // resize, a colour space change, anything else.
                snprintf(b, sizeof(b),
                         " pace=gen>real:%.1fms,real>gen:%.1fms,defer:%.1fms(%s)%s deferred:%u,late:%u"
                         "(present:%u,resize:%u,colorspace:%u,other:%u),backoff:%.1fms",
                         g2r, r2g, hold, mode, g, pw.deferred, pw.deferred_late, m_pace_late_by[1], m_pace_late_by[2],
                         m_pace_late_by[3], m_pace_late_by[4] + m_pace_late_by[0], m_pacer.defer_backoff() * 1000.0);
                for (auto& n : m_pace_late_by) {
                    n = 0;
                }
                pace_tag = b;
                const char* ui_mode = !in.even_pacing     ? "Even Frame Pacing off"
                                    : waiting             ? "waiting for a steady cadence"
                                    : m_pace_available     ? "on"
                                                           : "not available here (see the log)";
                snprintf(b, sizeof(b),
                         "Frame pacing: generated to real %.1f ms, real to generated %.1f ms, delay %.1f ms (%s)", g2r,
                         r2g, hold, ui_mode);
                pace_text = b;
                if (gpu) {
                    snprintf(b, sizeof(b),
                             ". On screen (from GPU timing): generated to real %.1f ms, real to generated %.1f ms.",
                             gpu_g2r, gpu_r2g);
                    pace_text += b;
                }
                if (pw.deferred != 0) {
                    snprintf(b, sizeof(b), "%sDeferred presents: %u, %u of them late.", gpu ? " " : ". ", pw.deferred,
                             pw.deferred_late);
                    pace_text += b;
                }
            } else {
                // Alternating / Synchronized Sequential (every tick draws one eye):
                // the time between the two presents of a pair as the display can
                // show them, and the GPU lag of each. Measured only; n/a for a
                // window without samples (or without GPU timestamps).
                const uint32_t n = m_phase_spacing.consume_samples();
                const char* p0 = in.afr ? "left" : "first";
                const char* p1 = in.afr ? "right" : "second";
                char b[256];
                if (n != 0 && m_phase_spacing.has()) {
                    const double i0 = m_phase_spacing.interval(0) * 1000.0;
                    const double i1 = m_phase_spacing.interval(1) * 1000.0;
                    snprintf(b, sizeof(b), " spacing=%s>%s:%.1fms,%s>%s:%.1fms,gpu_lag:%.1f/%.1fms", p0, p1, i0, p1, p0,
                             i1, m_phase_spacing.lag(0) * 1000.0, m_phase_spacing.lag(1) * 1000.0);
                    pace_tag = b;
                    snprintf(b, sizeof(b), "Frame spacing: %s to %s %.1f ms, %s to %s %.1f ms", p0, p1, i0, p1, p0, i1);
                    pace_text = b;
                } else {
                    pace_tag = " spacing=n/a";
                }
            }
        }

        if (in.nsf) {
            // Native Stereo Fix: depth = the right eye's source, ldepth = the
            // left eye's depth of the last fresh frame, ldepth_n = fresh frames
            // per left-eye depth in the window.
            spdlog::info("[Flat3D][framegen] method={} gen={} real={} idle={} resets={} chain_breaks={} depth={} "
                         "ldepth={} ldepth_n=split:{},pair:{},reproj:{} mv=L:{},R:{} mv_n=dlss:{},uev:{},cam:{} "
                         "disp_ms={:.2f} mem_mb={} vram_mb={}{}",
                         in.method, fg.shown_gen, fg.shown_real, st.idle, st.resets, st.chain_breaks, in.depth_tag,
                         FrameGen::nsf_left_tag(fg.nsf_left),
                         fg.nsf_left_n[(int)framegen::NsfLeftDepth::DSV_SPLIT],
                         fg.nsf_left_n[(int)framegen::NsfLeftDepth::DLSS_PAIR],
                         fg.nsf_left_n[(int)framegen::NsfLeftDepth::REPROJECTED], FrameGen::tier_tag(fg.eye_tier[0]),
                         FrameGen::tier_tag(fg.eye_tier[1]), tier_n(framegen::MotionTier::DLSS_INPUTS),
                         tier_n(framegen::MotionTier::UE_VELOCITY), tier_n(framegen::MotionTier::CAMERA_ONLY), disp_ms,
                         mem >> 20, vram_tag, pace_tag);
        } else {
            spdlog::info("[Flat3D][framegen] method={} gen={} real={} idle={} resets={} chain_breaks={} depth={} "
                         "mv=L:{},R:{} mv_n=dlss:{},uev:{},cam:{} disp_ms={:.2f} mem_mb={} vram_mb={}{}",
                         in.method, fg.shown_gen, fg.shown_real, st.idle, st.resets, st.chain_breaks, in.depth_tag,
                         FrameGen::tier_tag(fg.eye_tier[0]), FrameGen::tier_tag(fg.eye_tier[1]),
                         tier_n(framegen::MotionTier::DLSS_INPUTS), tier_n(framegen::MotionTier::UE_VELOCITY),
                         tier_n(framegen::MotionTier::CAMERA_ONLY), disp_ms, mem >> 20, vram_tag, pace_tag);
        }

        if (fg.no_depth != 0 || fg.no_camera != 0 || fg.dispatch_fail != 0 || fg.history_restarts != 0 ||
            fg.tier_restarts != 0 || fg.no_record != 0 || fg.afr_crosscheck != 0) {
            spdlog::info("[Flat3D][framegen] misses: no_depth={} no_camera={} no_eye_record={} dispatch_failed={} "
                         "fsr_restarts={} tier_restarts={} afr_crosscheck={} (resolver: {})",
                         fg.no_depth, fg.no_camera, fg.no_record, fg.dispatch_fail, fg.history_restarts,
                         fg.tier_restarts, fg.afr_crosscheck, fg.resolver.status());
        }

        // Native cadence: scene-fresh vs present-only presents (they alternate
        // while the skip runs), fresh frames without both eyes' draw records,
        // present-only presents that bound the held UI, and the skip's health.
        if (in.native && (fg.native_fresh != 0 || fg.native_po != 0)) {
            spdlog::info("[Flat3D][native-fg] fresh={} present_only={} no_records={} held_ui={} cadence={} ready={} "
                         "need={} missing={}",
                         fg.native_fresh, fg.native_po, fg.native_no_records, fg.native_held_ui,
                         in.cadence_on ? "on" : "off", fg.native_health.ready() ? "yes" : "no",
                         fg.native_health.need(), fg.native_missing[0] != '\0' ? fg.native_missing : "-");
        }

        // Native Stereo Fix: where the left eye's depth came from (fresh frames
        // with inputs, per kind), failed left-eye reprojections, and the counts
        // behind the exact first-pass copies (DLSS evaluates of the last frame,
        // DSV depth windows).
        if (in.nsf && fg.native_fresh != 0) {
            spdlog::info("[Flat3D][nsf-fg] left_depth={} split={} pair={} reproj={} reproj_fail={} dlss_evaluates={} "
                         "dsv_windows={} no_copy_because={}",
                         FrameGen::nsf_left_tag(fg.nsf_left), fg.nsf_left_n[(int)framegen::NsfLeftDepth::DSV_SPLIT],
                         fg.nsf_left_n[(int)framegen::NsfLeftDepth::DLSS_PAIR],
                         fg.nsf_left_n[(int)framegen::NsfLeftDepth::REPROJECTED], fg.nsf_reproj_fail,
                         in.nsf_dlss_evaluates, in.nsf_dsv_windows,
                         in.nsf_left_why[0] != '\0' ? in.nsf_left_why : "-");
        }

        // Motion capture health (DLSS copies per frame, UE velocity census).
        if (fg.active) {
            const auto dl = framegen::dlss_mv_ring().stats();
            const auto vr = framegen::velocity_ring().stats();
            const auto vc = framegen::velocity_harvest().census();
            spdlog::info("[Flat3D][framegen] mv sources: dlss_captures={} dlss_refused={} uev_harvest={} "
                         "uev_candidates={} uev_matched={} uev_other_targets={} uev_captures={} last_match={}x{} "
                         "last_reject={}x{} fmt={}",
                         dl.captures, dl.refused, framegen::velocity_harvest().enabled() ? "on" : "off",
                         vc.format_matches, vc.extent_matches, vc.other_targets, vr.captures, vc.last_match_w,
                         vc.last_match_h, vc.last_reject_w, vc.last_reject_h, (uint32_t)vc.last_reject_format);
        }

        {
            std::scoped_lock lock{m_fg_status_mtx};
            m_fg_status.generated = fg.shown_gen;
            m_fg_status.real = fg.shown_real;
            m_fg_status.pace = std::move(pace_text);
        }

        fg.window_start = now;
        fg.shown_gen = 0;
        fg.shown_real = 0;
        fg.no_depth = 0;
        fg.no_camera = 0;
        fg.dispatch_fail = 0;
        fg.history_restarts = 0;
        fg.tier_restarts = 0;
        fg.no_record = 0;
        fg.afr_crosscheck = 0;
        fg.native_fresh = 0;
        fg.native_po = 0;
        fg.native_no_records = 0;
        fg.native_held_ui = 0;
        memset(fg.nsf_left_n, 0, sizeof(fg.nsf_left_n));
        fg.nsf_reproj_fail = 0;
        memset(fg.tier_count, 0, sizeof(fg.tier_count));
        fg.disp_ms_sum = 0.0;
        fg.disp_samples = 0;
        status_dirty = true;
    }

    // Motion vector tiers per eye (UI), and why the higher tiers were not used.
    status_dirty = status_dirty || fg.eye_tier[0] != fg.published_tier[0] || fg.eye_tier[1] != fg.published_tier[1] ||
                   fg.nsf_left != fg.nsf_left_published || in.nsf_left_why != fg.nsf_why_published;
    if (status_dirty || m_fg_status.active != fg.active) {
        std::scoped_lock lock{m_fg_status_mtx};
        fg.published_tier[0] = fg.eye_tier[0];
        fg.published_tier[1] = fg.eye_tier[1];
        fg.nsf_left_published = fg.nsf_left;
        fg.nsf_why_published = in.nsf_left_why;
        m_fg_status.active = fg.active;
        m_fg_status.state = FrameGen::state_text(fg.active ? fg.state : FrameGen::State::OFF);
        m_fg_status.label = FrameGen::state_label(fg.active ? fg.state : FrameGen::State::OFF);
        if (fg.active && fg.state == FrameGen::State::NATIVE_WAIT && fg.native_missing[0] != '\0') {
            m_fg_status.state += std::string{" - missing: "} + fg.native_missing;
        }
        m_fg_status.depth = in.depth_name;
        if (in.nsf) {
            // The right eye's source, then where the left eye's depth comes from
            // (and why there is no exact copy of the first pass when reprojected).
            m_fg_status.depth += std::string{" | left eye: "} + FrameGen::nsf_left_text(fg.nsf_left);
            if (fg.nsf_left == framegen::NsfLeftDepth::REPROJECTED && in.nsf_left_why[0] != '\0') {
                m_fg_status.depth += std::string{" ("} + in.nsf_left_why + ")";
            }
        }
        m_fg_status.mv =
            std::string{"L: "} + FrameGen::tier_text(fg.eye_tier[0]) + ", R: " + FrameGen::tier_text(fg.eye_tier[1]);
        m_fg_status.mv_note.clear();
        for (int e = 0; e < 2 && m_fg_status.mv_note.empty(); ++e) {
            if (fg.eye_tier[e] == (uint8_t)framegen::MotionTier::CAMERA_ONLY) {
                m_fg_status.mv_note = std::string{"DLSS: "} + fg.why_dlss[e] + "; UE velocity: " + fg.why_vel[e];
            } else if (fg.eye_tier[e] == (uint8_t)framegen::MotionTier::UE_VELOCITY) {
                m_fg_status.mv_note = std::string{"DLSS: "} + fg.why_dlss[e];
            }
        }
        if (framegen_backend() == FrameGenBackend::READY) {
            m_fg_status.backend = fg.backend.status(); // a FAILED reason stays as written
        }
        if (fg.active) {
            m_fg_status.provider = fg.backend.provider_version();
            m_fg_status.memory_per_eye = fg.backend.context_memory_bytes(0);
        }
    }
}

void Flat3DCompositorD3D12::read_depth_slot(uint32_t slot, float nearz_uu,
                                            float* out_center_uu, float* out_nearest_uu) {
    auto* buffer = m_depth_readback[slot].Get();

    if (buffer == nullptr || m_depth_roi_w == 0 || nearz_uu <= 0.0f) {
        return;
    }

    // Planar D32S8 reads as tightly packed 32-bit floats (plane 0 only).
    const bool is_r32 = m_depth_format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                        m_depth_format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                        m_depth_format == DXGI_FORMAT_R32_TYPELESS ||
                        m_depth_format == DXGI_FORMAT_R32_FLOAT || m_depth_format == DXGI_FORMAT_D32_FLOAT;

    void* data = nullptr;
    const D3D12_RANGE read_range{0, (SIZE_T)m_depth_row_pitch * kDepthStripes * kStripeRows};

    if (FAILED(buffer->Map(0, &read_range, &data))) {
        return;
    }

    const auto device_to_z = [&](float d) {
        if (d <= 1e-9f) {
            return 1e9f;
        }
        return std::min(nearz_uu / d, 1e9f);
    };

    // Samples essentially AT the near plane are not scene geometry — they are
    // camera-clipped polys or full-screen overlay/backdrop quads drawn at the
    // near plane (Expedition 33 dialogs). Feeding them into the nearest
    // percentile permanently saturates auto-convergence at its floor, so they
    // are excluded from the nearest estimate; the convergence floor already
    // covers the genuine camera-clip case.
    const float z_glue_uu = nearz_uu * 1.5f;

    std::vector<float> z_samples;
    z_samples.reserve((m_depth_roi_w / 4 + 1) * kDepthStripes);
    std::vector<float> center_samples;       // tiny box, crosshair depth
    std::vector<float> center_region_samples; // mid-screen, auto-convergence bias

    uint32_t total = 0;
    uint32_t far_rejected = 0;
    uint32_t glued = 0;
    float d_min = 1.0f;
    float d_max = 0.0f;

    const uint32_t center_stripe = kDepthStripes / 2;
    const uint32_t center_x = m_depth_roi_w / 2;

    // Aim column, corrected for the lateral bias of reading a PER-EYE depth
    // buffer. A near object under the FUSED reticle does NOT sit at eye-center
    // in this buffer: only content at the convergence depth does, and anything
    // nearer or further is displaced by its own disparity. Sampling the center
    // column therefore reads past the target, worst at distance, and
    // ASYMMETRICALLY - which is why the target used to be picked up earlier
    // from one side than the other.
    //
    // The previous code compensated by widening this window to ~6% of the ROI
    // and taking the nearest thing in it. That caught the target but could not
    // tell it apart from any other near surface in the band, since it threw
    // away the one thing that is known exactly: the DIRECTION and size of the
    // displacement. Correct the position instead, then the window can be narrow.
    //
    // The correction needs the depth it is measuring, so it uses the previous
    // frame's value; it settles in a frame or two and the result is EMA-smoothed
    // anyway. Before the first valid sample offset_px() returns 0 and the window
    // is simply centered.
    const auto& aim = m_depth_aim[slot];
    const float aim_x = std::clamp((float)center_x + aim.offset_px(m_center_ema_uu),
                                   0.0f, (float)(m_depth_roi_w - 1));

    // Narrow, now that the window is aimed at the right column: wide enough to
    // absorb a frame of EMA lag and to hit a thin target, not wide enough to
    // latch onto a near object the reticle is not on.
    const uint32_t kAimHalfW = std::max<uint32_t>(6u, (uint32_t)(aim.eye_w * 0.015f));
    // Central sub-region (mid ~40% of the ROI both axes): the aim target sits
    // here even though it is rarely the frame's global nearest object.
    const uint32_t cregion_x0 = (uint32_t)(m_depth_roi_w * 0.30f);
    const uint32_t cregion_x1 = (uint32_t)(m_depth_roi_w * 0.70f);

    for (uint32_t row = 0; row < kDepthStripes * kStripeRows; ++row) {
        const uint8_t* row_data = (const uint8_t*)data + (size_t)row * m_depth_row_pitch;
        const uint32_t stripe = row / kStripeRows;
        const bool is_center_region_row = stripe >= 3 && stripe <= 5; // mid ~third vertically

        for (uint32_t x = 0; x < m_depth_roi_w; x += 4) {
            const uint8_t* texel = row_data + (size_t)x * 4u;
            float d;
            if (is_r32) {
                d = *(const float*)texel;
            } else {
                const uint32_t v = *(const uint32_t*)texel;
                d = (float)(v & 0xFFFFFF) / 16777215.0f;
            }

            ++total;
            d_min = std::min(d_min, d);
            d_max = std::max(d_max, d);

            const float z = device_to_z(d);
            if (z >= 1e9f) {
                ++far_rejected;
            } else if (z < z_glue_uu) {
                ++glued;
            } else {
                z_samples.push_back(z);
                if (is_center_region_row && x >= cregion_x0 && x <= cregion_x1) {
                    center_region_samples.push_back(z);
                }
            }
        }
    }

    // Dense sweep: full-resolution (every texel) scan of the reticle's rows
    // around a given column. Sampling every texel guarantees a thin/small
    // target is hit. Kept scene depth only (far-sentinel / near-plane "glued"
    // texels excluded), same as the ROI loop.
    const auto sweep_window = [&](float cx, std::vector<float>& out) {
        const uint32_t xi = (uint32_t)std::lround(std::clamp(cx, 0.0f, (float)(m_depth_roi_w - 1)));
        const uint32_t x0 = xi > kAimHalfW ? xi - kAimHalfW : 0u;
        const uint32_t x1 = std::min(xi + kAimHalfW, m_depth_roi_w - 1);
        for (uint32_t r = 0; r < kStripeRows; ++r) {
            const uint32_t row = center_stripe * kStripeRows + r;
            const uint8_t* row_data = (const uint8_t*)data + (size_t)row * m_depth_row_pitch;
            for (uint32_t x = x0; x <= x1; ++x) {
                const uint8_t* texel = row_data + (size_t)x * 4u;
                float d;
                if (is_r32) {
                    d = *(const float*)texel;
                } else {
                    const uint32_t v = *(const uint32_t*)texel;
                    d = (float)(v & 0xFFFFFF) / 16777215.0f;
                }
                const float z = device_to_z(d);
                if (z < 1e9f && z >= z_glue_uu) {
                    out.push_back(z);
                }
            }
        }
    };

    // 3rd-nearest of a dense window: rejects a lone 1-2px speck / edge texel
    // but lets a genuine small target win (a percentile that scales with the
    // sample count would need MORE coverage as density rises, defeating the
    // point - a small object covers only a few dense texels).
    const auto third_nearest = [](std::vector<float>& v) {
        if (v.empty()) {
            return -1.0f;
        }
        const size_t i = std::min<size_t>(2, v.size() - 1);
        std::nth_element(v.begin(), v.begin() + i, v.end());
        return v[i];
    };

    // The aim window is what the crosshair uses. The other two feed ONLY the
    // diagnostic trace: they make the sampled-eye identity OBSERVABLE from a
    // log instead of inferred. With the reticle on a near target exactly one of
    // aim/mirror reads it - if it is consistently the mirror, the eye the
    // snapshot assumed is the wrong one (see sampled_eye_dir); if only the
    // uncorrected window reads it, the buffer is not a per-eye render at all.
    sweep_window(aim_x, center_samples);
    std::vector<float> mirror_samples; // same |dx|, opposite side
    std::vector<float> uncorr_samples; // dx = 0
    sweep_window(2.0f * (float)center_x - aim_x, mirror_samples);
    sweep_window((float)center_x, uncorr_samples);
    const float mirror_z_raw = third_nearest(mirror_samples);
    const float uncorr_z_raw = third_nearest(uncorr_samples);

    const D3D12_RANGE no_write{0, 0};
    buffer->Unmap(0, &no_write);

    // Sample-data diagnostics: the raw picture behind the auto-convergence /
    // crosshair decisions. glued≈total means a full-screen near overlay (or a
    // wrong buffer); far≈total means a cleared/unrendered target.
    // Aim/crosshair depth: the NEAREST surface in the eye-corrected aim window;
    // the whole reticle region then renders at that single depth. A tiny near
    // percentile instead of the raw minimum rejects a lone near speck but still
    // pins the crosshair to the closest thing under the aim point rather than
    // the background behind a small target.
    float center_z_raw = -1.0f;
    if (!center_samples.empty()) {
        // 3rd-nearest of the dense aim window: rejects a lone 1-2px speck / edge
        // texel but lets a genuine small target win (a percentile that scales
        // with the sample count would need MORE coverage as density rises,
        // defeating the point — a small object covers only a few dense texels).
        const size_t ci = std::min<size_t>(2, center_samples.size() - 1);
        std::nth_element(center_samples.begin(), center_samples.begin() + ci, center_samples.end());
        center_z_raw = center_samples[ci];

        if (m_center_ema_uu <= 0.0f) {
            m_center_ema_uu = center_z_raw;
        } else if (std::fabs(center_z_raw - m_center_ema_uu) / m_center_ema_uu > 0.01f) {
            m_center_ema_uu += (center_z_raw - m_center_ema_uu) * 0.25f;
        }
    }

    // Nearest significant depth (auto-convergence input): ~2nd percentile of
    // the whole ROI so a few stray near pixels don't dominate.
    float nearest_raw = -1.0f;
    if (z_samples.size() >= 16) {
        const size_t k = std::max<size_t>(3, z_samples.size() / 50);
        std::nth_element(z_samples.begin(), z_samples.begin() + k, z_samples.end());
        nearest_raw = z_samples[k];
    }
    // Center-weighting: the aim target sits mid-screen but is rarely the
    // frame's global nearest object, so plain nearest never reacts to it. Take
    // a low percentile (~10th, robust vs near specks) of the central region and
    // let it win when it is closer — a centered/aimed enemy then drives the
    // pull-in without waiting for it to become the whole frame's nearest thing.
    if (center_region_samples.size() >= 16) {
        const size_t kc = std::max<size_t>(3, center_region_samples.size() / 10);
        std::nth_element(center_region_samples.begin(), center_region_samples.begin() + kc,
                         center_region_samples.end());
        const float center_near = center_region_samples[kc];
        if (nearest_raw <= 0.0f || center_near < nearest_raw) {
            nearest_raw = center_near;
        }
    }
    if (out_nearest_uu != nullptr && nearest_raw > 0.0f) {
        *out_nearest_uu = nearest_raw;
    }

    if (out_center_uu != nullptr) {
        *out_center_uu = m_center_ema_uu;
    }

    // Sample-data diagnostics: the crosshair center depth and the
    // auto-convergence nearest alongside the ROI spread. glued≈total means a
    // full-screen near overlay (or a wrong buffer); far≈total means a
    // cleared/unrendered target; center ≫ p2 means the crosshair is grabbing
    // background behind a small aim target.
    if (const auto now = std::chrono::steady_clock::now(); now - m_last_depth_stats > std::chrono::seconds(5)) {
        m_last_depth_stats = now;

        float p2 = -1.0f, p50 = -1.0f, p98 = -1.0f;
        if (!z_samples.empty()) {
            auto sorted = z_samples;
            const auto at = [&](float frac) {
                const size_t i = std::min(sorted.size() - 1, (size_t)((sorted.size() - 1) * frac));
                std::nth_element(sorted.begin(), sorted.begin() + i, sorted.end());
                return sorted[i];
            };
            p2 = at(0.02f);
            p50 = at(0.5f);
            p98 = at(0.98f);
        }

        spdlog::info("[Flat3D][depth-sample] nearz={:.3f}uu center(znear={:.1f} ema={:.1f}) nearest(p2)={:.1f} "
                     "aim(x={:.1f} center={} dx={:+.1f} eye={} halfw={}) probe(uncorr={:.1f} aim={:.1f} mirror={:.1f}) "
                     "ROI z(p2/p50/p98)={:.1f}/{:.1f}/{:.1f}uu samples={} far={} glued(z<{:.3f})={} kept={} "
                     "d=[{:.6f}..{:.6f}]",
                     nearz_uu, center_z_raw, m_center_ema_uu, nearest_raw,
                     aim_x, center_x, aim_x - (float)center_x, aim.dir > 0.0f ? 'L' : 'R', kAimHalfW,
                     uncorr_z_raw, center_z_raw, mirror_z_raw,
                     p2, p50, p98,
                     total, far_rejected, z_glue_uu, glued, z_samples.size(), d_min, d_max);
    }
}

void Flat3DCompositorD3D12::build_sbs(ID3D12GraphicsCommandList* cmd, const Flat3DFrameParams& params,
                                      uint32_t out_w, uint32_t out_h) {
    // The weaver input is built at DISPLAY resolution (upscale-then-weave):
    // the SR lenticular pattern is display-pixel-exact only when its input
    // matches the panel, regardless of the game's render resolution.
    if (m_sbs_tex == nullptr || m_sbs_w != out_w || m_sbs_h != out_h) {
        m_sbs_tex.Reset();

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = (uint64_t)out_w * 2;
        desc.Height = out_h;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        // Concrete (non-typeless) format: the weaver already binds this via
        // view_format_for, and a typeless resource can't be read back by
        // ScreenGrab for the screenshot (fails with ERROR_NOT_SUPPORTED).
        desc.Format = view_format_for(m_eye_format);
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                     IID_PPV_ARGS(&m_sbs_tex)))) {
            spdlog::error("[Flat3D][D3D12] Failed to create SbS texture");
            m_sbs_tex.Reset();
            return;
        }

        m_sbs_w = out_w;
        m_sbs_h = out_h;
#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
        m_sr_input_bound = false; // weaver must rebind the recreated input
#endif

        if (m_sbs_rtv_heap == nullptr) {
            D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
            heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            heap_desc.NumDescriptors = 1;

            if (FAILED(m_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_sbs_rtv_heap)))) {
                spdlog::error("[Flat3D][D3D12] Failed to create SbS RTV heap");
                m_sbs_tex.Reset();
                return;
            }
        }

        D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
        rtv_desc.Format = view_format_for(m_eye_format);
        rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        m_device->CreateRenderTargetView(m_sbs_tex.Get(), &rtv_desc, m_sbs_rtv_heap->GetCPUDescriptorHandleForHeapStart());
    }

    if (m_sbs_pso == nullptr) {
        return;
    }

    // Render the pair with the repack shader in SBS mode instead of copying:
    // honors eye swap and applies the SDR color correction to the weaver
    // input (the weaver bypasses the backbuffer repack pass entirely).
    barrier(cmd, m_sbs_tex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);

    cmd->SetPipelineState(m_sbs_pso.Get());
    auto rtv = m_sbs_rtv_heap->GetCPUDescriptorHandleForHeapStart();
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

    D3D12_VIEWPORT viewport{};
    viewport.Width = (float)(m_sbs_w * 2);
    viewport.Height = (float)m_sbs_h;
    viewport.MaxDepth = 1.0f;
    cmd->RSSetViewports(1, &viewport);

    D3D12_RECT scissor{0, 0, (LONG)(m_sbs_w * 2), (LONG)m_sbs_h};
    cmd->RSSetScissorRects(1, &scissor);

    RepackConstants constants{};
    constants.out_size[0] = (int32_t)(m_sbs_w * 2);
    constants.out_size[1] = (int32_t)m_sbs_h;
    constants.mode = (int32_t)Flat3DOutputMode::SBS;
    constants.eye_swap = params.eye_swap ? 1 : 0;
    // The weaver consumes SDR sRGB: HDR eyes (until the decision has switched
    // the engine to SDR for LeiaSR) are normalised to it here.
    constants.colorspace = 0;
    constants.paper_white = params.paper_white_nits;
    constants.eye_colorspace = (int32_t)m_eye_colorspace;
    // Anti-crosstalk headroom for the weaver's ACT pass — this is the one
    // repack that feeds the LeiaSR weaver, so it is the only place it applies.
    constants.ghost_contrast = params.ghost_contrast;
    constants.ghost_lift = params.ghost_lift;
    constants.scene_shift_uv = params.scene_shift_px / (float)m_eye_w;
    constants.scene_scale = params.scene_scale;

    cmd->SetGraphicsRoot32BitConstants(0, 12, &constants, 0);
    cmd->SetGraphicsRootDescriptorTable(1, m_srv_heap->GetGPUDescriptorHandleForHeapStart()); // t0/t1 = eyes

    cmd->DrawInstanced(3, 1, 0, 0);

    barrier(cmd, m_sbs_tex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

bool Flat3DCompositorD3D12::save_screenshot(ID3D12CommandQueue* queue, const Flat3DFrameParams& params,
                                            const std::wstring& parallel_path, const std::wstring& crossview_path) {
    if (!m_ready || queue == nullptr || m_screenshot_pso == nullptr ||
        m_eye_tex[0] == nullptr || m_eye_tex[1] == nullptr || m_eye_w == 0 || m_eye_h == 0) {
        return false;
    }

    if (!m_screenshot_ctx.ready() && !m_screenshot_ctx.setup(L"Flat3D screenshot")) {
        spdlog::error("[Flat3D][D3D12] Screenshot command context setup failed");
        return false;
    }

    // The SbS is rendered with the DISPLAY repack shader into an 8-bit RTV that
    // mirrors the backbuffer's sRGB-ness, always as SDR: SDR eyes go in as they
    // are, HDR eyes are normalised (paper white = 1.0). Rendering into the raw
    // backbuffer format instead washes 10-bit (R10G10B10A2) titles out in
    // ScreenGrab's >8-bit WIC conversion, while _SRGB backbuffers still get
    // their sRGB encode here.
    const uint32_t ss_w = m_eye_w * 2;
    const uint32_t ss_h = m_eye_h;
    const DXGI_FORMAT ss_fmt = screenshot_8bit_format(m_backbuffer_format);

    if (m_screenshot_tex == nullptr || m_screenshot_w != ss_w || m_screenshot_h != ss_h ||
        m_screenshot_fmt != ss_fmt) {
        m_screenshot_tex.Reset();

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = ss_w;
        desc.Height = ss_h;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = ss_fmt;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                     IID_PPV_ARGS(&m_screenshot_tex)))) {
            spdlog::error("[Flat3D][D3D12] Failed to create screenshot texture");
            m_screenshot_tex.Reset();
            return false;
        }

        if (m_screenshot_rtv_heap == nullptr) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = 1;
            if (FAILED(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_screenshot_rtv_heap)))) {
                spdlog::error("[Flat3D][D3D12] Failed to create screenshot RTV heap");
                m_screenshot_tex.Reset();
                return false;
            }
        }

        D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
        rtv_desc.Format = ss_fmt;
        rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        m_device->CreateRenderTargetView(m_screenshot_tex.Get(), &rtv_desc,
                                         m_screenshot_rtv_heap->GetCPUDescriptorHandleForHeapStart());
        m_screenshot_w = ss_w;
        m_screenshot_h = ss_h;
        m_screenshot_fmt = ss_fmt;
    }

    // cross=false is the geometric left|right pair; cross=true swaps the halves
    // for cross-eyed viewing. Kept in RENDER_TARGET throughout (ScreenGrab
    // transitions to COPY_SOURCE and back).
    const auto build_and_save = [&](bool cross, const std::wstring& path) -> bool {
        if (path.empty()) {
            return true;
        }

        m_screenshot_ctx.wait(INFINITE); // resets the list into the recording state
        auto* cmd = m_screenshot_ctx.cmd_list.Get();

        ID3D12DescriptorHeap* heaps[] = {m_srv_heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetGraphicsRootSignature(m_root_sig.Get());
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        cmd->SetPipelineState(m_screenshot_pso.Get());
        auto rtv = m_screenshot_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

        D3D12_VIEWPORT vp{};
        vp.Width = (float)m_screenshot_w;
        vp.Height = (float)m_screenshot_h;
        vp.MaxDepth = 1.0f;
        cmd->RSSetViewports(1, &vp);
        D3D12_RECT sc{0, 0, (LONG)m_screenshot_w, (LONG)m_screenshot_h};
        cmd->RSSetScissorRects(1, &sc);

        // The display repack with an SDR output (the 8-bit JPG) - only the
        // mode is forced to SbS and eye_swap, taken geometrically (eye0 =
        // left), selects parallel/cross. Ghost reduction stays off (defaults).
        RepackConstants constants{};
        constants.out_size[0] = (int32_t)m_screenshot_w;
        constants.out_size[1] = (int32_t)m_screenshot_h;
        constants.mode = (int32_t)Flat3DOutputMode::SBS;
        constants.eye_swap = cross ? 1 : 0;
        constants.colorspace = (int32_t)Flat3DColorSpace::SDR;
        constants.paper_white = params.paper_white_nits;
        constants.eye_colorspace = (int32_t)m_eye_colorspace;
        constants.scene_shift_uv = params.scene_shift_px / (float)m_eye_w;
        constants.scene_scale = params.scene_scale;

        cmd->SetGraphicsRoot32BitConstants(0, 12, &constants, 0);
        cmd->SetGraphicsRootDescriptorTable(1, m_srv_heap->GetGPUDescriptorHandleForHeapStart()); // t0/t1 = eyes

        cmd->DrawInstanced(3, 1, 0, 0);

        m_screenshot_ctx.has_commands = true;
        m_screenshot_ctx.execute();
        m_screenshot_ctx.wait(INFINITE); // block until the render is on the GPU

        // 24bpp BGR (no alpha): the eye textures carry the game's backbuffer
        // alpha, which is meaningless and often ~0 (FF7 Rebirth's UI-alpha path
        // leaves it fully transparent), and JPEG has no alpha channel anyway.
        // JPEG at kScreenshotJpegQuality instead of PNG: a 3840x1080 PNG is
        // 4-5 MB (about 0.65 MB as JPEG), too large to attach or post where 3D screenshots get
        // shared, with no visible gain for cross/parallel viewing (same choice
        // as VRto3D). forceSRGB=true tags the file sRGB (EXIF ColorSpace)
        // WITHOUT touching pixels, so color-managed viewers don't treat the
        // 8-bit UNORM target as linear and wash the shot out.
        const HRESULT hr = DirectX::SaveWICTextureToFile(
            queue, m_screenshot_tex.Get(), GUID_ContainerFormatJpeg, path.c_str(),
            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET,
            &GUID_WICPixelFormat24bppBGR, &set_screenshot_jpeg_quality, /*forceSRGB=*/true);
        if (FAILED(hr)) {
            spdlog::error("[Flat3D][D3D12] Screenshot encode failed (hr=0x{:x})", (uint32_t)hr);
            return false;
        }
        return true;
    };

    bool ok = build_and_save(false, parallel_path);
    ok = build_and_save(true, crossview_path) && ok;
    return ok;
}

void Flat3DCompositorD3D12::begin_raw_eye_dump() {
    // A second request while one runs is ignored: its copies may still be in
    // flight on the GPU, so they must not be released here. A finished dump
    // released its copies after saving them (synchronously).
    if (m_raw_dump_active) {
        return;
    }
    m_raw_dump_active = true;
    m_raw_dump_mask = 0;
    m_raw_dump_frames = 0;
    m_raw_dump_framegen = false;
    // TEMPORARY burst: its copies were released by the last save (or reset()).
    m_raw_burst_n = 0;
    m_raw_burst_alloc_tried = false;
    for (auto& copied : m_raw_burst_copied) {
        copied = 0;
    }
}

void Flat3DCompositorD3D12::record_raw_eye_dump(ID3D12GraphicsCommandList* cmd, ID3D12Resource* right_eye_src,
                                                const Flat3DFrameParams& params, uint32_t eye_refresh_mask,
                                                bool framegen_ran) {
    ++m_raw_dump_frames;

    // A copy target with the source's exact description (CopyResource needs it).
    const auto make_copy = [&](ID3D12Resource* src, ComPtr<ID3D12Resource>& dst) {
        auto desc = src->GetDesc();
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        desc.Alignment = 0;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;

        if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&dst)))) {
            dst.Reset();
            return false;
        }
        return true;
    };

    // The eyes are in RENDER_TARGET here (ingest_scene / assemble_present_pair),
    // waiting for the overlay pass.
    for (int eye = 0; eye < 2; ++eye) {
        const uint32_t bit = 1u << eye;

        if ((eye_refresh_mask & bit) == 0 || (m_raw_dump_mask & bit) != 0 || m_eye_tex[eye] == nullptr ||
            !make_copy(m_eye_tex[eye].Get(), m_raw_dump_eye[eye])) {
            continue;
        }

        barrier(cmd, m_eye_tex[eye].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(m_raw_dump_eye[eye].Get(), m_eye_tex[eye].Get());
        barrier(cmd, m_eye_tex[eye].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        m_raw_dump_mask |= bit;
        m_raw_dump_framegen = m_raw_dump_framegen || framegen_ran;
    }

    // Frame generation's own inputs as the resolver left them (depth R32F
    // reversed-Z, motion R16G16F in pixels, previous minus current): what FSR
    // was given for each eye. They keep the last resolve's content on a
    // present-only present. Resting in NON_PIXEL_SHADER_RESOURCE.
    if (framegen_ran && m_fg != nullptr) {
        constexpr auto kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        for (int eye = 0; eye < 2; ++eye) {
            ID3D12Resource* const srcs[2]{m_fg->resolver.depth_texture(eye), m_fg->resolver.motion_texture(eye)};
            ComPtr<ID3D12Resource>* const dsts[2]{&m_raw_dump_fg_depth[eye], &m_raw_dump_fg_motion[eye]};
            for (int k = 0; k < 2; ++k) {
                if (srcs[k] == nullptr || *dsts[k] != nullptr || !make_copy(srcs[k], *dsts[k])) {
                    continue;
                }
                barrier(cmd, srcs[k], kRest, D3D12_RESOURCE_STATE_COPY_SOURCE);
                cmd->CopyResource(dsts[k]->Get(), srcs[k]);
                barrier(cmd, srcs[k], D3D12_RESOURCE_STATE_COPY_SOURCE, kRest);
            }
        }
    }

    // The Native Stereo Fix capture itself, in its own format: whether the
    // capture pass writes the same encoding as the main pass is the question.
    // Back in RENDER_TARGET (kEngineSrcColor) after the ingest.
    if (m_raw_dump_capture == nullptr && right_eye_src != nullptr && params.native_stereo_layout &&
        !params.warp_frame && right_eye_src->GetDesc().SampleDesc.Count == 1 &&
        make_copy(right_eye_src, m_raw_dump_capture)) {
        barrier(cmd, right_eye_src, kEngineSrcColor, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(m_raw_dump_capture.Get(), right_eye_src);
        barrier(cmd, right_eye_src, D3D12_RESOURCE_STATE_COPY_SOURCE, kEngineSrcColor);
    }
}

namespace {
// TEMPORARY (raw eye dump burst): a COPY_DEST copy target with src's
// description, and whether src still has that shape (CopyResource needs
// identical dimensions and format; a resize mid-burst must skip, not poison
// the command list).
bool create_burst_copy(ID3D12Device* device, ID3D12Resource* src, Microsoft::WRL::ComPtr<ID3D12Resource>& dst) {
    auto desc = src->GetDesc();
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    desc.Alignment = 0;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    if (device == nullptr || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                    IID_PPV_ARGS(&dst)))) {
        dst.Reset();
        return false;
    }
    return true;
}

bool burst_copy_fits(ID3D12Resource* src, ID3D12Resource* dst) {
    if (src == nullptr || dst == nullptr) {
        return false;
    }
    const auto s = src->GetDesc();
    const auto d = dst->GetDesc();
    return s.Dimension == d.Dimension && s.Width == d.Width && s.Height == d.Height &&
           s.DepthOrArraySize == d.DepthOrArraySize && s.MipLevels == d.MipLevels && s.Format == d.Format &&
           s.SampleDesc.Count == d.SampleDesc.Count && s.SampleDesc.Quality == d.SampleDesc.Quality;
}

const char* burst_eye_mask(uint32_t mask) {
    switch (mask & 0b11u) {
    case 0b01u: return "L";
    case 0b10u: return "R";
    case 0b11u: return "L+R";
    default: return "none";
    }
}
} // namespace

void Flat3DCompositorD3D12::record_raw_eye_burst(ID3D12GraphicsCommandList* cmd, ID3D12Resource* backbuffer,
                                                 const Flat3DFrameParams& params, uint32_t eye_refresh_mask,
                                                 bool framegen_ran, uint32_t framegen_gen_mask, PresentKind kind,
                                                 bool have_ui, bool have_menu, bool ui_held) {
    const int n = m_raw_burst_n++;
    m_raw_burst_copied[n] = 0;
    m_raw_burst_this_present = n;

    // All copies up front, on the burst's first present: allocating on later
    // presents would hitch inside the very sequence being recorded.
    if (!m_raw_burst_alloc_tried) {
        m_raw_burst_alloc_tried = true;
        int failed = 0;
        for (int i = 0; i < kRawBurstPresents; ++i) {
            if (!create_burst_copy(m_device, backbuffer, m_raw_burst_out[i])) {
                ++failed;
            }
            for (int eye = 0; eye < 2; ++eye) {
                if (m_eye_tex[eye] == nullptr ||
                    !create_burst_copy(m_device, m_eye_tex[eye].Get(), m_raw_burst_eye[i][eye])) {
                    ++failed;
                }
            }
        }
        if (failed != 0) {
            spdlog::warn("[Flat3D][burst] {} of {} copy textures could not be created - those copies are skipped",
                         failed, kRawBurstPresents * 3);
        }
        if (params.mode == (int32_t)Flat3DOutputMode::KATANGA) {
            spdlog::info("[Flat3D][burst] Katanga output: the backbuffer holds only the local left-eye preview; "
                         "Katanga is handed the eye caches (the seqL/seqR copies)");
        }
    }

    // (a) The final picture. Every output path of output_pair() - the repack,
    // the LeiaSR weave and the LeiaSR HDR restore - leaves the backbuffer back
    // in PRESENT, and nothing in composite() writes it after that.
    if (burst_copy_fits(backbuffer, m_raw_burst_out[n].Get())) {
        barrier(cmd, backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(m_raw_burst_out[n].Get(), backbuffer);
        barrier(cmd, backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
        m_raw_burst_copied[n] |= 1u;
    }

    // (b) The eye caches as this present shows them (overlays baked): output_pair()
    // left them in PIXEL_SHADER_RESOURCE, which is where the next ingest expects them.
    for (int eye = 0; eye < 2; ++eye) {
        if (!burst_copy_fits(m_eye_tex[eye].Get(), m_raw_burst_eye[n][eye].Get())) {
            continue;
        }
        barrier(cmd, m_eye_tex[eye].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(m_raw_burst_eye[n][eye].Get(), m_eye_tex[eye].Get());
        barrier(cmd, m_eye_tex[eye].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        m_raw_burst_copied[n] |= (uint8_t)(2u << eye);
    }

    // What kind of present this was, mirroring record_overlays(): overlays bake
    // only into the eyes refreshed this present (an unrefreshed eye keeps its
    // previous bake), and only when some layer is wanted.
    const bool want_ui = params.ui_enabled && have_ui;
    const bool want_crosshair = params.crosshair_mode == 1 && have_ui;
    const bool want_laser = params.crosshair_mode == 2;
    const bool want_menu = !m_ss_active && have_menu;
    const bool any_overlay = want_ui || want_crosshair || want_laser || want_menu || params.cursor_enabled;
    const char* const kind_name = kind == PresentKind::GENERATED      ? "generated"
                                : kind == PresentKind::PRESENT_ONLY ? "present-only"
                                                                    : "real";
    const auto copied = m_raw_burst_copied[n];

    spdlog::info("[Flat3D][burst] {:02}: pair={} framegen={} generated_eyes={} refresh_mask={} "
                 "engine_frame={} presenting_frame={} afr={} fresh_eye={} pair_second={} | "
                 "overlay_baked={} ui_tex={}{} ui_enabled={} game_ui_baked={} menu={} crosshair_mode={} "
                 "cursor={} hud_mode={} paper_white={:.1f} ui_invert_alpha={:.2f} ui_color_gate={:.2f} "
                 "eye_space={} out_space={} | copies out={} L={} R={}",
                 n, kind_name, framegen_ran ? "on" : "off", burst_eye_mask(framegen_gen_mask),
                 burst_eye_mask(eye_refresh_mask), params.new_engine_frame ? "new" : "repeat",
                 params.presenting_frame, params.afr_frame ? 1 : 0, params.afr_left_eye ? "L" : "R",
                 params.afr_pair_second ? 1 : 0, burst_eye_mask(any_overlay ? eye_refresh_mask : 0u),
                 have_ui ? "bound" : "none", ui_held ? " (held from the last fresh present)" : "",
                 params.ui_enabled ? 1 : 0, burst_eye_mask(want_ui ? eye_refresh_mask : 0u), want_menu ? 1 : 0,
                 params.crosshair_mode, params.cursor_enabled ? 1 : 0, m_hud_mode_effective, params.paper_white_nits,
                 params.ui_invert_alpha, params.ui_color_gate, (int32_t)m_eye_colorspace, (int32_t)m_colorspace,
                 (copied & 1u) != 0 ? "yes" : "skipped", (copied & 2u) != 0 ? "yes" : "skipped",
                 (copied & 4u) != 0 ? "yes" : "skipped");
}

void Flat3DCompositorD3D12::release_raw_eye_burst() {
    for (int i = 0; i < kRawBurstPresents; ++i) {
        m_raw_burst_out[i].Reset();
        m_raw_burst_eye[i][0].Reset();
        m_raw_burst_eye[i][1].Reset();
        m_raw_burst_copied[i] = 0;
    }
    m_raw_burst_n = 0;
    m_raw_burst_alloc_tried = false;
}

bool Flat3DCompositorD3D12::save_raw_eye_dump(ID3D12CommandQueue* queue, const std::wstring& dir,
                                              const std::wstring& stamp) {
    m_raw_dump_active = false;

    if (queue == nullptr) {
        return false;
    }

    spdlog::info("[Flat3D][hdr] raw eye dump: compositor eyes {} (format {}), output {} (backbuffer format {}){}",
                 hdr::name(m_eye_encoding), (uint32_t)m_eye_format, hdr::name(m_output_encoding),
                 (uint32_t)m_backbuffer_format, m_src_srgb ? ", SDR eyes encoded for the HDR output" : "");

    bool ok = true;
    const auto save = [&](ID3D12Resource* tex, const wchar_t* prefix) {
        const auto path = (std::filesystem::path(dir) / (std::wstring(prefix) + stamp + L".dds")).wstring();
        const auto desc = tex->GetDesc();
        // Left in COPY_DEST since the copy; ScreenGrab transitions and waits.
        const HRESULT hr = DirectX::SaveDDSTextureToFile(queue, tex, path.c_str(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                         D3D12_RESOURCE_STATE_COPY_DEST);
        if (FAILED(hr)) {
            spdlog::error("[Flat3D][hdr] raw eye dump: {} failed (hr=0x{:x})", utility::narrow(path), (uint32_t)hr);
            ok = false;
            return;
        }
        spdlog::info("[Flat3D][hdr] raw eye dump: {} (DXGI format {}, {}x{})", utility::narrow(path),
                     (uint32_t)desc.Format, (uint64_t)desc.Width, desc.Height);
    };

    for (int eye = 0; eye < 2; ++eye) {
        if (m_raw_dump_eye[eye] != nullptr && (m_raw_dump_mask & (1u << eye)) != 0) {
            save(m_raw_dump_eye[eye].Get(), eye == 0 ? L"eye_L_" : L"eye_R_");
        } else {
            spdlog::warn("[Flat3D][hdr] raw eye dump: the {} eye was not refreshed within {} presents",
                         eye == 0 ? "left" : "right", m_raw_dump_frames);
            ok = false;
        }
    }

    if (m_raw_dump_capture != nullptr) {
        save(m_raw_dump_capture.Get(), L"eye_R_capture_");
    }

    if (m_raw_dump_framegen) {
        spdlog::info("[Flat3D][hdr] raw eye dump: frame generation was running - an eye may be a generated one");
    }

    for (int eye = 0; eye < 2; ++eye) {
        if (m_raw_dump_fg_depth[eye] != nullptr) {
            save(m_raw_dump_fg_depth[eye].Get(), eye == 0 ? L"fg_depth_L_" : L"fg_depth_R_");
        }
        if (m_raw_dump_fg_motion[eye] != nullptr) {
            save(m_raw_dump_fg_motion[eye].Get(), eye == 0 ? L"fg_motion_L_" : L"fg_motion_R_");
        }
        m_raw_dump_fg_depth[eye].Reset();
        m_raw_dump_fg_motion[eye].Reset();
    }

    // TEMPORARY burst: consecutive presents, in present order (NN = 00..07). The
    // copies sit in COPY_DEST like the eyes above; ScreenGrab sizes its readback
    // from each texture's own footprint (format, size, row pitch).
    for (int i = 0; i < m_raw_burst_n; ++i) {
        const std::wstring idx = (i < 10 ? L"0" : L"") + std::to_wstring(i) + L"_";
        const auto copied = m_raw_burst_copied[i];
        if ((copied & 1u) != 0) {
            save(m_raw_burst_out[i].Get(), (std::wstring(L"out_") + idx).c_str());
        }
        if ((copied & 2u) != 0) {
            save(m_raw_burst_eye[i][0].Get(), (std::wstring(L"seqL_") + idx).c_str());
        }
        if ((copied & 4u) != 0) {
            save(m_raw_burst_eye[i][1].Get(), (std::wstring(L"seqR_") + idx).c_str());
        }
    }
    if (m_raw_burst_n < kRawBurstPresents) {
        spdlog::warn("[Flat3D][burst] only {} of {} presents recorded within {} presents", m_raw_burst_n,
                     kRawBurstPresents, m_raw_dump_frames);
    }
    release_raw_eye_burst();

    m_raw_dump_eye[0].Reset();
    m_raw_dump_eye[1].Reset();
    m_raw_dump_capture.Reset();
    return ok;
}

bool Flat3DCompositorD3D12::leiasr_crosstalk_controls() const {
#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
    return m_sr != nullptr && m_sr_woven && m_sr_crosstalk.supported;
#else
    return false;
#endif
}

bool Flat3DCompositorD3D12::weave_leiasr(ID3D12GraphicsCommandList* cmd, ID3D12Resource* backbuffer,
                                         uint32_t out_w, uint32_t out_h, HWND hwnd,
                                         const Flat3DFrameParams& params, bool hdr) {
#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
    if (hdr ? (m_leia_hdr_in == nullptr || m_leia_hdr_out == nullptr) : m_sbs_tex == nullptr) {
        return false;
    }

    // Resolve SR's window/monitor queries to physical pixels for the whole
    // create+weave interaction, so the weave maps to the full native panel
    // instead of a DPI-virtualized sub-region (top-left) under a non-per-
    // monitor-aware host game.
    leiasr::ScopedPerMonitorDpi dpi_guard{};

    if (m_sr == nullptr && !m_sr_attempted) {
        m_sr_attempted = true;

        // One call replaces context creation, weaver creation and
        // initialize(): SR-lib performs them in the required order (the
        // initialize MUST follow weaver creation or eye tracking silently never
        // starts), probes the delay-loaded SR DLLs before touching any SDK
        // entry point, and converts the SDK's exceptions — notably
        // ServerNotAvailableException when the service isn't running — into an
        // HRESULT. It also applies the weaver defaults (latency 1 frame, late
        // latching on).
        const HRESULT hr = SimulatedReality::CreateSRInterfaceDX12(m_device, hwnd, &m_sr);

        if (FAILED(hr) || m_sr == nullptr) {
            spdlog::warn("[Flat3D][D3D12] LeiaSR: CreateSRInterfaceDX12 failed (hr {:#x}) — falling back to SbS",
                         (uint32_t)hr);
            m_sr = nullptr;
            return false;
        }

        // Input is sRGB 8-bit from the engine; the weaver converts on read and
        // re-encodes on write.
        m_sr->SetShaderSRGBConversion(true, true);
        m_sr_hdr = false;

        // A new weaver starts from the panel's own crosstalk settings.
        m_sr_crosstalk.reset();

        spdlog::info("[Flat3D][D3D12] LeiaSR weaver ready");
    }

    if (m_sr == nullptr) {
        return false;
    }

    // The interface persists across presents: a change between the SDR and
    // the HDR weave re-applies the conversions here and the input / output
    // format below. HDR: the input already holds linear light and the target
    // is FP16, so no conversion either way. SDR: as the weaver was created.
    if (hdr != m_sr_hdr) {
        try {
            m_sr->SetShaderSRGBConversion(!hdr, !hdr);
        } catch (...) {
            if (hdr) {
                // Left as SDR-switched-back-pending: the SDR weave re-applies
                // its own conversions in the same present.
                m_sr_hdr = true;
                m_sr_input_bound = false;
                fail_leia_hdr("the weaver threw on its HDR settings");
                return false;
            }
            spdlog::warn("[Flat3D][D3D12] LeiaSR: the weaver threw switching back to the SDR weave - disabling weaver");
            set_leiasr_lens(false);
            m_sr->Delete();
            m_sr = nullptr;
            m_sr_input_bound = false;
            m_sr_crosstalk.reset();
            m_sr_hdr = false;
            return false;
        }
        m_sr_hdr = hdr;
        m_sr_input_bound = false;
        spdlog::info("[Flat3D][D3D12] LeiaSR: {} weave{}", hdr ? "HDR" : "SDR",
                     hdr ? " (linear light scaled into 0..1, FP16)" : "");
    }

    if (!m_sr_input_bound) {
        if (hdr) {
            // The FP16 pair (2W x H, linear light / the weave level) in, the
            // FP16 intermediate's format out.
            try {
                m_sr->SetInputTexture(m_leia_hdr_in.Get());
                m_sr->SetOutputFormat(DXGI_FORMAT_R16G16B16A16_FLOAT);
            } catch (...) {
                fail_leia_hdr("the weaver threw on its FP16 input / output");
                return false; // m_sr_hdr stays true: the SDR weave rebinds everything
            }
        } else {
            // The FULL combined-SbS texture (2W x H): the weaver samples exactly
            // width x height texels and expects L in the left half, R in the right.
            // SR-lib reads the dimensions and format straight off the resource, so
            // it cannot be told a size the texture doesn't have.
            m_sr->SetInputTexture(m_sbs_tex.Get());
            m_sr->SetOutputFormat(view_format_for(m_backbuffer_format));
        }
        m_sr_input_bound = true;
    }

    // The weaver's own anti-crosstalk. Only calls through when a value changed
    // (or the weaver is new), so this is a compare on steady frames. Under the
    // HDR weave it runs on the scaled linear values (0..1 = black..display
    // peak), not on the sRGB-decoded SDR it was tuned on: judge it on the panel.
    m_sr_crosstalk.apply(params.leia_act_mode, params.leia_act_strength, params.leia_act_contrast,
                         "[Flat3D][D3D12]", [this](int mode, float strength, float contrast) {
                             return m_sr->SetCrosstalk((SimulatedReality::SRCrosstalkMode)mode, strength, contrast);
                         });

    // The weaver records into cmd and draws to the currently bound RTV. The
    // effective viewport is the command list's rasterizer state — the eye/SbS
    // passes above left it at eye size, so reset it to swap-chain dims here
    // (the weaver's own setViewport alone is not sufficient).
    // HDR: the target is the backbuffer-sized FP16 intermediate (same
    // viewport and scissor, so the weave stays 1:1 on physical pixels);
    // restore_leia_hdr then writes the backbuffer.
    ID3D12Resource* const target = hdr ? m_leia_hdr_out.Get() : backbuffer;
    const auto target_rest = hdr ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PRESENT;
    D3D12_CPU_DESCRIPTOR_HANDLE target_rtv{};

    if (hdr) {
        target_rtv = m_leia_hdr_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        target_rtv.ptr += (size_t)1 * m_rtv_stride;
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
        rtv_desc.Format = view_format_for(m_backbuffer_format);
        rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

        target_rtv = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        target_rtv.ptr += (size_t)2 * m_rtv_stride;
        m_device->CreateRenderTargetView(backbuffer, &rtv_desc, target_rtv);
    }

    barrier(cmd, target, target_rest, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cmd->OMSetRenderTargets(1, &target_rtv, FALSE, nullptr);

    D3D12_VIEWPORT viewport{};
    viewport.Width = (float)out_w;
    viewport.Height = (float)out_h;
    viewport.MaxDepth = 1.0f;
    D3D12_RECT scissor{0, 0, (LONG)out_w, (LONG)out_h};
    cmd->RSSetViewports(1, &viewport);
    cmd->RSSetScissorRects(1, &scissor);

    try {
        // Weave() does SetCommandList + SetViewport + SetScissorRect itself.
        // The RSSetViewports above is still required and is NOT the same thing:
        // D3D12 rasterizes against the command list's own viewport state.
        m_sr->Weave(cmd, viewport, scissor);
    } catch (...) {
        barrier(cmd, target, D3D12_RESOURCE_STATE_RENDER_TARGET, target_rest);

        if (hdr) {
            // The SDR weave follows in this present: give it back the
            // compositor's heaps and root signature the weaver may have changed.
            ID3D12DescriptorHeap* heaps[] = {m_srv_heap.Get()};
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->SetGraphicsRootSignature(m_root_sig.Get());
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            m_sr_input_bound = false;
            fail_leia_hdr("the HDR weave threw");
            return false;
        }

        // SR service crash / display unplug mid-session — disable and fall
        // back to SbS instead of taking the game down.
        spdlog::warn("[Flat3D][D3D12] LeiaSR: weave threw — disabling weaver");
        // Hand the lens back BEFORE Delete() destroys the context that owns it.
        set_leiasr_lens(false);
        m_sr->Delete(); // weaver then context, in that order
        m_sr = nullptr;
        m_sr_input_bound = false;
        m_sr_crosstalk.reset();
        m_sr_hdr = false;
        return false;
    }

    barrier(cmd, target, D3D12_RESOURCE_STATE_RENDER_TARGET, target_rest);

    if (hdr) {
        restore_leia_hdr(cmd, backbuffer, out_w, out_h, params);
    }
    return true;
#else
    (void)cmd; (void)backbuffer; (void)out_w; (void)out_h; (void)hwnd; (void)params; (void)hdr;
    return false;
#endif
}

bool Flat3DCompositorD3D12::leia_hdr_wanted() const {
    return !m_leia_hdr_failed && m_eye_encoding != hdr::Encoding::SDR &&
           m_output_encoding != hdr::Encoding::SDR;
}

void Flat3DCompositorD3D12::fail_leia_hdr(const char* why) {
    if (m_leia_hdr_failed) {
        return;
    }
    m_leia_hdr_failed = true;
    m_leia_hdr_failure_pending = true;
    spdlog::warn("[Flat3D][D3D12] LeiaSR HDR weave: {} - weaving SDR for the rest of the session", why);
}

bool Flat3DCompositorD3D12::ensure_leia_hdr(uint32_t out_w, uint32_t out_h) {
    if (m_leia_hdr_failed || m_device == nullptr || m_root_sig == nullptr || out_w == 0 || out_h == 0) {
        return false;
    }

    constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    // --- pipelines (once per setup): the repack shader into FP16, the restore
    // pass into the backbuffer's format. Compiled here, not in create_pipelines,
    // so nothing of this exists (or can fail setup) while the option is off.
    if (m_leia_hdr_build_pso == nullptr || m_leia_hdr_restore_pso == nullptr) {
        const auto compile = [](const char* src, const char* entry, const char* target,
                                Microsoft::WRL::ComPtr<ID3DBlob>& out) {
            Microsoft::WRL::ComPtr<ID3DBlob> err{};
            if (FAILED(D3DCompile(src, strlen(src), "flat3d12_leia_hdr", nullptr, nullptr, entry, target, 0, 0, &out,
                                  &err))) {
                spdlog::error("[Flat3D][D3D12] LeiaSR HDR shader compile failed ({}): {}", entry,
                              err != nullptr ? (const char*)err->GetBufferPointer() : "?");
                return false;
            }
            return true;
        };

        const auto make_pso = [&](ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rtv_format,
                                  ComPtr<ID3D12PipelineState>& out) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
            pso.pRootSignature = m_root_sig.Get();
            pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
            pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
            pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pso.SampleMask = UINT_MAX;
            pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pso.RasterizerState.DepthClipEnable = TRUE;
            pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pso.NumRenderTargets = 1;
            pso.RTVFormats[0] = view_format_for(rtv_format);
            pso.SampleDesc.Count = 1;
            return SUCCEEDED(m_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&out)));
        };

        Microsoft::WRL::ComPtr<ID3DBlob> repack_vs{}, repack_ps{}, restore_vs{}, restore_ps{};
        if (!compile(g_flat3d_repack_hlsl, "vs_main", "vs_5_0", repack_vs) ||
            !compile(g_flat3d_repack_hlsl, "ps_main", "ps_5_0", repack_ps) ||
            !compile(g_flat3d_leia_hdr_restore_hlsl, "vs_main", "vs_5_0", restore_vs) ||
            !compile(g_flat3d_leia_hdr_restore_hlsl, "ps_main", "ps_5_0", restore_ps)) {
            fail_leia_hdr("a shader did not compile");
            return false;
        }
        if (!make_pso(repack_vs.Get(), repack_ps.Get(), kFormat, m_leia_hdr_build_pso) ||
            !make_pso(restore_vs.Get(), restore_ps.Get(), m_backbuffer_format, m_leia_hdr_restore_pso)) {
            m_leia_hdr_build_pso.Reset();
            m_leia_hdr_restore_pso.Reset();
            fail_leia_hdr("a pipeline could not be created");
            return false;
        }
    }

    // --- the two FP16 textures (per output size) -----------------------------
    if (m_leia_hdr_in != nullptr && m_leia_hdr_out != nullptr && m_leia_hdr_w == out_w && m_leia_hdr_h == out_h) {
        return true;
    }

    // A resize: the old pair may still be read by presents in flight.
    if (m_leia_hdr_in != nullptr || m_leia_hdr_out != nullptr) {
        wait_ring_idle();
    }
    m_leia_hdr_in.Reset();
    m_leia_hdr_out.Reset();
    m_leia_hdr_w = 0;
    m_leia_hdr_h = 0;

    if (m_leia_hdr_rtv_heap == nullptr) {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap_desc.NumDescriptors = 2;
        if (FAILED(m_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_leia_hdr_rtv_heap)))) {
            fail_leia_hdr("its RTV heap could not be created");
            return false;
        }
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = (uint64_t)out_w * 2;
    desc.Height = out_h;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = kFormat;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                 IID_PPV_ARGS(&m_leia_hdr_in)))) {
        m_leia_hdr_in.Reset();
        fail_leia_hdr("its FP16 input could not be created");
        return false;
    }

    desc.Width = out_w;
    if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                 IID_PPV_ARGS(&m_leia_hdr_out)))) {
        m_leia_hdr_in.Reset();
        m_leia_hdr_out.Reset();
        fail_leia_hdr("its FP16 intermediate could not be created");
        return false;
    }

    D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
    rtv_desc.Format = kFormat;
    rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    auto rtv = m_leia_hdr_rtv_heap->GetCPUDescriptorHandleForHeapStart();
    m_device->CreateRenderTargetView(m_leia_hdr_in.Get(), &rtv_desc, rtv);
    rtv.ptr += m_rtv_stride;
    m_device->CreateRenderTargetView(m_leia_hdr_out.Get(), &rtv_desc, rtv);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = kFormat;
    srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_desc.Texture2D.MipLevels = 1;
    auto srv = m_srv_heap->GetCPUDescriptorHandleForHeapStart();
    srv.ptr += (size_t)kLeiaHdrSrvSlot * m_srv_stride;
    m_device->CreateShaderResourceView(m_leia_hdr_out.Get(), &srv_desc, srv);

    m_leia_hdr_w = out_w;
    m_leia_hdr_h = out_h;
#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
    m_sr_input_bound = false; // the weaver must rebind a recreated input
#endif

    spdlog::info("[Flat3D][D3D12] LeiaSR HDR weave: FP16 input {}x{}, intermediate {}x{}, output {}", out_w * 2, out_h,
                 out_w, out_h, hdr::name(m_output_encoding));
    return true;
}

void Flat3DCompositorD3D12::build_sbs_hdr(ID3D12GraphicsCommandList* cmd, const Flat3DFrameParams& params) {
    // The same SbS repack as build_sbs (display resolution, eye swap, the
    // symmetric-projection shift), into linear light / the weave level instead
    // of SDR. Ghost reduction is SDR-only (the shader gates it on colorspace 0).
    barrier(cmd, m_leia_hdr_in.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);

    cmd->SetPipelineState(m_leia_hdr_build_pso.Get());
    auto rtv = m_leia_hdr_rtv_heap->GetCPUDescriptorHandleForHeapStart();
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

    D3D12_VIEWPORT viewport{};
    viewport.Width = (float)(m_leia_hdr_w * 2);
    viewport.Height = (float)m_leia_hdr_h;
    viewport.MaxDepth = 1.0f;
    cmd->RSSetViewports(1, &viewport);

    D3D12_RECT scissor{0, 0, (LONG)(m_leia_hdr_w * 2), (LONG)m_leia_hdr_h};
    cmd->RSSetScissorRects(1, &scissor);

    RepackConstants constants{};
    constants.out_size[0] = (int32_t)(m_leia_hdr_w * 2);
    constants.out_size[1] = (int32_t)m_leia_hdr_h;
    constants.mode = (int32_t)Flat3DOutputMode::SBS;
    constants.eye_swap = params.eye_swap ? 1 : 0;
    constants.colorspace = kRepackWeaveLinear;
    constants.paper_white = params.paper_white_nits;
    constants.eye_colorspace = (int32_t)m_eye_colorspace;
    constants.scene_shift_uv = params.scene_shift_px / (float)m_eye_w;
    constants.scene_scale = params.scene_scale;
    constants.weave_peak_nits = params.leia_hdr_peak_nits;

    cmd->SetGraphicsRoot32BitConstants(0, 12, &constants, 0);
    cmd->SetGraphicsRootDescriptorTable(1, m_srv_heap->GetGPUDescriptorHandleForHeapStart()); // t0/t1 = eyes

    cmd->DrawInstanced(3, 1, 0, 0);

    barrier(cmd, m_leia_hdr_in.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

void Flat3DCompositorD3D12::restore_leia_hdr(ID3D12GraphicsCommandList* cmd, ID3D12Resource* backbuffer,
                                             uint32_t out_w, uint32_t out_h, const Flat3DFrameParams& params) {
    // The weaver set its own heaps, root signature and pipeline.
    ID3D12DescriptorHeap* heaps[] = {m_srv_heap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetGraphicsRootSignature(m_root_sig.Get());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
    rtv_desc.Format = view_format_for(m_backbuffer_format);
    rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

    auto bb_rtv = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
    bb_rtv.ptr += (size_t)2 * m_rtv_stride;
    m_device->CreateRenderTargetView(backbuffer, &rtv_desc, bb_rtv);

    barrier(cmd, backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);

    cmd->SetPipelineState(m_leia_hdr_restore_pso.Get());
    cmd->OMSetRenderTargets(1, &bb_rtv, FALSE, nullptr);

    // 1:1: the intermediate is the backbuffer's size and the shader Loads the
    // pixel under it.
    D3D12_VIEWPORT viewport{};
    viewport.Width = (float)out_w;
    viewport.Height = (float)out_h;
    viewport.MaxDepth = 1.0f;
    cmd->RSSetViewports(1, &viewport);
    D3D12_RECT scissor{0, 0, (LONG)out_w, (LONG)out_h};
    cmd->RSSetScissorRects(1, &scissor);

    // The level the input was divided by (the same params as build_sbs_hdr).
    LeiaHdrRestoreConstants constants{};
    constants.peak_nits = params.leia_hdr_peak_nits;
    constants.colorspace = (int32_t)m_colorspace;
    cmd->SetGraphicsRoot32BitConstants(0, 4, &constants, 0);

    auto table = m_srv_heap->GetGPUDescriptorHandleForHeapStart();
    table.ptr += (size_t)kLeiaHdrSrvSlot * m_srv_stride; // t0 = the woven intermediate
    cmd->SetGraphicsRootDescriptorTable(1, table);

    cmd->DrawInstanced(3, 1, 0, 0);

    barrier(cmd, backbuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
}

void Flat3DCompositorD3D12::set_leiasr_lens(bool enabled) {
#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
    m_sr_woven = enabled;

    if (m_sr == nullptr) {
        return;
    }

    // Context-scoped, so it works off the context SR-lib created for our
    // interface — nothing to wire up beyond having an interface alive.
    const HRESULT hr = enabled ? SimulatedReality::SREnableLensHint()
                               : SimulatedReality::SRDisableLensHint();

    // S_FALSE = already in that state (the common per-frame case). Only a real
    // transition is worth a line; E_NOINTERFACE just means a fixed-lens panel.
    if (hr == S_OK) {
        spdlog::info("[Flat3D] LeiaSR: switchable lens {}", enabled ? "enabled" : "released");
    }
#else
    (void)enabled;
#endif
}

void Flat3DCompositorD3D12::destroy_leiasr() {
    // Release the lens while the interface — and so the SRContext that owns the
    // hint — is still alive. A game exit or device reset must not leave the
    // panel lensed for whatever runs next.
    set_leiasr_lens(false);

#ifdef UEVR_FLAT3D_HAS_LEIASR_DX12
    if (m_sr != nullptr) {
        // Delete() tears down the weaver and then the context, in that order,
        // and pairs SRContext::create with deleteSRContext (the SDK's matching
        // free — plain delete would free it on the wrong heap, and leaking it
        // leaves the SR service holding a session that degrades across restarts).
        m_sr->Delete();
        m_sr = nullptr;
    }
    m_sr_attempted = false;
    m_sr_input_bound = false;
    m_sr_crosstalk.reset();
    m_sr_woven = false;
    m_sr_hdr = false;
#endif
    m_sbs_tex.Reset();
    m_sbs_rtv_heap.Reset();

    // The HDR weave's textures and pipelines (the pipelines follow the root
    // signature and backbuffer format of a setup). m_leia_hdr_failed stays:
    // a failure holds for the session.
    m_leia_hdr_in.Reset();
    m_leia_hdr_out.Reset();
    m_leia_hdr_rtv_heap.Reset();
    m_leia_hdr_build_pso.Reset();
    m_leia_hdr_restore_pso.Reset();
    m_leia_hdr_w = 0;
    m_leia_hdr_h = 0;
}

void Flat3DCompositorD3D12::reset() {
    for (auto& ctx : m_cmds) {
        ctx.reset();
    }

    for (int i = 0; i < 2; ++i) {
        m_eye_tex[i].Reset();
    }

    m_pair_pending.Reset();
    m_pair_pending_valid = false;
    m_raw_dump_active = false;
    m_raw_dump_eye[0].Reset();
    m_raw_dump_eye[1].Reset();
    m_raw_dump_capture.Reset();
    for (int eye = 0; eye < 2; ++eye) {
        m_raw_dump_fg_depth[eye].Reset();
        m_raw_dump_fg_motion[eye].Reset();
    }
    release_raw_eye_burst();
    // Even Frame Pacing: the timestamps (GPU idle, the ring waited above) and
    // the pacer's state; its present sequence keeps counting.
    pace_gpu_release();
    m_pacer.reset();
    m_phase_spacing.reset();
    m_pace = {};
    // Pair textures, FFX contexts, resolver outputs: the ring contexts above have
    // waited for their work, so this is GPU idle for everything we submitted.
    framegen_release();

    for (uint32_t i = 0; i < kRing; ++i) {
        m_depth_readback[i].Reset();
        m_depth_copied[i] = false;
        m_coverage_readback[i].Reset();
        m_coverage_copied[i] = false;
        m_anchor_cb[i].Reset(); // implicit unmap on release
        m_anchor_cb_ptr[i] = nullptr;
    }

    m_have_depth_srv = false;
    m_hud_depth_uscale = 1.0f;
    m_hud_mode_effective = 0;

    m_classify_pso.Reset();
    m_hud_mask[0].Reset();
    m_hud_mask[1].Reset();
    m_hud_mask_rtv_heap.Reset();
    m_hud_prev_ui.Reset();
    m_hud_prev_w = 0;
    m_hud_prev_h = 0;
    m_hud_prev_fmt = DXGI_FORMAT_UNKNOWN;
    m_mask_idx = 0;
    m_hud_prev_valid = false;

    m_huddepth_pso.Reset();
    m_huddepth_tex[0].Reset();
    m_huddepth_tex[1].Reset();
    m_huddepth_rtv_heap.Reset();
    m_huddepth_srv_made = false;
    m_huddepth_anchor.reset();

    destroy_leiasr();

    m_screenshot_ctx.reset();
    m_screenshot_tex.Reset();
    m_screenshot_rtv_heap.Reset();
    m_screenshot_pso.Reset();
    m_screenshot_w = 0;
    m_screenshot_h = 0;
    m_screenshot_fmt = DXGI_FORMAT_UNKNOWN;

    m_srv_heap.Reset();
    m_rtv_heap.Reset();
    m_root_sig.Reset();
    m_repack_pso.Reset();
    m_sbs_pso.Reset();
    m_overlay_pso.Reset();

    m_coverage_pso.Reset();
    m_coverage_rt.Reset();
    m_coverage_ema = 0.0f;
    m_coverage_disabled = false;

    m_depth_format = DXGI_FORMAT_UNKNOWN;
    m_depth_disabled = false;
    m_depth_roi_w = 0;
    m_depth_row_pitch = 0;
    m_frame = 0;
    m_center_ema_uu = -1.0f;
    m_depth_format_warned = false;

    m_device = nullptr;
    m_eye_w = 0;
    m_eye_h = 0;
    m_eye_format = DXGI_FORMAT_UNKNOWN;
    m_backbuffer_format = DXGI_FORMAT_UNKNOWN;
    m_eye_encoding = hdr::Encoding::SDR;
    m_output_encoding = hdr::Encoding::SDR;
    m_colorspace = Flat3DColorSpace::SDR;
    m_eye_colorspace = Flat3DColorSpace::SDR;
    m_src_srgb = false;
    m_second_eye_streak = {};
    m_second_eye_failed = false;
    m_ready = false;
}

} // namespace vrmod::flat3d
