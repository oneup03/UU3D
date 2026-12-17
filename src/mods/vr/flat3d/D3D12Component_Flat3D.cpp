// D3D12Component::on_frame_flat3d — flat-3D-monitor replacement for the VR
// submit (see D3D11Component_Flat3D.cpp for the D3D11 counterpart). Own TU
// to keep the upstream D3D12Component.cpp diff to a single branch line.

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <thread>

#include <utility/Logging.hpp>
#include <utility/Module.hpp>
#include <utility/String.hpp>

#include "Framework.hpp"
#include "../../VR.hpp"
#include "../GameDepthCapture.hpp"

#include "../D3D12Component.hpp"
#include "Flat3DDisplayHdr.hpp"
#include "Flat3DDxgiFormat.hpp"
#include "Flat3DFrameGenInputs.hpp"

#include <d3dcompiler.h>
#pragma comment(lib, "d3dcompiler") // runtime shader compilation (D3DCompile)

namespace vrmod {
// AFW (Asynchronous Frame Warp) for Flat3D. Mirrors the OpenXR warp block in
// D3D12Component::on_frame, but sized to the Flat3D display eye extent and feeding
// the Flat3D compositor instead of the VR compositor. Depth + motion vectors are
// harvested globally (DLSS NGX hook / NeverDLSS raw barriers) into
// vr->depthDesc/motionVectorsDesc regardless of runtime. The PDAFWPlugin and the
// Flat3D compositor both run on the game's main command queue, so the warp (below)
// is serialized before the compositor's read of the warped eye — no extra fence.
namespace {
// Flat3D frame generation, tier 2: D3D12Hook's post-original ResourceBarrier
// callback (no vtable patch of our own, see uevr3d-afw-hook-callbacks). One
// relaxed atomic load when the harvest is off. D3D12Hook keeps nested barriers
// (the harvest's own copy) out of this callback. The AFW raw harvest is an
// inline hook that only works under AFW, where frame generation (and with it
// this harvest) is off, so the two never act on the same barrier.
void WINAPI flat3d_framegen_on_barriers(ID3D12GraphicsCommandList* cmd, UINT count,
                                        const D3D12_RESOURCE_BARRIER* barriers) {
    auto& harvest = flat3d::framegen::velocity_harvest();
    if (!harvest.enabled()) {
        return;
    }
    const auto& vr = VR::get();
    if (vr == nullptr) {
        return;
    }
    // The engine frame these commands belong to: the frame the next present shows
    // (same clock as the DLSS harvest's last_dlss_frame_count).
    harvest.on_barriers(cmd, count, barriers, (uint32_t)vr->get_render_frame_count());
}

double flat3d_steady_seconds(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double>(t.time_since_epoch()).count();
}

// UE velocity decode -> per-object pixel motion vectors for the AFW plugin.
// UE EncodeVelocityToTexture(): xy = V * (0.499 * 0.5) + 32767/65535, where V is
// the NDC delta (this - prev, y up) of a moving pixel; untouched (static) pixels
// stay 0, so x > 0 means "velocity written". Jitter is already removed by UE.
// Output convention: previous minus current, y-down pixels (DLSS / plugin).
// AddCameraMotion: a moving pixel also gets the camera-induced motion between
// the current eye camera and the "previous" camera the plugin will use for
// this vector type (same eye's last frame for Normal, the other eye's last
// render for FromOtherEye), from this frame's reverse-Z depth; static pixels
// stay zero either way.
const char* const g_afw_velocity_decode_hlsl = R"(
Texture2D<float4> VelocityTex : register(t0);
Texture2D<float> DepthTex : register(t1);
RWTexture2D<float2> MotionOut : register(u0);
cbuffer Constants : register(b0) {
    float4x4 ClipToView;
    float4x4 ViewToWorld;
    float4x4 PrevWorldToView;
    float4x4 PrevViewToClip;
    uint Width; uint Height; float ScaleX; float ScaleY;
    uint AddCameraMotion; uint Pad0; uint Pad1; uint Pad2;
};
[numthreads(8, 8, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Width || id.y >= Height) { return; }
    const float4 enc = VelocityTex.Load(int3(id.xy, 0));
    float2 mv = float2(0.0, 0.0);
    if (enc.x > 0.0) {
        const float inv = 1.0 / (0.499 * 0.5);
        const float2 v = enc.xy * inv - (32767.0 / 65535.0) * inv; // NDC delta this - prev, y up
        mv = float2(-v.x * 0.5 * (float)Width, v.y * 0.5 * (float)Height); // prev - this, y down
        if (AddCameraMotion != 0) {
            const float d = DepthTex.Load(int3(id.xy, 0)).r;
            if (d > 0.0) {
                const float2 pix = float2(id.xy) + 0.5;
                const float2 ndc = float2(pix.x / (float)Width * 2.0 - 1.0, 1.0 - pix.y / (float)Height * 2.0);
                float4 view = mul(ClipToView, float4(ndc, d, 1.0));
                view /= view.w;
                const float4 world = mul(ViewToWorld, view);
                const float4 pclip = mul(PrevViewToClip, mul(PrevWorldToView, world));
                if (pclip.w > 0.0) {
                    const float2 pndc = pclip.xy / pclip.w;
                    const float2 ppix = float2((pndc.x + 1.0) * 0.5 * (float)Width, (1.0 - pndc.y) * 0.5 * (float)Height);
                    mv += ppix - pix;
                }
            }
        }
        mv *= float2(ScaleX, ScaleY);
    }
    MotionOut[id.xy] = mv;
}
)";

struct AfwVelocityDecodeConstants {
    glm::mat4 clip_to_view;
    glm::mat4 view_to_world;
    glm::mat4 prev_world_to_view;
    glm::mat4 prev_view_to_clip;
    uint32_t width, height;
    float scale_x, scale_y;
    uint32_t add_camera_motion, pad0, pad1, pad2;
};
} // namespace

bool D3D12Component::ensure_afw_velocity_decode(ID3D12Device* device) {
    auto& d = m_afw_velocity_decode;
    if (d.ready) {
        return true;
    }
    if (d.attempted || device == nullptr) {
        return false;
    }
    d.attempted = true;

    D3D12_DESCRIPTOR_RANGE vel_range{};
    vel_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    vel_range.NumDescriptors = 1;
    vel_range.BaseShaderRegister = 0;
    D3D12_DESCRIPTOR_RANGE depth_range{};
    depth_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    depth_range.NumDescriptors = 1;
    depth_range.BaseShaderRegister = 1;
    D3D12_DESCRIPTOR_RANGE uav_range{};
    uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.NumDescriptors = 1;
    uav_range.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[4]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &vel_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &depth_range;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable.NumDescriptorRanges = 1;
    params[3].DescriptorTable.pDescriptorRanges = &uav_range;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 4;
    rs_desc.pParameters = params;

    ComPtr<ID3DBlob> rs_blob{}, rs_err{};
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &rs_err))) {
        spdlog::error("[Flat3D][AFW] velocity decode: root signature serialize failed: {}",
            rs_err != nullptr ? (const char*)rs_err->GetBufferPointer() : "?");
        return false;
    }
    if (FAILED(device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&d.root_sig)))) {
        spdlog::error("[Flat3D][AFW] velocity decode: CreateRootSignature failed");
        return false;
    }

    ComPtr<ID3DBlob> cs{}, err{};
    if (FAILED(D3DCompile(g_afw_velocity_decode_hlsl, strlen(g_afw_velocity_decode_hlsl), "afw_velocity_decode",
            nullptr, nullptr, "cs_main", "cs_5_0", 0, 0, &cs, &err))) {
        spdlog::error("[Flat3D][AFW] velocity decode: shader compile failed: {}",
            err != nullptr ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = d.root_sig.Get();
    pso.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&d.pso)))) {
        spdlog::error("[Flat3D][AFW] velocity decode: CreateComputePipelineState failed");
        return false;
    }

    for (uint32_t i = 0; i < AfwVelocityDecode::kRing; ++i) {
        if (!d.cmds[i].setup(L"Flat3D AFW velocity decode")) {
            spdlog::error("[Flat3D][AFW] velocity decode: command context {} setup failed", i);
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 512; // sizeof(AfwVelocityDecodeConstants) rounded up to the 256-byte CBV granularity
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, IID_PPV_ARGS(&d.cb[i])))) {
            spdlog::error("[Flat3D][AFW] velocity decode: constant buffer {} creation failed", i);
            return false;
        }
        const D3D12_RANGE no_read{0, 0};
        if (FAILED(d.cb[i]->Map(0, &no_read, &d.cb_mapped[i])) || d.cb_mapped[i] == nullptr) {
            spdlog::error("[Flat3D][AFW] velocity decode: constant buffer {} map failed", i);
            return false;
        }
    }

    d.ready = true;
    SPDLOG_INFO("[Flat3D][AFW] velocity decode pass ready (UE velocity -> per-object pixel motion vectors)");
    return true;
}

