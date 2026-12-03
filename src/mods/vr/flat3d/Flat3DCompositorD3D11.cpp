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
#pragma comment(lib, "d3dcompiler") // runtime shader compilation (D3DCompile)

#include <wincodec.h>
#include <ScreenGrab.h>

#include <spdlog/spdlog.h>
#include <utility/String.hpp>

#include "Flat3DCompositorD3D11.hpp"
#include "Flat3DDxgiFormat.hpp"

#ifdef UEVR_FLAT3D_HAS_LEIASR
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
        spdlog::warn("[Flat3D][D3D11] Screenshot: could not set the JPEG quality (hr=0x{:x})", (uint32_t)hr);
    }
}

// Compact scoped backup of every piece of pipeline state the compositor
// touches (same spirit as D3D11Component.cpp's DX11StateBackup, which is
// file-local there).
class ScopedD3D11State {
public:
    explicit ScopedD3D11State(ID3D11DeviceContext* ctx) : m_ctx{ctx} {
        m_ctx->IAGetInputLayout(&m_layout);
        m_ctx->IAGetPrimitiveTopology(&m_topology);
        m_ctx->IAGetVertexBuffers(0, 1, &m_vb, &m_vb_stride, &m_vb_offset);
        m_ctx->IAGetIndexBuffer(&m_ib, &m_ib_format, &m_ib_offset);
        m_ctx->VSGetShader(&m_vs, nullptr, nullptr);
        m_ctx->VSGetConstantBuffers(0, 1, &m_vs_cb);
        m_ctx->PSGetShader(&m_ps, nullptr, nullptr);
        m_ctx->PSGetConstantBuffers(0, 1, &m_ps_cb);
        ID3D11ShaderResourceView* srvs[2]{};
        m_ctx->PSGetShaderResources(0, 2, srvs);
        for (size_t i = 0; i < 2; ++i) {
            m_ps_srvs[i].Attach(srvs[i]);
        }
        m_ctx->PSGetSamplers(0, 1, &m_ps_sampler);
        m_ctx->GSGetShader(&m_gs, nullptr, nullptr);
        m_ctx->HSGetShader(&m_hs, nullptr, nullptr);
        m_ctx->DSGetShader(&m_ds, nullptr, nullptr);
        m_ctx->RSGetState(&m_rs);
        m_num_viewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        m_ctx->RSGetViewports(&m_num_viewports, m_viewports);
        m_num_scissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        m_ctx->RSGetScissorRects(&m_num_scissors, m_scissors);
        m_ctx->OMGetBlendState(&m_blend, m_blend_factor, &m_sample_mask);
        m_ctx->OMGetDepthStencilState(&m_depth, &m_stencil_ref);
        ID3D11RenderTargetView* raw_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        m_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw_rtvs, &m_dsv);
        for (size_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            m_rtvs[i].Attach(raw_rtvs[i]);
        }
    }

    ~ScopedD3D11State() {
        m_ctx->IASetInputLayout(m_layout.Get());
        m_ctx->IASetPrimitiveTopology(m_topology);
        m_ctx->IASetVertexBuffers(0, 1, m_vb.GetAddressOf(), &m_vb_stride, &m_vb_offset);
        m_ctx->IASetIndexBuffer(m_ib.Get(), m_ib_format, m_ib_offset);
        m_ctx->VSSetShader(m_vs.Get(), nullptr, 0);
        m_ctx->VSSetConstantBuffers(0, 1, m_vs_cb.GetAddressOf());
        m_ctx->PSSetShader(m_ps.Get(), nullptr, 0);
        m_ctx->PSSetConstantBuffers(0, 1, m_ps_cb.GetAddressOf());
        ID3D11ShaderResourceView* srvs[2] = {m_ps_srvs[0].Get(), m_ps_srvs[1].Get()};
        m_ctx->PSSetShaderResources(0, 2, srvs);
        m_ctx->PSSetSamplers(0, 1, m_ps_sampler.GetAddressOf());
        m_ctx->GSSetShader(m_gs.Get(), nullptr, 0);
        m_ctx->HSSetShader(m_hs.Get(), nullptr, 0);
        m_ctx->DSSetShader(m_ds.Get(), nullptr, 0);
        m_ctx->RSSetState(m_rs.Get());
        if (m_num_viewports > 0) {
            m_ctx->RSSetViewports(m_num_viewports, m_viewports);
        }
        if (m_num_scissors > 0) {
            m_ctx->RSSetScissorRects(m_num_scissors, m_scissors);
        }
        m_ctx->OMSetBlendState(m_blend.Get(), m_blend_factor, m_sample_mask);
        m_ctx->OMSetDepthStencilState(m_depth.Get(), m_stencil_ref);
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        for (size_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            rtvs[i] = m_rtvs[i].Get();
        }
        m_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, m_dsv.Get());
    }

private:
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    ID3D11DeviceContext* m_ctx{};
    ComPtr<ID3D11InputLayout> m_layout{};
    D3D11_PRIMITIVE_TOPOLOGY m_topology{};
    ComPtr<ID3D11Buffer> m_vb{};
    UINT m_vb_stride{}, m_vb_offset{};
    ComPtr<ID3D11Buffer> m_ib{};
    DXGI_FORMAT m_ib_format{};
    UINT m_ib_offset{};
    ComPtr<ID3D11VertexShader> m_vs{};
    ComPtr<ID3D11Buffer> m_vs_cb{};
    ComPtr<ID3D11PixelShader> m_ps{};
    ComPtr<ID3D11Buffer> m_ps_cb{};
    ComPtr<ID3D11ShaderResourceView> m_ps_srvs[2]{};
    ComPtr<ID3D11SamplerState> m_ps_sampler{};
    ComPtr<ID3D11GeometryShader> m_gs{};
    ComPtr<ID3D11HullShader> m_hs{};
    ComPtr<ID3D11DomainShader> m_ds{};
    ComPtr<ID3D11RasterizerState> m_rs{};
    UINT m_num_viewports{};
    D3D11_VIEWPORT m_viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT m_num_scissors{};
    D3D11_RECT m_scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    ComPtr<ID3D11BlendState> m_blend{};
    float m_blend_factor[4]{};
    UINT m_sample_mask{};
    ComPtr<ID3D11DepthStencilState> m_depth{};
    UINT m_stencil_ref{};
    ComPtr<ID3D11RenderTargetView> m_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ComPtr<ID3D11DepthStencilView> m_dsv{};
};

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
} // namespace

void Flat3DCompositorD3D11::set_encodings(hdr::Encoding eye, hdr::Encoding output) {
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

bool Flat3DCompositorD3D11::setup(ID3D11Device* device, uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT eye_format,
                                  DXGI_FORMAT backbuffer_format, hdr::Encoding eye_encoding,
                                  hdr::Encoding output_encoding, HWND hwnd) {
    if (m_ready && eye_w == m_eye_w && eye_h == m_eye_h && eye_format == m_eye_format &&
        backbuffer_format == m_backbuffer_format) {
        m_hwnd = hwnd;
        // Only the encodings changed: every pass reads them per present, so
        // nothing has to be rebuilt.
        if (eye_encoding != m_eye_encoding || output_encoding != m_output_encoding) {
            spdlog::info("[Flat3D][hdr] D3D11 compositor: eyes {} -> {}, output {} -> {}", hdr::name(m_eye_encoding),
                         hdr::name(eye_encoding), hdr::name(m_output_encoding), hdr::name(output_encoding));
            set_encodings(eye_encoding, output_encoding);
        }
        return true;
    }

    reset();

    if (device == nullptr || eye_w == 0 || eye_h == 0) {
        return false;
    }

    m_hwnd = hwnd;
    m_backbuffer_format = backbuffer_format;
    set_encodings(eye_encoding, output_encoding);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = eye_w;
    desc.Height = eye_h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = eye_format; // same family as the double-wide -> CopySubresourceRegion-compatible
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    const auto view_fmt = view_format_for(eye_format);

    // Eye size/format changed: drop the synced-pair stash so it is lazily
    // recreated at the new dimensions.
    m_pair_pending.Reset();
    m_pair_pending_valid = false;

    for (int i = 0; i < 2; ++i) {
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_eye_tex[i]))) {
            spdlog::error("[Flat3D] Failed to create eye texture {}", i);
            reset();
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = view_fmt;
        srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Texture2D.MipLevels = 1;

        if (FAILED(device->CreateShaderResourceView(m_eye_tex[i].Get(), &srv_desc, &m_eye_srv[i]))) {
            spdlog::error("[Flat3D] Failed to create eye SRV {}", i);
            reset();
            return false;
        }

        D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{};
        rtv_desc.Format = view_fmt;
        rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

        if (FAILED(device->CreateRenderTargetView(m_eye_tex[i].Get(), &rtv_desc, &m_eye_rtv[i]))) {
            spdlog::error("[Flat3D] Failed to create eye RTV {}", i);
            reset();
            return false;
        }
    }

    // Full-screen-GUI coverage: 1x1 R32_FLOAT target + a small staging ring.
    // All optional — failure just leaves the coverage signal off (cursor +
    // pause detection still work).
    {
        D3D11_TEXTURE2D_DESC cov_desc{};
        cov_desc.Width = 1;
        cov_desc.Height = 1;
        cov_desc.MipLevels = 1;
        cov_desc.ArraySize = 1;
        cov_desc.Format = DXGI_FORMAT_R32_FLOAT;
        cov_desc.SampleDesc.Count = 1;
        cov_desc.Usage = D3D11_USAGE_DEFAULT;
        cov_desc.BindFlags = D3D11_BIND_RENDER_TARGET;

        if (SUCCEEDED(device->CreateTexture2D(&cov_desc, nullptr, &m_coverage_rt)) &&
            SUCCEEDED(device->CreateRenderTargetView(m_coverage_rt.Get(), nullptr, &m_coverage_rtv))) {
            D3D11_TEXTURE2D_DESC st_desc = cov_desc;
            st_desc.Usage = D3D11_USAGE_STAGING;
            st_desc.BindFlags = 0;
            st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

            for (auto& tex : m_coverage_staging) {
                if (FAILED(device->CreateTexture2D(&st_desc, nullptr, &tex))) {
                    for (auto& t : m_coverage_staging) t.Reset();
                    m_coverage_rt.Reset();
                    m_coverage_rtv.Reset();
                    break;
                }
            }
        } else {
            m_coverage_rt.Reset();
            m_coverage_rtv.Reset();
        }
    }

    if (!create_pipeline(device)) {
        reset();
        return false;
    }

    m_eye_w = eye_w;
    m_eye_h = eye_h;
    m_eye_format = eye_format;
    m_ready = true;

    spdlog::info("[Flat3D] Compositor ready: {}x{} per eye (format {}; eyes {}, output {})", eye_w, eye_h,
                 (uint32_t)eye_format, hdr::name(m_eye_encoding), hdr::name(m_output_encoding));

    return true;
}

