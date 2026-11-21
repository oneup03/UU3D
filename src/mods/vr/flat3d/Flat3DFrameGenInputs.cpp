// Per-eye frame generation inputs (Flat3D): camera ring + input-resolve compute
// pass. See Flat3DFrameGenInputs.hpp for the conventions. Compiled by both
// UEVRBackend and tools/ffx-fg-harness: D3D12, Win32 and d3dcompiler only.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

#include <d3dcompiler.h>

#include "Flat3DFrameGenInputs.hpp"

#pragma comment(lib, "d3dcompiler") // runtime shader compilation (D3DCompile)

namespace vrmod::flat3d::framegen {

namespace {

// Camera-only tier. One thread per output pixel:
//   1. point-sample the eye's sub-rectangle of the source depth, flip forward-Z
//      sources, write the normalised reversed-Z depth;
//   2. build the view-space point divided by its forward distance D,
//      h = (x/D, y/D, -1, 1/D) with 1/D = d / near: d = 0 (sky) makes h a
//      direction, so the sky moves with the camera rotation only;
//   3. previous clip = Reproj * h (Reproj = P_prev * inverse(V_prev) * V_cur,
//      built on the CPU in double so no world-space coordinates reach the GPU);
//   4. motion = previous pixel - current pixel (pixels, +y down).
// EXTENSION POINT (tiers 1/2): a velocity / DLSS motion-vector SRV at t1 and a
// mode bit in Flags select an object-motion source here; the camera term below
// stays the base for UE velocity (which only encodes per-object motion).
const char* const g_resolve_hlsl = R"(
Texture2D<float> SrcDepth : register(t0);
RWTexture2D<float> OutDepth : register(u0);
RWTexture2D<float2> OutMotion : register(u1);
cbuffer Constants : register(b0) {
    float4x4 Reproj;
    float4 CurProj;
    float4 SrcRect;
    uint OutW;
    uint OutH;
    float InvNear;
    uint Flags;
};
[numthreads(8, 8, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= OutW || id.y >= OutH) { return; }
    const float2 out_size = float2((float)OutW, (float)OutH);
    const float2 pix = float2(id.xy) + 0.5;
    const float2 uv = pix / out_size;
    const float2 texel = min(floor(uv * SrcRect.zw), SrcRect.zw - 1.0);
    float d = SrcDepth.Load(int3(int2(SrcRect.xy + texel), 0));
    if ((Flags & 1u) == 0u) { d = 1.0 - d; }
    d = saturate(d);
    OutDepth[id.xy] = d;
    float2 mv = float2(0.0, 0.0);
    if ((Flags & 2u) != 0u) {
        const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
        const float4 h = float4((ndc.x + CurProj.z) / CurProj.x, (ndc.y + CurProj.w) / CurProj.y, -1.0, d * InvNear);
        const float4 pc = mul(Reproj, h);
        if (pc.w > 1e-6) {
            const float2 pndc = pc.xy / pc.w;
            const float2 ppix = float2((pndc.x + 1.0) * 0.5, (1.0 - pndc.y) * 0.5) * out_size;
            mv = ppix - pix;
        }
    }
    OutMotion[id.xy] = mv;
}
)";

struct ResolveConstants {
    float reproj[16];   // column-major (HLSL cbuffer default packing)
    float cur_proj[4];  // P00, P11, P20, P21
    float src_rect[4];  // x, y, w, h
    uint32_t out_w;
    uint32_t out_h;
    float inv_near;
    uint32_t flags;     // bit0 reversed-Z source, bit1 previous camera valid
};
static_assert(sizeof(ResolveConstants) == 28 * 4, "root constant count");
constexpr uint32_t kRootConstants = sizeof(ResolveConstants) / 4;

int64_t qpc_now() {
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

double qpc_to_ms(int64_t delta) {
    static const double freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (double)f.QuadPart;
    }();
    return (double)delta * 1000.0 / freq;
}

// Wrap-aware frame ordering (g_frame_count is truncated to 32 bits).
bool frame_newer(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}

// --- double-precision column-major 4x4 helpers -----------------------------------
struct M4d {
    double m[16];
};

M4d to_d(const Mat4& a) {
    M4d r{};
    for (int i = 0; i < 16; ++i) {
        r.m[i] = a.m[i];
    }
    return r;
}

M4d mul(const M4d& a, const M4d& b) {
    M4d r{};
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            double s = 0.0;
            for (int k = 0; k < 4; ++k) {
                s += a.m[k * 4 + row] * b.m[c * 4 + k];
            }
            r.m[c * 4 + row] = s;
        }
    }
    return r;
}