bool D3D12Component::run_afw_velocity_decode(VR* vr, const AfwVelocityDecodeParams& p) {
    auto* device = g_framework->get_d3d12_hook()->get_device();
    if (!ensure_afw_velocity_decode(device)) {
        return false;
    }
    if (p.velocity == nullptr || p.out_mv == nullptr || p.depth == nullptr ||
        p.velocity->pTexture == nullptr || p.out_mv->pTexture == nullptr ||
        p.velocity->shaderResourceViewHandle.ptr == 0 || p.out_mv->unorderedAccessViewHandle.ptr == 0) {
        return false;
    }
    // Camera motion needs this frame's depth through the plugin's SRV. Without one
    // (or without a depth copy source when the plugin depth is only filled later on
    // the plugin's own list) fall back to object-only vectors.
    const bool depth_usable = p.depth->pTexture != nullptr && p.depth->shaderResourceViewHandle.ptr != 0;
    const bool add_camera = p.add_camera_motion && depth_usable;
    auto* heap = vr->d3d12Renderer->GetViewHeap();
    if (heap == nullptr) {
        return false;
    }

    auto& d = m_afw_velocity_decode;
    const uint32_t slot = d.frame++ % AfwVelocityDecode::kRing;
    auto& ctx = d.cmds[slot];
    ctx.wait(INFINITE); // legacy CommandContext: void wait, no poison/recovery machinery
    if (!ctx.ready()) {
        return false;
    }
    auto* cmd = ctx.cmd_list.Get();

    const auto od = p.out_mv->pTexture->GetDesc();
    AfwVelocityDecodeConstants constants{};
    constants.clip_to_view = p.clip_to_view;
    constants.view_to_world = p.view_to_world;
    constants.prev_world_to_view = p.prev_world_to_view;
    constants.prev_view_to_clip = p.prev_view_to_clip;
    constants.width = (uint32_t)od.Width;
    constants.height = od.Height;
    constants.scale_x = p.scale_x;
    constants.scale_y = p.scale_y;
    constants.add_camera_motion = add_camera ? 1u : 0u;
    memcpy(d.cb_mapped[slot], &constants, sizeof(constants));

    // Flat3D depth-source fallback: the plugin's per-eye depth is normally filled
    // on the plugin's list, which executes after us. Copy this frame's depth in
    // here first so the camera reprojection and the warp both see it.
    if (add_camera && p.depth_copy_src != nullptr && p.depth_copy_src != p.depth->pTexture) {
        D3D12_RESOURCE_BARRIER pre[2]{};
        pre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        pre[0].Transition.pResource = p.depth_copy_src;
        pre[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        pre[0].Transition.StateBefore = p.depth_copy_src_state;
        pre[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        pre[1] = pre[0];
        pre[1].Transition.pResource = p.depth->pTexture;
        pre[1].Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
        pre[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        cmd->ResourceBarrier(2, pre);
        cmd->CopyResource(p.depth->pTexture, p.depth_copy_src);
        D3D12_RESOURCE_BARRIER post[2]{pre[0], pre[1]};
        std::swap(post[0].Transition.StateBefore, post[0].Transition.StateAfter);
        std::swap(post[1].Transition.StateBefore, post[1].Transition.StateAfter);
        cmd->ResourceBarrier(2, post);
    }

    // The plugin keeps its MV buffer in ALL_SHADER_RESOURCE at rest (its own
    // CreateTexture initial state); the velocity and depth copies rest there too,
    // which includes the NON_PIXEL_SHADER_RESOURCE bit a compute SRV read needs.
    D3D12_RESOURCE_BARRIER to_uav{};
    to_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_uav.Transition.pResource = p.out_mv->pTexture;
    to_uav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_uav.Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    to_uav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    cmd->ResourceBarrier(1, &to_uav);

    ID3D12DescriptorHeap* heaps[] = { heap };
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(d.root_sig.Get());
    cmd->SetPipelineState(d.pso.Get());
    cmd->SetComputeRootConstantBufferView(0, d.cb[slot]->GetGPUVirtualAddress());
    cmd->SetComputeRootDescriptorTable(1, p.velocity->shaderResourceViewHandle);
    // The depth table must be bound even when unused; the velocity SRV is a valid stand-in.
    cmd->SetComputeRootDescriptorTable(2, depth_usable ? p.depth->shaderResourceViewHandle : p.velocity->shaderResourceViewHandle);
    cmd->SetComputeRootDescriptorTable(3, p.out_mv->unorderedAccessViewHandle);
    cmd->Dispatch((constants.width + 7) / 8, (constants.height + 7) / 8, 1);

    D3D12_RESOURCE_BARRIER back = to_uav;
    back.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    back.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    cmd->ResourceBarrier(1, &back);

    ctx.has_commands = true;
    ctx.execute();
    return !ctx.last_close_failed;
}

ID3D12Resource* D3D12Component::run_flat3d_framewarp(
    VR* vr,
    ID3D12Resource* double_wide,
    uint32_t eye_w, uint32_t eye_h,
    DXGI_FORMAT eye_format,
    DXGI_FORMAT backbuffer_format,
    bool extreme,
    uint32_t backbuffer_index,
    ID3D12Resource* fallback_depth,
    D3D12_RESOURCE_STATES fallback_depth_state)
{
    // State trace: log only on transitions so the log shows when the warp
    // actually engages vs falls back to plain AFR (and why).
    static int s_afw_state = -1;
    const auto trace = [](int state, const char* what) {
        if (s_afw_state != state) {
            s_afw_state = state;
            spdlog::info("[Flat3D][AFW] {}", what);
        }
    };

    // Only once AFW has engaged (post-warmup, DX12) and the real plugin device is
    // live. The dummy PDAFWPlugin returns a null renderer from InitDevice, so this
    // stays a no-op and the caller falls back to plain AFR (stale-eye reuse).
    if (!vr->is_using_afw() || double_wide == nullptr) {
        trace(1, "warp idle (warmup / resolution-change window)");
        return nullptr;
    }
    if (vr->d3d12Renderer == nullptr) {
        trace(2, "warp unavailable: real PDAFWPlugin.dll not loaded - plain AFR fallback");
        return nullptr;
    }

    const EyeIndex nEye = (vr->m_render_frame_count % 2 == vr->m_left_eye_interval) ? EyeLeft : EyeRight;
    const EyeIndex nEyeOther = (nEye == EyeLeft) ? EyeRight : EyeLeft;

    // The plugin creates its eye buffers AND their SRV/UAV/RTV views directly
    // from the format we hand it. UE's double-wide is often a *_TYPELESS
    // format (Hogwarts: B8G8R8A8_TYPELESS) — views created off a typeless
    // format are invalid/undefined, which corrupts the warp output. Hand the
    // plugin the typed equivalent; Crop's CopyTextureRegion stays legal (same
    // format family). PureDark's own path always passes a concrete swapchain
    // format here.
    const auto typed_eye_format = [](DXGI_FORMAT f) {
        switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:                                return f;
        }
    }(eye_format);

    // (Re)allocate the plugin-owned per-eye framebuffers at the Flat3D eye extent
    // (NOT hmd dims — see the OpenXR setup()'s InitFrameWarp block, which uses
    // get_hmd_width/height). Only re-init on a size/format change.
    static uint32_t s_last_w = 0, s_last_h = 0;
    static DXGI_FORMAT s_last_eye_fmt = DXGI_FORMAT_UNKNOWN;
    static DXGI_FORMAT s_last_bb_fmt = DXGI_FORMAT_UNKNOWN;
    if (s_last_w != eye_w || s_last_h != eye_h || s_last_eye_fmt != typed_eye_format || s_last_bb_fmt != backbuffer_format) {
        FrameWarpInitParams ip{ (int)eye_w, (int)eye_h, typed_eye_format, backbuffer_format };
        m_eyeFrameBuffers = InitFrameWarp(ip);
        s_last_w = eye_w; s_last_h = eye_h; s_last_eye_fmt = typed_eye_format; s_last_bb_fmt = backbuffer_format;
        SPDLOG_INFO("[Flat3D][AFW] InitFrameWarp {}x{} eyeFmt={} (raw {}) bbFmt={}",
            eye_w, eye_h, (uint32_t)typed_eye_format, (uint32_t)eye_format, (uint32_t)backbuffer_format);
    }

    auto& eyeFB = m_eyeFrameBuffers.eyeFrameBuffers[nEye];
    auto& otherFB = m_eyeFrameBuffers.eyeFrameBuffers[nEyeOther];
    if (eyeFB.color.pTexture == nullptr || otherFB.color.pTexture == nullptr) {
        trace(3, "warp unavailable: plugin eye framebuffers not allocated - plain AFR fallback");
        return nullptr; // plugin didn't allocate (dummy / init failed)
    }

    // Seed the depth SIZE from the engine pool if the harvest hasn't set rawDepthTex
    // yet (mirrors on_frame). The harvest hooks fill the CONTENT; this only sizes the
    // depthDesc/motionVectorsDesc copies the plugin samples.
    if (!vr->rawDepthTex) {
        if (auto& rt_pool = vr->get_render_target_pool_hook(); rt_pool != nullptr) {
            if (auto seed = rt_pool->get_texture<ID3D12Resource>(L"SceneDepthZ"); seed) {
                vr->rawDepthTex = seed.Get();
            }
        }
    }

    // Allocate depthDesc / motionVectorsDesc (mirror on_frame). depth sized to
    // rawDepthTex; MV to rawMotionVectorsTex, else an R16G16_FLOAT placeholder.
    if (vr->rawDepthTex) {
        const auto d = vr->rawDepthTex->GetDesc();
        for (int i = 0; i < 2; ++i) {
            if (vr->depthDesc[i].pTexture == nullptr ||
                vr->depthDesc[i].pTexture->GetDesc().Width != d.Width ||
                vr->depthDesc[i].pTexture->GetDesc().Height != d.Height) {
                vr->d3d12Renderer->CreateTexture((int)d.Width, (int)d.Height, d.Format,
                    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->depthDesc[i], true);
            }
        }
        if (!vr->rawMotionVectorsTex) {
            for (int i = 0; i < 2; ++i) {
                if (vr->motionVectorsDesc[i].pTexture == nullptr ||
                    vr->motionVectorsDesc[i].pTexture->GetDesc().Width != d.Width ||
                    vr->motionVectorsDesc[i].pTexture->GetDesc().Height != d.Height) {
                    vr->d3d12Renderer->CreateTexture((int)d.Width, (int)d.Height, DXGI_FORMAT_R16G16_FLOAT,
                        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->motionVectorsDesc[i], true);
                }
            }
        }
    }
    if (vr->rawMotionVectorsTex) {
        const auto d = vr->rawMotionVectorsTex->GetDesc();
        for (int i = 0; i < 2; ++i) {
            if (vr->motionVectorsDesc[i].pTexture == nullptr ||
                vr->motionVectorsDesc[i].pTexture->GetDesc().Width != d.Width ||
                vr->motionVectorsDesc[i].pTexture->GetDesc().Height != d.Height) {
                vr->d3d12Renderer->CreateTexture((int)d.Width, (int)d.Height, DXGI_FORMAT_R16G16_FLOAT,
                    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->motionVectorsDesc[i], true);
            }
        }
    }

    // AFW without DLSS. Neither harvest path (NGX hook, NeverDLSS stencil-clear
    // heuristic) copied depth for this eye this frame, but the compositor resolved
    // this frame's scene depth from the Flat3D depth source (DSV Observer / Engine
    // Pool / Per-Draw). That is the same reverse-Z scene depth DLSS would be fed,
    // so size the plugin's per-eye depth buffer to it and copy it in below, on the
    // plugin's command list. The zeroed motion-vector placeholder stays: Alternate
    // Eye Warping reprojects the same frame's other eye from depth alone.
    const bool depth_fed_this_frame = vr->afw_depth_fed_frame[nEye] == (uint32_t)vr->m_render_frame_count;
    bool use_fallback_depth = false;
    if (!depth_fed_this_frame && fallback_depth != nullptr) {
        const auto fd = fallback_depth->GetDesc();
        if (fd.Width > 0 && fd.Height > 0) {
            if (vr->depthDesc[nEye].pTexture == nullptr ||
                vr->depthDesc[nEye].pTexture->GetDesc().Width != fd.Width ||
                vr->depthDesc[nEye].pTexture->GetDesc().Height != fd.Height ||
                vr->depthDesc[nEye].pTexture->GetDesc().Format != fd.Format) {
                vr->d3d12Renderer->CreateTexture((int)fd.Width, (int)fd.Height, fd.Format,
                    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->depthDesc[nEye], true);
                SPDLOG_INFO("[Flat3D][AFW] depth buffer for eye {} sized to the Flat3D depth source: {}x{} fmt={}",
                    (int)nEye, (uint32_t)fd.Width, fd.Height, (uint32_t)fd.Format);
            }
            if (!vr->rawMotionVectorsTex) {
                if (vr->motionVectorsDesc[nEye].pTexture == nullptr ||
                    vr->motionVectorsDesc[nEye].pTexture->GetDesc().Width != fd.Width ||
                    vr->motionVectorsDesc[nEye].pTexture->GetDesc().Height != fd.Height) {
                    vr->d3d12Renderer->CreateTexture((int)fd.Width, (int)fd.Height, DXGI_FORMAT_R16G16_FLOAT,
                        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->motionVectorsDesc[nEye], true);
                }
            }
            if (vr->renderSize[0] != fd.Width || vr->renderSize[1] != fd.Height) {
                vr->renderSize[0] = (UINT)fd.Width;
                vr->renderSize[1] = fd.Height;
            }
            use_fallback_depth = vr->depthDesc[nEye].pTexture != nullptr;
        }
    }

    // Don't warp against garbage: require depth for this eye. Until a harvest
    // path or the Flat3D depth source produces it, fall back to plain AFR.
    if (vr->depthDesc[nEye].pTexture == nullptr || (!depth_fed_this_frame && !use_fallback_depth)) {
        trace(4, "warp waiting for depth: no DLSS/raw harvest this frame and no Flat3D depth-source snapshot - plain AFR fallback");
        return nullptr;
    }

    // Camera matrices src(current eye)->dest(other eye). Rate-limited internally.
    vr->update_camera_data(vr->m_render_frame_count);

    // Wrap the engine double-wide as a plugin TextureDesc. The compositor keeps it
    // in RENDER_TARGET (kEngineSrcColor), or PRESENT under extreme-compat; Crop
    // transitions to COPY_SOURCE and restores it before the compositor reads it.
    static TextureDesc s_dwDesc[8];
    const uint32_t di = backbuffer_index % 8;
    if (s_dwDesc[di].pTexture != double_wide) {
        s_dwDesc[di] = TextureDesc{};
        s_dwDesc[di].pTexture = double_wide;
        s_dwDesc[di].initialState = extreme ? D3D12_RESOURCE_STATE_PRESENT : D3D12_RESOURCE_STATE_RENDER_TARGET;
        vr->d3d12Renderer->SetupTextureDesc(s_dwDesc[di]);
    }

    auto* cmdList = vr->d3d12Renderer->BeginCommandList((int)backbuffer_index);

    // Per-object vectors with camera motion need this frame's depth BEFORE the
    // plugin's list runs, so in that case the decode pass copies the fallback depth
    // itself (same copy, earlier on the queue) and the plugin copy below is skipped.
    bool depth_copied_by_decode = false;

    // AFW without DLSS, motion vectors. Neither the NGX hook nor the raw R16G16F
    // harvest copied motion vectors for this eye this frame. If the per-object feed
    // is on and the ResourceBarrier hook harvested UE's velocity buffer for this eye,
    // decode it into pixel motion for moving objects (static pixels zero) straight
    // into motionVectorsDesc[nEye] with our own compute pass, executed on the game
    // queue ahead of the plugin's list, and tell the plugin the vectors are
    // ObjectOnly (it supplies the camera motion itself from depth + camera data).
    // Otherwise the zeroed placeholder stays and the warp is depth-only.
    {
        const uint32_t frame = (uint32_t)vr->m_render_frame_count;
        const bool mv_fed_this_frame = vr->afw_mv_fed_frame[nEye] == frame;
        auto& mvDesc = vr->motionVectorsDesc[nEye];
        if (!mv_fed_this_frame && mvDesc.pTexture != nullptr) {
            const bool velocity_this_frame = vr->afw_velocity_fed_frame[nEye] == frame && vr->rawVelocityDesc[nEye].pTexture != nullptr;
            static bool s_pool_census_done = false;
            if (vr->is_afw_velocity_feed_enabled() && velocity_this_frame) {
                static bool s_logged[2]{false, false};
                // Vector type the plugin will be told (mirrors the selection below):
                // ObjectOnly only when the user picks it; otherwise Normal (same eye's
                // last frame) while the ghosting fix is active, else FromOtherEye
                // (the other eye's last render), with camera motion baked in.
                const int type_override = vr->m_afw_mv_type->value();
                const bool object_only = type_override == 3;
                const bool normal_type = type_override == 1 || (type_override == 0 && vr->is_ghosting_fix_active());
                AfwVelocityDecodeParams dp{};
                dp.velocity = &vr->rawVelocityDesc[nEye];
                dp.out_mv = &mvDesc;
                dp.depth = &vr->depthDesc[nEye];
                if (use_fallback_depth) {
                    dp.depth_copy_src = fallback_depth;
                    dp.depth_copy_src_state = fallback_depth_state;
                }
                dp.clip_to_view = vr->cameraData[nEye].srcClipToViewMatrix;
                dp.view_to_world = vr->cameraData[nEye].srcViewToWorldMatrix;
                if (normal_type) {
                    dp.prev_world_to_view = vr->cameraDataForMV[nEye].srcWorldToViewMatrixPrev;
                    dp.prev_view_to_clip = vr->cameraDataForMV[nEye].srcViewToClipMatrixPrev;
                } else {
                    dp.prev_world_to_view = vr->cameraDataForMV[nEye].destWorldToViewMatrix;
                    dp.prev_view_to_clip = vr->cameraDataForMV[nEye].destViewToClipMatrix;
                }
                dp.add_camera_motion = !object_only;
                dp.scale_x = vr->m_afw_velocity_mv_scale_x->value();
                dp.scale_y = vr->m_afw_velocity_mv_scale_y->value();
                if (run_afw_velocity_decode(vr, dp)) {
                    vr->mvScale[0] = 1.0f; // the decode writes pixels at the MV buffer's resolution
                    vr->mvScale[1] = 1.0f;
                    vr->afw_mv_fed_frame[nEye] = frame;
                    vr->afw_mv_feed.store(VR::AFW_MV_FEED_UE_VELOCITY, std::memory_order_relaxed);
                    if (dp.add_camera_motion && use_fallback_depth) {
                        depth_copied_by_decode = true;
                        vr->afw_depth_fed_frame[nEye] = frame;
                        vr->afw_depth_feed.store(VR::AFW_DEPTH_FEED_FLAT3D, std::memory_order_relaxed);
                    }
                    if (!s_logged[nEye]) {
                        s_logged[nEye] = true;
                        const auto vd = vr->rawVelocityDesc[nEye].pTexture->GetDesc();
                        const auto md = mvDesc.pTexture->GetDesc();
                        SPDLOG_INFO("[Flat3D][AFW] per-object motion vectors for eye {}: UE velocity {}x{} fmt={} decoded into {}x{} fmt={} ({})",
                            (int)nEye, (uint32_t)vd.Width, vd.Height, (uint32_t)vd.Format, (uint32_t)md.Width, md.Height, (uint32_t)md.Format,
                            object_only ? "ObjectOnly" : normal_type ? "Normal + camera motion" : "FromOtherEye + camera motion");
                    }
                }
            } else {
                // Nothing fed within the last pair of frames: report the zero placeholder.
                if (frame - vr->afw_mv_fed_frame[nEyeOther] > 2) {
                    vr->afw_mv_feed.store(VR::AFW_MV_FEED_NONE, std::memory_order_relaxed);
                }
                // One-time census of the engine's pooled render-target names that look
                // like velocity / motion buffers, to pick a by-name source if the barrier
                // heuristic never finds UE's velocity buffer in this title.
                if (!s_pool_census_done && frame > 300 && vr->is_afw_velocity_feed_enabled() && !velocity_this_frame) {
                    s_pool_census_done = true;
                    if (auto& rt_pool = vr->get_render_target_pool_hook(); rt_pool != nullptr) {
                        std::string hits{};
                        for (const auto& n : rt_pool->snapshot_render_target_names()) {
                            std::wstring lower = n;
                            for (auto& c : lower) c = (wchar_t)towlower(c);
                            if (lower.find(L"velocity") != std::wstring::npos || lower.find(L"motion") != std::wstring::npos) {
                                hits += utility::narrow(n) + ", ";
                            }
                        }
                        SPDLOG_INFO("[Flat3D][AFW] no UE velocity harvested yet; pooled render targets named like velocity/motion: {}",
                            hits.empty() ? std::string{"(none)"} : hits);
                    }
                }
            }
        }
    }

    if (use_fallback_depth && !depth_copied_by_decode) {
        // The source rests in fallback_depth_state (observer snapshot: PSR|NPSR;
        // engine pool: DEPTH_READ|PSR|NPSR); the plugin's Copy transitions it to
        // COPY_SOURCE and back around the copy, exactly as the NGX path does for
        // the DLSS input depth.
        TextureDesc src{};
        src.pTexture = fallback_depth;
        src.initialState = fallback_depth_state;
        vr->d3d12Renderer->Copy(cmdList, vr->depthDesc[nEye], src);
        vr->afw_depth_fed_frame[nEye] = (uint32_t)vr->m_render_frame_count;
        vr->afw_depth_feed.store(VR::AFW_DEPTH_FEED_FLAT3D, std::memory_order_relaxed);
    }

    // Crop the freshly-rendered eye (left half of the double-wide) into the plugin's
    // current-eye color buffer.
    D3D12_BOX src_box{ 0, 0, 0, eye_w, eye_h, 1 };
    vr->d3d12Renderer->Crop(cmdList, eyeFB.color, s_dwDesc[di], src_box);

    static FrameBufferDesc s_in{};
    s_in.color = eyeFB.color;
    s_in.depth = vr->depthDesc[nEye];
    s_in.motionVectors = vr->motionVectorsDesc[nEye];

    FrameWarpEvaluateParams p{};
    p.InCmdList = cmdList;
    p.InEyeFrameBuffer = &s_in;
    p.InUIColorAlpha = nullptr;
    p.IsHudlessColor = true;
    // Normal only when each eye really owns a scene history (ghosting fix ACTIVE);
    // in remap-only mode the previous frame still belongs to the other eye. The
    // per-object decode bakes the matching camera motion into its vectors, so the
    // same selection applies whether or not vectors were fed this frame.
    MVType mv_type = vr->is_ghosting_fix_active() ? Normal : FromOtherEye;
    switch (vr->m_afw_mv_type->value()) {
    case 1: mv_type = Normal; break;
    case 2: mv_type = FromOtherEye; break;
    case 3: mv_type = ObjectOnly; break;
    default: break;
    }
    p.MotionVectorsType = mv_type;
    p.InMotionScale[0] = vr->mvScale[0];
    p.InMotionScale[1] = vr->mvScale[1];
    p.Mode = (FrameWarpMode)vr->m_framewarp_mode->value();
    p.EyeIndex = nEye;
    p.ClearBeforeWarping = vr->m_clear_before_framewarp->value();
    p.CameraData = &vr->cameraData[nEye];
    p.IgnoreMotionThreshold = vr->m_ignore_motion_threshold->value();
    p.Debug = vr->m_framewarp_debug->value();
    if (vr->is_fix_object_motion_vector() && vr->is_fix_moving_object_brightness_flickering() &&
        (vr->is_ghosting_fix_enabled() || vr->afw_velocity_fed_frame[nEye] == (uint32_t)vr->m_render_frame_count) &&
        vr->rawVelocityDesc[nEye].pTexture != nullptr) {
        p.InUEVelocityBuffer = &vr->rawVelocityDesc[nEye];
    }
    p.UseUINT64 = vr->is_use_uint64();
    EvaluateFrameWarp(p);

    vr->d3d12Renderer->EndCommandList((int)backbuffer_index);

    trace(0, "warp ENGAGED - reprojecting the second eye from depth + motion vectors");

    // The plugin reprojected into the OTHER eye's buffer, left in ALL_SHADER_RESOURCE.
    return otherFB.color.pTexture;
}

vr::EVRCompositorError D3D12Component::on_frame_flat3d(VR* vr) {
    auto& hook = g_framework->get_d3d12_hook();

    // Even Frame Pacing: a deferred present's measurements, back from the
    // hook's worker (kept by the compositor until its GPU ring reaches that
    // present). A failed Present was not shown: left out (a gap).
    if (DeferredPresent::Result r{}; hook->deferred_present().take_result(r) && SUCCEEDED(r.hr)) {
        m_flat3d_compositor.framegen_pacing_deferred_result(r.id, r.t_present_call_s, r.t_present_return_s,
                                                            r.t_queue_idle_s, r.flushed, (uint8_t)r.flushed_by);
    }

    // Leave the game's vsync alone (interlaced modes need tear-free scanout).

    auto device = hook->get_device();
    auto swapchain = hook->get_swap_chain();

    // DSV-observer depth: snapshot the live scene depth at the API level (no
    // engine hook, sees depth allocated at any time). Only the flat3d on_frame
    // path registers this observer, so there is no contention over the slot.
    // AFW without DLSS feeds the warp from the same source, so keep the observer
    // armed whenever AFW is the rendering method and the source is the observer.
    const bool wants_dsv_depth = vr->flat3d_wants_dsv_depth();
    m_flat3d_depth_observer.set_ue5_rdg_depth_capture_enabled(wants_dsv_depth);
    hook->set_depth_stencil_observer(wants_dsv_depth ? &m_flat3d_depth_observer : nullptr);

    ComPtr<ID3D12Resource> real_backbuffer{};
    if (FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&real_backbuffer))) ||
        real_backbuffer == nullptr) {
        SPDLOG_ERROR_EVERY_N_SEC(1, "[Flat3D] Failed to get real backbuffer");
        return vr::VRCompositorError_None;
    }

    // Extreme compatibility mode suppresses the double-wide: the game renders
    // ONE full-width eye per frame straight into the real backbuffer (AFR is
    // forced) — read the backbuffer itself as the eye source. The eye-cache
    // copy is recorded before the repack write in the same command list.
    const bool extreme = vr->is_extreme_compatibility_mode_enabled();

    ComPtr<ID3D12Resource> double_wide{};

    if (extreme) {
        double_wide = real_backbuffer;
    } else {
        const auto ue4_texture = vr->m_fake_stereo_hook->get_render_target_manager()->get_render_target();

        if (ue4_texture != nullptr) {
            double_wide = (ID3D12Resource*)ue4_texture->get_native_resource();
        }
    }

    if (double_wide == nullptr) {
        SPDLOG_ERROR_EVERY_N_SEC(1, "[Flat3D] No engine render target yet");
        return vr::VRCompositorError_None;
    }

    const auto dw_desc = double_wide->GetDesc();
    const auto bb_desc = real_backbuffer->GetDesc();

    // Single-width source: the whole texture is ONE eye (extreme compat, or the
    // single-view target above). Decided from the texture itself rather than the
    // setting, so the frames right after a mode toggle — where the old
    // double-wide is still live — keep slicing correctly.
    const bool single_width_src =
        extreme || dw_desc.Width <= (uint64_t)vr->get_hmd_width() + 8;
    const auto eye_w = (uint32_t)(single_width_src ? dw_desc.Width : dw_desc.Width / 2);
    const auto eye_h = (uint32_t)dw_desc.Height;

    // The observer selects a DSV/RDG candidate by matching the scene source
    // extent (or its shape at a render resolution when the game upscales; a
    // double-wide source also has a per-eye shape).
    if (wants_dsv_depth) {
        m_flat3d_depth_observer.set_depth_trace_expected_extent((uint32_t)dw_desc.Width, dw_desc.Height,
                                                                single_width_src ? 0u : eye_w);
    }

    // The eye and output encodings (Flat3DHdr.hpp): the output from the
    // backbuffer (10-bit is PQ when the hook tracked a PQ color space or the
    // engine reports PQ), the eyes from the engine's own HDR state.
    const auto engine_hdr = vr->flat3d_engine_hdr();
    const auto output_enc = flat3d::hdr::output_encoding(flat3d::backbuffer_kind_of(bb_desc.Format),
                                                         hook->is_swapchain_pq(), engine_hdr);
    const auto eye_enc = flat3d::hdr::eye_encoding(engine_hdr, extreme, output_enc);

    if (!m_flat3d_compositor.setup(device, eye_w, eye_h, dw_desc.Format, bb_desc.Format, eye_enc, output_enc)) {
        SPDLOG_ERROR_EVERY_N_SEC(1, "[Flat3D] Compositor setup failed");
        return vr::VRCompositorError_None;
    }

    m_last_rendered_frame = vr->m_render_frame_count;

    auto params = vr->build_flat3d_frame_params(eye_w, eye_h);
    params.extreme_backbuffer_src = extreme;

    // Per-eye frame generation (Synced Sequential, AFR). The option alone loads
    // the FSR provider once (arming needs a healthy backend); the predicate
    // decides this present. Option off: no FrameGenInput reaches the compositor,
    // which then runs exactly the plain path, and no motion capture runs.
    const bool fg_option = vr->is_flat3d_framegen_requested();
    if (fg_option) {
        if (m_flat3d_compositor.framegen_backend() == flat3d::Flat3DCompositorD3D12::FrameGenBackend::UNTRIED) {
            const auto dir = utility::get_module_directoryw(GetModuleHandleW(L"UEVRBackend.dll"));
            m_flat3d_compositor.framegen_load(dir.has_value() ? dir->c_str() : L"");
        }
        // A capture requested this present begins below; stand down for it too.
        vr->set_flat3d_framegen_screenshot(m_flat3d_compositor.screenshot_active() ||
                                           vr->get_flat3d_runtime()->screenshot_requested.load());
        // Tier 2 harvest: D3D12Hook's post-original ResourceBarrier callback (an
        // unused slot otherwise; one patcher per vtable slot stays D3D12Hook).
        D3D12Hook::RawResourceBarrierFn expected = nullptr;
        D3D12Hook::s_on_raw_resource_barrier.compare_exchange_strong(expected, &flat3d_framegen_on_barriers,
                                                                     std::memory_order_acq_rel);
    }
    vr->flat3d_framegen_log_transition();
    const bool fg_armed = fg_option && vr->is_flat3d_framegen_armed();
    const bool fg_afr = fg_armed && vr->is_flat3d_framegen_afr_cadence();
    // Native Stereo (both eyes every engine frame; the skip makes every other
    // present present-only). NSF: the right eye comes from the capture pass.
    const bool fg_native_requested = fg_option && vr->is_flat3d_framegen_native_cadence();
    const bool fg_native = fg_armed && vr->is_flat3d_framegen_native_cadence();
    const bool fg_nsf = fg_native_requested && params.native_stereo_layout;
    // The DSV observer splits the NSF frame's two scene passes (the left eye's
    // depth exists only between them). Measured while the option is requested,
    // armed or not, so the left-depth verdict can recover.
    m_flat3d_depth_observer.set_two_window_capture(fg_nsf && wants_dsv_depth);

    // Motion vector tiers 1 / 2 for the frames recorded from here to the next
    // present (the captures are keyed by that frame). Only while armed. AFR
    // family: only while the engine keeps one view history per eye (otherwise
    // UE's vectors of an eye are relative to the OTHER eye's previous frame).
    // Native: each view has its own engine view state, so an eye's vectors are
    // relative to that eye's previous frame without the ghosting fix.
    const bool fg_mv_tiers = fg_armed && (fg_native || vr->is_ghosting_fix_active());
    if (auto& dlss_ring = flat3d::framegen::dlss_mv_ring(); fg_option) {
        dlss_ring.set_enabled(fg_mv_tiers);
        // DLSS vectors win: no velocity copies while they keep arriving.
        const auto dl = dlss_ring.stats();
        const bool dlss_recent = dl.captures != 0 && flat3d::framegen::present_serial() - dl.last_serial <= 8;
        flat3d::framegen::VelocityHarvest::Config hc{};
        hc.enabled = fg_mv_tiers && !dlss_recent;
        // NSF: each scene pass renders one view at the eye size (the left pass
        // first; one velocity capture per pass); Native: both views side by side
        // in one double-wide target.
        hc.target_w = fg_nsf ? eye_w : (uint32_t)dw_desc.Width;
        hc.target_h = dw_desc.Height;
        hc.eyes_in_target = (single_width_src || fg_nsf) ? 1 : 2;
        hc.both_views = fg_native && !fg_nsf;
        hc.two_passes = fg_nsf;
        flat3d::framegen::velocity_harvest().configure(hc);
    } else if (dlss_ring.enabled() || flat3d::framegen::velocity_harvest().enabled()) {
        dlss_ring.set_enabled(false);
        flat3d::framegen::velocity_harvest().configure({});
    }
    // Native Stereo Fix + DLSS Depth source: the NGX hook copies every evaluate's
    // input depth (the left eye's depth from the frame's first of two evaluates).
    // Requested, armed or not, so the depth verdict below sees it.
    flat3d::framegen::dlss_depth_pairs().set_enabled(fg_nsf && vr->flat3d_wants_dlss_depth());

    // Native frame generation pacing (the skip runs): the generated pair and the
    // real pair are submitted back to back - the present-only frame costs almost
    // nothing - and interval 0 shows only the newest, so the generated pair
    // would be discarded. No-Tear Fast and Use In-Game Setting present at
    // interval 1 (tearing stripped) while it runs; Force On and Force 1/2 keep
    // their intervals. Re-evaluated every present, so it reverts the moment the
    // skip stops.
    const bool fg_native_pacing = fg_native && vr->flat3d_framegen_native_pacing();

    // VSync Override: force the present interval (consumed one-shot by the
    // present hook, so re-assert every frame). 0 = respect the game.
    if (params.vsync_override == 0 && fg_native_pacing) {
        hook->set_next_present_interval(1);
        hook->set_next_present_no_tearing();
    } else if (params.vsync_override == 1) {
        hook->set_next_present_interval(1);
    } else if (params.vsync_override == 3) {
        // Force 1/2: stereo pair rate at half the display refresh, locked to
        // the display. Native stereo presents both eyes per frame (interval
        // 2); the AFR family presents one eye per frame (interval 1, so a pair
        // spans two refreshes). The guard enforces the interval on vblank when
        // DXGI does not block (game window covered by a Katanga consumer).
        // Keyed on full pairs per present, so armed frame generation (a pair
        // every present in every method) takes the native interval too.
        const uint32_t interval = vr->flat3d_presents_full_pairs() ? 2u : 1u;
        hook->set_next_present_interval(interval);
        hook->set_next_present_vblank_guard(interval, params.refresh_period_ms);
    } else if (params.vsync_override >= 2) {
        // No-Tear Fast: interval 0 with ALLOW_TEARING stripped — flip-model
        // scanout stays tear-free while presents run unthrottled, so both
        // AFR/Synced-Sequential eye frames land every refresh. Native frame
        // generation: interval 1 (see above; t.MaxFPS is uncapped meanwhile).
        hook->set_next_present_interval(fg_native_pacing ? 1u : 0u);
        hook->set_next_present_no_tearing();
    }
    {
        static bool s_logged_native_pacing = false;
        if (fg_native_pacing != s_logged_native_pacing) {
            s_logged_native_pacing = fg_native_pacing;
            const char* interval = params.vsync_override == 3                        ? "2 + vblank guard"
                                 : (params.vsync_override == 1 || fg_native_pacing) ? "1"
                                 : params.vsync_override == 0                       ? "the game's own"
                                                                                    : "0";
            spdlog::info("[Flat3D][framegen] native pacing {}: VSync Override {} -> interval {}",
                         fg_native_pacing ? "on" : "off", params.vsync_override, interval);
        }
    }

    // Native-stereo-fix titles render the RIGHT eye into a dedicated
    // scene-capture target (the double-wide's right half is never written).
    ComPtr<ID3D12Resource> right_eye_src{};
    if (params.native_stereo_layout) {
        const auto scene_capture = vr->m_fake_stereo_hook->get_render_target_manager()->get_scene_capture_render_target();
        if (scene_capture != nullptr) {
            right_eye_src = (ID3D12Resource*)scene_capture->get_native_resource();
        }

        // A stale capture (pre-resolution-change, mid-recreation) renders
        // into a corner of the eye — treat it as missing (stable mono) until
        // its size matches again.
        if (right_eye_src != nullptr) {
            const auto sc_desc = right_eye_src->GetDesc();
            if (sc_desc.Width != eye_w || sc_desc.Height != eye_h) {
                SPDLOG_INFO_EVERY_N_SEC(1, "[Flat3D] Scene capture {}x{} != eye {}x{} — waiting for recreation",
                                        sc_desc.Width, sc_desc.Height, eye_w, eye_h);
                right_eye_src.Reset();
            }
        }
    }

    // Redirected game UI layer (may be null).
    ID3D12Resource* ui_tex = nullptr;
    const auto ui_target = vr->m_fake_stereo_hook->get_render_target_manager()->get_ui_target();

    if (ui_target != nullptr) {
        ui_tex = (ID3D12Resource*)ui_target->get_native_resource();
    }

    // The UI target must match the size the ENGINE draws Slate at — its own
    // requested resolution (the swapchain itself is held at native by the
    // 3D Display output override). After an in-game resolution change the
    // target goes stale and Slate draws cropped; ask the hook to recreate it
    // (once per size — same trigger the HMD paths fire via their
    // UI-swapchain size checks).
    if (ui_tex != nullptr) {
        uint64_t expect_w = bb_desc.Width;
        uint32_t expect_h = bb_desc.Height;

        if (const auto& d3d12_hook = g_framework->get_d3d12_hook(); d3d12_hook != nullptr) {
            if (d3d12_hook->get_engine_believed_width() != 0 && d3d12_hook->get_engine_believed_height() != 0) {
                expect_w = d3d12_hook->get_engine_believed_width();
                expect_h = d3d12_hook->get_engine_believed_height();
            }
        }

        const auto ui_desc = ui_tex->GetDesc();
        if (ui_desc.Width != expect_w || ui_desc.Height != expect_h) {
            static uint64_t last_requested_w = 0;
            static uint32_t last_requested_h = 0;
            if (last_requested_w != expect_w || last_requested_h != expect_h) {
                last_requested_w = expect_w;
                last_requested_h = expect_h;
                spdlog::info("[Flat3D][D3D12] UI target {}x{} != engine viewport {}x{} — requesting recreate",
                             ui_desc.Width, ui_desc.Height, expect_w, expect_h);
                vr->m_fake_stereo_hook->set_should_recreate_textures(true);
            }
            ui_tex = nullptr; // skip the stale layer this frame
        }
    }

    // --- UI aspect / top-left crop -----------------------------------------
    // Each output mode gives each EYE a slice of the backbuffer. The UI overlay
    // is reconciled to that eye so it isn't squished, and under Native Render +
    // Upscale it's sampled from the top-left perceived region (see below).
    {
        const auto m = (flat3d::Flat3DOutputMode)params.mode;
        // The slice of the output one eye is shown in (half the width, or half
        // the height less the frame packing gap).
        float eye_slice_w = 0.0f;
        float eye_slice_h = 0.0f;
        flat3d::output_eye_slice(m, (float)bb_desc.Width, (float)bb_desc.Height, eye_slice_w, eye_slice_h);

        const float scene_aspect = eye_h > 0 ? (float)eye_w / (float)eye_h : 0.0f;

        uint64_t ui_w = 0; uint32_t ui_h = 0; float ui_aspect = 0.0f;
        if (auto* ui_native = (ID3D12Resource*)(vr->m_fake_stereo_hook->get_render_target_manager()->get_ui_target()
                                    ? vr->m_fake_stereo_hook->get_render_target_manager()->get_ui_target()->get_native_resource()
                                    : nullptr)) {
            const auto d = ui_native->GetDesc();
            ui_w = d.Width; ui_h = d.Height;
            ui_aspect = ui_h > 0 ? (float)ui_w / (float)ui_h : 0.0f;
        }

        // Reconcile the UI-target aspect to the EYE-TEXTURE aspect (scene_aspect =
        // eye_w/eye_h) — NOT the output slice. The overlay is drawn into the eye
        // texture (the same surface the scene fills), so the eye aspect is the
        // right reference. Using the slice would wrongly crop packed modes
        // (half-SbS/half-TaB) where the slice is squished and the display
        // stretches it back. crop<1 = cover (central crop), crop>1 = contain
        // (letterbox); when ui_aspect==eye_aspect all modes are a no-op.
        if (params.ui_topleft_crop && ui_w > 0 && ui_h > 0) {
            // Native Render + Upscale: the game/menu draw their UI at the
            // PERCEIVED client size (the client-rect spoof's half-panel width x
            // full height = eye_slice_w x eye_slice_h) into the TOP-LEFT of a
            // full-width target — sample exactly that region from the origin
            // (draw_layer anchors it at 0). NOTE: use the perceived size, NOT the
            // eye RENDER size — a game that renders its scene below native
            // (DLSS/dynamic-res, e.g. Jedi Survivor at 960x540) still draws its
            // UI at the full perceived 1920x1080, so eye_w would crop it too tight.
            const float cx = eye_slice_w / (float)ui_w;
            const float cy = eye_slice_h / (float)ui_h;
            params.ui_crop_x = cx < 1.0f ? cx : 1.0f;
            params.ui_crop_y = cy < 1.0f ? cy : 1.0f;
            params.ui_org_x = flat3d::ui_region_origin(true, params.ui_crop_x);
            params.ui_org_y = flat3d::ui_region_origin(true, params.ui_crop_y);
        } else {
            // Not packed-native: ui_aspect ~= eye aspect, so this is a no-op
            // central crop (packed-native goes through the top-left branch above).
            vrmod::flat3d::compute_ui_aspect_crop(
                0, ui_aspect, scene_aspect, params.ui_crop_x, params.ui_crop_y);
            params.ui_org_x = flat3d::ui_region_origin(false, params.ui_crop_x);
            params.ui_org_y = flat3d::ui_region_origin(false, params.ui_crop_y);
        }

        // The UU3D menu is drawn at the perceived one-eye size into the top-left
        // of ITS texture, which is always the whole output's size - so its crop
        // comes from that texture, not from the game's UI target.
        params.menu_crop_x = 1.0f;
        params.menu_crop_y = 1.0f;
        if (params.ui_topleft_crop) {
            if (auto* menu_rt = g_framework->get_rendertarget_d3d12().Get(); menu_rt != nullptr) {
                const auto md = menu_rt->GetDesc();
                if (md.Width > 0 && md.Height > 0) {
                    params.menu_crop_x = (std::min)(eye_slice_w / (float)md.Width, 1.0f);
                    params.menu_crop_y = (std::min)(eye_slice_h / (float)md.Height, 1.0f);
                }
            }
        }
    }

    // SceneDepthZ for the adaptive crosshair / auto-convergence and/or the
    // depth-adaptive HUD mode.
    ComPtr<ID3D12Resource> scene_depth{};

    // State the depth resource sits in outside our copies: UE keeps pooled
    // SceneDepthZ in a depth-read state, while the DSV-observer snapshot is an
    // owned plain copy (no DEPTH_READ capability) parked in PSR|NPSR.
    constexpr auto kPoolDepthState = D3D12_RESOURCE_STATE_DEPTH_READ |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr auto kShaderReadState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto scene_depth_state = kPoolDepthState;

    // AFW without DLSS: the warp needs this frame's scene depth too, so resolve
    // the Flat3D depth source on warp frames even when no depth feature wants it.
    // Armed frame generation needs it on every present (its motion vectors); a
    // requested NSF one keeps measuring the eyes' depth (the verdict that arms
    // it) and the observer's two-window split going.
    d3d12::DepthStencilCaptureObserver::TwoWindowFrame dsv_tw{};
    ComPtr<ID3D12Resource> dsv_first{};
    if (params.want_depth || params.hud_depth_mode == 1 || params.warp_frame || fg_armed || fg_nsf) {
        switch (vr->flat3d_depth_source()) {
        case VR::FLAT3D_DEPTH_DLSS: {
            // Our own plugin-free snapshot of the DLSS input depth (captured in the
            // NGX EvaluateFeature hook into vr->m_dlss_depth[]). The exact render-res
            // scene depth the game feeds DLSS. Works in any rendering method; stays
            // null until DLSS is active, in which case the depth features hold their
            // last values (same graceful behavior as the other sources).
            const int n_eye = (vr->m_render_frame_count % 2 == vr->m_left_eye_interval) ? 0 : 1;
            auto dlss_depth = vr->get_dlss_depth_copy(n_eye);
            if (dlss_depth == nullptr) {
                dlss_depth = vr->get_dlss_depth_copy(1 - n_eye); // eye-index conventions differ; either is fine
            }
            if (dlss_depth != nullptr) {
                scene_depth = dlss_depth;             // owned copy, reverse-Z device depth
                scene_depth_state = kShaderReadState; // == ALL_SHADER_RESOURCE bits
            }
            break;
        }

        case VR::FLAT3D_DEPTH_DSV_OBSERVER:
            if (wants_dsv_depth) {
                // Owned snapshot from the D3D12Hook DSV/barrier observer. No
                // engine hook (safe where the pool's FindFreeElement hook
                // crashes) and visible even when the game allocated depth once
                // at load. The observer captures one verified window per frame;
                // re-arm after consuming this frame's snapshot.
                scene_depth = m_flat3d_depth_observer.captured_depth_snapshot();
                scene_depth_state = kShaderReadState;
                // Two-window mode (NSF frame generation): the frame just
                // recorded, read before the re-arm rotates its window count.
                if (m_flat3d_depth_observer.two_window_capture()) {
                    dsv_tw = m_flat3d_depth_observer.two_window_frame();
                    dsv_first = m_flat3d_depth_observer.captured_first_depth_snapshot();
                }
                m_flat3d_depth_observer.request_ue5_rdg_depth_capture();
            }
            break;

        case VR::FLAT3D_DEPTH_ENGINE_POOL:
            // Engine pool: read the game's live SceneDepthZ by name. Because it
            // reads UE's own render-target pool it finds a depth buffer allocated
            // once at load — which the API-level path never observes being created
            // (e.g. SMT5V). The pool's inline FindFreeElement hook installs on the
            // engine tick after activate(), so the first frames may be null.
            if (auto& rt_pool = vr->get_render_target_pool_hook(); rt_pool != nullptr) {
                rt_pool->activate();
                scene_depth = rt_pool->get_texture<ID3D12Resource>(L"SceneDepthZ");
            }
            break;

        default: {
            // API-level per-draw capture: watches the game's own D3D12 rendering
            // and identifies scene depth by per-draw counting, independent of RDG
            // resource names (which shipping titles strip/rename). No engine hook,
            // so it is safe on every title but blind to depth created before our
            // D3D hook installed.
            auto& gdc = GameDepthCapture::get();
            if (auto* dev = g_framework->get_d3d12_hook()->get_device()) {
                gdc.ensure_installed_d3d12(dev);
                uint32_t rw = 0, rh = 0;
                if (double_wide != nullptr) {
                    const auto dwd = double_wide->GetDesc();
                    rw = (uint32_t)dwd.Width;
                    rh = (uint32_t)dwd.Height;
                }
                gdc.end_frame_d3d12(rw, rh);
            }
            scene_depth = gdc.get_native<ID3D12Resource>();
            // Only trust the published depth for the CPU readback if it was
            // selected by real draw attribution. On a loading screen the scene
            // stops rendering and GameDepthCapture falls back to a size-matched
            // registry resource whose live GPU state we cannot know; issuing our
            // COPY_SOURCE barrier against it with the wrong StateBefore fails the
            // command-list Close and used to leave the compositor flickering for
            // the rest of the session. Skip it — auto-convergence / adaptive
            // crosshair simply hold their last values until real depth returns.
            if (scene_depth != nullptr && !gdc.last_publish_via_draws()) {
                scene_depth = nullptr;
            }
            break;
        }
        }
    }

    // Frame generation: does this depth belong to the draw this present shows?
    // Under Synced Sequential and AFR each present is one eye's draw, so a source
    // that lags a draw holds the OTHER eye's depth - not trusted (no dispatch).
    const char* fg_depth_name = "none";
    const char* fg_depth_tag = "none";
    bool fg_depth_trusted = false;
    uint32_t fg_depth_rect[4]{};
    // Native: per-view rectangles (NSF: [1] = the right eye's view of its depth).
    uint32_t fg_depth_rect_eye[2][4]{};
    // NSF: the right eye's depth when it is not scene_depth (the frame's second
    // DLSS evaluate), and the offered exact copy of the first scene pass (left
    // eye) with its view rectangle, which kind it is, and why there is none.
    ComPtr<ID3D12Resource> fg_depth_nsf_right{};
    ComPtr<ID3D12Resource> fg_depth_left{};
    uint32_t fg_depth_left_rect[4]{};
    auto fg_nsf_offer = flat3d::framegen::NsfLeftDepth::NONE;
    const char* fg_nsf_why = "";
    uint32_t fg_nsf_dlss_evals = 0;

    // Native Stereo Fix, any depth source. Measured while frame generation is
    // requested, armed or not, so the verdict that arms it can recover. Every
    // source holds the RIGHT eye's depth at Present: the capture pass (right eye)
    // renders after the primary pass (left eye) on the same pooled scene depth -
    // Engine Pool reads the pool's latest SceneDepthZ, Per-Draw the depth with the
    // most draws, DLSS Depth the frame's last evaluate, the DSV Observer its last
    // same-frame window. The left eye's depth: an exact copy of the first pass
    // when the source has one (the DSV Observer's two-window split, the first of
    // exactly two DLSS evaluates), else the compositor reprojects the right eye's
    // into the left eye's view. So the pair is usable exactly when the right eye's
    // depth is: judged on scene-fresh presents, published to VR once a failure
    // held for 3 s (the arming predicate turns it into FG_NSF_LEFT_DEPTH),
    // cleared by one good frame.
    // A view rectangle for a render-resolution depth that is not DLSS Depth's own
    // copy (Engine Pool / Per-Draw / DSV Observer): the DLSS input depth subrect of
    // this frame when the depth has the DLSS input depth's extent, i.e. is the same
    // scene depth (UE pads pooled extents, e.g. a 1281x721 view in 1284x724).
    // Without DLSS (TSR, FSR) the whole texture is the view, padding included.
    const auto dlss_matches = [&](ID3D12Resource* tex) {
        if (tex == nullptr || vr->last_dlss_frame_count != vr->m_render_frame_count) {
            return false;
        }
        const auto td = tex->GetDesc();
        return td.Width == vr->renderSize[0] && td.Height == vr->renderSize[1];
    };
    // NSF: one view per scene pass - the latest view rectangle of this frame.
    const auto dlss_view_rect = [&](ID3D12Resource* tex, uint32_t (&out)[4]) {
        if (!dlss_matches(tex)) {
            return;
        }
        const int rf = (int)vr->m_render_frame_count;
        for (int v = 1; v >= 0; --v) {
            if (vr->fg_dlss_depth_rect_view_frame[v].load(std::memory_order_acquire) == rf) {
                for (int i = 0; i < 4; ++i) {
                    out[i] = vr->fg_dlss_depth_rect_view[v][i].load(std::memory_order_relaxed);
                }
                return;
            }
        }
    };

    if (fg_nsf) {
        using Nsf = VR::Flat3DNsfLeftDepth;
        using Left = flat3d::framegen::NsfLeftDepth;
        const bool fresh = params.new_engine_frame;
        const int rf = (int)vr->m_render_frame_count;
        Nsf now_verdict = Nsf::OK;
        uint32_t detail = 0;

        switch (vr->flat3d_depth_source()) {
        case VR::FLAT3D_DEPTH_DLSS: {
            auto& pairs = flat3d::framegen::dlss_depth_pairs();
            fg_nsf_dlss_evals = pairs.evaluates((uint32_t)rf);
            flat3d::framegen::DepthPair pair{};
            if (pairs.find((uint32_t)rf, pair)) {
                // Exactly two evaluates: both eyes from the frame's own copies (the
                // second is the depth the DLSS Depth source holds at Present).
                fg_depth_nsf_right = pair.depth[1];
                fg_depth_left = pair.depth[0];
                for (int i = 0; i < 4; ++i) {
                    fg_depth_rect_eye[1][i] = pair.rect[1][i];
                    fg_depth_left_rect[i] = pair.rect[0][i];
                }
                fg_depth_trusted = true;
                fg_nsf_offer = Left::DLSS_PAIR;
                fg_depth_tag = "dlss-pair";
                fg_depth_name = "DLSS Depth (the frame's two evaluates, one per scene pass)";
                detail = fg_nsf_dlss_evals;
                break;
            }
            // No pair: the right eye is the frame's last evaluate (the slot both
            // evaluates copy into) once both views were named this frame, i.e. at
            // least two evaluates. One evaluate cannot be assigned to an eye.
            const int n_eye = (vr->m_render_frame_count % 2 == vr->m_left_eye_interval) ? 0 : 1;
            const bool own_slot = scene_depth != nullptr && scene_depth.Get() == vr->get_dlss_depth_copy(n_eye).Get();
            const bool this_frame = vr->last_dlss_frame_count == vr->m_render_frame_count;
            const bool views = vr->fg_dlss_depth_rect_view_frame[0].load(std::memory_order_acquire) == rf &&
                               vr->fg_dlss_depth_rect_view_frame[1].load(std::memory_order_acquire) == rf;
            fg_depth_trusted = own_slot && this_frame && views;
            if (fg_depth_trusted) {
                for (int i = 0; i < 4; ++i) {
                    fg_depth_rect_eye[1][i] = vr->fg_dlss_depth_rect_view[1][i].load(std::memory_order_relaxed);
                }
            }
            fg_nsf_why = fg_nsf_dlss_evals > 2
                             ? "DLSS evaluated more than twice this frame, the passes cannot be told apart"
                         : fg_nsf_dlss_evals == 1 ? "DLSS evaluated once this frame, a pair needs two"
                                                  : "no per-evaluate DLSS depth copy of this frame";
            fg_depth_tag = fg_depth_trusted        ? "dlss"
                         : scene_depth == nullptr ? "dlss-none"
                         : !this_frame            ? "dlss-stale"
                                                  : "dlss-one-pass";
            fg_depth_name = fg_depth_trusted ? "DLSS Depth (right eye: the frame's last DLSS evaluate)"
                          : scene_depth == nullptr
                              ? "DLSS Depth (no DLSS input yet - is DLSS on in the game?)"
                          : !this_frame ? "DLSS Depth (DLSS did not run this frame)"
                                        : "DLSS Depth (DLSS ran for one scene pass only - its depth cannot be assigned "
                                          "to an eye; try Engine Pool)";
            now_verdict = fg_depth_trusted        ? Nsf::OK
                        : scene_depth == nullptr ? Nsf::DLSS_NO_INPUT
                        : !this_frame            ? Nsf::DLSS_STALE
                                                 : Nsf::DLSS_ONE_PASS;
            detail = fg_nsf_dlss_evals;
            break;
        }

        case VR::FLAT3D_DEPTH_DSV_OBSERVER: {
            // Two-window split (on while requested): the normal snapshot = the
            // capture pass (right eye, its windows last), the first-pass copy = the
            // left eye. Without a verified split the normal snapshot is still the
            // last window only while the frame has no more windows than the
            // observer refreshes it for (else an earlier one, maybe the left pass).
            const bool same_frame = m_flat3d_depth_observer.captures_same_frame_depth();
            const bool verified = dsv_tw.verified() && same_frame;
            const bool right_fresh = dsv_tw.generation != 0 && dsv_tw.generation != m_flat3d_fg_dsv_fresh_generation;
            const bool left_fresh =
                dsv_tw.first_generation != 0 && dsv_tw.first_generation != m_flat3d_fg_dsv_first_generation;
            const bool last_window =
                verified ||
                (dsv_tw.windows >= 1 && dsv_tw.windows <= m_flat3d_depth_observer.opening_captures_per_frame());
            if (fresh) {
                m_flat3d_fg_dsv_fresh_generation = dsv_tw.generation;
                m_flat3d_fg_dsv_first_generation = dsv_tw.first_generation;
            }
            if (dsv_tw.windows != 0) {
                m_flat3d_fg_nsf_last_windows = dsv_tw.windows;
            }
            fg_depth_trusted = scene_depth != nullptr && same_frame && right_fresh && last_window;
            if (fg_depth_trusted) {
                dlss_view_rect(scene_depth.Get(), fg_depth_rect_eye[1]);
            }
            if (fg_depth_trusted && verified && dsv_first != nullptr && left_fresh) {
                fg_depth_left = dsv_first;
                fg_nsf_offer = Left::DSV_SPLIT;
                // Both passes render the same view size.
                dlss_view_rect(dsv_first.Get(), fg_depth_left_rect);
            } else {
                fg_nsf_why = !verified && dsv_tw.windows != 0 && (dsv_tw.windows % 2) != 0
                                 ? "an odd number of depth windows this frame, the two scene passes cannot be split"
                             : !verified ? "the two scene passes are not split (yet)"
                                         : "no first-pass depth copy this frame";
            }

            fg_depth_tag = fg_depth_trusted        ? (fg_nsf_offer == Left::DSV_SPLIT ? "dsv-2win" : "dsv")
                         : scene_depth == nullptr ? "dsv-none"
                         : !same_frame            ? "dsv-lagged"
                         : !right_fresh           ? "dsv-stale"
                                                  : "dsv-windows";
            fg_depth_name = fg_depth_trusted
                                ? (fg_nsf_offer == Left::DSV_SPLIT ? "DSV Observer (both scene passes)"
                                                                   : "DSV Observer (right eye: the last depth window)")
                          : scene_depth == nullptr
                              ? "DSV Observer (nothing captured yet - render-resolution depth is accepted after "
                                "about half a second without display-size depth)"
                          : !same_frame  ? "DSV Observer (previous-frame depth only in this title - pick another source)"
                          : !right_fresh ? "DSV Observer (no capture this frame)"
                                         : "DSV Observer (more depth windows per frame than it captures and no even "
                                           "split - the right eye's is not certain; pick another source)";
            now_verdict = fg_depth_trusted        ? Nsf::OK
                        : scene_depth == nullptr ? Nsf::DSV_NO_CAPTURE
                        : !same_frame            ? Nsf::DSV_PREVIOUS_FRAME
                        : !right_fresh           ? Nsf::DSV_STALE
                                                 : Nsf::DSV_WINDOWS;
            detail = m_flat3d_fg_nsf_last_windows;
            break;
        }

        case VR::FLAT3D_DEPTH_ENGINE_POOL:
            fg_depth_trusted = scene_depth != nullptr;
            if (fg_depth_trusted) {
                dlss_view_rect(scene_depth.Get(), fg_depth_rect_eye[1]);
            }
            fg_depth_tag = fg_depth_trusted ? "pool" : "pool-missing";
            fg_depth_name = fg_depth_trusted ? "Engine Pool (right eye: the capture pass's SceneDepthZ)"
                                             : "Engine Pool (SceneDepthZ not found yet)";
            fg_nsf_why = "Engine Pool keeps no copy of the first scene pass";
            now_verdict = fg_depth_trusted ? Nsf::OK : Nsf::POOL_MISSING;
            break;

        default:
            // Already nulled above unless draw attribution picked it this frame.
            fg_depth_trusted = scene_depth != nullptr;
            if (fg_depth_trusted) {
                dlss_view_rect(scene_depth.Get(), fg_depth_rect_eye[1]);
            }
            fg_depth_tag = fg_depth_trusted ? "per-draw" : "per-draw-missing";
            fg_depth_name = fg_depth_trusted ? "Per-Draw Capture (right eye: the depth with the most draws)"
                                             : "Per-Draw Capture (no draw-attributed depth)";
            fg_nsf_why = "Per-Draw keeps no copy of the first scene pass";
            now_verdict = fg_depth_trusted ? Nsf::OK : Nsf::PER_DRAW_MISSING;
            break;
        }

        if (fresh) {
            auto verdict = (Nsf)vr->m_fg_nsf_left_depth.load(std::memory_order_relaxed);
            const auto now = std::chrono::steady_clock::now();
            if (now_verdict == Nsf::OK) {
                m_flat3d_fg_nsf_bad_since = {};
                verdict = Nsf::OK;
            } else {
                if (m_flat3d_fg_nsf_bad_since.time_since_epoch().count() == 0) {
                    m_flat3d_fg_nsf_bad_since = now;
                }
                verdict = now - m_flat3d_fg_nsf_bad_since >= std::chrono::seconds(3) ? now_verdict : Nsf::CHECKING;
            }
            vr->m_fg_nsf_windows.store(detail, std::memory_order_relaxed);
            vr->m_fg_nsf_left_depth.store((uint8_t)verdict, std::memory_order_release);
        }
    } else if (vr->m_fg_nsf_left_depth.load(std::memory_order_relaxed) != 0) {
        vr->m_fg_nsf_left_depth.store(0, std::memory_order_release);
        m_flat3d_fg_nsf_bad_since = {};
    }

    // Plain Native Stereo (NSF is handled above, any source).
    if (fg_native && !fg_nsf) {
        const bool fresh = params.new_engine_frame;
        switch (vr->flat3d_depth_source()) {
        case VR::FLAT3D_DEPTH_DLSS: {
            // One DLSS evaluate per view: both views' input depth subrects must be
            // from this frame (the NGX hook names each view by its subrect position).
            const int n_eye = (vr->m_render_frame_count % 2 == vr->m_left_eye_interval) ? 0 : 1;
            const bool own_slot = scene_depth != nullptr && scene_depth.Get() == vr->get_dlss_depth_copy(n_eye).Get();
            const int rf = (int)vr->m_render_frame_count;
            const bool views = vr->fg_dlss_depth_rect_view_frame[0].load(std::memory_order_acquire) == rf &&
                               vr->fg_dlss_depth_rect_view_frame[1].load(std::memory_order_acquire) == rf;
            fg_depth_trusted = own_slot && vr->last_dlss_frame_count == vr->m_render_frame_count && views;
            if (fg_depth_trusted) {
                for (int v = 0; v < 2; ++v) {
                    for (int i = 0; i < 4; ++i) {
                        fg_depth_rect_eye[v][i] = vr->fg_dlss_depth_rect_view[v][i].load(std::memory_order_relaxed);
                    }
                }
            }
            fg_depth_tag = fg_depth_trusted ? "dlss" : !views && own_slot ? "dlss-one-view" : "dlss-stale";
            fg_depth_name = scene_depth == nullptr ? "DLSS Depth (no DLSS input yet)"
                          : fg_depth_trusted       ? "DLSS Depth"
                          : !views && own_slot     ? "DLSS Depth (not both views evaluated this frame)"
                                                   : "DLSS Depth (not from this frame)";
            break;
        }

        case VR::FLAT3D_DEPTH_DSV_OBSERVER: {
            // A Native snapshot is this frame's when the observer captured since
            // the previous scene-fresh present (present-only frames render no
            // depth) and the title has same-frame windows.
            const bool same_frame = m_flat3d_depth_observer.captures_same_frame_depth();
            const auto generation = m_flat3d_depth_observer.captured_depth_generation();
            const bool moved = scene_depth != nullptr && generation != 0 && generation != m_flat3d_fg_dsv_fresh_generation;
            if (fresh) {
                m_flat3d_fg_dsv_fresh_generation = generation;
            }
            // One double-wide depth holds both views; a per-eye one (a
            // two-slice array the observer copies slice 0 of) holds the left
            // eye. Double-wide = twice the eye width, or twice its aspect.
            bool both_views = false;
            if (scene_depth != nullptr) {
                const auto sd = scene_depth->GetDesc();
                const double eye_aspect = eye_h != 0 ? (double)eye_w / (double)eye_h : 0.0;
                const double aspect = sd.Height != 0 ? (double)sd.Width / (double)sd.Height : 0.0;
                both_views = sd.Width + 8 >= (uint64_t)eye_w * 2 ||
                             (eye_aspect > 0.0 && std::fabs(aspect - 2.0 * eye_aspect) <= 0.03 * 2.0 * eye_aspect);
            }
            fg_depth_trusted = moved && same_frame && both_views;
            // Render-resolution depth that is the DLSS input: both views' subrects
            // when both were evaluated this frame (else the halves).
            if (fg_depth_trusted && dlss_matches(scene_depth.Get())) {
                const int rf = (int)vr->m_render_frame_count;
                if (vr->fg_dlss_depth_rect_view_frame[0].load(std::memory_order_acquire) == rf &&
                    vr->fg_dlss_depth_rect_view_frame[1].load(std::memory_order_acquire) == rf) {
                    for (int v = 0; v < 2; ++v) {
                        for (int i = 0; i < 4; ++i) {
                            fg_depth_rect_eye[v][i] = vr->fg_dlss_depth_rect_view[v][i].load(std::memory_order_relaxed);
                        }
                    }
                }
            }
            fg_depth_tag = fg_depth_trusted ? "dsv" : !moved ? "dsv-stale" : !same_frame ? "dsv-lagged" : "dsv-one-view";
            fg_depth_name = scene_depth == nullptr ? "DSV Observer (no capture yet)"
                          : !moved                 ? "DSV Observer (no capture this frame)"
                          : !same_frame            ? "DSV Observer (lags one frame in this title - pick another source)"
                          : !both_views            ? "DSV Observer (captured one eye only - the depth is per eye here)"
                                                   : "DSV Observer";
            break;
        }

        case VR::FLAT3D_DEPTH_ENGINE_POOL:
            fg_depth_trusted = scene_depth != nullptr;
            fg_depth_tag = fg_depth_trusted ? "pool" : "pool-missing";
            fg_depth_name = fg_depth_trusted ? "Engine Pool" : "Engine Pool (SceneDepthZ not found yet)";
            break;

        default:
            fg_depth_trusted = scene_depth != nullptr;
            fg_depth_tag = fg_depth_trusted ? "per-draw" : "per-draw-missing";
            fg_depth_name = fg_depth_trusted ? "Per-Draw Capture" : "Per-Draw Capture (no draw-attributed depth)";
            break;
        }
    } else if (fg_armed && !fg_native) {
        switch (vr->flat3d_depth_source()) {
        case VR::FLAT3D_DEPTH_DLSS: {
            // The NGX hook copies into the slot of the same eye-parity expression
            // during this frame's rendering; it is this frame's only when DLSS ran
            // this frame and the snapshot came from that slot (not the fallback).
            // (Parity here only names the copy slot both sides use for this
            // frame; the eye itself comes from the measured records.)
            const int n_eye = (vr->m_render_frame_count % 2 == vr->m_left_eye_interval) ? 0 : 1;
            const bool own_slot = scene_depth != nullptr && scene_depth.Get() == vr->get_dlss_depth_copy(n_eye).Get();
            fg_depth_trusted = own_slot && vr->last_dlss_frame_count == vr->m_render_frame_count;
            // The DLSS input depth is the engine's scene depth with the view at
            // the input subrect (the NGX hook records it with the frame).
            if (fg_depth_trusted && vr->fg_dlss_depth_rect_frame.load(std::memory_order_acquire) == vr->m_render_frame_count) {
                for (int i = 0; i < 4; ++i) {
                    fg_depth_rect[i] = vr->fg_dlss_depth_rect[i].load(std::memory_order_relaxed);
                }
            }
            fg_depth_tag = fg_depth_trusted ? "dlss" : "dlss-stale";
            fg_depth_name = scene_depth == nullptr ? "DLSS Depth (no DLSS input yet)"
                          : fg_depth_trusted       ? "DLSS Depth"
                                                   : "DLSS Depth (not from this frame)";
            break;
        }

        case VR::FLAT3D_DEPTH_DSV_OBSERVER: {
            // A snapshot is this frame's when a capture happened since the last
            // present AND the title has opening windows (closing-window captures
            // see the previous draw's depth).
            const auto generation = m_flat3d_depth_observer.captured_depth_generation();
            const bool fresh = scene_depth != nullptr && generation != 0 && generation != m_flat3d_fg_dsv_generation;
            m_flat3d_fg_dsv_generation = generation;
            const bool same_frame = m_flat3d_depth_observer.captures_same_frame_depth();
            fg_depth_trusted = fresh && same_frame;
            // Render-resolution depth that is the DLSS input: its subrect.
            if (fg_depth_trusted && dlss_matches(scene_depth.Get()) &&
                vr->fg_dlss_depth_rect_frame.load(std::memory_order_acquire) == vr->m_render_frame_count) {
                for (int i = 0; i < 4; ++i) {
                    fg_depth_rect[i] = vr->fg_dlss_depth_rect[i].load(std::memory_order_relaxed);
                }
            }
            fg_depth_tag = fg_depth_trusted ? "dsv" : !fresh ? "dsv-stale" : "dsv-lagged";
            fg_depth_name = scene_depth == nullptr ? "DSV Observer (no capture yet)"
                          : !fresh                 ? "DSV Observer (no capture this frame)"
                          : !same_frame            ? "DSV Observer (lags one frame in this title - pick another source)"
                                                   : "DSV Observer";
            break;
        }

        case VR::FLAT3D_DEPTH_ENGINE_POOL:
            fg_depth_trusted = scene_depth != nullptr;
            fg_depth_tag = fg_depth_trusted ? "pool" : "pool-missing";
            fg_depth_name = fg_depth_trusted ? "Engine Pool" : "Engine Pool (SceneDepthZ not found yet)";
            break;

        default:
            // Already nulled above unless draw attribution picked it this frame.
            fg_depth_trusted = scene_depth != nullptr;
            fg_depth_tag = fg_depth_trusted ? "per-draw" : "per-draw-missing";
            fg_depth_name = fg_depth_trusted ? "Per-Draw Capture" : "Per-Draw Capture (no draw-attributed depth)";
            break;
        }
    }

    float center_uu = -1.0f;
    float nearest_uu = -1.0f;
    float ui_coverage = 0.0f;

    // AFW: reproject the freshly-rendered eye into the other eye (DLSS / raw depth +
    // motion vectors). When it runs, the warped eye is handed to the compositor as
    // the discrete second per-eye source (via the right_eye_src argument — free here
    // because AFW and native-stereo-fix are mutually exclusive). On any miss (plugin
    // absent, depth not live yet), warp_frame is cleared and the compositor falls
    // back to plain AFR (stale-eye reuse).
    ID3D12Resource* warped_eye = nullptr; // plugin-owned; borrowed for this frame
    if (params.warp_frame) {
        warped_eye = run_flat3d_framewarp(vr, double_wide.Get(), eye_w, eye_h,
            dw_desc.Format, bb_desc.Format, extreme, swapchain->GetCurrentBackBufferIndex(),
            scene_depth.Get(), scene_depth_state);
        if (warped_eye == nullptr) {
            // Warp unavailable this frame (plugin absent / depth not live yet). The
            // engine still rendered only ONE eye (AFW rides AFR), so fall back to
            // plain AFR: fresh eye from the left half, other eye from the stale
            // cache — NOT both double-wide halves (the right half is garbage here).
            params.warp_frame = false;
            params.afr_frame = true;
        }
    }
    ID3D12Resource* second_eye_src = params.warp_frame ? warped_eye : right_eye_src.Get();

    // UEVR's own ImGui menu: composite it into the eyes at menu depth
    // (Framework skips its flat backbuffer draw when we consumed it).
    ID3D12Resource* menu_tex = g_framework->get_rendertarget_d3d12().Get();

    // 3D screenshot: begin a capture (composite hides the UEVR menu while it
    // runs) the present the hotkey / menu button fired.
    if (vr->get_flat3d_runtime()->screenshot_requested.exchange(false)) {
        m_flat3d_compositor.begin_screenshot();
    }
    // Debug raw eye dump (3D Display > Advanced): composite() copies the eyes.
    if (vr->take_flat3d_raw_eye_dump_request()) {
        m_flat3d_compositor.begin_raw_eye_dump();
    }

    flat3d::Flat3DCompositorD3D12::FrameGenInput fg_in{};
    if (fg_option) {
        if (m_flat3d_fg_timestamp_hz == 0) {
            UINT64 hz = 0;
            if (auto* queue = hook->get_command_queue(); queue != nullptr && SUCCEEDED(queue->GetTimestampFrequency(&hz))) {
                m_flat3d_fg_timestamp_hz = hz;
            }
        }
        fg_in.armed = fg_armed;
        fg_in.afr = fg_afr;
        fg_in.native = fg_native;
        fg_in.cadence_on = fg_native && vr->flat3d_framegen_native_skip_wanted();
        fg_in.even_pacing = fg_native && vr->flat3d_framegen_even_pacing();
        fg_in.nsf = fg_native && fg_nsf;
        if (fg_in.nsf) {
            // The left eye's depth: the offered copy of the first scene pass
            // (DSV split / DLSS pair), else reprojected from the right eye's.
            fg_in.nsf_left_offer = fg_nsf_offer;
            fg_in.depth_left = fg_depth_left.Get();
            fg_in.depth_left_state = kShaderReadState;
            for (int i = 0; i < 4; ++i) {
                fg_in.depth_left_rect[i] = fg_depth_left_rect[i];
            }
            fg_in.nsf_left_why = fg_nsf_why;
            fg_in.nsf_dlss_evaluates = fg_nsf_dlss_evals;
            fg_in.nsf_dsv_windows = dsv_tw.windows;
        }
        for (int v = 0; v < 2; ++v) {
            for (int i = 0; i < 4; ++i) {
                fg_in.depth_rect_eye[v][i] = fg_depth_rect_eye[v][i];
            }
        }
        fg_in.mv_tiers_allowed = fg_mv_tiers;
        fg_in.mv_tiers_why_not = !vr->is_ghosting_fix_enabled()
                                     ? "ghosting fix off (UE motion of an eye references the other eye's frame)"
                                     : "ghosting fix not active yet (one view history for both eyes)";
        for (int i = 0; i < 4; ++i) {
            fg_in.depth_rect[i] = fg_depth_rect[i];
        }
        fg_in.debug_show = (uint8_t)std::clamp(vr->flat3d_framegen_debug_show(), 0, 2);
        fg_in.debug_view = vr->flat3d_framegen_debug_view();
        // NSF with a DLSS pair: the right eye is the pair's second evaluate.
        fg_in.depth = !fg_armed                     ? nullptr
                    : fg_depth_nsf_right != nullptr ? fg_depth_nsf_right.Get()
                                                    : scene_depth.Get();
        fg_in.depth_state = fg_depth_nsf_right != nullptr ? kShaderReadState : scene_depth_state;
        fg_in.depth_trusted = fg_depth_trusted;
        fg_in.depth_name = fg_depth_name;
        fg_in.depth_tag = fg_depth_tag;
        fg_in.method = vr->flat3d_framegen_method_tag();
        fg_in.timestamp_hz = m_flat3d_fg_timestamp_hz;
        fg_in.queue = hook->get_command_queue();
        // HDR eyes: the engine's peak, else the display's (Windows HDR Calibration included).
        const auto display = flat3d::Flat3DDisplayHdr::get().info();
        const auto range = flat3d::hdr::luminance_range(engine_hdr, display.valid, display.min_nits, display.max_nits);
        fg_in.hdr_min_nits = range.min_nits;
        fg_in.hdr_max_nits = range.max_nits;
        fg_in.hdr_range_source = range.source;
    }

    // Debug (Frame Gen NSF Left Depth Probe): the depth readback and the depth
    // overlays sample the first scene pass's depth copy - the DSV observer's
    // first-pass copy, or the first of the frame's two DLSS evaluates - named as
    // the LEFT eye, so the [Flat3D][depth-sample] probe(uncorr/aim/mirror) trace
    // shows whether that copy is the left eye (frame generation keeps its inputs).
    ID3D12Resource* composite_depth = scene_depth.Get();
    if (fg_nsf && vr->flat3d_framegen_nsf_left_depth_probe()) {
        ID3D12Resource* const first_pass = wants_dsv_depth ? dsv_first.Get()
                                         : fg_nsf_offer == flat3d::framegen::NsfLeftDepth::DLSS_PAIR
                                             ? fg_depth_left.Get()
                                             : nullptr;
        if (first_pass != nullptr) {
            composite_depth = first_pass;
            params.depth_eye_override = 1;
            static bool s_logged = false;
            if (!s_logged) {
                s_logged = true;
                spdlog::info("[Flat3D][framegen] NSF left depth probe: the depth readback samples the first scene "
                             "pass copy ({}) as the LEFT eye (expect eye=L and the target under probe aim=)",
                             wants_dsv_depth ? "DSV Observer" : "first DLSS evaluate");
            }
        }
    }

    const bool composited = m_flat3d_compositor.composite(double_wide.Get(), second_eye_src, ui_tex, menu_tex,
                                       real_backbuffer.Get(), (uint32_t)bb_desc.Width, bb_desc.Height, params,
                                       composite_depth, vr->get_flat3d_runtime()->game_nearz.load(),
                                       &center_uu, &nearest_uu, &ui_coverage, g_framework->get_window(),
                                       scene_depth_state, fg_option ? &fg_in : nullptr);

    vr->get_flat3d_runtime()->leiasr_crosstalk_controls.store(m_flat3d_compositor.leiasr_crosstalk_controls());

    // The second eye's texture never matched the stereo target's format family
    // (its copy is not issued): the HDR stereo target failed, stay SDR.
    if (flat3d::Flat3DCompositorD3D12::SecondEyeMismatch mm{}; m_flat3d_compositor.take_second_eye_format_failure(mm) &&
                                                               !vr->flat3d_hdr_eye_format_failed()) {
        spdlog::warn("[Flat3D][hdr] the {} ({}, DXGI {}) does not match the stereo target ({}, DXGI {}) - staying SDR",
                     mm.warp ? "AFW warped eye" : "Native Stereo Fix capture", flat3d::format_name(mm.src),
                     (uint32_t)mm.src, flat3d::format_name(mm.pair), (uint32_t)mm.pair);
        vr->set_flat3d_hdr_eye_format_failed(true);
    }

    // The LeiaSR HDR weave failed (the compositor logged why and weaves SDR
    // from now on): the decision makes LeiaSR SDR again for this session.
    if (m_flat3d_compositor.take_leia_hdr_failure() && !vr->flat3d_leia_hdr_failed()) {
        spdlog::warn("[Flat3D][hdr] the LeiaSR HDR weave failed - LeiaSR stays SDR for this session");
        vr->set_flat3d_leia_hdr_failed();
    }

    if (!composited) {
        // Even Frame Pacing: nothing is held, but the pacer sees the present
        // (its cadence broke here).
        m_flat3d_compositor.framegen_pacing_presented(flat3d_steady_seconds(std::chrono::steady_clock::now()), 0.0);
        return vr::VRCompositorError_None;
    }

    vr->get_flat3d_runtime()->ui_coverage.store(ui_coverage);

    if (menu_tex != nullptr) {
        g_framework->set_flat3d_menu_composited(true);
    }

    if (params.want_depth) {
        auto* flat3d = vr->get_flat3d_runtime();
        flat3d->center_depth_uu.store(center_uu);
        if (nearest_uu > 0.0f) {
            flat3d->nearest_depth_uu.store(nearest_uu);
        }
    }

    // Katanga handoff via the D3D11On12 bridge. Uses the composited per-eye
    // D3D12 textures; the local window shows a left-eye preview. Set up here,
    // published in the pacing block at the end (it decides when).
    const bool katanga_ready = params.mode == (int32_t)flat3d::Flat3DOutputMode::KATANGA &&
                               m_flat3d_katanga12.ensure(device, hook->get_command_queue(),
                                                         m_flat3d_compositor.eye_width(),
                                                         m_flat3d_compositor.eye_height(),
                                                         m_flat3d_compositor.eye_format());

    // 3D screenshot: once both eyes have been refreshed with the UEVR menu
    // hidden (AFR-correct), save the composited pair — game HUD, crosshair,
    // cursor and convergence, but no UEVR menu — as a parallel-view JPG plus a
    // cross-view companion.
    if (m_flat3d_compositor.screenshot_capture_complete()) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto dir = fs::path(Framework::get_persistent_dir()) / "flat3d_screenshots";
        fs::create_directories(dir, ec);

        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t stamp[32];
        swprintf_s(stamp, L"%04u%02u%02u_%02u%02u%02u_%03u",
                   st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        const auto parallel_path = (dir / (std::wstring(L"sbs_") + stamp + L".jpg")).wstring();
        const auto crossview_path = (dir / (std::wstring(L"sbs_") + stamp + L"_crossview.jpg")).wstring();

        if (m_flat3d_compositor.save_screenshot(hook->get_command_queue(), params, parallel_path, crossview_path)) {
            spdlog::info("[Flat3D] Saved 3D screenshot: {}", utility::narrow(parallel_path));
            // Success chime (mirrors VRto3D's BeepSuccess). Detached: Beep()
            // blocks for its full duration and this runs on the present thread.
            std::thread([] { Beep(400, 400); }).detach();
        } else {
            SPDLOG_ERROR_EVERY_N_SEC(1, "[Flat3D] Screenshot save failed");
        }
        m_flat3d_compositor.end_screenshot();
    }

    // Debug raw eye dump: once both eyes were copied (or the budget ran out),
    // write them next to the 3D screenshots.
    if (m_flat3d_compositor.raw_eye_dump_complete()) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto dir = fs::path(Framework::get_persistent_dir()) / "flat3d_screenshots";
        fs::create_directories(dir, ec);

        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t stamp[32];
        swprintf_s(stamp, L"%04u%02u%02u_%02u%02u%02u_%03u",
                   st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        m_flat3d_compositor.save_raw_eye_dump(hook->get_command_queue(), dir.wstring(), stamp);
    }

    // Even Frame Pacing (Native cadence frame generation, option on): every
    // command list of this present is submitted (composite); the real
    // pair's present (the present-only one right after a generated one) should
    // land half a pair period after the generated pair. The hook hands this
    // present's original Present call to its worker thread, made at the target
    // time (defer_next_present), and returns to the engine at once: nothing
    // waits on this thread (that would hold up the engine's next frame). For
    // 5 s after the hook refused a deferral (exclusive fullscreen, ...) none is
    // asked for and the presents are not paced.
    {
        using steady = std::chrono::steady_clock;
        static bool s_defer_asked = false;          // present thread only
        static double s_defer_refused_s = -1.0e9;   // when the hook last refused a deferral
        const auto t0 = steady::now();
        const double t0_s = flat3d_steady_seconds(t0);
        if (s_defer_asked && hook->deferred_present().last_refused()) {
            s_defer_refused_s = t0_s;
        }
        s_defer_asked = false;
        const bool available = t0_s - s_defer_refused_s >= 5.0;
        m_flat3d_compositor.framegen_pacing_set_available(available);

        // The pair this present shows (cleared by framegen_pacing_presented).
        const auto pace_kind = m_flat3d_compositor.framegen_pace_kind();
        const bool pace_generating = m_flat3d_compositor.framegen_pace_generating();
        // Frame generation made this present's pairs (any method): Katanga's
        // frame-ready event then waits for the GPU (Flat3DKatangaD3D12::present).
        const bool katanga_ready_on_gpu = pace_generating || m_flat3d_compositor.framegen_pace_phase() >= 0;

        auto t1 = t0;
        double held_s = 0.0;
        bool deferred = false;
        if (available) {
            const double defer_s = m_flat3d_compositor.framegen_pacing_defer(t0_s);
            if (defer_s > 0.0) {
                deferred = true;
                held_s = defer_s;
                t1 = t0 + std::chrono::duration_cast<steady::duration>(std::chrono::duration<double>(defer_s));
            }
        }
        const uint64_t seq = m_flat3d_compositor.framegen_pacing_presented(flat3d_steady_seconds(t1), held_s, deferred);

        // Katanga: the viewer shows what is in the shared texture, not what the
        // game window presents, so the PUBLISH is what has to be paced. A
        // deferred real pair is published from the hook's worker right before
        // its deferred Present (the eye textures rest untouched until the next
        // present, which first completes a pending deferred one); every other
        // pair is published now, as before. Published at once, the real pair
        // overwrote the generated one about a millisecond after it and the
        // viewer hardly ever showed a generated pair.
        // Two kinds of viewer: Katanga.exe / VRScreenCap sample the texture on
        // the headset's own clock, so what counts is when a pair LANDS in it
        // (the pacer's target, GPU lag included); NV3D-Glass / WibbleWobble
        // take one frame per frame-ready event, so the event has to come at
        // that same moment (katanga_ready_on_gpu).
        std::function<void()> katanga_publish{};
        if (katanga_ready) {
            const int l = params.eye_swap ? 1 : 0;
            ComPtr<ID3D12Resource> left{m_flat3d_compositor.eye_texture(l)};
            ComPtr<ID3D12Resource> right{m_flat3d_compositor.eye_texture(1 - l)};
            if (deferred) {
                katanga_publish = [this, left, right, katanga_ready_on_gpu] {
                    m_flat3d_katanga12.present(left.Get(), right.Get(), katanga_ready_on_gpu);
                };
            } else {
                m_flat3d_katanga12.present(left.Get(), right.Get(), katanga_ready_on_gpu);
            }
        }

        if (deferred) {
            hook->defer_next_present(t1, seq, std::move(katanga_publish));
            s_defer_asked = true;
        }

        // Force 1/2 while Native frame generation generates: one generated and
        // one real pair per 4 refreshes is the pair rate Force 1/2 stands for
        // (half the refresh). The guard paces that PERIOD once, after the real
        // pair's present (deferred or not), so the engine's next frame starts on
        // a vblank; the generated present is not held (holding it delayed the
        // real pair and the engine's next frame: the frame rate dropped and the
        // two pairs still came out back to back). Replaces the interval-2
        // request made for this present above.
        if (params.vsync_override == 3 && pace_generating) {
            if (pace_kind == flat3d::framegen::PresentKind::PRESENT_ONLY) {
                hook->set_next_present_vblank_guard(4, params.refresh_period_ms);
            } else if (pace_kind == flat3d::framegen::PresentKind::GENERATED) {
                hook->set_next_present_vblank_guard(0, params.refresh_period_ms);
            }
        }

        // TEMPORARY (brightness flicker hunt): the burst entry of this present,
        // with the deferral this present was given (0 = presented now).
        if (const int n = m_flat3d_compositor.raw_burst_index_this_present(); n >= 0) {
            spdlog::info("[Flat3D][burst] {:02}: presented, defer={:.2f}ms", n, held_s * 1000.0);
        }
    }

    // Drives the one-time window activation / mouse centering; overlay
    // component post-submit paths early-out for non-OpenVR runtimes.
    vr->m_submitted = true;

    return vr::VRCompositorError_None;
}
} // namespace vrmod