bool Flat3DCompositorD3D11::create_pipeline(ID3D11Device* device) {
    Microsoft::WRL::ComPtr<ID3DBlob> vs_blob{};
    Microsoft::WRL::ComPtr<ID3DBlob> ps_blob{};
    Microsoft::WRL::ComPtr<ID3DBlob> error_blob{};

    auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        const auto hr = D3DCompile(g_flat3d_repack_hlsl, strlen(g_flat3d_repack_hlsl), "flat3d_repack",
                                   nullptr, nullptr, entry, target, 0, 0, &out, &error_blob);
        if (FAILED(hr)) {
            spdlog::error("[Flat3D] Shader compile failed ({}): {}", entry,
                          error_blob != nullptr ? (const char*)error_blob->GetBufferPointer() : "unknown error");
            return false;
        }
        return true;
    };

    if (!compile("vs_main", "vs_5_0", vs_blob) || !compile("ps_main", "ps_5_0", ps_blob)) {
        return false;
    }

    if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &m_vs)) ||
        FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &m_ps))) {
        spdlog::error("[Flat3D] Failed to create shaders");
        return false;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(RepackConstants);
    cb_desc.Usage = D3D11_USAGE_DEFAULT;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    if (FAILED(device->CreateBuffer(&cb_desc, nullptr, &m_cb))) {
        spdlog::error("[Flat3D] Failed to create constant buffer");
        return false;
    }

    D3D11_SAMPLER_DESC samp_desc{};
    samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.MaxLOD = D3D11_FLOAT32_MAX;

    if (FAILED(device->CreateSamplerState(&samp_desc, &m_sampler))) {
        spdlog::error("[Flat3D] Failed to create sampler");
        return false;
    }

    D3D11_RASTERIZER_DESC rs_desc{};
    rs_desc.FillMode = D3D11_FILL_SOLID;
    rs_desc.CullMode = D3D11_CULL_NONE;
    rs_desc.DepthClipEnable = TRUE;

    if (FAILED(device->CreateRasterizerState(&rs_desc, &m_rasterizer))) {
        spdlog::error("[Flat3D] Failed to create rasterizer state");
        return false;
    }

    D3D11_BLEND_DESC blend_desc{}; // opaque
    blend_desc.RenderTarget[0].BlendEnable = FALSE;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    if (FAILED(device->CreateBlendState(&blend_desc, &m_blend))) {
        spdlog::error("[Flat3D] Failed to create blend state");
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC ds_desc{}; // depth off
    ds_desc.DepthEnable = FALSE;
    ds_desc.StencilEnable = FALSE;

    if (FAILED(device->CreateDepthStencilState(&ds_desc, &m_depth))) {
        spdlog::error("[Flat3D] Failed to create depth-stencil state");
        return false;
    }

    // ---- overlay pipeline (UI / crosshair region / laser dot) --------------
    Microsoft::WRL::ComPtr<ID3DBlob> ovs_blob{};
    Microsoft::WRL::ComPtr<ID3DBlob> ops_blob{};

    auto compile_overlay = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        Microsoft::WRL::ComPtr<ID3DBlob> err{};
        const auto hr = D3DCompile(g_flat3d_overlay_hlsl, strlen(g_flat3d_overlay_hlsl), "flat3d_overlay",
                                   nullptr, nullptr, entry, target, 0, 0, &out, &err);
        if (FAILED(hr)) {
            spdlog::error("[Flat3D] Overlay shader compile failed ({}): {}", entry,
                          err != nullptr ? (const char*)err->GetBufferPointer() : "unknown error");
            return false;
        }
        return true;
    };

    if (!compile_overlay("vs_main", "vs_5_0", ovs_blob) || !compile_overlay("ps_main", "ps_5_0", ops_blob)) {
        return false;
    }

    if (FAILED(device->CreateVertexShader(ovs_blob->GetBufferPointer(), ovs_blob->GetBufferSize(), nullptr, &m_overlay_vs)) ||
        FAILED(device->CreatePixelShader(ops_blob->GetBufferPointer(), ops_blob->GetBufferSize(), nullptr, &m_overlay_ps))) {
        spdlog::error("[Flat3D] Failed to create overlay shaders");
        return false;
    }

    D3D11_BUFFER_DESC ocb_desc{};
    ocb_desc.ByteWidth = sizeof(OverlayConstants);
    ocb_desc.Usage = D3D11_USAGE_DEFAULT;
    ocb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    if (FAILED(device->CreateBuffer(&ocb_desc, nullptr, &m_overlay_cb))) {
        spdlog::error("[Flat3D] Failed to create overlay constant buffer");
        return false;
    }

    D3D11_BUFFER_DESC acb_desc{};
    acb_desc.ByteWidth = sizeof(HudAnchorConstants);
    acb_desc.Usage = D3D11_USAGE_DEFAULT;
    acb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    if (FAILED(device->CreateBuffer(&acb_desc, nullptr, &m_anchor_cb))) {
        spdlog::error("[Flat3D] Failed to create HUD anchor constant buffer");
        return false;
    }

    // HUD world/static classification pass.
    {
        Microsoft::WRL::ComPtr<ID3DBlob> cvs_blob{};
        Microsoft::WRL::ComPtr<ID3DBlob> cps_blob{};

        auto compile_classify = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
            Microsoft::WRL::ComPtr<ID3DBlob> err{};
            const auto hr = D3DCompile(g_flat3d_hudclass_hlsl, strlen(g_flat3d_hudclass_hlsl), "flat3d_hudclass",
                                       nullptr, nullptr, entry, target, 0, 0, &out, &err);
            if (FAILED(hr)) {
                spdlog::error("[Flat3D] HUD classify shader compile failed ({}): {}", entry,
                              err != nullptr ? (const char*)err->GetBufferPointer() : "unknown error");
                return false;
            }
            return true;
        };

        if (!compile_classify("vs_main", "vs_5_0", cvs_blob) || !compile_classify("ps_main", "ps_5_0", cps_blob)) {
            return false;
        }

        if (FAILED(device->CreateVertexShader(cvs_blob->GetBufferPointer(), cvs_blob->GetBufferSize(), nullptr, &m_classify_vs)) ||
            FAILED(device->CreatePixelShader(cps_blob->GetBufferPointer(), cps_blob->GetBufferSize(), nullptr, &m_classify_ps))) {
            spdlog::error("[Flat3D] Failed to create HUD classify shaders");
            return false;
        }

        D3D11_BUFFER_DESC ccb_desc{};
        ccb_desc.ByteWidth = sizeof(HudClassifyConstants);
        ccb_desc.Usage = D3D11_USAGE_DEFAULT;
        ccb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

        if (FAILED(device->CreateBuffer(&ccb_desc, nullptr, &m_classify_cb))) {
            spdlog::error("[Flat3D] Failed to create HUD classify constant buffer");
            return false;
        }
    }

    // Per-tile HUD depth pre-pass (mode 1). Non-fatal: leave the PS null on
    // failure so the pass is simply skipped (like the classify pass gates on
    // m_classify_ps).
    {
        Microsoft::WRL::ComPtr<ID3DBlob> dvs_blob{};
        Microsoft::WRL::ComPtr<ID3DBlob> dps_blob{};

        auto compile_huddepth = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
            Microsoft::WRL::ComPtr<ID3DBlob> err{};
            const auto hr = D3DCompile(g_flat3d_huddepth_hlsl, strlen(g_flat3d_huddepth_hlsl), "flat3d_huddepth",
                                       nullptr, nullptr, entry, target, 0, 0, &out, &err);
            if (FAILED(hr)) {
                spdlog::error("[Flat3D] HUD depth shader compile failed ({}): {}", entry,
                              err != nullptr ? (const char*)err->GetBufferPointer() : "unknown error");
                return false;
            }
            return true;
        };

        if (compile_huddepth("vs_main", "vs_5_0", dvs_blob) && compile_huddepth("ps_main", "ps_5_0", dps_blob)) {
            if (SUCCEEDED(device->CreateVertexShader(dvs_blob->GetBufferPointer(), dvs_blob->GetBufferSize(), nullptr, &m_huddepth_vs)) &&
                SUCCEEDED(device->CreatePixelShader(dps_blob->GetBufferPointer(), dps_blob->GetBufferSize(), nullptr, &m_huddepth_ps))) {
                D3D11_BUFFER_DESC dcb_desc{};
                dcb_desc.ByteWidth = sizeof(HudDepthConstants);
                dcb_desc.Usage = D3D11_USAGE_DEFAULT;
                dcb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

                if (FAILED(device->CreateBuffer(&dcb_desc, nullptr, &m_huddepth_cb))) {
                    spdlog::error("[Flat3D] Failed to create HUD depth constant buffer");
                    m_huddepth_vs.Reset();
                    m_huddepth_ps.Reset();
                }
            } else {
                spdlog::error("[Flat3D] Failed to create HUD depth shaders");
                m_huddepth_vs.Reset();
                m_huddepth_ps.Reset();
            }
        }
    }

    // Depth stripe extraction (the D3D11 readback path). Optional: on failure
    // the readback simply stays unavailable, like a missing depth source.
    {
        Microsoft::WRL::ComPtr<ID3DBlob> xvs_blob{};
        Microsoft::WRL::ComPtr<ID3DBlob> xps_blob{};

        auto compile_depthx = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
            Microsoft::WRL::ComPtr<ID3DBlob> err{};
            const auto hr = D3DCompile(g_flat3d_depthextract_hlsl, strlen(g_flat3d_depthextract_hlsl), "flat3d_depthextract",
                                       nullptr, nullptr, entry, target, 0, 0, &out, &err);
            if (FAILED(hr)) {
                spdlog::error("[Flat3D] Depth extract shader compile failed ({}): {}", entry,
                              err != nullptr ? (const char*)err->GetBufferPointer() : "unknown error");
                return false;
            }
            return true;
        };

        if (compile_depthx("vs_main", "vs_5_0", xvs_blob) && compile_depthx("ps_main", "ps_5_0", xps_blob)) {
            if (SUCCEEDED(device->CreateVertexShader(xvs_blob->GetBufferPointer(), xvs_blob->GetBufferSize(), nullptr, &m_depthx_vs)) &&
                SUCCEEDED(device->CreatePixelShader(xps_blob->GetBufferPointer(), xps_blob->GetBufferSize(), nullptr, &m_depthx_ps))) {
                D3D11_BUFFER_DESC xcb_desc{};
                xcb_desc.ByteWidth = sizeof(DepthExtractConstants);
                xcb_desc.Usage = D3D11_USAGE_DEFAULT;
                xcb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

                if (FAILED(device->CreateBuffer(&xcb_desc, nullptr, &m_depthx_cb))) {
                    spdlog::error("[Flat3D] Failed to create depth extract constant buffer");
                    m_depthx_vs.Reset();
                    m_depthx_ps.Reset();
                }
            } else {
                spdlog::error("[Flat3D] Failed to create depth extract shaders");
                m_depthx_vs.Reset();
                m_depthx_ps.Reset();
            }
        }
    }

    // Premultiplied alpha (matches the UI target's blend model / SpriteBatch).
    D3D11_BLEND_DESC oblend_desc{};
    oblend_desc.RenderTarget[0].BlendEnable = TRUE;
    oblend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    oblend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    oblend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    oblend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    oblend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    oblend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    oblend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    if (FAILED(device->CreateBlendState(&oblend_desc, &m_overlay_blend))) {
        spdlog::error("[Flat3D] Failed to create overlay blend state");
        return false;
    }

    // Full-screen-GUI coverage reduction (optional — on failure the coverage
    // signal is simply absent; cursor + pause detection remain).
    {
        Microsoft::WRL::ComPtr<ID3DBlob> vvs_blob{};
        Microsoft::WRL::ComPtr<ID3DBlob> vps_blob{};

        auto compile_coverage = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
            Microsoft::WRL::ComPtr<ID3DBlob> err{};
            const auto hr = D3DCompile(g_flat3d_coverage_hlsl, strlen(g_flat3d_coverage_hlsl), "flat3d_coverage",
                                       nullptr, nullptr, entry, target, 0, 0, &out, &err);
            if (FAILED(hr)) {
                spdlog::error("[Flat3D] Coverage shader compile failed ({}): {}", entry,
                              err != nullptr ? (const char*)err->GetBufferPointer() : "unknown error");
                return false;
            }
            return true;
        };

        if (compile_coverage("vs_main", "vs_5_0", vvs_blob) && compile_coverage("ps_main", "ps_5_0", vps_blob)) {
            device->CreateVertexShader(vvs_blob->GetBufferPointer(), vvs_blob->GetBufferSize(), nullptr, &m_coverage_vs);
            device->CreatePixelShader(vps_blob->GetBufferPointer(), vps_blob->GetBufferSize(), nullptr, &m_coverage_ps);

            D3D11_BUFFER_DESC covcb_desc{};
            covcb_desc.ByteWidth = 32; // six floats (CovParams), 16-byte aligned
            covcb_desc.Usage = D3D11_USAGE_DEFAULT;
            covcb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            device->CreateBuffer(&covcb_desc, nullptr, &m_coverage_cb);
        }
    }

    return true;
}