// General 4x4 inverse (cofactor expansion; layout-agnostic).
bool inverse(const M4d& in, M4d& out) {
    const double* m = in.m;
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] -
             m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] +
             m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] -
             m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] +
              m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] +
             m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] -
             m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] +
             m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] -
              m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] -
             m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] +
             m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] -
              m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] +
              m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] +
             m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] -
             m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] +
              m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] -
              m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!(std::fabs(det) > 1e-30)) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        out.m[i] = inv[i] / det;
    }
    return true;
}

void column3(const Mat4& a, int col, float out[3], bool normalize, float sign = 1.0f) {
    double v[3]{a.m[col * 4 + 0], a.m[col * 4 + 1], a.m[col * 4 + 2]};
    double len = 1.0;
    if (normalize) {
        len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (!(len > 1e-12)) {
            len = 1.0;
        }
    }
    for (int i = 0; i < 3; ++i) {
        out[i] = (float)(sign * v[i] / len);
    }
}

// Rotation angle (degrees) between two view_to_world rotations.
double rotation_delta_deg(const Mat4& a, const Mat4& b) {
    float ax[3][3], bx[3][3];
    for (int c = 0; c < 3; ++c) {
        column3(a, c, ax[c], true);
        column3(b, c, bx[c], true);
    }
    // trace(Ra^T Rb) = sum over columns of dot(a_c, b_c)
    double tr = 0.0;
    for (int c = 0; c < 3; ++c) {
        tr += (double)ax[c][0] * bx[c][0] + (double)ax[c][1] * bx[c][1] + (double)ax[c][2] * bx[c][2];
    }
    const double cosv = std::clamp((tr - 1.0) * 0.5, -1.0, 1.0);
    return std::acos(cosv) * 57.29577951308232;
}

// Source depth format handling: the SRV format, and the typeless staging format
// when the resource cannot be read through an SRV directly (typed depth formats
// and DENY_SHADER_RESOURCE).
struct DepthFormat {
    DXGI_FORMAT srv{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT stage{DXGI_FORMAT_UNKNOWN};
    bool needs_copy{false};
};

DepthFormat depth_format_info(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        return {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_TYPELESS, false};
    case DXGI_FORMAT_D32_FLOAT:
        return {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_TYPELESS, true};
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS, false};
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS, true};
    case DXGI_FORMAT_R24G8_TYPELESS:
        return {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS, false};
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS, true};
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_TYPELESS, false};
    case DXGI_FORMAT_D16_UNORM:
        return {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_TYPELESS, true};
    default:
        return {};
    }
}

void transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (r == nullptr || from == to) {
        return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cmd->ResourceBarrier(1, &b);
}

Microsoft::WRL::ComPtr<ID3D12Resource> make_texture(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT f,
                                                    D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                                    const wchar_t* name) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = f;
    rd.SampleDesc.Count = 1;
    rd.Flags = flags;
    Microsoft::WRL::ComPtr<ID3D12Resource> r{};
    if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    r->SetName(name);
    return r;
}

} // namespace

// --- CameraRing -------------------------------------------------------------------

CameraRing& camera_ring() {
    static CameraRing ring{};
    return ring;
}

CameraRecord* CameraRing::upsert(uint32_t frame, int eye) {
    for (uint32_t i = 0; i < kSize; ++i) {
        if (m_used[i] && m_slots[i].frame == frame && m_slots[i].eye == (uint8_t)eye) {
            return &m_slots[i];
        }
    }
    const uint32_t i = m_next;
    m_next = (m_next + 1) % kSize;
    m_slots[i] = CameraRecord{};
    m_slots[i].frame = frame;
    m_slots[i].eye = (uint8_t)eye;
    m_slots[i].qpc = qpc_now();
    m_used[i] = true;
    return &m_slots[i];
}