bool Flat3DCompositorD3D11::composite(ID3D11DeviceContext* context,
                                      ID3D11Texture2D* double_wide,
                                      ID3D11Texture2D* right_eye_src,
                                      ID3D11ShaderResourceView* ui_srv,
                                      ID3D11Texture2D* menu_tex,
                                      ID3D11Texture2D* scene_depth,
                                      ID3D11RenderTargetView* backbuffer_rtv,
                                      uint32_t out_w, uint32_t out_h,
                                      const Flat3DFrameParams& params,
                                      float* out_ui_coverage) {
    if (out_ui_coverage != nullptr) {
        *out_ui_coverage = m_coverage_ema;
    }

    if (!m_ready || context == nullptr || double_wide == nullptr || backbuffer_rtv == nullptr) {
        return false;
    }

    // Depth-adaptive HUD / geometry cursor: cached SRV over SceneDepthZ
    // (recreated when the pooled texture changes).
    if ((params.hud_depth_mode == 1 || params.cursor_depth_mode == 1) && scene_depth != nullptr) {
        if (m_hud_depth_src != scene_depth || m_hud_depth_srv == nullptr) {
            m_hud_depth_srv.Reset();
            m_hud_depth_src = nullptr;

            D3D11_TEXTURE2D_DESC sd_desc{};
            scene_depth->GetDesc(&sd_desc);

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

            if (srv_fmt != DXGI_FORMAT_UNKNOWN && (sd_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
                ComPtr<ID3D11Device> device{};
                scene_depth->GetDevice(&device);

                D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
                srv_desc.Format = srv_fmt;
                srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srv_desc.Texture2D.MipLevels = 1;

                if (device != nullptr && SUCCEEDED(device->CreateShaderResourceView(scene_depth, &srv_desc, &m_hud_depth_srv))) {
                    m_hud_depth_src = scene_depth;
                    m_hud_depth_uscale =
                        depth_is_double_wide(sd_desc.Width, sd_desc.Height, m_eye_w, m_eye_h) ? 0.5f : 1.0f;
                }
            }
        }

        // Which eye the bound buffer is, for the shader-side lateral
        // correction. Refreshed EVERY frame, not just when the SRV is
        // recreated: under AFR the engine alternates eyes while handing back
        // the same pooled depth texture, so a value latched at creation time
        // would be right on half the frames and inverted on the other half.
        m_depth_sampled_dir = sampled_eye_dir(params, m_hud_depth_uscale < 1.0f);
    }

    // HUD anchor constants (b1) — refreshed every frame (empty when off).
    if (m_anchor_cb != nullptr) {
        HudAnchorConstants ac{};
        ac.count = (int32_t)params.anchor_count;
        ac.radius_uv = params.hud_marker_radius;
        ac.feather_uv = params.hud_marker_radius * 0.35f;

        for (uint32_t i = 0; i < params.anchor_count && i < Flat3DFrameParams::kMaxHudAnchors; ++i) {
            ac.anchors[i][0] = params.anchors[i][0];
            ac.anchors[i][1] = params.anchors[i][1];
            ac.anchors[i][2] = params.anchors[i][2];
        }

        context->UpdateSubresource(m_anchor_cb.Get(), 0, nullptr, &ac, 0, 0);
    }

    // SRV over the Framework's IMGUI RT (UEVR menu), cached until the
    // texture is recreated. It holds last frame's menu — the Framework draws
    // this frame's AFTER the composite (same latency the HMD overlay has).
    ID3D11ShaderResourceView* menu_srv = nullptr;

    if (menu_tex != nullptr) {
        if (m_menu_src != menu_tex || m_menu_srv == nullptr) {
            m_menu_srv.Reset();
            m_menu_src = nullptr;

            ComPtr<ID3D11Device> device{};
            menu_tex->GetDevice(&device);

            if (device != nullptr && SUCCEEDED(device->CreateShaderResourceView(menu_tex, nullptr, &m_menu_srv))) {
                m_menu_src = menu_tex;
            }
        }

        menu_srv = m_menu_srv.Get();
    }

    // --- 1. Refresh the per-eye cache from the double-wide ------------------
    // Full-stereo frame: both halves. AFR frame: only the freshly-rendered
    // eye's half — the other eye keeps last frame's image (same as HMD AFR).
    //
    // The Native Stereo Fix capture is copied into the pair only within one
    // format family: CopySubresourceRegion across families (an 8-bit capture
    // next to a 10-bit stereo target) is invalid. Such a copy is not issued -
    // the eye keeps its last image - and counted (take_second_eye_format_failure).
    DXGI_FORMAT second_format = DXGI_FORMAT_UNKNOWN;
    if (right_eye_src != nullptr) {
        D3D11_TEXTURE2D_DESC sc_desc{};
        right_eye_src->GetDesc(&sc_desc);
        second_format = sc_desc.Format;
    }
    const bool second_mismatch = right_eye_src != nullptr && copy_families_differ(second_format, m_eye_format);
    bool second_copied = false;  // this present copied (or skipped) the capture
    uint32_t second_skipped = 0; // eyes whose copy was not issued

    const auto copy_half = [&](int eye) {
        D3D11_BOX box{};
        box.left = (eye == 0) ? 0 : m_eye_w;
        box.right = (eye == 0) ? m_eye_w : m_eye_w * 2;
        box.top = 0;
        box.bottom = m_eye_h;
        box.front = 0;
        box.back = 1;

        // AFR / synced sequential: the engine renders ONE view per frame and
        // it always lands in the LEFT half of the double-wide (same source
        // box the HMD AFR submit paths use) — regardless of which eye it is.
        if (params.afr_frame) {
            box.left = 0;
            box.right = m_eye_w;
        }

        // Native-stereo-fix titles: only the LEFT half of the double-wide is
        // written by the engine — the RIGHT eye is rendered into a dedicated
        // scene-capture target (same consumption as the HMD submit path,
        // D3D11Component.cpp's copy into the right half at submit time).
        if (params.native_stereo_layout) {
            box.left = 0;
            box.right = m_eye_w;

            if (eye == 1 && right_eye_src != nullptr) {
                second_copied = true;
                if (second_mismatch) {
                    second_skipped |= 1u << eye;
                    return;
                }
                D3D11_TEXTURE2D_DESC sc_desc{};
                right_eye_src->GetDesc(&sc_desc);
                box.right = std::min<UINT>(m_eye_w, sc_desc.Width);
                box.bottom = std::min<UINT>(m_eye_h, sc_desc.Height);
                context->CopySubresourceRegion(m_eye_tex[1].Get(), 0, 0, 0, 0, right_eye_src, 0, &box);
                return;
            }
            // No scene capture (yet): fall through and duplicate the left half
            // so the output is at least stable mono.
        }

        context->CopySubresourceRegion(m_eye_tex[eye].Get(), 0, 0, 0, 0, double_wide, 0, &box);
    };

    // Records which eyes actually got new scene content this present —
    // overlays bake only into those (see draw_overlays).
    uint32_t eye_refresh_mask = 0b11;

    if (params.afr_frame) {
        const int fresh = params.afr_left_eye ? 0 : 1;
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
            if (m_pair_pending == nullptr && m_eye_tex[0] != nullptr) {
                ComPtr<ID3D11Device> pair_device{};
                context->GetDevice(&pair_device);
                D3D11_TEXTURE2D_DESC pd{};
                m_eye_tex[0]->GetDesc(&pd);
                pd.BindFlags = 0; // copy staging between the halves only
                pd.MiscFlags = 0;
                if (pair_device == nullptr || FAILED(pair_device->CreateTexture2D(&pd, nullptr, &m_pair_pending))) {
                    m_pair_pending.Reset();
                }
            }

            if (m_pair_pending != nullptr) {
                // AFR sources always render into the LEFT half (see copy_half).
                D3D11_BOX box{};
                box.right = m_eye_w;
                box.bottom = m_eye_h;
                box.back = 1;
                context->CopySubresourceRegion(m_pair_pending.Get(), 0, 0, 0, 0, double_wide, 0, &box);
                m_pair_pending_valid = true;
                m_pair_pending_eye = fresh;
                eye_refresh_mask = 0; // held pair: both eyes keep their composited image
            } else {
                copy_half(fresh); // allocation failed: fall back to plain AFR
                eye_refresh_mask = 1u << fresh;
            }
        } else {
            // Publish the stashed first half into ITS eye slot (recorded at
            // stash time — the pair boundary is not a stable parity, so never
            // assume the stash is simply the complement of the current eye).
            if (m_pair_pending_valid && m_pair_pending_eye != fresh) {
                context->CopyResource(m_eye_tex[m_pair_pending_eye].Get(), m_pair_pending.Get());
                eye_refresh_mask = 0b11; // both halves republished together
            } else {
                eye_refresh_mask = 1u << fresh;
            }
            m_pair_pending_valid = false;
            copy_half(fresh);
        }
    } else {
        m_pair_pending_valid = false; // native frame: any held stash is stale
        copy_half(0);
        copy_half(1);
    }

    if (second_copied && m_second_eye_streak.on_copy(second_skipped != 0)) {
        m_second_eye_failed = true;
        m_second_eye_mismatch = SecondEyeMismatch{second_format, m_eye_format};
    }
    // A skipped eye kept its last image: no overlay bake.
    eye_refresh_mask &= ~second_skipped;

    if (m_raw_dump_active) {
        record_raw_eye_dump(context, right_eye_src, params, eye_refresh_mask);
    }

    ScopedD3D11State state_backup{context};

    // --- HUD world/static classification (mode 1) ----------------------------
    bool classification_ok = false;
    ++m_hud_classify_serial;

    if (params.hud_depth_mode == 1 && m_hud_depth_srv != nullptr && ui_srv != nullptr && m_classify_ps != nullptr) {
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);

        if (m_hud_mask_tex[0] == nullptr && device != nullptr) {
            D3D11_TEXTURE2D_DESC mask_desc{};
            mask_desc.Width = kHudMaskW;
            mask_desc.Height = kHudMaskH;
            mask_desc.MipLevels = 1;
            mask_desc.ArraySize = 1;
            mask_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // r=class, g=anim, b=occupancy
            mask_desc.SampleDesc.Count = 1;
            mask_desc.Usage = D3D11_USAGE_DEFAULT;
            mask_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

            bool ok = true;
            for (int i = 0; i < 2 && ok; ++i) {
                ok = SUCCEEDED(device->CreateTexture2D(&mask_desc, nullptr, &m_hud_mask_tex[i])) &&
                     SUCCEEDED(device->CreateRenderTargetView(m_hud_mask_tex[i].Get(), nullptr, &m_hud_mask_rtv[i])) &&
                     SUCCEEDED(device->CreateShaderResourceView(m_hud_mask_tex[i].Get(), nullptr, &m_hud_mask_srv[i]));
            }

            if (ok) {
                const float zero_clear[4]{};
                context->ClearRenderTargetView(m_hud_mask_rtv[0].Get(), zero_clear);
                context->ClearRenderTargetView(m_hud_mask_rtv[1].Get(), zero_clear);
            } else {
                for (int i = 0; i < 2; ++i) {
                    m_hud_mask_tex[i].Reset();
                    m_hud_mask_rtv[i].Reset();
                    m_hud_mask_srv[i].Reset();
                }
            }
        }

        ComPtr<ID3D11Resource> ui_res{};
        ui_srv->GetResource(&ui_res);
        ComPtr<ID3D11Texture2D> ui_tex2d{};

        if (ui_res != nullptr) {
            ui_res.As(&ui_tex2d);
        }

        if (m_hud_mask_tex[0] != nullptr && ui_tex2d != nullptr && device != nullptr) {
            D3D11_TEXTURE2D_DESC ui_desc{};
            ui_tex2d->GetDesc(&ui_desc);

            if (m_hud_prev_ui == nullptr || m_hud_prev_w != ui_desc.Width || m_hud_prev_h != ui_desc.Height ||
                m_hud_prev_fmt != ui_desc.Format) {
                m_hud_prev_ui.Reset();
                m_hud_prev_srv.Reset();
                m_hud_prev_valid = false;

                auto prev_desc = ui_desc;
                prev_desc.Usage = D3D11_USAGE_DEFAULT;
                prev_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                prev_desc.CPUAccessFlags = 0;
                prev_desc.MiscFlags = 0;

                // SRV needs a typed view over typeless UI formats.
                D3D11_SHADER_RESOURCE_VIEW_DESC prev_srv_desc{};
                prev_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                prev_srv_desc.Texture2D.MipLevels = 1;

                switch (ui_desc.Format) {
                case DXGI_FORMAT_B8G8R8A8_TYPELESS:
                    prev_srv_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    break;
                case DXGI_FORMAT_R8G8B8A8_TYPELESS:
                    prev_srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    break;
                default:
                    prev_srv_desc.Format = ui_desc.Format;
                    break;
                }

                if (SUCCEEDED(device->CreateTexture2D(&prev_desc, nullptr, &m_hud_prev_ui)) &&
                    SUCCEEDED(device->CreateShaderResourceView(m_hud_prev_ui.Get(), &prev_srv_desc, &m_hud_prev_srv))) {
                    m_hud_prev_w = ui_desc.Width;
                    m_hud_prev_h = ui_desc.Height;
                    m_hud_prev_fmt = ui_desc.Format;
                } else {
                    m_hud_prev_ui.Reset();
                    m_hud_prev_srv.Reset();
                }
            }

            if (m_hud_prev_ui != nullptr) {
                const int old_idx = m_mask_idx;
                const int new_idx = 1 - m_mask_idx;

                // The classify pass runs in UI-TARGET uv, but flow and the
                // user's region settings are authored in SCREEN (eye) uv. The
                // overlay reads a central crop of the UI, so map screen->UI:
                // extent *= crop; off-centre position re-centres about 0.5.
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
                // Screen position -> UI uv: org + v * crop (the crop is central,
                // or anchored at the target's origin under packed-native output).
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
                context->UpdateSubresource(m_classify_cb.Get(), 0, nullptr, &cc, 0, 0);

                context->IASetInputLayout(nullptr);
                context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                context->VSSetShader(m_classify_vs.Get(), nullptr, 0);
                context->PSSetShader(m_classify_ps.Get(), nullptr, 0);
                context->GSSetShader(nullptr, nullptr, 0);
                context->HSSetShader(nullptr, nullptr, 0);
                context->DSSetShader(nullptr, nullptr, 0);
                context->RSSetState(m_rasterizer.Get());
                context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
                context->OMSetDepthStencilState(m_depth.Get(), 0);

                ID3D11Buffer* classify_cbs[] = {m_classify_cb.Get()};
                context->PSSetConstantBuffers(0, 1, classify_cbs);

                ID3D11ShaderResourceView* classify_srvs[] = {ui_srv, m_hud_prev_srv.Get(), m_hud_mask_srv[old_idx].Get()};
                context->PSSetShaderResources(0, 3, classify_srvs);

                ID3D11SamplerState* classify_samplers[] = {m_sampler.Get()};
                context->PSSetSamplers(0, 1, classify_samplers);

                D3D11_VIEWPORT vp{};
                vp.Width = (float)kHudMaskW;
                vp.Height = (float)kHudMaskH;
                vp.MaxDepth = 1.0f;
                context->RSSetViewports(1, &vp);

                D3D11_RECT sc{0, 0, (LONG)kHudMaskW, (LONG)kHudMaskH};
                context->RSSetScissorRects(1, &sc);

                ID3D11RenderTargetView* mask_rtvs[] = {m_hud_mask_rtv[new_idx].Get()};
                context->OMSetRenderTargets(1, mask_rtvs, nullptr);
                context->Draw(3, 0);

                ID3D11RenderTargetView* null_rtv[] = {nullptr};
                context->OMSetRenderTargets(1, null_rtv, nullptr);

                ID3D11ShaderResourceView* null_srvs[3] = {};
                context->PSSetShaderResources(0, 3, null_srvs);

                // Snapshot cur UI as next frame's reference (BEFORE the
                // post-composite UI clear the component performs).
                context->CopyResource(m_hud_prev_ui.Get(), ui_tex2d.Get());

                m_hud_prev_valid = true;
                m_mask_idx = new_idx;
                classification_ok = true;
            }
        }
    }

    // --- HUD per-tile depth pre-pass (mode 1) --------------------------------
    // Resolve one nearest-surface depth per world tile, then min-z-flood it
    // across contiguous world tiles into a 64x36 R32F ping-pong so a whole icon
    // shifts at ONE depth. Sampled by the overlay shader at t4. Only runs when
    // the classify pass produced a fresh mask this frame (m_hud_mask_srv[m_mask_idx]).
    if (classification_ok && params.hud_depth_mode == 1 && m_hud_depth_srv != nullptr &&
        m_huddepth_ps != nullptr) {
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);

        if (m_huddepth_tex[0] == nullptr && device != nullptr) {
            D3D11_TEXTURE2D_DESC dep_desc{};
            dep_desc.Width = kHudMaskW;
            dep_desc.Height = kHudMaskH;
            dep_desc.MipLevels = 1;
            dep_desc.ArraySize = 1;
            dep_desc.Format = DXGI_FORMAT_R32_FLOAT;
            dep_desc.SampleDesc.Count = 1;
            dep_desc.Usage = D3D11_USAGE_DEFAULT;
            dep_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

            bool ok = true;
            for (int i = 0; i < 2 && ok; ++i) {
                ok = SUCCEEDED(device->CreateTexture2D(&dep_desc, nullptr, &m_huddepth_tex[i])) &&
                     SUCCEEDED(device->CreateRenderTargetView(m_huddepth_tex[i].Get(), nullptr, &m_huddepth_rtv[i])) &&
                     SUCCEEDED(device->CreateShaderResourceView(m_huddepth_tex[i].Get(), nullptr, &m_huddepth_srv[i]));
            }

            if (ok) {
                const float zero_clear[4]{};
                context->ClearRenderTargetView(m_huddepth_rtv[0].Get(), zero_clear);
                context->ClearRenderTargetView(m_huddepth_rtv[1].Get(), zero_clear);
            } else {
                for (int i = 0; i < 2; ++i) {
                    m_huddepth_tex[i].Reset();
                    m_huddepth_rtv[i].Reset();
                    m_huddepth_srv[i].Reset();
                }
            }
        }

        if (m_huddepth_tex[0] != nullptr) {
            HudDepthConstants dc{};
            dc.mask_thr = 0.2f;
            dc.inv_mask_size[0] = 1.0f / (float)kHudMaskW;
            dc.inv_mask_size[1] = 1.0f / (float)kHudMaskH;
            dc.hud_depth_uscale = m_hud_depth_uscale;
            dc.hud_nearz_uu = params.hud_nearz_uu;
            dc.aspect_xy = m_eye_w > 0 ? (float)m_eye_h / (float)m_eye_w : 0.5625f;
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

            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(m_huddepth_vs.Get(), nullptr, 0);
            context->PSSetShader(m_huddepth_ps.Get(), nullptr, 0);
            context->GSSetShader(nullptr, nullptr, 0);
            context->HSSetShader(nullptr, nullptr, 0);
            context->DSSetShader(nullptr, nullptr, 0);
            context->RSSetState(m_rasterizer.Get());
            context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            context->OMSetDepthStencilState(m_depth.Get(), 0);

            ID3D11Buffer* depth_cbs[] = {m_huddepth_cb.Get()};
            context->PSSetConstantBuffers(0, 1, depth_cbs);

            ID3D11SamplerState* depth_samplers[] = {m_sampler.Get()};
            context->PSSetSamplers(0, 1, depth_samplers);

            D3D11_VIEWPORT vp{};
            vp.Width = (float)kHudMaskW;
            vp.Height = (float)kHudMaskH;
            vp.MaxDepth = 1.0f;
            context->RSSetViewports(1, &vp);

            D3D11_RECT sc{0, 0, (LONG)kHudMaskW, (LONG)kHudMaskH};
            context->RSSetScissorRects(1, &sc);

            ID3D11RenderTargetView* null_rtv[] = {nullptr};
            ID3D11ShaderResourceView* null_srvs[3] = {};

            // The depth buffer alternates eyes in AFR / Synced Sequential: only
            // the anchor eye's presents resolve - and of those only the ones
            // whose UI matches the depth's world state - the others carry the
            // last final tile depth through the floods (HudDepthEyeAnchor).
            const bool resolve = m_huddepth_anchor.resolve_now(m_depth_sampled_dir, m_hud_classify_serial,
                                                               !params.hud_ui_ahead_of_depth);

            // Iteration 0 (resolve): mask (t0) + scene depth (t1), no prev depth.
            if (resolve) {
                dc.pass_idx = 0;
                context->UpdateSubresource(m_huddepth_cb.Get(), 0, nullptr, &dc, 0, 0);

                ID3D11ShaderResourceView* dsrvs[] = {m_hud_mask_srv[m_mask_idx].Get(), m_hud_depth_srv.Get(), nullptr};
                context->PSSetShaderResources(0, 3, dsrvs);

                ID3D11RenderTargetView* rtvs[] = {m_huddepth_rtv[0].Get()};
                context->OMSetRenderTargets(1, rtvs, nullptr);
                context->Draw(3, 0);

                context->OMSetRenderTargets(1, null_rtv, nullptr);
                context->PSSetShaderResources(0, 3, null_srvs);
            }

            // A carry present floods from the last present's final tile depth.
            int last = resolve ? 0 : m_huddepth_idx;

            // Iterations 1..N (diffuse min-z flood): ping-pong prev depth as t2.
            for (uint32_t i = 1; i <= kHudDepthDiffusePasses; ++i) {
                const int src_idx = last;
                const int dst_idx = 1 - last;

                dc.pass_idx = (!resolve && i == 1) ? -1 : (int32_t)i;
                context->UpdateSubresource(m_huddepth_cb.Get(), 0, nullptr, &dc, 0, 0);

                ID3D11ShaderResourceView* dsrvs[] = {m_hud_mask_srv[m_mask_idx].Get(), m_hud_depth_srv.Get(),
                                                     m_huddepth_srv[src_idx].Get()};
                context->PSSetShaderResources(0, 3, dsrvs);

                ID3D11RenderTargetView* rtvs[] = {m_huddepth_rtv[dst_idx].Get()};
                context->OMSetRenderTargets(1, rtvs, nullptr);
                context->Draw(3, 0);

                context->OMSetRenderTargets(1, null_rtv, nullptr);
                context->PSSetShaderResources(0, 3, null_srvs);

                last = dst_idx;
            }

            // Last-written index is sampled by the overlay shader at t4.
            m_huddepth_idx = last;
        }
    }

    m_hud_mode_effective = params.hud_depth_mode;
    if (m_hud_mode_effective == 1 && (m_hud_depth_srv == nullptr || !classification_ok)) {
        m_hud_mode_effective = 0;
    }

    // --- 2. Draw the UI layer + crosshair + UEVR menu into each eye ----------
    // 3D-screenshot capture: record which eyes are refreshed this present
    // (draw_overlays below hides the UEVR menu while m_ss_active).
    if (m_ss_active) {
        m_ss_captured_mask |= eye_refresh_mask;
        ++m_ss_frames;
    }

    draw_overlays(context, ui_srv, menu_srv, params, eye_refresh_mask);

    // --- 2b. Full-screen-GUI coverage reduction (independent of HUD mode) ----
    // Average the UI's alpha coverage to the 1x1 target and read back the
    // oldest staging slot without stalling. Runs before the LeiaSR early-out so
    // it works in every output mode. Also unbinds the eye RTVs draw_overlays
    // left set, which the repack below needs unbound to sample them.
    if (m_coverage_ps != nullptr && m_coverage_rtv != nullptr && m_coverage_staging[0] != nullptr &&
        ui_srv != nullptr) {
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(m_coverage_vs.Get(), nullptr, 0);
        context->PSSetShader(m_coverage_ps.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);

        ID3D11ShaderResourceView* cov_srv[] = {ui_srv};
        context->PSSetShaderResources(0, 1, cov_srv);
        ID3D11SamplerState* cov_samp[] = {m_sampler.Get()};
        context->PSSetSamplers(0, 1, cov_samp);

        if (m_coverage_cb != nullptr) {
            // Measure the part of the UI target the eye shows (a full-screen
            // menu fills only that part of it under a crop).
            const float cov_cb[8]{params.ui_invert_alpha, params.ui_color_gate, params.ui_org_x,
                                  params.ui_org_y,        params.ui_crop_x,     params.ui_crop_y,
                                  0.0f,                   0.0f};
            context->UpdateSubresource(m_coverage_cb.Get(), 0, nullptr, cov_cb, 0, 0);
            ID3D11Buffer* cov_cbs[] = {m_coverage_cb.Get()};
            context->PSSetConstantBuffers(0, 1, cov_cbs);
        }

        context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        context->OMSetDepthStencilState(m_depth.Get(), 0);
        context->RSSetState(m_rasterizer.Get());

        D3D11_VIEWPORT cov_vp{};
        cov_vp.Width = 1.0f;
        cov_vp.Height = 1.0f;
        cov_vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &cov_vp);
        D3D11_RECT cov_sc{0, 0, 1, 1};
        context->RSSetScissorRects(1, &cov_sc);

        ID3D11RenderTargetView* cov_rtvs[] = {m_coverage_rtv.Get()};
        context->OMSetRenderTargets(1, cov_rtvs, nullptr);
        context->Draw(3, 0);

        ID3D11RenderTargetView* null_rtv[] = {nullptr};
        context->OMSetRenderTargets(1, null_rtv, nullptr);

        const auto write_slot = m_coverage_frame % kDepthRing;
        context->CopyResource(m_coverage_staging[write_slot].Get(), m_coverage_rt.Get());
        ++m_coverage_frame;

        // Read the oldest slot (had kDepthRing-1 frames to complete) without
        // waiting; skip on WAS_STILL_DRAWING.
        if (m_coverage_frame >= kDepthRing) {
            const auto read_slot = m_coverage_frame % kDepthRing;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context->Map(m_coverage_staging[read_slot].Get(), 0, D3D11_MAP_READ,
                                       D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) && mapped.pData != nullptr) {
                const float cov = *(const float*)mapped.pData;
                context->Unmap(m_coverage_staging[read_slot].Get(), 0);
                if (cov >= 0.0f && cov <= 1.0f) {
                    m_coverage_ema += (cov - m_coverage_ema) * 0.25f;
                }
            }
        }

        if (out_ui_coverage != nullptr) {
            *out_ui_coverage = m_coverage_ema;
        }
    }

    // --- 3a. LeiaSR: weave the SbS pair straight into the backbuffer --------
    if (params.mode == (int32_t)Flat3DOutputMode::LEIA_SR && leiasr_available()) {
        // The experimental HDR weave (Flat3D_LeiaSRHDR) only with HDR eyes and
        // an HDR backbuffer. A failure there fails it for the session and this
        // present weaves SDR instead; the weaver merely failing to start is not
        // an HDR failure (the next present falls back to the repack, as before).
        bool woven = false;
        bool hdr_tried = false;
        if (leia_hdr_wanted(params) && ensure_leia_hdr(context, out_w, out_h)) {
            hdr_tried = true;
            woven = weave_leiasr(context, backbuffer_rtv, out_w, out_h, params, true);
        }
        if (!woven && (!hdr_tried || m_leia_hdr_failed)) {
            woven = weave_leiasr(context, backbuffer_rtv, out_w, out_h, params, false);
        }
        // The lens preference tracks whether we actually wove, not the
        // requested mode: a LeiaSR frame that fell back must not leave the
        // panel lensed either.
        set_leiasr_lens(woven);
        return woven;
    }

    // Any other output mode: hand the lens back. Idempotent, so this costs
    // nothing on the frames where we never held it.
    set_leiasr_lens(false);

    // --- 3b. Repack into the real backbuffer --------------------------------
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
    context->UpdateSubresource(m_cb.Get(), 0, nullptr, &constants, 0, 0);

    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer* null_vb = nullptr;
    UINT zero = 0;
    context->IASetVertexBuffers(0, 1, &null_vb, &zero, &zero);
    context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);

    context->VSSetShader(m_vs.Get(), nullptr, 0);
    context->PSSetShader(m_ps.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);

    ID3D11Buffer* cbs[] = {m_cb.Get()};
    context->PSSetConstantBuffers(0, 1, cbs);

    ID3D11ShaderResourceView* srvs[] = {m_eye_srv[0].Get(), m_eye_srv[1].Get()};
    context->PSSetShaderResources(0, 2, srvs);

    ID3D11SamplerState* samplers[] = {m_sampler.Get()};
    context->PSSetSamplers(0, 1, samplers);

    context->RSSetState(m_rasterizer.Get());

    D3D11_VIEWPORT viewport{};
    viewport.Width = (float)out_w;
    viewport.Height = (float)out_h;
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);

    D3D11_RECT scissor{0, 0, (LONG)out_w, (LONG)out_h};
    context->RSSetScissorRects(1, &scissor);

    context->OMSetBlendState(m_blend.Get(), nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(m_depth.Get(), 0);

    ID3D11RenderTargetView* rtvs[] = {backbuffer_rtv};
    context->OMSetRenderTargets(1, rtvs, nullptr);

    context->Draw(3, 0);

    return true;
}

// Draws the game-UI layer (at GUI depth), the extracted crosshair region (at
// aim depth), and/or the procedural laser dot into BOTH eye textures with
// per-eye parallax. dir = +1 for the left eye, -1 for the right.
void Flat3DCompositorD3D11::draw_overlays(ID3D11DeviceContext* context, ID3D11ShaderResourceView* ui_srv,
                                          ID3D11ShaderResourceView* menu_srv, const Flat3DFrameParams& params,
                                          uint32_t eye_refresh_mask) {
    // A 3D-screenshot capture hides only the UEVR menu (layer 3) so it doesn't
    // land in the saved pair; the game HUD, crosshair and stereo cursor stay.
    // See begin_screenshot().
    const bool want_ui = params.ui_enabled && ui_srv != nullptr;
    const bool want_game_crosshair = params.crosshair_mode == 1 && ui_srv != nullptr;
    const bool want_laser = params.crosshair_mode == 2;
    const bool want_menu = !m_ss_active && menu_srv != nullptr;
    const bool want_cursor = params.cursor_enabled;

    // Effective mode computed in composite (depth SRV + classification state).
    const int32_t hud_mode = m_hud_mode_effective;

    if (!want_ui && !want_game_crosshair && !want_laser && !want_menu && !want_cursor) {
        return;
    }

    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(m_overlay_vs.Get(), nullptr, 0);
    context->PSSetShader(m_overlay_ps.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->RSSetState(m_rasterizer.Get());
    context->OMSetBlendState(m_overlay_blend.Get(), nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(m_depth.Get(), 0);

    ID3D11Buffer* cbs[] = {m_overlay_cb.Get(), m_anchor_cb.Get()};
    context->PSSetConstantBuffers(0, 2, cbs);

    // t4 = per-tile HUD depth (mode 1). When the depth pre-pass didn't run this
    // frame m_huddepth_srv[m_huddepth_idx] is null, which the shader reads as
    // "flat" (safe). It's only sampled when hud_mode == 1 anyway.
    ID3D11ShaderResourceView* srvs[] = {ui_srv, menu_srv, m_hud_depth_srv.Get(), m_hud_mask_srv[m_mask_idx].Get(),
                                        m_huddepth_srv[m_huddepth_idx].Get()};
    context->PSSetShaderResources(0, 5, srvs);

    ID3D11SamplerState* samplers[] = {m_sampler.Get()};
    context->PSSetSamplers(0, 1, samplers);

    D3D11_VIEWPORT viewport{};
    viewport.Width = (float)m_eye_w;
    viewport.Height = (float)m_eye_h;
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);

    D3D11_RECT scissor{0, 0, (LONG)m_eye_w, (LONG)m_eye_h};
    context->RSSetScissorRects(1, &scissor);

    // The overlay shader converts UI colors into the EYE space: an HDR eye
    // gets them at paper white.
    const int32_t eye_space = (int32_t)m_eye_colorspace;

    const auto argb = params.crosshair_color_argb;
    const float laser_a = ((argb >> 24) & 0xFF) / 255.0f;
    const float laser_r = ((argb >> 16) & 0xFF) / 255.0f;
    const float laser_g = ((argb >> 8) & 0xFF) / 255.0f;
    const float laser_b = (argb & 0xFF) / 255.0f;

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

        ID3D11RenderTargetView* rtvs[] = {m_eye_rtv[eye].Get()};
        context->OMSetRenderTargets(1, rtvs, nullptr);

        const float ui_shift_uv = dir * params.ui_shift_px / (float)m_eye_w;
        const float ch_shift_uv = dir * params.crosshair_shift_px / (float)m_eye_w;
        const float menu_shift_uv = dir * params.menu_shift_px / (float)m_eye_w;

        // Geometry-depth cursor: only when selected AND scene depth is bound —
        // otherwise it falls back to the static GUI-depth placement below.
        const int32_t cursor_geo = (params.cursor_depth_mode == 1 && m_hud_depth_srv != nullptr) ? 1 : 0;

        auto draw_layer = [&](int32_t layer, float shift_uv, float scale, float center_x, float center_y) {
            OverlayConstants oc{};
            // Central aspect crop of the GAME-UI texture only (layers 0/1): the
            // game constrains its HUD to a central slice matching the eye aspect,
            // so sample that slice instead of the whole (wider/taller) target.
            // Folded into the src-uv map about center 0.5. Other layers (menu,
            // cursor) are authored at eye aspect already => no crop.
            // Native Render + Upscale: game HUD (0/1) AND UEVR menu (3) draw at
            // the perceived half width into the TOP-LEFT of a full-width target —
            // sample that top-left region (anchor 0) rather than the centre.
            const bool topleft = params.ui_topleft_crop && (layer == 0 || layer == 1 || layer == 3);
            const bool crop_layer = (layer == 0 || layer == 1) || topleft;
            // The menu (3) has its own factors: its texture is the whole
            // output's size regardless of the game's UI target.
            const float crop_x = !crop_layer ? 1.0f : (layer == 3 ? params.menu_crop_x : params.ui_crop_x);
            const float crop_y = !crop_layer ? 1.0f : (layer == 3 ? params.menu_crop_y : params.ui_crop_y);
            // UI center within the target: central (0.5), or the centre of the
            // TOP-LEFT crop region (crop/2) under Native Render + Upscale. The
            // fit-squish `scale`, scene_scale and per-eye depth shift are applied
            // about that centre, so the GUI still stays on-screen / squishes at
            // depth. (crop*0.5 collapses to 0.5 for central => unchanged.)
            const float ui_cx = topleft ? crop_x * 0.5f : 0.5f;
            const float ui_cy = topleft ? crop_y * 0.5f : 0.5f;
            oc.uv_scale[0] = crop_x / scale;
            oc.uv_scale[1] = crop_y * params.scene_scale;
            oc.uv_offset[0] = ui_cx - crop_x * (0.5f + shift_uv) / scale;
            oc.uv_offset[1] = ui_cy - 0.5f * crop_y * params.scene_scale;
            oc.color[0] = laser_r;
            oc.color[1] = laser_g;
            oc.color[2] = laser_b;
            oc.color[3] = laser_a;
            oc.layer = layer;
            oc.ui_invert_alpha = params.ui_invert_alpha; // shader applies it only to game-UI layers (0/1)
            oc.ui_color_gate = params.ui_color_gate;     // zero alpha on colourless pixels (invert-0.5 tint fix)
            oc.colorspace = eye_space;
            oc.paper_white = params.paper_white_nits;
            // Region math: the crosshair region rides at the CROSSHAIR shift.
            oc.region_radius_uv = (layer == 2 || layer == 4) ? 0.0f
                                : (want_game_crosshair ? params.crosshair_region_radius : 0.0f);
            oc.region_center[0] = center_x;
            oc.region_center[1] = center_y;
            oc.dot_radius_px = (layer == 4) ? params.cursor_size_px : params.crosshair_size_px;
            oc.eye_width_px = (float)m_eye_w;
            oc.eye_height_px = (float)m_eye_h;
            // Low 4 bits = mode; bits 4..7 = x-dilation tiles, bits 8..11 = y,
            // bit 12 = the SAMPLED eye (set = right).
            // The dilation is authored as a fraction of screen WIDTH; convert to
            // MASK TILES per axis (grid 64x36) AND fold in the central UI crop so
            // the neighbourhood keeps a fixed on-screen shape: x needs *crop_x
            // (UI-u is magnified 1/crop_x on screen), y needs *crop_y.
            const int32_t base_mode = (layer == 0) ? ((hud_mode == 1 && params.hud_debug) ? 3 : hud_mode) : 0;
            const int32_t tiles_x = std::clamp(
                (int32_t)std::lround(params.hud_icon_radius * 64.0f * params.ui_crop_x), 1, 8);
            const int32_t tiles_y = std::clamp(
                (int32_t)std::lround(params.hud_icon_radius * 36.0f * params.ui_crop_y), 1, 15);
            // Which eye the bound scene_depth belongs to. Packed rather than
            // given its own float because the block is full and 28 dwords is a
            // 16-byte multiple this cbuffer's ByteWidth depends on. This is NOT
            // `dir`: that is the eye being DRAWN, and the overlay pass runs once
            // per eye against this one buffer.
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
            context->UpdateSubresource(m_overlay_cb.Get(), 0, nullptr, &oc, 0, 0);
            context->Draw(3, 0);
        };

        if (want_ui) {
            // Depth modes ride the same flat transform (fit-scale included);
            // the shader adds only the per-pixel DELTA from the flat shift.
            draw_layer(0, ui_shift_uv, params.ui_scale, 0.5f + ch_shift_uv, params.crosshair_region_center_y);
        }
        if (want_game_crosshair) {
            // Same UI texture, only the center region, at the aim-depth shift.
            // Scale matches the UI scale so the reticle isn't resized.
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

    // Unbind the eye RTV before the repack pass samples the eye textures,
    // and drop the depth/mask SRVs so they don't linger past the overlay pass.
    ID3D11RenderTargetView* null_rtv[] = {nullptr};
    context->OMSetRenderTargets(1, null_rtv, nullptr);

    ID3D11ShaderResourceView* null_srvs[5] = {};
    context->PSSetShaderResources(0, 5, null_srvs);
}

// Non-blocking SceneDepthZ readback: copies a few thin ROI stripes of one eye's
// half into a staging ring, maps the oldest entry with DO_NOT_WAIT, and derives
// the aim-point depth (nearest around the eye-corrected aim column) and the
// nearest significant depth (~2nd percentile, rejects specks). Values in UE
// units. params supplies the per-capture stereo snapshot the aim correction
// needs - see Flat3DDepthAim.
void Flat3DCompositorD3D11::sample_depth(ID3D11DeviceContext* context, ID3D11Texture2D* scene_depth,
                                         float nearz_uu, const Flat3DFrameParams& params,
                                         float* out_center_uu, float* out_nearest_uu) {
    if (out_center_uu != nullptr) *out_center_uu = m_center_ema_uu;
    if (out_nearest_uu != nullptr) *out_nearest_uu = -1.0f;

    if (context == nullptr || scene_depth == nullptr || nearz_uu <= 0.0f) {
        return;
    }

    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);

    D3D11_TEXTURE2D_DESC sd_desc{};
    scene_depth->GetDesc(&sd_desc);

    // Supported depth layouts, as the SHADER RESOURCE VIEW format the extract
    // pass reads them through.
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
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_D16_UNORM:
        srv_fmt = DXGI_FORMAT_R16_UNORM;
        break;
    default:
        break;
    }

    // One line per distinct depth resource: the facts a failed readback needs.
    // Without SHADER_RESOURCE it cannot be read this way at all, and a
    // multisampled one could never have been read by the old boxed copy.
    if (scene_depth != m_depth_logged_src) {
        m_depth_logged_src = scene_depth;
        spdlog::info("[Flat3D][depth-src] SceneDepthZ {} {}x{} fmt={} samples={} bind=0x{:x} usage={} -> srv_fmt={}",
                     (const void*)scene_depth, sd_desc.Width, sd_desc.Height, (uint32_t)sd_desc.Format,
                     sd_desc.SampleDesc.Count, sd_desc.BindFlags, (uint32_t)sd_desc.Usage, (uint32_t)srv_fmt);
    }

    if (srv_fmt == DXGI_FORMAT_UNKNOWN || (sd_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
        m_depthx_vs == nullptr || m_depthx_ps == nullptr || m_depthx_cb == nullptr) {
        if (!m_depth_format_warned) {
            m_depth_format_warned = true;
            spdlog::warn("[Flat3D] SceneDepthZ fmt={} bind=0x{:x} cannot be read for depth sampling "
                         "(needs a known depth format, SHADER_RESOURCE, and the extract pipeline)",
                         (uint32_t)sd_desc.Format, sd_desc.BindFlags);
        }
        return;
    }

    // The staging ring is always R32_FLOAT now (the extract target's format):
    // the reader below takes 4-byte float texels whatever the source was.
    const bool is_r32 = true;
    const bool is_d32s8 = false;

    // SceneDepthZ under stereo is double-wide; use the left-eye half. If it
    // isn't (single-wide), use the whole width. Render-resolution depth keeps
    // the double-wide shape at a smaller size.
    const bool depth_dw = depth_is_double_wide(sd_desc.Width, sd_desc.Height, m_eye_w, m_eye_h);
    const uint32_t eye_w = depth_dw ? sd_desc.Width / 2 : sd_desc.Width;
    const uint32_t eye_h = sd_desc.Height;

    // ROI: central 84% x 90%.
    const uint32_t roi_x0 = (uint32_t)(eye_w * 0.08f);
    const uint32_t roi_x1 = (uint32_t)(eye_w * 0.92f);
    const uint32_t roi_w = roi_x1 - roi_x0;
    const uint32_t roi_y0 = (uint32_t)(eye_h * 0.05f);
    const uint32_t roi_y1 = (uint32_t)(eye_h * 0.95f);

    if (roi_w == 0 || roi_y1 <= roi_y0) {
        return;
    }

    // (Re)create the staging ring.
    if (m_depth_staging[0] == nullptr || m_depth_roi_w != roi_w || m_depth_format != sd_desc.Format) {
        for (auto& tex : m_depth_staging) {
            tex.Reset();
        }

        D3D11_TEXTURE2D_DESC st_desc{};
        st_desc.Width = roi_w;
        st_desc.Height = kDepthStripes * kStripeRows;
        st_desc.MipLevels = 1;
        st_desc.ArraySize = 1;
        st_desc.Format = DXGI_FORMAT_R32_FLOAT; // the extract target's format, not the source's
        st_desc.SampleDesc.Count = 1;
        st_desc.Usage = D3D11_USAGE_STAGING;
        st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        for (auto& tex : m_depth_staging) {
            if (FAILED(device->CreateTexture2D(&st_desc, nullptr, &tex))) {
                spdlog::error("[Flat3D] Failed to create depth staging texture");
                for (auto& t : m_depth_staging) t.Reset();
                return;
            }
        }

        // The extract target the shader writes and the ring copies from.
        m_depthx_tex.Reset();
        m_depthx_rtv.Reset();
        D3D11_TEXTURE2D_DESC x_desc = st_desc;
        x_desc.Usage = D3D11_USAGE_DEFAULT;
        x_desc.CPUAccessFlags = 0;
        x_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device->CreateTexture2D(&x_desc, nullptr, &m_depthx_tex)) ||
            FAILED(device->CreateRenderTargetView(m_depthx_tex.Get(), nullptr, &m_depthx_rtv))) {
            spdlog::error("[Flat3D] Failed to create depth extract target");
            m_depthx_tex.Reset();
            m_depthx_rtv.Reset();
            for (auto& t : m_depth_staging) t.Reset();
            return;
        }

        // A format change means a different resource: drop the source SRV too.
        m_depthx_src_srv.Reset();
        m_depthx_src = nullptr;

        m_depth_roi_w = roi_w;
        m_depth_format = sd_desc.Format;
    }

    // SRV over the game's depth, rebuilt when the pooled resource changes.
    const bool src_msaa = sd_desc.SampleDesc.Count > 1;
    if (m_depthx_src_srv == nullptr || m_depthx_src != scene_depth) {
        m_depthx_src_srv.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = srv_fmt;
        if (src_msaa) {
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv_desc.Texture2D.MipLevels = 1;
        }
        if (FAILED(device->CreateShaderResourceView(scene_depth, &srv_desc, &m_depthx_src_srv))) {
            if (!m_depth_format_warned) {
                m_depth_format_warned = true;
                spdlog::warn("[Flat3D] CreateShaderResourceView over SceneDepthZ failed (fmt={} srv_fmt={} samples={})",
                             (uint32_t)sd_desc.Format, (uint32_t)srv_fmt, sd_desc.SampleDesc.Count);
            }
            return;
        }
        m_depthx_src = scene_depth;
        m_depthx_src_msaa = src_msaa;
    }

    // Copy this frame's stripes into the current ring slot.
    const auto write_slot = m_depth_frame % kDepthRing;
    auto* dst = m_depth_staging[write_slot].Get();

    // Record the stereo state THIS capture is taken under, so the readback (a
    // few frames later, possibly at a different convergence) corrects the
    // sample column with the right numbers. hud_k_px is in OUTPUT eye pixels;
    // rescale it to depth-buffer texels.
    const float aim_px_scale = m_eye_w > 0
        ? (float)eye_w / (float)m_eye_w / std::max(params.scene_scale, 1e-3f)
        : 0.0f;
    m_depth_aim[write_slot].k_px = params.hud_k_px * aim_px_scale;
    m_depth_aim[write_slot].bias_px = params.scene_shift_px * aim_px_scale;
    m_depth_aim[write_slot].inv_conv_uu = params.hud_inv_conv_uu;
    m_depth_aim[write_slot].eye_w = (float)eye_w;
    m_depth_aim[write_slot].dir = sampled_eye_dir(params, depth_dw);

    // Extract the stripes through the SRV into the R32_FLOAT target, then copy
    // THAT - whole, single-sample, not a depth format - into the staging ring.
    // A direct copy out of the depth resource is what D3D11 silently refuses:
    // a boxed region of a depth-stencil format, or anything out of a
    // multisampled one. The refused copy returns void and leaves the staging
    // zero-filled, which read back as "every texel exactly 0.0".
    {
        ScopedD3D11State state{context};

        DepthExtractConstants xc{};
        xc.roi_x0 = roi_x0;
        xc.roi_y0 = roi_y0;
        xc.roi_y_span = roi_y1 - roi_y0 - kStripeRows;
        xc.stripes = kDepthStripes;
        xc.stripe_rows = kStripeRows;
        xc.msaa_samples = src_msaa ? sd_desc.SampleDesc.Count : 1u;
        context->UpdateSubresource(m_depthx_cb.Get(), 0, nullptr, &xc, 0, 0);

        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(m_depthx_vs.Get(), nullptr, 0);
        context->PSSetShader(m_depthx_ps.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->RSSetState(m_rasterizer.Get());
        context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        context->OMSetDepthStencilState(m_depth.Get(), 0);
        ID3D11Buffer* cbs[] = {m_depthx_cb.Get()};
        context->PSSetConstantBuffers(0, 1, cbs);

        // The game may still have this very resource bound as its DSV. Bind our
        // target (which drops that DSV) BEFORE the SRV, or D3D11 resolves the
        // read/write hazard by silently nulling the SRV - and we would read
        // zeros again by a different route. The scoped state puts the game's
        // DSV back afterwards.
        ID3D11RenderTargetView* rtvs[] = {m_depthx_rtv.Get()};
        context->OMSetRenderTargets(1, rtvs, nullptr);
        // Sentinel: the full-coverage draw overwrites every texel, so -1 can
        // only survive if the draw never wrote. A readback of d=[-1..-1] then
        // says "the pass did not execute"; d=[0..0] says "the source is zero".
        // Those two were indistinguishable before and cost a wrong diagnosis.
        const float sentinel[4]{-1.0f, -1.0f, -1.0f, -1.0f};
        context->ClearRenderTargetView(m_depthx_rtv.Get(), sentinel);
        ID3D11ShaderResourceView* srvs[2] = {src_msaa ? nullptr : m_depthx_src_srv.Get(),
                                             src_msaa ? m_depthx_src_srv.Get() : nullptr};
        context->PSSetShaderResources(0, 2, srvs);

        D3D11_VIEWPORT vp{};
        vp.Width = (float)roi_w;
        vp.Height = (float)(kDepthStripes * kStripeRows);
        vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &vp);
        D3D11_RECT sc{0, 0, (LONG)roi_w, (LONG)(kDepthStripes * kStripeRows)};
        context->RSSetScissorRects(1, &sc);

        context->Draw(3, 0);

        ID3D11ShaderResourceView* null_srvs[2] = {};
        context->PSSetShaderResources(0, 2, null_srvs);
        ID3D11RenderTargetView* null_rtv[] = {nullptr};
        context->OMSetRenderTargets(1, null_rtv, nullptr);
    }

    context->CopyResource(dst, m_depthx_tex.Get());

    ++m_depth_frame;

    // Map the OLDEST slot without waiting (it has had kDepthRing-1 frames to
    // complete). If the driver still isn't done, skip this frame.
    if (m_depth_frame < kDepthRing) {
        return;
    }

    const auto read_slot = m_depth_frame % kDepthRing; // slot about to be reused = oldest
    D3D11_MAPPED_SUBRESOURCE mapped{};

    if (FAILED(context->Map(m_depth_staging[read_slot].Get(), 0, D3D11_MAP_READ,
                            D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
        return;
    }

    // Reversed-Z with infinite far: z_view = nearz / depth_sample.
    const auto device_to_z = [&](float d) {
        if (d <= 1e-9f) {
            return 1e9f; // far plane / sky
        }
        return std::min(nearz_uu / d, 1e9f);
    };

    // Samples essentially AT the near plane are not scene geometry — they are
    // camera-clipped polys or full-screen overlay/backdrop quads drawn at the
    // near plane. Feeding them into the nearest percentile permanently
    // saturates auto-convergence at its floor, so they are excluded from the
    // nearest estimate; the convergence floor already covers the genuine
    // camera-clip case.
    const float z_glue_uu = nearz_uu * 1.5f;

    std::vector<float> z_samples;
    z_samples.reserve((roi_w / 4 + 1) * kDepthStripes);
    std::vector<float> center_samples;       // tiny box, crosshair depth
    std::vector<float> center_region_samples; // mid-screen, auto-convergence bias

    uint32_t total = 0;
    uint32_t far_rejected = 0;
    uint32_t glued = 0;
    float d_min = 1.0f;
    float d_max = 0.0f;

    const uint32_t center_stripe = kDepthStripes / 2; // frac 0.5 stripe
    const uint32_t center_x = roi_w / 2;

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
    const auto& aim = m_depth_aim[read_slot];
    const float aim_x = std::clamp((float)center_x + aim.offset_px(m_center_ema_uu),
                                   0.0f, (float)(roi_w - 1));

    // Narrow, now that the window is aimed at the right column: wide enough to
    // absorb a frame of EMA lag and to hit a thin target, not wide enough to
    // latch onto a near object the reticle is not on.
    const uint32_t kAimHalfW = std::max<uint32_t>(6u, (uint32_t)(aim.eye_w * 0.015f));
    // Central sub-region (mid ~40% of the ROI both axes): the aim target sits
    // here even though it is rarely the frame's global nearest object.
    const uint32_t cregion_x0 = (uint32_t)(roi_w * 0.30f);
    const uint32_t cregion_x1 = (uint32_t)(roi_w * 0.70f);

    for (uint32_t row = 0; row < kDepthStripes * kStripeRows; ++row) {
        const uint8_t* row_data = (const uint8_t*)mapped.pData + row * mapped.RowPitch;
        const uint32_t stripe = row / kStripeRows;
        const bool is_center_region_row = stripe >= 3 && stripe <= 5; // mid ~third vertically

        for (uint32_t x = 0; x < roi_w; x += 4) {
            // D32S8 staging texels are 8 bytes; the depth float is the first dword.
            const uint8_t* texel = row_data + (size_t)x * (is_d32s8 ? 8u : 4u);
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
        const uint32_t xi = (uint32_t)std::lround(std::clamp(cx, 0.0f, (float)(roi_w - 1)));
        const uint32_t x0 = xi > kAimHalfW ? xi - kAimHalfW : 0u;
        const uint32_t x1 = std::min(xi + kAimHalfW, roi_w - 1);
        for (uint32_t r = 0; r < kStripeRows; ++r) {
            const uint32_t row = center_stripe * kStripeRows + r;
            const uint8_t* row_data = (const uint8_t*)mapped.pData + row * mapped.RowPitch;
            for (uint32_t x = x0; x <= x1; ++x) {
                const uint8_t* texel = row_data + (size_t)x * (is_d32s8 ? 8u : 4u);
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

    context->Unmap(m_depth_staging[read_slot].Get(), 0);

    // Sample-data diagnostics: the raw picture behind the auto-convergence /
    // crosshair decisions. glued≈total means a full-screen near overlay (or a
    // wrong buffer); far≈total means a cleared/unrendered target.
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

        spdlog::info("[Flat3D][depth-sample] nearz={:.3f}uu center(ema={:.1f})uu "
                     "aim(x={:.1f} center={} dx={:+.1f} eye={} halfw={}) probe(uncorr={:.1f} aim={:.1f} mirror={:.1f}) "
                     "samples={} far={} "
                     "glued(z<{:.3f}uu)={} kept={} d=[{:.6f}..{:.6f}] z(p2/p50/p98)={:.1f}/{:.1f}/{:.1f}uu",
                     nearz_uu, m_center_ema_uu,
                     aim_x, center_x, aim_x - (float)center_x, aim.dir > 0.0f ? 'L' : 'R', kAimHalfW,
                     uncorr_z_raw, third_nearest(center_samples), mirror_z_raw,
                     total, far_rejected, z_glue_uu, glued, z_samples.size(),
                     d_min, d_max, p2, p50, p98);
    }

    // Aim/crosshair depth: the NEAREST surface in the eye-corrected aim window;
    // the whole reticle region then renders at that single depth. A tiny near
    // percentile instead of the raw minimum rejects a lone near speck but still
    // pins the crosshair to the closest thing under the aim point.
    if (!center_samples.empty()) {
        // 3rd-nearest of the dense aim window: rejects a lone 1-2px speck / edge
        // texel but lets a genuine small target win (a percentile that scales
        // with the sample count would need MORE coverage as density rises,
        // defeating the point — a small object covers only a few dense texels).
        const size_t ci = std::min<size_t>(2, center_samples.size() - 1);
        std::nth_element(center_samples.begin(), center_samples.begin() + ci, center_samples.end());
        const float center_z = center_samples[ci];

        if (m_center_ema_uu <= 0.0f) {
            m_center_ema_uu = center_z;
        } else if (std::fabs(center_z - m_center_ema_uu) / m_center_ema_uu > 0.01f) {
            m_center_ema_uu += (center_z - m_center_ema_uu) * 0.25f;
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
}

bool Flat3DCompositorD3D11::leiasr_crosstalk_controls() const {
#ifdef UEVR_FLAT3D_HAS_LEIASR
    return m_sr != nullptr && m_sr_woven && m_sr_crosstalk.supported;
#else
    return false;
#endif
}

bool Flat3DCompositorD3D11::leiasr_available() const {
#ifdef UEVR_FLAT3D_HAS_LEIASR
    // True while the interface exists OR creation hasn't been attempted yet —
    // weave_leiasr() creates it lazily on the first call, so gating on the
    // interface alone would mean it never gets created. The runtime probe keeps
    // us out of the SDK entirely on machines without the SR Platform (SR-lib
    // probes again inside Create*, but this one runs before we commit to the
    // LeiaSR branch at all).
    return m_sr != nullptr || (!m_sr_attempted && leiasr::sr_runtime_available());
#else
    return false;
#endif
}

bool Flat3DCompositorD3D11::build_sbs(ID3D11DeviceContext* context, const Flat3DFrameParams& params,
                                      uint32_t out_w, uint32_t out_h) {
    if (m_sbs_tex == nullptr || m_sbs_w != out_w || m_sbs_h != out_h) {
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);

        m_sbs_tex.Reset();
        m_sbs_srv.Reset();
        m_sbs_rtv.Reset();
        m_sbs_w = out_w;
        m_sbs_h = out_h;

        // Concrete (non-typeless) format: a typeless resource can't create the
        // SRV below, nor be read back by ScreenGrab for the screenshot (fails
        // with ERROR_NOT_SUPPORTED).
        const DXGI_FORMAT sbs_format = view_format_for(m_eye_format);

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = out_w * 2;
        desc.Height = out_h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = sbs_format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

        if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_sbs_tex))) {
            spdlog::error("[Flat3D] Failed to create SbS texture");
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = sbs_format;
        srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Texture2D.MipLevels = 1;

        if (FAILED(device->CreateShaderResourceView(m_sbs_tex.Get(), &srv_desc, &m_sbs_srv))) {
            spdlog::error("[Flat3D] Failed to create SbS SRV");
            m_sbs_tex.Reset();
            return false;
        }

        if (FAILED(device->CreateRenderTargetView(m_sbs_tex.Get(), nullptr, &m_sbs_rtv))) {
            spdlog::error("[Flat3D] Failed to create SbS RTV");
            m_sbs_tex.Reset();
            m_sbs_srv.Reset();
            return false;
        }

#ifdef UEVR_FLAT3D_HAS_LEIASR
        m_sr_input_bound = false; // the weaver must rebind the recreated input
#endif
    }

    // Render the pair with the repack shader in SBS mode instead of copying:
    // honors eye swap. The LeiaSR weaver consumes SDR sRGB: HDR eyes (until the
    // decision has switched the engine to SDR for LeiaSR) are normalised to it
    // here. This is also the one repack that feeds the weaver, so it is where
    // the anti-crosstalk headroom belongs.
    RepackConstants constants{};
    constants.out_size[0] = (int32_t)(m_sbs_w * 2);
    constants.out_size[1] = (int32_t)m_sbs_h;
    constants.mode = (int32_t)Flat3DOutputMode::SBS;
    constants.eye_swap = params.eye_swap ? 1 : 0;
    constants.colorspace = 0; // SDR sRGB
    constants.paper_white = params.paper_white_nits;
    constants.eye_colorspace = (int32_t)m_eye_colorspace;
    constants.ghost_contrast = params.ghost_contrast;
    constants.ghost_lift = params.ghost_lift;
    constants.scene_shift_uv = params.scene_shift_px / (float)m_eye_w;
    constants.scene_scale = params.scene_scale;
    context->UpdateSubresource(m_cb.Get(), 0, nullptr, &constants, 0, 0);

    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(m_vs.Get(), nullptr, 0);
    context->PSSetShader(m_ps.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);

    ID3D11Buffer* cbs[] = {m_cb.Get()};
    context->PSSetConstantBuffers(0, 1, cbs);

    ID3D11ShaderResourceView* eye_srvs[] = {m_eye_srv[0].Get(), m_eye_srv[1].Get()};
    context->PSSetShaderResources(0, 2, eye_srvs);

    ID3D11SamplerState* samplers[] = {m_sampler.Get()};
    context->PSSetSamplers(0, 1, samplers);

    context->RSSetState(m_rasterizer.Get());

    D3D11_VIEWPORT sbs_viewport{};
    sbs_viewport.Width = (float)(m_sbs_w * 2);
    sbs_viewport.Height = (float)m_sbs_h;
    sbs_viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &sbs_viewport);

    D3D11_RECT sbs_scissor{0, 0, (LONG)(m_sbs_w * 2), (LONG)m_sbs_h};
    context->RSSetScissorRects(1, &sbs_scissor);

    context->OMSetBlendState(m_blend.Get(), nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(m_depth.Get(), 0);

    ID3D11RenderTargetView* sbs_rtvs[] = {m_sbs_rtv.Get()};
    context->OMSetRenderTargets(1, sbs_rtvs, nullptr);

    context->Draw(3, 0);

    // Unbind so the caller (weaver / ScreenGrab) can sample m_sbs_tex.
    ID3D11RenderTargetView* null_rtvs[] = {nullptr};
    context->OMSetRenderTargets(1, null_rtvs, nullptr);
    return true;
}

bool Flat3DCompositorD3D11::save_screenshot(ID3D11DeviceContext* context, const Flat3DFrameParams& params,
                                            const std::wstring& parallel_path, const std::wstring& crossview_path) {
    if (!m_ready || context == nullptr || m_eye_tex[0] == nullptr || m_eye_tex[1] == nullptr ||
        m_eye_w == 0 || m_eye_h == 0) {
        return false;
    }

    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);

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
        m_screenshot_rtv.Reset();

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = ss_w;
        desc.Height = ss_h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = ss_fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;

        if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_screenshot_tex))) {
            spdlog::error("[Flat3D][D3D11] Failed to create screenshot texture");
            return false;
        }
        if (FAILED(device->CreateRenderTargetView(m_screenshot_tex.Get(), nullptr, &m_screenshot_rtv))) {
            spdlog::error("[Flat3D][D3D11] Failed to create screenshot RTV");
            m_screenshot_tex.Reset();
            return false;
        }
        m_screenshot_w = ss_w;
        m_screenshot_h = ss_h;
        m_screenshot_fmt = ss_fmt;
    }

    // Restore the game's pipeline state on return — the repack render clobbers it.
    ScopedD3D11State _state{context};

    // cross=false gives the geometric left|right pair; cross=true swaps the
    // halves for cross-eyed viewing. The display repack with an SDR output
    // (the 8-bit JPG) and only the mode forced to SbS; ghost reduction stays
    // off (defaults).
    const auto build_and_save = [&](bool cross, const std::wstring& path) -> bool {
        if (path.empty()) {
            return true;
        }

        RepackConstants constants{};
        constants.out_size[0] = (int32_t)m_screenshot_w;
        constants.out_size[1] = (int32_t)m_screenshot_h;
        constants.mode = (int32_t)Flat3DOutputMode::SBS;
        constants.eye_swap = cross ? 1 : 0; // eye0 is always the left eye
        constants.colorspace = (int32_t)Flat3DColorSpace::SDR;
        constants.paper_white = params.paper_white_nits;
        constants.eye_colorspace = (int32_t)m_eye_colorspace;
        constants.scene_shift_uv = params.scene_shift_px / (float)m_eye_w;
        constants.scene_scale = params.scene_scale;
        context->UpdateSubresource(m_cb.Get(), 0, nullptr, &constants, 0, 0);

        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(m_vs.Get(), nullptr, 0);
        context->PSSetShader(m_ps.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);

        ID3D11Buffer* cbs[] = {m_cb.Get()};
        context->PSSetConstantBuffers(0, 1, cbs);

        ID3D11ShaderResourceView* eye_srvs[] = {m_eye_srv[0].Get(), m_eye_srv[1].Get()};
        context->PSSetShaderResources(0, 2, eye_srvs);

        ID3D11SamplerState* samplers[] = {m_sampler.Get()};
        context->PSSetSamplers(0, 1, samplers);

        context->RSSetState(m_rasterizer.Get());

        D3D11_VIEWPORT vp{};
        vp.Width = (float)m_screenshot_w;
        vp.Height = (float)m_screenshot_h;
        vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &vp);

        D3D11_RECT sc{0, 0, (LONG)m_screenshot_w, (LONG)m_screenshot_h};
        context->RSSetScissorRects(1, &sc);

        context->OMSetBlendState(m_blend.Get(), nullptr, 0xFFFFFFFF);
        context->OMSetDepthStencilState(m_depth.Get(), 0);

        ID3D11RenderTargetView* rtvs[] = {m_screenshot_rtv.Get()};
        context->OMSetRenderTargets(1, rtvs, nullptr);

        context->Draw(3, 0);

        // Unbind before ScreenGrab copies m_screenshot_tex.
        ID3D11RenderTargetView* null_rtv[] = {nullptr};
        context->OMSetRenderTargets(1, null_rtv, nullptr);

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
            context, m_screenshot_tex.Get(), GUID_ContainerFormatJpeg, path.c_str(),
            &GUID_WICPixelFormat24bppBGR, &set_screenshot_jpeg_quality, /*forceSRGB=*/true);
        if (FAILED(hr)) {
            spdlog::error("[Flat3D][D3D11] Screenshot encode failed (hr=0x{:x})", (uint32_t)hr);
            return false;
        }
        return true;
    };

    bool ok = build_and_save(false, parallel_path);
    ok = build_and_save(true, crossview_path) && ok;
    return ok;
}