void CameraRing::push_view(uint32_t frame, int eye, const float* view_to_world16) {
    if (view_to_world16 == nullptr || eye < 0 || eye > 1) {
        return;
    }
    std::scoped_lock lock{m_mtx};
    auto* r = upsert(frame, eye);
    memcpy(r->view_to_world.m, view_to_world16, sizeof(r->view_to_world.m));
    r->parts |= CameraRecord::kViewPart;
}

void CameraRing::push_projection(uint32_t frame, int eye, const float* projection16, float near_m) {
    if (projection16 == nullptr || eye < 0 || eye > 1) {
        return;
    }
    std::scoped_lock lock{m_mtx};
    auto* r = upsert(frame, eye);
    memcpy(r->projection.m, projection16, sizeof(r->projection.m));
    r->near_m = near_m;
    r->parts |= CameraRecord::kProjectionPart;
}

bool CameraRing::find(uint32_t frame, int eye, CameraRecord& out) const {
    std::scoped_lock lock{m_mtx};
    for (uint32_t i = 0; i < kSize; ++i) {
        if (m_used[i] && m_slots[i].frame == frame && m_slots[i].eye == (uint8_t)eye && m_slots[i].complete()) {
            out = m_slots[i];
            return true;
        }
    }
    return false;
}

bool CameraRing::latest(int eye, CameraRecord& out) const {
    std::scoped_lock lock{m_mtx};
    const CameraRecord* best = nullptr;
    for (uint32_t i = 0; i < kSize; ++i) {
        const auto& s = m_slots[i];
        if (m_used[i] && s.eye == (uint8_t)eye && s.complete() && (best == nullptr || frame_newer(s.frame, best->frame))) {
            best = &s;
        }
    }
    if (best == nullptr) {
        return false;
    }
    out = *best;
    return true;
}

void CameraRing::clear() {
    std::scoped_lock lock{m_mtx};
    for (uint32_t i = 0; i < kSize; ++i) {
        m_used[i] = false;
        m_slots[i] = CameraRecord{};
    }
    m_next = 0;
}

// --- InputResolver ----------------------------------------------------------------

InputResolver::~InputResolver() {
    shutdown();
}

void InputResolver::bury(Microsoft::WRL::ComPtr<ID3D12Resource>& r) {
    if (r != nullptr) {
        m_graveyard.emplace_back(m_resolves, std::move(r));
        r.Reset();
    }
}

void InputResolver::collect_graveyard() {
    m_graveyard.erase(std::remove_if(m_graveyard.begin(), m_graveyard.end(),
                                     [&](const auto& it) { return m_resolves - it.first > kDescriptorSets; }),
                      m_graveyard.end());
}

void InputResolver::fail(const char* why) {
    m_status = why;
    if (m_last_fail_logged != why) {
        m_last_fail_logged = why;
        log_message(LogLevel::WARN, "[Flat3D][framegen] input resolve: %s", why);
    }
}

bool InputResolver::init(ID3D12Device* device) {
    std::scoped_lock lock{m_mtx};
    if (m_ready) {
        return true;
    }
    if (m_attempted || device == nullptr) {
        return false;
    }
    m_attempted = true;

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = kRootConstants;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 2;
    rs.pParameters = params;

    Microsoft::WRL::ComPtr<ID3DBlob> rs_blob{}, rs_err{};
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &rs_err)) ||
        FAILED(device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                           IID_PPV_ARGS(&m_root_sig)))) {
        fail("root signature creation failed");
        return false;
    }

    Microsoft::WRL::ComPtr<ID3DBlob> cs{}, err{};
    if (FAILED(D3DCompile(g_resolve_hlsl, strlen(g_resolve_hlsl), "flat3d_framegen_resolve", nullptr, nullptr, "cs_main",
                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err))) {
        log_message(LogLevel::ERR, "[Flat3D][framegen] input resolve shader compile failed: %s",
                    err != nullptr ? (const char*)err->GetBufferPointer() : "?");
        fail("shader compile failed");
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = m_root_sig.Get();
    pso.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_pso)))) {
        fail("compute PSO creation failed");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kDescriptorSets * 3;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_heap)))) {
        fail("descriptor heap creation failed");
        return false;
    }
    m_heap->SetName(L"Flat3D FrameGen inputs heap");
    m_descriptor_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    m_device = device;
    m_ready = true;
    m_status = "ready";
    log_message(LogLevel::INFO, "[Flat3D][framegen] input resolve pass ready (camera-only motion vectors)");
    return true;
}