void Flat3DCompositorD3D11::begin_raw_eye_dump() {
    if (m_raw_dump_active) {
        return; // one dump at a time; a finished one released its copies
    }
    m_raw_dump_active = true;
    m_raw_dump_mask = 0;
    m_raw_dump_frames = 0;
}

void Flat3DCompositorD3D11::record_raw_eye_dump(ID3D11DeviceContext* context, ID3D11Texture2D* right_eye_src,
                                                const Flat3DFrameParams& params, uint32_t eye_refresh_mask) {
    ++m_raw_dump_frames;

    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);
    if (device == nullptr) {
        return;
    }

    // A plain copy target with the source's size, format and sample count
    // (CopyResource needs them equal); no bind or sharing flags.
    const auto make_copy = [&](ID3D11Texture2D* src, ComPtr<ID3D11Texture2D>& dst) {
        D3D11_TEXTURE2D_DESC desc{};
        src->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;

        if (FAILED(device->CreateTexture2D(&desc, nullptr, &dst))) {
            dst.Reset();
            return false;
        }
        return true;
    };

    for (int eye = 0; eye < 2; ++eye) {
        const uint32_t bit = 1u << eye;

        if ((eye_refresh_mask & bit) == 0 || (m_raw_dump_mask & bit) != 0 || m_eye_tex[eye] == nullptr ||
            !make_copy(m_eye_tex[eye].Get(), m_raw_dump_eye[eye])) {
            continue;
        }

        context->CopyResource(m_raw_dump_eye[eye].Get(), m_eye_tex[eye].Get());
        m_raw_dump_mask |= bit;
    }

    // The Native Stereo Fix capture itself, in its own format: whether the
    // capture pass writes the same encoding as the main pass is the question.
    if (m_raw_dump_capture == nullptr && right_eye_src != nullptr && params.native_stereo_layout &&
        make_copy(right_eye_src, m_raw_dump_capture)) {
        context->CopyResource(m_raw_dump_capture.Get(), right_eye_src);
    }
}

bool Flat3DCompositorD3D11::save_raw_eye_dump(ID3D11DeviceContext* context, const std::wstring& dir,
                                              const std::wstring& stamp) {
    m_raw_dump_active = false;

    if (context == nullptr) {
        return false;
    }

    spdlog::info("[Flat3D][hdr] raw eye dump: compositor eyes {} (format {}), output {} (backbuffer format {}){}",
                 hdr::name(m_eye_encoding), (uint32_t)m_eye_format, hdr::name(m_output_encoding),
                 (uint32_t)m_backbuffer_format, m_src_srgb ? ", SDR eyes encoded for the HDR output" : "");

    bool ok = true;
    const auto save = [&](ID3D11Texture2D* tex, const wchar_t* prefix) {
        const auto path = (std::filesystem::path(dir) / (std::wstring(prefix) + stamp + L".dds")).wstring();
        D3D11_TEXTURE2D_DESC desc{};
        tex->GetDesc(&desc);
        const HRESULT hr = DirectX::SaveDDSTextureToFile(context, tex, path.c_str());
        if (FAILED(hr)) {
            spdlog::error("[Flat3D][hdr] raw eye dump: {} failed (hr=0x{:x})", utility::narrow(path), (uint32_t)hr);
            ok = false;
            return;
        }
        spdlog::info("[Flat3D][hdr] raw eye dump: {} (DXGI format {}, {}x{})", utility::narrow(path),
                     (uint32_t)desc.Format, desc.Width, desc.Height);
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

    m_raw_dump_eye[0].Reset();
    m_raw_dump_eye[1].Reset();
    m_raw_dump_capture.Reset();
    return ok;
}

bool Flat3DCompositorD3D11::weave_leiasr(ID3D11DeviceContext* context, ID3D11RenderTargetView* backbuffer_rtv,
                                         uint32_t out_w, uint32_t out_h, const Flat3DFrameParams& params, bool hdr) {
#ifdef UEVR_FLAT3D_HAS_LEIASR
    // Resolve SR's window/monitor queries to physical pixels for the whole
    // create+weave interaction (maps the weave to the full native panel rather
    // than a DPI-virtualized sub-region under a non-per-monitor-aware host).
    leiasr::ScopedPerMonitorDpi dpi_guard{};

    // Lazy one-shot weaver creation (SRService may block briefly).
    if (m_sr == nullptr && !m_sr_attempted) {
        m_sr_attempted = true;

        // One call replaces context creation, weaver creation and initialize():
        // SR-lib performs them in the required order (the initialize MUST
        // follow weaver creation or eye tracking silently never starts), probes
        // the delay-loaded SR DLLs before touching any SDK entry point, and
        // converts the SDK's exceptions — notably ServerNotAvailableException
        // when the service isn't running — into an HRESULT. It also applies the
        // weaver defaults (latency 1 frame, late latching on).
        const HRESULT hr = SimulatedReality::CreateSRInterfaceDX11(context, m_hwnd, &m_sr);

        if (FAILED(hr) || m_sr == nullptr) {
            spdlog::warn("[Flat3D] LeiaSR: CreateSRInterfaceDX11 failed (hr {:#x}) — falling back to SbS",
                         (uint32_t)hr);
            m_sr = nullptr;
            return false;
        }

        // Input is sRGB 8-bit from the engine; weaver converts on read/write.
        m_sr->SetShaderSRGBConversion(true, true);
        m_sr_hdr = false;

        // A new weaver starts from the panel's own crosstalk settings.
        m_sr_crosstalk.reset();

        spdlog::info("[Flat3D] LeiaSR weaver ready");
    }

    // Build the SbS input the weaver expects from the two eye textures, at
    // DISPLAY resolution (upscale-then-weave): the SR lenticular pattern is
    // display-pixel-exact only when its input matches the panel. The HDR
    // weave's input (ensure_leia_hdr made it) is the same pair in linear light.
    if (hdr) {
        build_sbs_hdr(context, params);
    } else if (!build_sbs(context, params, out_w, out_h)) {
        return false;
    }

    if (m_sr == nullptr) {
        return false;
    }

    // The interface persists across presents: a change between the SDR and
    // the HDR weave re-applies the conversions here and the input below. HDR:
    // the input already holds linear light and the target is FP16, so no
    // conversion either way. SDR: as the weaver was created. (The DX11 weaver
    // has no output format: it writes into whatever target is bound.)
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
            spdlog::warn("[Flat3D] LeiaSR: the weaver threw switching back to the SDR weave - disabling weaver");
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
        spdlog::info("[Flat3D] LeiaSR: {} weave{}", hdr ? "HDR" : "SDR",
                     hdr ? " (linear light scaled into 0..1, FP16)" : "");
    }

    if (!m_sr_input_bound) {
        if (hdr) {
            // The FP16 pair (2W x H, linear light / the weave level).
            try {
                m_sr->SetInputTexture(m_leia_hdr_in_srv.Get());
            } catch (...) {
                fail_leia_hdr("the weaver threw on its FP16 input");
                return false; // m_sr_hdr stays true: the SDR weave rebinds everything
            }
        } else {
            // SR-lib reads width/height/format off the resource behind the SRV, so
            // the weaver gets the FULL combined-SbS width (2W) that m_sbs_tex
            // actually has. This used to pass m_sbs_w — the PER-EYE width — for a
            // 2W-wide texture, which under-reported it by half; every other use of
            // m_sbs_w in build_sbs doubles it, and the SDK documents this parameter
            // identically on all four backends as "width of the texture".
            m_sr->SetInputTexture(m_sbs_srv.Get());
        }
        m_sr_input_bound = true;
    }

    // The weaver's own anti-crosstalk. Only calls through when a value changed
    // (or the weaver is new), so this is a compare on steady frames. Under the
    // HDR weave it runs on the scaled linear values (0..1 = black..display
    // peak), not on the sRGB-decoded SDR it was tuned on: judge it on the panel.
    m_sr_crosstalk.apply(params.leia_act_mode, params.leia_act_strength, params.leia_act_contrast,
                         "[Flat3D]", [this](int mode, float strength, float contrast) {
                             return m_sr->SetCrosstalk((SimulatedReality::SRCrosstalkMode)mode, strength, contrast);
                         });

    D3D11_VIEWPORT viewport{};
    viewport.Width = (float)out_w;
    viewport.Height = (float)out_h;
    viewport.MaxDepth = 1.0f;

    // HDR: the target is the backbuffer-sized FP16 intermediate (same
    // viewport, so the weave stays 1:1 on physical pixels); restore_leia_hdr
    // then writes the backbuffer.
    ID3D11RenderTargetView* rtvs[] = {hdr ? m_leia_hdr_out_rtv.Get() : backbuffer_rtv};
    context->OMSetRenderTargets(1, rtvs, nullptr);
    context->RSSetViewports(1, &viewport);

    try {
        m_sr->Weave();
    } catch (...) {
        if (hdr) {
            ID3D11RenderTargetView* null_rtv[] = {nullptr};
            context->OMSetRenderTargets(1, null_rtv, nullptr);
            m_sr_input_bound = false;
            fail_leia_hdr("the HDR weave threw");
            return false;
        }

        // SR service crash / display unplug mid-session — disable and fall
        // back to SbS instead of taking the game down.
        spdlog::warn("[Flat3D] LeiaSR: weave threw — disabling weaver");
        // Hand the lens back BEFORE Delete() destroys the context that owns it.
        set_leiasr_lens(false);
        m_sr->Delete(); // weaver then context, in that order
        m_sr = nullptr;
        m_sr_input_bound = false;
        m_sr_crosstalk.reset();
        m_sr_hdr = false;
        return false;
    }

    if (hdr) {
        restore_leia_hdr(context, backbuffer_rtv, out_w, out_h, params);
    }

    ID3D11RenderTargetView* null_rtv[] = {nullptr};
    context->OMSetRenderTargets(1, null_rtv, nullptr);

    return true;
#else
    (void)context; (void)backbuffer_rtv; (void)out_w; (void)out_h; (void)params; (void)hdr;
    return false;
#endif
}