bool InputResolver::ready() const {
    std::scoped_lock lock{m_mtx};
    return m_ready;
}

const char* InputResolver::status() const {
    std::scoped_lock lock{m_mtx};
    return m_status;
}

void InputResolver::shutdown() {
    std::scoped_lock lock{m_mtx};
    for (auto& e : m_eye) {
        e = EyeState{};
    }
    m_graveyard.clear();
    m_pso.Reset();
    m_root_sig.Reset();
    m_heap.Reset();
    m_device = nullptr;
    m_ready = false;
    m_attempted = false;
    m_status = "not initialised";
    m_last_fail_logged = nullptr;
}

void InputResolver::reset_eye(int eye) {
    std::scoped_lock lock{m_mtx};
    for (int e = 0; e < 2; ++e) {
        if (eye < 0 || eye == e) {
            m_eye[e].have_prev = false;
        }
    }
}

void InputResolver::set_thresholds(const ResolveThresholds& t) {
    std::scoped_lock lock{m_mtx};
    m_thresholds = t;
}

ID3D12Resource* InputResolver::depth_texture(int eye) const {
    std::scoped_lock lock{m_mtx};
    return (eye >= 0 && eye <= 1) ? m_eye[eye].depth_out.Get() : nullptr;
}

ID3D12Resource* InputResolver::motion_texture(int eye) const {
    std::scoped_lock lock{m_mtx};
    return (eye >= 0 && eye <= 1) ? m_eye[eye].mv_out.Get() : nullptr;
}

bool InputResolver::ensure_outputs(EyeState& e, uint32_t w, uint32_t h) {
    if (e.depth_out != nullptr && e.mv_out != nullptr && e.w == w && e.h == h) {
        return true;
    }
    bury(e.depth_out);
    bury(e.mv_out);
    e.w = e.h = 0;
    constexpr auto kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    e.depth_out = make_texture(m_device, w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kRest,
                               L"Flat3D FrameGen depth");
    e.mv_out = make_texture(m_device, w, h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kRest,
                            L"Flat3D FrameGen motion vectors");
    if (e.depth_out == nullptr || e.mv_out == nullptr) {
        e.depth_out.Reset();
        e.mv_out.Reset();
        return false;
    }
    e.w = w;
    e.h = h;
    return true;
}