bool Flat3DCompositorD3D11::leia_hdr_wanted(const Flat3DFrameParams& params) const {
    return params.leia_hdr && !m_leia_hdr_failed && m_eye_encoding != hdr::Encoding::SDR &&
           m_output_encoding != hdr::Encoding::SDR;
}

void Flat3DCompositorD3D11::fail_leia_hdr(const char* why) {
    if (m_leia_hdr_failed) {
        return;
    }
    m_leia_hdr_failed = true;
    m_leia_hdr_failure_pending = true;
    spdlog::warn("[Flat3D] LeiaSR HDR weave: {} - weaving SDR for the rest of the session", why);
}

bool Flat3DCompositorD3D11::ensure_leia_hdr(ID3D11DeviceContext* context, uint32_t out_w, uint32_t out_h) {
    if (m_leia_hdr_failed || context == nullptr || out_w == 0 || out_h == 0) {
        return false;
    }

    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);
    if (device == nullptr) {
        return false;
    }

    constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    // --- the restore pass (once per setup). Compiled here, not in
    // create_pipeline, so nothing of this exists (or can fail setup) while the
    // option is off. The input is built with the repack shader (m_vs / m_ps).
    if (m_leia_hdr_vs == nullptr || m_leia_hdr_ps == nullptr || m_leia_hdr_cb == nullptr) {
        const auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
            ComPtr<ID3DBlob> err{};
            if (FAILED(D3DCompile(g_flat3d_leia_hdr_restore_hlsl, strlen(g_flat3d_leia_hdr_restore_hlsl),
                                  "flat3d_leia_hdr", nullptr, nullptr, entry, target, 0, 0, &out, &err))) {
                spdlog::error("[Flat3D] LeiaSR HDR shader compile failed ({}): {}", entry,
                              err != nullptr ? (const char*)err->GetBufferPointer() : "?");
                return false;
            }
            return true;
        };

        ComPtr<ID3DBlob> vs_blob{}, ps_blob{};
        if (!compile("vs_main", "vs_5_0", vs_blob) || !compile("ps_main", "ps_5_0", ps_blob)) {
            fail_leia_hdr("a shader did not compile");
            return false;
        }

        D3D11_BUFFER_DESC cb_desc{};
        cb_desc.ByteWidth = sizeof(LeiaHdrRestoreConstants);
        cb_desc.Usage = D3D11_USAGE_DEFAULT;
        cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

        if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr,
                                              &m_leia_hdr_vs)) ||
            FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr,
                                             &m_leia_hdr_ps)) ||
            FAILED(device->CreateBuffer(&cb_desc, nullptr, &m_leia_hdr_cb))) {
            m_leia_hdr_vs.Reset();
            m_leia_hdr_ps.Reset();
            m_leia_hdr_cb.Reset();
            fail_leia_hdr("its shaders could not be created");
            return false;
        }
    }

    // --- the two FP16 textures (per output size) -----------------------------
    if (m_leia_hdr_in != nullptr && m_leia_hdr_out != nullptr && m_leia_hdr_w == out_w && m_leia_hdr_h == out_h) {
        return true;
    }

    m_leia_hdr_in.Reset();
    m_leia_hdr_in_srv.Reset();
    m_leia_hdr_in_rtv.Reset();
    m_leia_hdr_out.Reset();
    m_leia_hdr_out_srv.Reset();
    m_leia_hdr_out_rtv.Reset();
    m_leia_hdr_w = 0;
    m_leia_hdr_h = 0;

    const auto make = [&](uint32_t w, uint32_t h, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv,
                          ComPtr<ID3D11RenderTargetView>& rtv) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = kFormat;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &tex)) &&
               SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv)) &&
               SUCCEEDED(device->CreateRenderTargetView(tex.Get(), nullptr, &rtv));
    };

    if (!make(out_w * 2, out_h, m_leia_hdr_in, m_leia_hdr_in_srv, m_leia_hdr_in_rtv) ||
        !make(out_w, out_h, m_leia_hdr_out, m_leia_hdr_out_srv, m_leia_hdr_out_rtv)) {
        m_leia_hdr_in.Reset();
        m_leia_hdr_in_srv.Reset();
        m_leia_hdr_in_rtv.Reset();
        m_leia_hdr_out.Reset();
        m_leia_hdr_out_srv.Reset();
        m_leia_hdr_out_rtv.Reset();
        fail_leia_hdr("its FP16 textures could not be created");
        return false;
    }

    m_leia_hdr_w = out_w;
    m_leia_hdr_h = out_h;