bool InputResolver::resolve_eye(ID3D12GraphicsCommandList* cmd, int eye, uint32_t frame, const DepthSource& depth,
                                uint32_t out_w, uint32_t out_h, EyeInputs& out) {
    std::scoped_lock lock{m_mtx};
    if (!m_ready) {
        return false;
    }
    if (cmd == nullptr || eye < 0 || eye > 1 || out_w == 0 || out_h == 0 || depth.texture == nullptr) {
        fail("invalid arguments");
        return false;
    }

    CameraRecord cur{};
    if (!camera_ring().find(frame, eye, cur)) {
        fail("no camera record for the frame");
        return false;
    }
    if (!(cur.near_m > 0.0f) || cur.projection.m[0] == 0.0f || cur.projection.m[5] == 0.0f) {
        fail("camera record has no usable projection / near plane");
        return false;
    }

    // --- source depth: format, sub-rectangle, SRV or staging copy
    const auto sdesc = depth.texture->GetDesc();
    const auto fmt = depth_format_info(sdesc.Format);
    if (sdesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sdesc.SampleDesc.Count != 1 ||
        sdesc.DepthOrArraySize != 1 || fmt.srv == DXGI_FORMAT_UNKNOWN) {
        fail("unsupported depth source (format, MSAA or array)");
        return false;
    }
    const bool needs_copy = fmt.needs_copy || (sdesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0;

    const uint32_t src_w = (uint32_t)sdesc.Width;
    const uint32_t src_h = sdesc.Height;
    uint32_t rx = depth.x, ry = depth.y, rw = depth.w, rh = depth.h;
    if (rw == 0 || rh == 0) {
        rx = ry = 0;
        rw = src_w;
        rh = src_h;
    }
    if (rx >= src_w || ry >= src_h) {
        fail("depth sub-rectangle outside the source");
        return false;
    }
    rw = std::min(rw, src_w - rx);
    rh = std::min(rh, src_h - ry);

    auto& e = m_eye[eye];
    collect_graveyard();
    if (!ensure_outputs(e, out_w, out_h)) {
        fail("output texture creation failed");
        return false;
    }

    if (needs_copy) {
        const bool stage_ok = e.stage != nullptr && [&] {
            const auto d = e.stage->GetDesc();
            return d.Width == sdesc.Width && d.Height == sdesc.Height && d.Format == fmt.stage;
        }();
        if (!stage_ok) {
            bury(e.stage);
            e.stage = make_texture(m_device, src_w, src_h, fmt.stage, D3D12_RESOURCE_FLAG_NONE,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"Flat3D FrameGen depth staging");
            if (e.stage == nullptr) {
                fail("depth staging texture creation failed");
                return false;
            }
        }
    }

    // --- camera terms (double precision, camera-relative)
    const bool have_prev = e.have_prev;
    const CameraRecord& prev = have_prev ? e.prev : cur;

    M4d prev_world_to_view{};
    if (!inverse(to_d(prev.view_to_world), prev_world_to_view)) {
        fail("previous camera matrix is singular");
        return false;
    }
    const M4d reproj = mul(to_d(prev.projection), mul(prev_world_to_view, to_d(cur.view_to_world)));

    ResolveConstants k{};
    for (int i = 0; i < 16; ++i) {
        k.reproj[i] = (float)reproj.m[i];
    }
    k.cur_proj[0] = cur.projection.m[0];      // [0][0]
    k.cur_proj[1] = cur.projection.m[5];      // [1][1]
    k.cur_proj[2] = cur.projection.m[2 * 4];  // [2][0]
    k.cur_proj[3] = cur.projection.m[2 * 4 + 1]; // [2][1]
    k.src_rect[0] = (float)rx;
    k.src_rect[1] = (float)ry;
    k.src_rect[2] = (float)rw;
    k.src_rect[3] = (float)rh;
    k.out_w = out_w;
    k.out_h = out_h;
    k.inv_near = 1.0f / cur.near_m;
    k.flags = (depth.reversed_z ? 1u : 0u) | (have_prev ? 2u : 0u);

    // Camera cut / jump: reset hint (the motion is still computed).
    bool jumped = false;
    if (have_prev) {
        const double dx = (double)cur.view_to_world.m[12] - prev.view_to_world.m[12];
        const double dy = (double)cur.view_to_world.m[13] - prev.view_to_world.m[13];
        const double dz = (double)cur.view_to_world.m[14] - prev.view_to_world.m[14];
        const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        const double rot = rotation_delta_deg(prev.view_to_world, cur.view_to_world);
        const double fov_ratio = std::fabs((double)cur.projection.m[5] / (double)prev.projection.m[5]);
        jumped = dist > m_thresholds.max_translation_m || rot > m_thresholds.max_rotation_deg ||
                 fov_ratio > m_thresholds.max_fov_ratio || fov_ratio < 1.0 / m_thresholds.max_fov_ratio;
    }

    // --- descriptors (rotating set)
    const uint32_t set = m_set;
    m_set = (m_set + 1) % kDescriptorSets;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)set * 3 * m_descriptor_size;
    gpu.ptr += (UINT64)set * 3 * m_descriptor_size;

    ID3D12Resource* const srv_res = needs_copy ? e.stage.Get() : depth.texture;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = fmt.srv;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MostDetailedMip = 0;
    srv.Texture2D.MipLevels = 1;
    srv.Texture2D.PlaneSlice = 0; // depth plane of the planar depth-stencil formats
    m_device->CreateShaderResourceView(srv_res, &srv, cpu);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu;
    cpu1.ptr += m_descriptor_size;
    m_device->CreateUnorderedAccessView(e.depth_out.Get(), nullptr, &uav, cpu1);
    uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu2 = cpu1;
    cpu2.ptr += m_descriptor_size;
    m_device->CreateUnorderedAccessView(e.mv_out.Get(), nullptr, &uav, cpu2);

    // --- record
    constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES src_used = depth.state;
    if (needs_copy) {
        transition(cmd, depth.texture, depth.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(cmd, e.stage.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyResource(e.stage.Get(), depth.texture);
        transition(cmd, e.stage.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
        transition(cmd, depth.texture, D3D12_RESOURCE_STATE_COPY_SOURCE, depth.state);
    } else if ((depth.state & kRead) == 0) {
        src_used = kRead;
        transition(cmd, depth.texture, depth.state, kRead);
    }

    D3D12_RESOURCE_BARRIER to_uav[2]{};
    for (int i = 0; i < 2; ++i) {
        to_uav[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_uav[i].Transition.pResource = i == 0 ? e.depth_out.Get() : e.mv_out.Get();
        to_uav[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_uav[i].Transition.StateBefore = kRead;
        to_uav[i].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    cmd->ResourceBarrier(2, to_uav);

    ID3D12DescriptorHeap* heaps[] = {m_heap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(m_root_sig.Get());
    cmd->SetPipelineState(m_pso.Get());
    cmd->SetComputeRoot32BitConstants(0, kRootConstants, &k, 0);
    cmd->SetComputeRootDescriptorTable(1, gpu);
    cmd->Dispatch((out_w + 7) / 8, (out_h + 7) / 8, 1);

    D3D12_RESOURCE_BARRIER back[2]{to_uav[0], to_uav[1]};
    for (auto& b : back) {
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    }
    cmd->ResourceBarrier(2, back);
    if (!needs_copy) {
        transition(cmd, depth.texture, src_used, depth.state);
    }

    // --- outputs
    out = EyeInputs{};
    out.depth = e.depth_out.Get();
    out.depth_state = kRead;
    out.motion_vectors = e.mv_out.Get();
    out.motion_vectors_state = kRead;
    out.motion_vector_scale[0] = 1.0f;
    out.motion_vector_scale[1] = 1.0f;
    out.render_width = out_w;
    out.render_height = out_h;
    out.camera_near = cur.near_m;
    out.camera_far = std::max(cur.near_m * 100000.0f, 1000.0f);
    out.fov_vertical = 2.0f * std::atan(1.0f / std::fabs(cur.projection.m[5]));
    out.view_space_to_meters = 1.0f;
    const double dt = have_prev ? qpc_to_ms(cur.qpc - prev.qpc) : 0.0;
    out.frame_time_delta_ms = (dt >= 1.0 && dt <= 200.0) ? (float)dt : (1000.0f / 60.0f);
    column3(cur.view_to_world, 3, out.camera_position, false);
    column3(cur.view_to_world, 0, out.camera_right, true);
    column3(cur.view_to_world, 1, out.camera_up, true);
    column3(cur.view_to_world, 2, out.camera_forward, true, -1.0f); // RH: the camera looks down -z
    out.reset_hint = !have_prev || jumped;
    out.tier = MotionTier::CAMERA_ONLY;
    out.frame = frame;

    e.prev = cur;
    e.have_prev = true;
    m_resolves++;
    m_status = "ready";
    m_last_fail_logged = nullptr;
    return true;
}

} // namespace vrmod::flat3d::framegen