#ifdef UEVR_FLAT3D_HAS_LEIASR
    m_sr_input_bound = false; // the weaver must rebind a recreated input
#endif

    spdlog::info("[Flat3D] LeiaSR HDR weave: FP16 input {}x{}, intermediate {}x{}, output {}", out_w * 2, out_h, out_w,
                 out_h, hdr::name(m_output_encoding));
    return true;
}

void Flat3DCompositorD3D11::build_sbs_hdr(ID3D11DeviceContext* context, const Flat3DFrameParams& params) {
    // The same SbS repack as build_sbs (display resolution, eye swap, the
    // symmetric-projection shift), into linear light / the weave level instead
    // of SDR. Ghost reduction is SDR-only (the shader gates it on colorspace 0).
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
    context->UpdateSubresource(m_cb.Get(), 0, nullptr, &constants, 0, 0);

    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(m_vs.Get(), nullptr, 0);
    context->PSSetShader(m_ps.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);

    ID3D11Buffer* cbs[] = {m_cb.Get()};
    context->PSSetConstantBuffers(0, 1, cbs);

    ID3D11ShaderResourceView* eye_srvs[] = {m_eye_srv[0].Get(), m_eye_srv[1].Get()};
    context->PSSetShaderResources(0, 2, eye_srvs);

    ID3D11SamplerState* samplers[] = {m_sampler.Get()};
    context->PSSetSamplers(0, 1, samplers);

    context->RSSetState(m_rasterizer.Get());

    D3D11_VIEWPORT viewport{};
    viewport.Width = (float)(m_leia_hdr_w * 2);
    viewport.Height = (float)m_leia_hdr_h;
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);

    D3D11_RECT scissor{0, 0, (LONG)(m_leia_hdr_w * 2), (LONG)m_leia_hdr_h};
    context->RSSetScissorRects(1, &scissor);

    context->OMSetBlendState(m_blend.Get(), nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(m_depth.Get(), 0);

    ID3D11RenderTargetView* rtvs[] = {m_leia_hdr_in_rtv.Get()};
    context->OMSetRenderTargets(1, rtvs, nullptr);

    context->Draw(3, 0);

    // Unbind so the weaver can sample m_leia_hdr_in.
    ID3D11RenderTargetView* null_rtvs[] = {nullptr};
    context->OMSetRenderTargets(1, null_rtvs, nullptr);
}

void Flat3DCompositorD3D11::restore_leia_hdr(ID3D11DeviceContext* context, ID3D11RenderTargetView* backbuffer_rtv,
                                             uint32_t out_w, uint32_t out_h, const Flat3DFrameParams& params) {
    // The backbuffer first: the intermediate leaves the output stage before it
    // is bound as an input.
    ID3D11RenderTargetView* rtvs[] = {backbuffer_rtv};
    context->OMSetRenderTargets(1, rtvs, nullptr);

    // The level the input was divided by (the same params as build_sbs_hdr).
    LeiaHdrRestoreConstants constants{};
    constants.peak_nits = params.leia_hdr_peak_nits;
    constants.colorspace = (int32_t)m_colorspace;
    context->UpdateSubresource(m_leia_hdr_cb.Get(), 0, nullptr, &constants, 0, 0);

    // The weaver set its own pipeline state.
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer* null_vb = nullptr;
    UINT zero = 0;
    context->IASetVertexBuffers(0, 1, &null_vb, &zero, &zero);
    context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);

    context->VSSetShader(m_leia_hdr_vs.Get(), nullptr, 0);
    context->PSSetShader(m_leia_hdr_ps.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);

    ID3D11Buffer* cbs[] = {m_leia_hdr_cb.Get()};
    context->PSSetConstantBuffers(0, 1, cbs);

    // 1:1: the intermediate is the backbuffer's size and the shader Loads the
    // pixel under it (no sampler).
    ID3D11ShaderResourceView* srvs[] = {m_leia_hdr_out_srv.Get()};
    context->PSSetShaderResources(0, 1, srvs);

    context->RSSetState(m_rasterizer.Get());

    D3D11_VIEWPORT viewport{};
    viewport.Width = (float)out_w;
    viewport.Height = (float)out_h;
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);

    D3D11_RECT scissor{0, 0, (LONG)out_w, (LONG)out_h};
    context->RSSetScissorRects(1, &scissor);

    context->OMSetBlendState(m_blend.Get(), nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(m_depth.Get(), 0);

    context->Draw(3, 0);

    // The intermediate is the weave's target next present.
    ID3D11ShaderResourceView* null_srvs[] = {nullptr};
    context->PSSetShaderResources(0, 1, null_srvs);
}

void Flat3DCompositorD3D11::set_leiasr_lens(bool enabled) {
#ifdef UEVR_FLAT3D_HAS_LEIASR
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

void Flat3DCompositorD3D11::destroy_leiasr() {
    // Release the lens while the interface — and so the SRContext that owns the
    // hint — is still alive. A game exit or device reset must not leave the
    // panel lensed for whatever runs next.
    set_leiasr_lens(false);

#ifdef UEVR_FLAT3D_HAS_LEIASR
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
    m_sbs_srv.Reset();
    m_sbs_rtv.Reset();

    // The HDR weave's textures and shaders. m_leia_hdr_failed stays: a
    // failure holds for the session.
    m_leia_hdr_in.Reset();
    m_leia_hdr_in_srv.Reset();
    m_leia_hdr_in_rtv.Reset();
    m_leia_hdr_out.Reset();
    m_leia_hdr_out_srv.Reset();
    m_leia_hdr_out_rtv.Reset();
    m_leia_hdr_vs.Reset();
    m_leia_hdr_ps.Reset();
    m_leia_hdr_cb.Reset();
    m_leia_hdr_w = 0;
    m_leia_hdr_h = 0;
}

void Flat3DCompositorD3D11::reset() {
    for (int i = 0; i < 2; ++i) {
        m_eye_tex[i].Reset();
        m_eye_srv[i].Reset();
        m_eye_rtv[i].Reset();
    }

    m_pair_pending.Reset();
    m_pair_pending_valid = false;
    m_raw_dump_active = false;
    m_raw_dump_eye[0].Reset();
    m_raw_dump_eye[1].Reset();
    m_raw_dump_capture.Reset();

    m_menu_srv.Reset();
    m_menu_src = nullptr;

    m_hud_depth_srv.Reset();
    m_hud_depth_src = nullptr;
    m_hud_depth_uscale = 1.0f;
    m_depth_sampled_dir = 1.0f;
    m_depthx_tex.Reset();
    m_depthx_rtv.Reset();
    m_depthx_src_srv.Reset();
    m_depthx_src = nullptr;
    m_depthx_src_msaa = false;
    m_depth_logged_src = nullptr;
    m_depthx_vs.Reset();
    m_depthx_ps.Reset();
    m_depthx_cb.Reset();
    m_anchor_cb.Reset();
    m_hud_mode_effective = 0;

    m_classify_vs.Reset();
    m_classify_ps.Reset();
    m_classify_cb.Reset();
    for (int i = 0; i < 2; ++i) {
        m_hud_mask_tex[i].Reset();
        m_hud_mask_rtv[i].Reset();
        m_hud_mask_srv[i].Reset();
    }
    m_hud_prev_ui.Reset();
    m_hud_prev_srv.Reset();
    m_hud_prev_w = 0;
    m_hud_prev_h = 0;
    m_hud_prev_fmt = DXGI_FORMAT_UNKNOWN;
    m_mask_idx = 0;
    m_hud_prev_valid = false;

    m_huddepth_vs.Reset();
    m_huddepth_ps.Reset();
    m_huddepth_cb.Reset();
    for (int i = 0; i < 2; ++i) {
        m_huddepth_tex[i].Reset();
        m_huddepth_rtv[i].Reset();
        m_huddepth_srv[i].Reset();
    }
    m_huddepth_idx = 0;
    m_huddepth_anchor.reset();

    m_vs.Reset();
    m_ps.Reset();
    m_cb.Reset();
    m_sampler.Reset();
    m_rasterizer.Reset();
    m_blend.Reset();
    m_depth.Reset();

    m_overlay_vs.Reset();
    m_overlay_ps.Reset();
    m_overlay_cb.Reset();
    m_overlay_blend.Reset();

    for (auto& tex : m_depth_staging) {
        tex.Reset();
    }
    m_depth_format = DXGI_FORMAT_UNKNOWN;
    m_depth_roi_w = 0;
    m_depth_frame = 0;
    m_center_ema_uu = -1.0f;
    m_depth_format_warned = false;

    m_coverage_vs.Reset();
    m_coverage_ps.Reset();
    m_coverage_rt.Reset();
    m_coverage_rtv.Reset();
    for (auto& tex : m_coverage_staging) {
        tex.Reset();
    }
    m_coverage_frame = 0;
    m_coverage_ema = 0.0f;

    destroy_leiasr();

    m_screenshot_tex.Reset();
    m_screenshot_rtv.Reset();
    m_screenshot_w = 0;
    m_screenshot_h = 0;
    m_screenshot_fmt = DXGI_FORMAT_UNKNOWN;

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
