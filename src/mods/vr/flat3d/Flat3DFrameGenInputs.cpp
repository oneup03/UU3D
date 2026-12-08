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

// Input resolve. One thread per output pixel:
//   1. point-sample the eye's sub-rectangle of the source depth, flip forward-Z
//      sources, write the normalised reversed-Z depth;
//   2. camera term: build the view-space point divided by its forward distance
//      D, h = (x/D, y/D, -1, 1/D) with 1/D = d / near: d = 0 (sky) makes h a
//      direction, so the sky moves with the camera rotation only; previous
//      clip = Reproj * h (Reproj = P_prev * inverse(V_prev) * V_cur, built on
//      the CPU in double so no world-space coordinates reach the GPU); camera
//      motion = previous pixel - current pixel (pixels, +y down);
//   3. tier 1 (Flags bit2): the DLSS vector of the point-sampled render-res
//      texel, raw * scale = previous - current in render pixels, scaled to the
//      output size. Tier 2 (bit3): UE's encoded velocity; a written texel
//      (x > 0) decodes to V = NDC current - previous (y up) -> previous -
//      current pixels (y down), an unwritten one keeps the camera term;
//   4. a game vector g combines with the camera term c as c + span * (g - c)
//      (object span, see the header; span 1 = g itself). Non-finite or
//      absurd game vectors keep the camera term.
const char* const g_resolve_hlsl = R"(
Texture2D<float> SrcDepth : register(t0);
Texture2D<float4> SrcMotion : register(t1);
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
    float4 MvRect;
    float4 MvParams;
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
    float2 cam = float2(0.0, 0.0);
    if ((Flags & 2u) != 0u) {
        const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
        const float4 h = float4((ndc.x + CurProj.z) / CurProj.x, (ndc.y + CurProj.w) / CurProj.y, -1.0, d * InvNear);
        const float4 pc = mul(Reproj, h);
        if (pc.w > 1e-6) {
            const float2 pndc = pc.xy / pc.w;
            const float2 ppix = float2((pndc.x + 1.0) * 0.5, (1.0 - pndc.y) * 0.5) * out_size;
            cam = ppix - pix;
        }
    }
    float2 mv = cam;
    if ((Flags & 12u) != 0u) {
        const float2 mt = min(floor(uv * MvRect.zw), MvRect.zw - 1.0);
        const float4 s = SrcMotion.Load(int3(int2(MvRect.xy + mt), 0));
        float2 game = float2(0.0, 0.0);
        bool have = false;
        if ((Flags & 4u) != 0u) {
            game = s.xy * MvParams.xy * (out_size / MvRect.zw);
            have = true;
        } else if (s.x > 0.0) {
            const float inv = 1.0 / (0.499 * 0.5);
            const float2 v = s.xy * inv - (32767.0 / 65535.0) * inv;
            game = float2(-v.x, v.y) * 0.5 * out_size;
            have = true;
        }
        if (have && all(abs(game) < out_size * 4.0)) {
            mv = ((Flags & 2u) != 0u) ? cam + MvParams.z * (game - cam) : game;
        }
    }
    OutMotion[id.xy] = mv;
}
)";

// Other-eye object motion (InputResolver::borrow_object_motion). One thread per
// pixel of the destination eye (the one without motion vectors of its own):
//   1. its own camera term, exactly as the resolve pass builds it (rows x, y, w
//      of that eye's Reproj);
//   2. the surface point in the source eye's view of the same frame (Cross);
//      depth there = d / w' (scaled by the near planes' ratio); the source eye
//      sees the point when its resolved depth at that texel agrees within
//      DepthTol (relative) - otherwise another surface covers it there;
//   3. the source eye's object motion at that texel = its resolved vector minus
//      its own camera term (its Reproj on its own depth); a vector of at least
//      MinObject px (and above the half-float rounding of the stored vector) is
//      added to the destination's camera term.
const char* const g_borrow_hlsl = R"(
Texture2D<float> DstDepth : register(t0);
Texture2D<float> SrcDepth : register(t1);
Texture2D<float2> SrcMotion : register(t2);
RWTexture2D<float2> OutMotion : register(u0);
cbuffer Constants : register(b0) {
    float4 DstRx;
    float4 DstRy;
    float4 DstRw;
    float4 SrcRx;
    float4 SrcRy;
    float4 SrcRw;
    float4 CrossRx;
    float4 CrossRy;
    float4 CrossRw;
    float4 DstProj;
    float4 SrcProj;
    uint Width;
    uint Height;
    float DstInvNear;
    float SrcInvNear;
    float DepthTol;
    float MinObject;
    uint Pad0;
    uint Pad1;
};
float4 view_h(float2 uv, float4 proj, float inv_d) {
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return float4((ndc.x + proj.z) / proj.x, (ndc.y + proj.w) / proj.y, -1.0, inv_d);
}
bool to_pixels(float4 rx, float4 ry, float4 rw, float4 h, float2 size, out float2 p, out float w) {
    w = dot(rw, h);
    p = float2(0.0, 0.0);
    if (!(w > 1e-6)) { return false; }
    const float2 ndc = float2(dot(rx, h), dot(ry, h)) / w;
    p = float2((ndc.x + 1.0) * 0.5, (1.0 - ndc.y) * 0.5) * size;
    return true;
}
[numthreads(8, 8, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Width || id.y >= Height) { return; }
    const float2 size = float2((float)Width, (float)Height);
    const float2 pix = float2(id.xy) + 0.5;
    const float d = saturate(DstDepth.Load(int3(id.xy, 0)));
    const float4 h = view_h(pix / size, DstProj, d * DstInvNear);
    float2 prev;
    float pw;
    float2 mv = float2(0.0, 0.0);
    if (to_pixels(DstRx, DstRy, DstRw, h, size, prev, pw)) { mv = prev - pix; }
    float2 spix;
    float cw;
    if (to_pixels(CrossRx, CrossRy, CrossRw, h, size, spix, cw) && all(spix >= 0.0) && all(spix < size)) {
        const int2 st = int2(floor(spix));
        const float ds = saturate(SrcDepth.Load(int3(st, 0)));
        const float expect = saturate(d / cw * (DstInvNear / SrcInvNear));
        if (abs(ds - expect) <= DepthTol * max(ds, expect) + 1e-7) {
            const float2 sm = SrcMotion.Load(int3(st, 0));
            const float2 sc = float2(st) + 0.5;
            const float4 hs = view_h(sc / size, SrcProj, ds * SrcInvNear);
            float2 sprev;
            float sw;
            if (to_pixels(SrcRx, SrcRy, SrcRw, hs, size, sprev, sw)) {
                const float2 obj = sm - (sprev - sc);
                const float2 floor_px = max(MinObject, abs(sm) * 0.002);
                if (any(abs(obj) >= floor_px) && all(abs(obj) < size * 4.0)) { mv += obj; }
            }
        }
    }
    OutMotion[id.xy] = mv;
}
)";

// Reprojected eye depth (Native Stereo Fix left eye): see DepthReprojector.
//   cs_clear: Splat = 0 (no sample).
//   cs_splat: one thread per SOURCE texel of the source eye; h as in the resolve
//     pass, previous-camera clip = Reproj * h with Reproj = P_dst * inverse(V_dst) *
//     V_src (both cameras of this frame); depth in the destination view = d / w'
//     (sky stays 0). Covers the destination pixel centres within +-0.55 px of the
//     reprojected centre on its row; nearest wins: InterlockedMax of asuint(d) + 1
//     (reversed-Z: larger = nearer; asuint is monotonic for d >= 0; 0 = no sample).
//   cs_fill: a pixel with a sample keeps it; a hole takes the FARTHER (smaller d) of
//     the nearest samples left and right on its row within Search px, or the one
//     side found, or 0 (sky).
const char* const g_reproject_hlsl = R"(
Texture2D<float> SrcDepth : register(t0);
RWTexture2D<uint> Splat : register(u0);
RWTexture2D<float> OutDepth : register(u1);
cbuffer Constants : register(b0) {
    float4x4 Reproj;
    float4 SrcProj;
    uint Width;
    uint Height;
    float InvNear;
    uint Search;
};
[numthreads(8, 8, 1)]
void cs_clear(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Width || id.y >= Height) { return; }
    Splat[id.xy] = 0u;
}
[numthreads(8, 8, 1)]
void cs_splat(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Width || id.y >= Height) { return; }
    const float2 size = float2((float)Width, (float)Height);
    const float2 uv = (float2(id.xy) + 0.5) / size;
    const float d = saturate(SrcDepth.Load(int3(id.xy, 0)));
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const float4 h = float4((ndc.x + SrcProj.z) / SrcProj.x, (ndc.y + SrcProj.w) / SrcProj.y, -1.0, d * InvNear);
    const float4 pc = mul(Reproj, h);
    if (!(pc.w > 1e-6)) { return; }
    const float2 pndc = pc.xy / pc.w;
    const float2 dst = float2((pndc.x + 1.0) * 0.5, (1.0 - pndc.y) * 0.5) * size;
    if (!(dst.y >= 0.0 && dst.y < size.y)) { return; }
    const int y = (int)floor(dst.y);
    const int x0 = max((int)ceil(dst.x - 1.05), 0);
    const int x1 = min((int)floor(dst.x + 0.05), (int)Width - 1);
    const uint v = asuint(saturate(d / pc.w)) + 1u;
    for (int x = x0; x <= x1; ++x) {
        uint prev;
        InterlockedMax(Splat[int2(x, y)], v, prev);
    }
}
[numthreads(8, 8, 1)]
void cs_fill(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Width || id.y >= Height) { return; }
    const uint v = Splat[id.xy];
    float d = 0.0;
    if (v != 0u) {
        d = asfloat(v - 1u);
    } else {
        float left = -1.0;
        float right = -1.0;
        [loop] for (uint i = 1u; i <= Search && i <= id.x; ++i) {
            const uint s = Splat[uint2(id.x - i, id.y)];
            if (s != 0u) { left = asfloat(s - 1u); break; }
        }
        [loop] for (uint j = 1u; j <= Search && id.x + j < Width; ++j) {
            const uint s = Splat[uint2(id.x + j, id.y)];
            if (s != 0u) { right = asfloat(s - 1u); break; }
        }
        if (left >= 0.0 && right >= 0.0) { d = min(left, right); }
        else if (left >= 0.0) { d = left; }
        else if (right >= 0.0) { d = right; }
    }
    OutDepth[id.xy] = d;
}
)";

struct ReprojectConstants {
    float reproj[16];  // column-major (HLSL cbuffer default packing)
    float src_proj[4]; // P00, P11, P20, P21 of the source eye
    uint32_t w;
    uint32_t h;
    float inv_near;
    uint32_t search;
};
static_assert(sizeof(ReprojectConstants) == 24 * 4, "root constant count");
constexpr uint32_t kReprojectRootConstants = sizeof(ReprojectConstants) / 4;

struct ResolveConstants {
    float reproj[16];   // column-major (HLSL cbuffer default packing)
    float cur_proj[4];  // P00, P11, P20, P21
    float src_rect[4];  // x, y, w, h
    uint32_t out_w;
    uint32_t out_h;
    float inv_near;
    uint32_t flags;     // bit0 reversed-Z source, bit1 previous camera valid, bit2 DLSS tier, bit3 UE velocity tier
    float mv_rect[4];   // motion source region x, y, w, h (texels)
    float mv_params[4]; // DLSS scale x, y; object span; unused
};
static_assert(sizeof(ResolveConstants) == 36 * 4, "root constant count");
constexpr uint32_t kRootConstants = sizeof(ResolveConstants) / 4;

struct BorrowConstants {
    float dst_r[3][4];   // rows x, y, w of the destination eye's Reproj (previous clip from its current h)
    float src_r[3][4];   // the same of the source eye
    float cross_r[3][4]; // rows x, y, w of P_src * inverse(V_src) * V_dst (same frame)
    float dst_proj[4];   // P00, P11, P20, P21
    float src_proj[4];
    uint32_t w;
    uint32_t h;
    float dst_inv_near;
    float src_inv_near;
    float depth_tol;
    float min_object;
    uint32_t pad[2];
};
static_assert(sizeof(BorrowConstants) == 52 * 4, "root constant count");
constexpr uint32_t kBorrowRootConstants = sizeof(BorrowConstants) / 4;

// Rows x, y and w of a column-major 4x4 (m[col * 4 + row]).
template <typename T>
void rows_xyw(const T* m, float out[3][4]) {
    static constexpr int kRows[3]{0, 1, 3};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r][c] = (float)m[c * 4 + kRows[r]];
        }
    }
}

// SRV format of a motion source (float = DLSS vectors, unorm = UE velocity).
DXGI_FORMAT motion_srv_format(DXGI_FORMAT f, bool unorm) {
    switch (f) {
    case DXGI_FORMAT_R16G16_FLOAT:
        return unorm ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_TYPELESS:
        return unorm ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return unorm ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return unorm ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R16G16_UNORM:
        return unorm ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return unorm ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return unorm ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

std::atomic<uint64_t> g_present_serial{1};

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

// --- present serial ---------------------------------------------------------------

uint64_t present_serial() {
    return g_present_serial.load(std::memory_order_acquire);
}

void advance_present_serial() {
    g_present_serial.fetch_add(1, std::memory_order_acq_rel);
}

// --- MotionRing -------------------------------------------------------------------

MotionRing& dlss_mv_ring() {
    static MotionRing ring{"dlss", false};
    return ring;
}

MotionRing& velocity_ring() {
    static MotionRing ring{"ue-velocity", true};
    return ring;
}

bool MotionRing::capture(ID3D12GraphicsCommandList* cmd, ID3D12Resource* src, D3D12_RESOURCE_STATES src_state,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t frame, const float scale[2], int view,
                         bool keep_first) {
    if (cmd == nullptr || src == nullptr || w == 0 || h == 0) {
        return false;
    }
    const int8_t view_key = (int8_t)(view < 0 ? -1 : (view > 1 ? 1 : view));

    const auto sd = src->GetDesc();
    const DXGI_FORMAT srv = motion_srv_format(sd.Format, m_unorm);
    const char* refusal = nullptr;
    if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sd.SampleDesc.Count != 1 || sd.DepthOrArraySize != 1) {
        refusal = "not a single-sample 2D texture";
    } else if (srv == DXGI_FORMAT_UNKNOWN) {
        refusal = "unsupported format";
    } else if ((uint64_t)x + w > sd.Width || (uint64_t)y + h > sd.Height) {
        refusal = "region outside the texture";
    } else if (cmd->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && cmd->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        refusal = "not a direct / compute command list";
    }

    std::scoped_lock lock{m_mtx};

    if (refusal != nullptr) {
        ++m_stats.refused;
        m_stats.last_refusal = refusal;
        m_stats.last_refused_format = sd.Format;
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D12Device> dev{};
    if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&dev))) || dev == nullptr) {
        ++m_stats.refused;
        m_stats.last_refusal = "no device";
        return false;
    }

    const uint64_t serial = present_serial();

    // Same (frame, serial, view) again (the target was transitioned twice this
    // frame): overwrite, the later copy is the more complete one (keep_first: the
    // first one is the wanted one, nothing is recorded). Otherwise the oldest slot.
    Slot* slot = nullptr;
    for (auto& s : m_slots) {
        if (s.valid && s.cap.frame == frame && s.cap.serial == serial && s.cap.view == view_key) {
            slot = &s;
            break;
        }
    }
    if (slot != nullptr && keep_first) {
        return false;
    }
    if (slot == nullptr) {
        slot = &m_slots[0];
        for (auto& s : m_slots) {
            if (!s.valid) {
                slot = &s;
                break;
            }
            if (s.seq < slot->seq) {
                slot = &s;
            }
        }
    }

    // A capture after the slot texture was replaced may still be read by a
    // frame in flight: replaced textures stay alive for a few rounds of the ring.
    ++m_seq;
    m_graveyard.erase(std::remove_if(m_graveyard.begin(), m_graveyard.end(),
                                     [&](const auto& it) { return m_seq - it.first > kSlots * 4; }),
                      m_graveyard.end());

    constexpr auto kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (slot->tex == nullptr || slot->format != sd.Format || slot->alloc_w < w || slot->alloc_h < h) {
        if (slot->tex != nullptr) {
            m_graveyard.emplace_back(m_seq, std::move(slot->tex));
            slot->tex.Reset();
        }
        const uint32_t aw = std::max(w, slot->format == sd.Format ? slot->alloc_w : 0u);
        const uint32_t ah = std::max(h, slot->format == sd.Format ? slot->alloc_h : 0u);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = aw;
        rd.Height = ah;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = sd.Format;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, kRest, nullptr,
                                                IID_PPV_ARGS(&slot->tex)))) {
            slot->tex.Reset();
            slot->valid = false;
            ++m_stats.refused;
            m_stats.last_refusal = "copy texture creation failed";
            return false;
        }
        slot->tex->SetName(m_unorm ? L"Flat3D FrameGen UE velocity copy" : L"Flat3D FrameGen DLSS motion copy");
        slot->format = sd.Format;
        slot->alloc_w = aw;
        slot->alloc_h = ah;
    }

    D3D12_RESOURCE_BARRIER b[2]{};
    for (auto& it : b) {
        it.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        it.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    b[0].Transition.pResource = src;
    b[0].Transition.StateBefore = src_state;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource = slot->tex.Get();
    b[1].Transition.StateBefore = kRest;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    const bool src_needs = src_state != D3D12_RESOURCE_STATE_COPY_SOURCE;
    cmd->ResourceBarrier(src_needs ? 2 : 1, src_needs ? b : b + 1);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = slot->tex.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = src;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    D3D12_BOX box{x, y, 0, x + w, y + h, 1};
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &from, &box);

    for (auto& it : b) {
        std::swap(it.Transition.StateBefore, it.Transition.StateAfter);
    }
    cmd->ResourceBarrier(src_needs ? 2 : 1, src_needs ? b : b + 1);

    slot->cap.texture = slot->tex;
    slot->cap.state = kRest;
    slot->cap.srv_format = srv;
    slot->cap.source_format = sd.Format;
    slot->cap.w = w;
    slot->cap.h = h;
    slot->cap.scale[0] = scale != nullptr ? scale[0] : 1.0f;
    slot->cap.scale[1] = scale != nullptr ? scale[1] : 1.0f;
    slot->cap.frame = frame;
    slot->cap.serial = serial;
    slot->cap.view = view_key;
    slot->valid = true;
    slot->seq = m_seq;

    ++m_stats.captures;
    m_stats.last_frame = frame;
    m_stats.last_serial = serial;
    return true;
}

bool MotionRing::find(uint32_t frame, MotionCapture& out, int view) const {
    std::scoped_lock lock{m_mtx};
    const uint64_t serial = present_serial();
    const Slot* best = nullptr;
    for (const auto& s : m_slots) {
        if (s.valid && s.tex != nullptr && s.cap.frame == frame && s.cap.serial == serial &&
            (view < 0 || s.cap.view == (int8_t)view) && (best == nullptr || s.seq > best->seq)) {
            best = &s;
        }
    }
    if (best == nullptr) {
        return false;
    }
    out = best->cap;
    return true;
}

bool MotionRing::has(uint32_t frame, int view) const {
    MotionCapture unused{};
    return find(frame, unused, view);
}

MotionRing::Stats MotionRing::stats() const {
    std::scoped_lock lock{m_mtx};
    return m_stats;
}

void MotionRing::trim(uint64_t serial_now) {
    std::scoped_lock lock{m_mtx};
    if (m_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const bool idle = m_stats.last_serial == 0 || serial_now - m_stats.last_serial > 600;
    if (!idle) {
        return;
    }
    bool any = !m_graveyard.empty();
    for (auto& s : m_slots) {
        any = any || s.tex != nullptr;
        s = Slot{};
    }
    m_graveyard.clear();
    if (any) {
        log_message(LogLevel::INFO, "[Flat3D][framegen] released the idle %s motion copies", m_tag);
    }
}

// --- DlssDepthPairRing (Native Stereo Fix, left eye source b) ----------------------

DlssDepthPairRing& dlss_depth_pairs() {
    static DlssDepthPairRing ring{};
    return ring;
}

uint32_t DlssDepthPairRing::capture(ID3D12GraphicsCommandList* cmd, ID3D12Resource* src,
                                    D3D12_RESOURCE_STATES src_state, const uint32_t rect[4], uint32_t frame) {
    std::scoped_lock lock{m_mtx};
    ++m_stats.evaluates;
    m_last_serial = present_serial();
    const auto t = m_book.on_evaluate(frame);
    if (!t.copy()) {
        return t.ordinal; // a third evaluate: the frame has no pair, nothing to copy
    }

    const char* refusal = nullptr;
    D3D12_RESOURCE_DESC sd{};
    Microsoft::WRL::ComPtr<ID3D12Device> dev{};
    if (cmd == nullptr || src == nullptr) {
        refusal = "no command list or depth";
    } else {
        sd = src->GetDesc();
        if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sd.SampleDesc.Count != 1 || sd.DepthOrArraySize != 1 ||
            sd.MipLevels != 1 || sd.Width == 0 || sd.Height == 0 ||
            (sd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
            refusal = "not a single-sample, single-mip, shader-readable 2D depth";
        } else if (cmd->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && cmd->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            refusal = "not a direct / compute command list";
        } else if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&dev))) || dev == nullptr) {
            refusal = "no device";
        }
    }
    if (refusal != nullptr) {
        ++m_stats.refused;
        m_stats.last_refusal = refusal;
        m_book.on_copied(t, false);
        return t.ordinal;
    }

    // A replaced copy may still be read by a frame in flight: kept for a while.
    ++m_seq;
    m_graveyard.erase(std::remove_if(m_graveyard.begin(), m_graveyard.end(),
                                     [&](const auto& it) { return m_seq - it.first > EvaluatePairBook::kSlots * 8; }),
                      m_graveyard.end());

    constexpr auto kRest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto& slot = m_slots[t.slot];
    auto& tex = slot.tex[t.ordinal];
    if (tex != nullptr) {
        const auto cur = tex->GetDesc();
        if (cur.Width != sd.Width || cur.Height != sd.Height || cur.Format != sd.Format) {
            m_graveyard.emplace_back(m_seq, std::move(tex));
            tex.Reset();
        }
    }
    if (tex == nullptr) {
        // A plain shader-readable copy (CopyResource needs the same format and
        // extent; depth-stencil resources are copied whole).
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        auto rd = sd;
        rd.Flags &= ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
                      D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
        rd.Alignment = 0;
        if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, kRest, nullptr, IID_PPV_ARGS(&tex)))) {
            tex.Reset();
            ++m_stats.refused;
            m_stats.last_refusal = "copy texture creation failed";
            m_book.on_copied(t, false);
            return t.ordinal;
        }
        tex->SetName(t.ordinal == 0 ? L"Flat3D FrameGen NSF DLSS depth (first evaluate)"
                                    : L"Flat3D FrameGen NSF DLSS depth (second evaluate)");
    }

    D3D12_RESOURCE_BARRIER b[2]{};
    for (auto& it : b) {
        it.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        it.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    b[0].Transition.pResource = src;
    b[0].Transition.StateBefore = src_state;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource = tex.Get();
    b[1].Transition.StateBefore = kRest;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    const bool src_needs = src_state != D3D12_RESOURCE_STATE_COPY_SOURCE;
    cmd->ResourceBarrier(src_needs ? 2 : 1, src_needs ? b : b + 1);
    cmd->CopyResource(tex.Get(), src);
    for (auto& it : b) {
        std::swap(it.Transition.StateBefore, it.Transition.StateAfter);
    }
    cmd->ResourceBarrier(src_needs ? 2 : 1, src_needs ? b : b + 1);

    for (int i = 0; i < 4; ++i) {
        slot.rect[t.ordinal][i] = rect != nullptr ? rect[i] : 0u;
    }
    ++m_stats.copies;
    m_book.on_copied(t, true);
    return t.ordinal;
}

bool DlssDepthPairRing::find(uint32_t frame, DepthPair& out) const {
    std::scoped_lock lock{m_mtx};
    const int s = m_book.pair_slot(frame);
    if (s < 0 || m_slots[s].tex[0] == nullptr || m_slots[s].tex[1] == nullptr) {
        return false;
    }
    out = DepthPair{};
    for (int e = 0; e < 2; ++e) {
        out.depth[e] = m_slots[s].tex[e];
        for (int i = 0; i < 4; ++i) {
            out.rect[e][i] = m_slots[s].rect[e][i];
        }
    }
    out.frame = frame;
    return true;
}

uint32_t DlssDepthPairRing::evaluates(uint32_t frame) const {
    std::scoped_lock lock{m_mtx};
    return m_book.count(frame);
}

DlssDepthPairRing::Stats DlssDepthPairRing::stats() const {
    std::scoped_lock lock{m_mtx};
    return m_stats;
}

void DlssDepthPairRing::trim(uint64_t serial_now) {
    std::scoped_lock lock{m_mtx};
    if (m_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (m_last_serial != 0 && serial_now - m_last_serial <= 600) {
        return;
    }
    bool any = !m_graveyard.empty();
    for (auto& s : m_slots) {
        any = any || s.tex[0] != nullptr || s.tex[1] != nullptr;
        s = Slot{};
    }
    m_graveyard.clear();
    m_book.clear();
    if (any) {
        log_message(LogLevel::INFO, "[Flat3D][framegen] released the idle NSF DLSS depth copies");
    }
}

// --- VelocityHarvest --------------------------------------------------------------

VelocityHarvest& velocity_harvest() {
    static VelocityHarvest harvest{};
    return harvest;
}

void VelocityHarvest::configure(const Config& c) {
    {
        std::scoped_lock lock{m_mtx};
        m_cfg = c;
    }
    m_enabled.store(c.enabled && c.target_w != 0 && c.target_h != 0, std::memory_order_relaxed);
}

VelocityHarvest::Census VelocityHarvest::census() const {
    std::scoped_lock lock{m_mtx};
    return m_census;
}

void VelocityHarvest::on_barriers(ID3D12GraphicsCommandList* cmd, uint32_t count,
                                  const D3D12_RESOURCE_BARRIER* barriers, uint32_t frame) {
    if (!enabled() || cmd == nullptr || barriers == nullptr) {
        return;
    }

    constexpr auto kNpsr = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& b = barriers[i];
        // States first (no COM call): UE's velocity target leaves the velocity
        // pass as a render target (or a pixel+compute read state) for a compute
        // read. Split barriers are skipped: the resource is not usable until END.
        if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || b.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE ||
            b.Transition.pResource == nullptr) {
            continue;
        }
        const auto before = b.Transition.StateBefore;
        const auto after = b.Transition.StateAfter;
        if ((after & kNpsr) != kNpsr || before == after ||
            (before != D3D12_RESOURCE_STATE_RENDER_TARGET && before != D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE) ||
            (b.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && b.Transition.Subresource != 0)) {
            continue;
        }

        const auto desc = b.Transition.pResource->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            (desc.Format != DXGI_FORMAT_R16G16B16A16_UNORM && desc.Format != DXGI_FORMAT_R16G16_UNORM) ||
            desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1 || desc.Height == 0) {
            continue;
        }

        Config cfg{};
        bool log_it = false;
        {
            std::scoped_lock lock{m_mtx};
            cfg = m_cfg;
            ++m_census.format_matches;
        }
        if (cfg.target_w == 0 || cfg.target_h == 0) {
            continue;
        }

        // The engine stereo target's aspect (any screen percentage).
        const double ta = (double)cfg.target_w / (double)cfg.target_h;
        const double va = (double)desc.Width / (double)desc.Height;
        const bool aspect_ok = std::fabs(va - ta) <= 0.02 * ta;
        const bool scale_ok = desc.Height >= cfg.target_h / 5 && (double)desc.Height <= (double)cfg.target_h * 1.02;
        const bool match = aspect_ok && scale_ok;
        // Native Stereo: both views side by side, copied whole (the present side
        // crops each eye's half). AFR family: the view in the left half.
        const uint32_t vw = (cfg.eyes_in_target == 2 && !cfg.both_views) ? (uint32_t)(desc.Width / 2)
                                                                         : (uint32_t)desc.Width;
        const uint32_t vh = desc.Height;

        bool other_resource = false;
        bool already_first = false;
        int view = -1;
        {
            std::scoped_lock lock{m_mtx};
            // One velocity target per frame: the first one matched this frame
            // (UE's velocity pass ends early in the frame). A later transition of
            // the SAME target re-captures it (the more complete copy); another
            // same-shaped target in that frame (a post-process buffer) is ignored.
            // two_passes (Native Stereo Fix): the first match is the primary
            // pass (view 0, left eye); the next transition with the same shape
            // and state pair is the capture pass's velocity (view 1, right eye),
            // on the same pooled target or another one; later ones are ignored.
            const uint64_t serial = present_serial();
            const bool same_frame = m_frame_valid && m_frame == frame && m_frame_serial == serial;
            const uint64_t shape = ((uint64_t)desc.Width << 44) ^ ((uint64_t)desc.Height << 28) ^
                                   ((uint64_t)desc.Format << 20) ^ ((uint64_t)before << 10) ^ (uint64_t)after;
            if (match && same_frame && cfg.two_passes) {
                if (m_frame_passes == 1 && shape == m_frame_shape) {
                    m_frame_passes = 2;
                    view = 1;
                } else if (m_frame_resource != b.Transition.pResource) {
                    other_resource = true;
                    ++m_census.other_targets;
                } else {
                    already_first = true;
                }
            } else if (match && same_frame && m_frame_resource != b.Transition.pResource) {
                other_resource = true;
                ++m_census.other_targets;
            } else if (match) {
                m_frame_valid = true;
                m_frame = frame;
                m_frame_serial = serial;
                m_frame_resource = b.Transition.pResource;
                m_frame_passes = 1;
                m_frame_shape = shape;
                view = cfg.two_passes ? 0 : -1;
            }
            if (match) {
                ++m_census.extent_matches;
                m_census.last_match_w = (uint32_t)desc.Width;
                m_census.last_match_h = desc.Height;
                m_census.last_match_format = desc.Format;
            } else {
                m_census.last_reject_w = (uint32_t)desc.Width;
                m_census.last_reject_h = desc.Height;
                m_census.last_reject_format = desc.Format;
            }
            // Census: each distinct candidate shape / state pair / outcome once
            // (16 lines at most), so a log shows what this game transitions.
            const uint64_t key = ((uint64_t)desc.Width << 40) ^ ((uint64_t)desc.Height << 24) ^
                                 ((uint64_t)desc.Format << 16) ^ ((uint64_t)before << 8) ^ (uint64_t)after ^
                                 (match ? (other_resource ? 0x2ull : already_first ? 0x3ull : 0x1ull) << 62 : 0ull) ^
                                 (view == 1 ? 1ull << 61 : 0ull);
            if (m_logged < kCensusLines &&
                std::find(m_logged_keys, m_logged_keys + m_logged, key) == m_logged_keys + m_logged) {
                m_logged_keys[m_logged++] = key;
                log_it = true;
            }
        }
        if (log_it) {
            log_message(LogLevel::INFO,
                        "[Flat3D][framegen] velocity census: %ux%u fmt=%u before=0x%x after=0x%x target=%ux%u eyes=%u -> %s",
                        (uint32_t)desc.Width, desc.Height, (uint32_t)desc.Format, (uint32_t)before, (uint32_t)after,
                        cfg.target_w, cfg.target_h, (uint32_t)cfg.eyes_in_target,
                        !match            ? (!aspect_ok ? "rejected (aspect)" : "rejected (size)")
                        : other_resource  ? "ignored (another target already captured this frame)"
                        : already_first   ? "ignored (both scene passes of the frame already captured)"
                        : view == 1       ? "captured (second scene pass - right eye)"
                        : view == 0       ? "captured (first scene pass - left eye)"
                        : cfg.both_views  ? "captured (both views copied)"
                                          : "captured (view region copied)");
        }
        if (!match || vw == 0 || other_resource || already_first) {
            continue;
        }

        const float one[2]{1.0f, 1.0f};
        velocity_ring().capture(cmd, b.Transition.pResource, after, 0, 0, vw, vh, frame, one, view, cfg.two_passes);
    }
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
    ranges[0].NumDescriptors = 2; // t0 depth, t1 motion source (null descriptor for the camera tier)
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 2;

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

    // The other-eye object motion pass (borrow_object_motion). Optional: a
    // failure here only leaves that pass off.
    {
        D3D12_DESCRIPTOR_RANGE br[2]{};
        br[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        br[0].NumDescriptors = 3; // t0 dst depth, t1 source depth, t2 source motion
        br[0].BaseShaderRegister = 0;
        br[0].OffsetInDescriptorsFromTableStart = 0;
        br[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        br[1].NumDescriptors = 1; // u0 dst motion
        br[1].BaseShaderRegister = 0;
        br[1].OffsetInDescriptorsFromTableStart = 3;
        D3D12_ROOT_PARAMETER bp[2]{};
        bp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        bp[0].Constants.ShaderRegister = 0;
        bp[0].Constants.Num32BitValues = kBorrowRootConstants;
        bp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        bp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        bp[1].DescriptorTable.NumDescriptorRanges = 2;
        bp[1].DescriptorTable.pDescriptorRanges = br;
        bp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC brs{};
        brs.NumParameters = 2;
        brs.pParameters = bp;
        Microsoft::WRL::ComPtr<ID3DBlob> b_blob{}, b_err{}, b_cs{};
        m_borrow_status = "pass unavailable (root signature, shader or PSO creation failed)";
        if (FAILED(D3D12SerializeRootSignature(&brs, D3D_ROOT_SIGNATURE_VERSION_1, &b_blob, &b_err)) ||
            FAILED(device->CreateRootSignature(0, b_blob->GetBufferPointer(), b_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&m_borrow_root_sig)))) {
            log_message(LogLevel::WARN, "[Flat3D][framegen] other-eye motion pass: root signature creation failed");
        } else if (FAILED(D3DCompile(g_borrow_hlsl, strlen(g_borrow_hlsl), "flat3d_framegen_borrow", nullptr, nullptr,
                                     "cs_main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b_cs, &b_err))) {
            log_message(LogLevel::WARN, "[Flat3D][framegen] other-eye motion pass: shader compile failed: %s",
                        b_err != nullptr ? (const char*)b_err->GetBufferPointer() : "?");
        } else {
            D3D12_COMPUTE_PIPELINE_STATE_DESC bpso{};
            bpso.pRootSignature = m_borrow_root_sig.Get();
            bpso.CS = {b_cs->GetBufferPointer(), b_cs->GetBufferSize()};
            if (FAILED(device->CreateComputePipelineState(&bpso, IID_PPV_ARGS(&m_borrow_pso)))) {
                log_message(LogLevel::WARN, "[Flat3D][framegen] other-eye motion pass: compute PSO creation failed");
            } else {
                m_borrow_status = "not used yet";
            }
        }
        if (m_borrow_pso == nullptr) {
            m_borrow_root_sig.Reset();
        }
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kDescriptorSets * kDescriptorsPerSet;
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
    log_message(LogLevel::INFO,
                "[Flat3D][framegen] input resolve pass ready (motion vector tiers: DLSS, UE velocity, camera)");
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
    m_borrow_pso.Reset();
    m_borrow_root_sig.Reset();
    m_borrow_status = "not used yet";
    m_heap.Reset();
    m_device = nullptr;
    m_ready = false;
    m_attempted = false;
    m_status = "not initialised";
    m_last_fail_logged = nullptr;
}

const char* InputResolver::borrow_status() const {
    std::scoped_lock lock{m_mtx};
    return m_borrow_status;
}

void InputResolver::reset_eye(int eye) {
    std::scoped_lock lock{m_mtx};
    for (int e = 0; e < 2; ++e) {
        if (eye < 0 || eye == e) {
            m_eye[e].have_prev = false;
            m_eye[e].prev_speed_mps = -1.0;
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
                                uint32_t out_w, uint32_t out_h, EyeInputs& out, const MotionInput* motion) {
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

    // --- motion source (tiers 1 / 2); anything unusable falls back to the camera tier
    MotionTier tier = MotionTier::CAMERA_ONLY;
    const char* motion_note = nullptr;
    if (motion != nullptr && motion->tier != MotionTier::CAMERA_ONLY) {
        if (motion->texture == nullptr || motion->w == 0 || motion->h == 0 ||
            motion->srv_format == DXGI_FORMAT_UNKNOWN) {
            motion_note = "motion source unusable (missing texture / region / format), camera tier used";
        } else {
            const auto md = motion->texture->GetDesc();
            if ((uint64_t)motion->x + motion->w > md.Width || (uint64_t)motion->y + motion->h > md.Height) {
                motion_note = "motion source region outside its texture, camera tier used";
            } else if (!(std::isfinite(motion->scale[0]) && std::isfinite(motion->scale[1]) &&
                         std::isfinite(motion->object_span))) {
                motion_note = "motion source scale not finite, camera tier used";
            } else {
                tier = motion->tier;
            }
        }
    }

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
    k.flags = (depth.reversed_z ? 1u : 0u) | (have_prev ? 2u : 0u) |
              (tier == MotionTier::DLSS_INPUTS ? 4u : 0u) | (tier == MotionTier::UE_VELOCITY ? 8u : 0u);
    if (tier != MotionTier::CAMERA_ONLY) {
        k.mv_rect[0] = (float)motion->x;
        k.mv_rect[1] = (float)motion->y;
        k.mv_rect[2] = (float)motion->w;
        k.mv_rect[3] = (float)motion->h;
        k.mv_params[0] = motion->scale[0];
        k.mv_params[1] = motion->scale[1];
        k.mv_params[2] = motion->object_span;
    } else {
        k.mv_rect[2] = 1.0f;
        k.mv_rect[3] = 1.0f;
        k.mv_params[2] = 1.0f;
    }

    // Camera cut / jump: reset hint (the motion is still computed).
    bool jumped = false;
    if (have_prev) {
        const double dx = (double)cur.view_to_world.m[12] - prev.view_to_world.m[12];
        const double dy = (double)cur.view_to_world.m[13] - prev.view_to_world.m[13];
        const double dz = (double)cur.view_to_world.m[14] - prev.view_to_world.m[14];
        const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        const double rot = rotation_delta_deg(prev.view_to_world, cur.view_to_world);
        const double fov_ratio = std::fabs((double)cur.projection.m[5] / (double)prev.projection.m[5]);
        // Translation: a cut only when out of line with the recent camera
        // speed (fast steady motion is not one). The frame time is the
        // eye's own (two engine frames under Alternating).
        const double step_ms = qpc_to_ms(cur.qpc - prev.qpc);
        const bool step_timed = step_ms >= 1.0 && step_ms <= 1000.0;
        jumped = translation_is_cut(dist, step_timed ? step_ms : 0.0, e.prev_speed_mps,
                                    m_thresholds.max_translation_m) ||
                 rot > m_thresholds.max_rotation_deg || fov_ratio > m_thresholds.max_fov_ratio ||
                 fov_ratio < 1.0 / m_thresholds.max_fov_ratio;
        e.prev_speed_mps = step_timed ? dist / (step_ms / 1000.0) : -1.0;
    }

    // --- descriptors (rotating set)
    const uint32_t set = m_set;
    m_set = (m_set + 1) % kDescriptorSets;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)set * kDescriptorsPerSet * m_descriptor_size;
    gpu.ptr += (UINT64)set * kDescriptorsPerSet * m_descriptor_size;
    const auto at = [&](uint32_t i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
        h.ptr += (SIZE_T)i * m_descriptor_size;
        return h;
    };

    ID3D12Resource* const srv_res = needs_copy ? e.stage.Get() : depth.texture;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = fmt.srv;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MostDetailedMip = 0;
    srv.Texture2D.MipLevels = 1;
    srv.Texture2D.PlaneSlice = 0; // depth plane of the planar depth-stencil formats
    m_device->CreateShaderResourceView(srv_res, &srv, at(0));

    // t1: the motion source, or a null descriptor (never read: the tier bits are clear).
    D3D12_SHADER_RESOURCE_VIEW_DESC msrv = srv;
    msrv.Format = tier != MotionTier::CAMERA_ONLY ? motion->srv_format : DXGI_FORMAT_R16G16_FLOAT;
    m_device->CreateShaderResourceView(tier != MotionTier::CAMERA_ONLY ? motion->texture : nullptr, &msrv, at(1));

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    m_device->CreateUnorderedAccessView(e.depth_out.Get(), nullptr, &uav, at(2));
    uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    m_device->CreateUnorderedAccessView(e.mv_out.Get(), nullptr, &uav, at(3));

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
    const bool motion_transition = tier != MotionTier::CAMERA_ONLY && (motion->state & kRead) == 0;
    if (motion_transition) {
        transition(cmd, motion->texture, motion->state, kRead);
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
    if (motion_transition) {
        transition(cmd, motion->texture, kRead, motion->state);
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
    out.tier = tier;
    out.frame = frame;

    e.last_valid = true;
    e.last_had_prev = have_prev;
    e.last_frame = frame;
    e.last_cam = cur;
    for (int i = 0; i < 16; ++i) {
        e.last_reproj[i] = k.reproj[i];
    }
    e.last_tier = tier;

    e.prev = cur;
    e.have_prev = true;
    m_resolves++;
    if (motion_note != nullptr) {
        fail(motion_note); // status + one log line; the resolve itself succeeded on the camera tier
    } else {
        m_status = "ready";
        m_last_fail_logged = nullptr;
    }
    return true;
}

bool InputResolver::borrow_object_motion(ID3D12GraphicsCommandList* cmd, int dst_eye, uint32_t frame,
                                         EyeInputs& dst_inputs) {
    std::scoped_lock lock{m_mtx};
    if (!m_ready || cmd == nullptr || dst_eye < 0 || dst_eye > 1) {
        return false;
    }
    if (m_borrow_pso == nullptr) {
        return false; // m_borrow_status says why since init()
    }
    auto& dst = m_eye[dst_eye];
    auto& src = m_eye[1 - dst_eye];
    if (!dst.last_valid || !src.last_valid || dst.last_frame != frame || src.last_frame != frame ||
        dst.mv_out == nullptr || dst.depth_out == nullptr || src.mv_out == nullptr || src.depth_out == nullptr) {
        m_borrow_status = "an eye was not resolved for this frame";
        return false;
    }
    if (dst.w != src.w || dst.h != src.h || dst.w == 0 || dst.h == 0) {
        m_borrow_status = "the eyes' input sizes differ";
        return false;
    }
    if (dst.last_tier != MotionTier::CAMERA_ONLY) {
        m_borrow_status = "the eye has motion vectors of its own";
        return false;
    }
    if (src.last_tier == MotionTier::CAMERA_ONLY) {
        m_borrow_status = "the other eye has camera-only vectors too";
        return false;
    }
    if (!dst.last_had_prev || !src.last_had_prev) {
        // First frame after a reset: no camera term to split the object motion
        // from. The eye's dispatch is a reset (it reads no vectors), so nothing
        // is recorded, but the tier is reported as it will be from the next
        // frame on - it must not change one frame after every reset.
        dst_inputs.tier = src.last_tier;
        dst_inputs.motion_from_other_eye = true;
        m_borrow_status = "used (reset frame: nothing to rewrite)";
        return true;
    }

    // The destination eye's surface point in the source eye's view of the same frame.
    M4d src_world_to_view{};
    if (!inverse(to_d(src.last_cam.view_to_world), src_world_to_view)) {
        m_borrow_status = "the other eye's camera matrix is singular";
        return false;
    }
    const M4d cross = mul(to_d(src.last_cam.projection), mul(src_world_to_view, to_d(dst.last_cam.view_to_world)));

    BorrowConstants k{};
    rows_xyw(dst.last_reproj, k.dst_r);
    rows_xyw(src.last_reproj, k.src_r);
    rows_xyw(cross.m, k.cross_r);
    const auto proj4 = [](const CameraRecord& c, float out[4]) {
        out[0] = c.projection.m[0];         // [0][0]
        out[1] = c.projection.m[5];         // [1][1]
        out[2] = c.projection.m[2 * 4];     // [2][0]
        out[3] = c.projection.m[2 * 4 + 1]; // [2][1]
    };
    proj4(dst.last_cam, k.dst_proj);
    proj4(src.last_cam, k.src_proj);
    k.w = dst.w;
    k.h = dst.h;
    k.dst_inv_near = 1.0f / dst.last_cam.near_m;
    k.src_inv_near = 1.0f / src.last_cam.near_m;
    k.depth_tol = kBorrowDepthTolerance;
    k.min_object = kBorrowMinObjectPx;

    const uint32_t set = m_set;
    m_set = (m_set + 1) % kDescriptorSets;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)set * kDescriptorsPerSet * m_descriptor_size;
    gpu.ptr += (UINT64)set * kDescriptorsPerSet * m_descriptor_size;
    const auto at = [&](uint32_t i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
        h.ptr += (SIZE_T)i * m_descriptor_size;
        return h;
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    m_device->CreateShaderResourceView(dst.depth_out.Get(), &srv, at(0));
    m_device->CreateShaderResourceView(src.depth_out.Get(), &srv, at(1));
    srv.Format = DXGI_FORMAT_R16G16_FLOAT;
    m_device->CreateShaderResourceView(src.mv_out.Get(), &srv, at(2));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    m_device->CreateUnorderedAccessView(dst.mv_out.Get(), nullptr, &uav, at(3));

    // Every input rests in NON_PIXEL_SHADER_RESOURCE; only the output moves.
    constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    transition(cmd, dst.mv_out.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {m_heap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(m_borrow_root_sig.Get());
    cmd->SetPipelineState(m_borrow_pso.Get());
    cmd->SetComputeRoot32BitConstants(0, kBorrowRootConstants, &k, 0);
    cmd->SetComputeRootDescriptorTable(1, gpu);
    cmd->Dispatch((dst.w + 7) / 8, (dst.h + 7) / 8, 1);
    transition(cmd, dst.mv_out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);

    dst_inputs.tier = src.last_tier;
    dst_inputs.motion_from_other_eye = true;
    m_borrow_status = "used";
    return true;
}

// --- DepthReprojector -------------------------------------------------------------

DepthReprojector::~DepthReprojector() {
    shutdown();
}

void DepthReprojector::fail(const char* why) {
    m_status = why;
    if (m_last_fail_logged != why) {
        m_last_fail_logged = why;
        log_message(LogLevel::WARN, "[Flat3D][framegen] depth reprojection: %s", why);
    }
}

void DepthReprojector::bury(Microsoft::WRL::ComPtr<ID3D12Resource>& r) {
    if (r != nullptr) {
        m_graveyard.emplace_back(m_count, std::move(r));
        r.Reset();
    }
}

bool DepthReprojector::init(ID3D12Device* device) {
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
    ranges[0].NumDescriptors = 1; // t0 source depth
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2; // u0 splat, u1 output depth
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = kReprojectRootConstants;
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

    const auto make_pso = [&](const char* entry, Microsoft::WRL::ComPtr<ID3D12PipelineState>& out) {
        Microsoft::WRL::ComPtr<ID3DBlob> cs{}, err{};
        if (FAILED(D3DCompile(g_reproject_hlsl, strlen(g_reproject_hlsl), "flat3d_framegen_reproject", nullptr, nullptr,
                              entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err))) {
            log_message(LogLevel::ERR, "[Flat3D][framegen] depth reprojection shader %s compile failed: %s", entry,
                        err != nullptr ? (const char*)err->GetBufferPointer() : "?");
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = m_root_sig.Get();
        pso.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        return SUCCEEDED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&out)));
    };
    if (!make_pso("cs_clear", m_clear_pso) || !make_pso("cs_splat", m_splat_pso) || !make_pso("cs_fill", m_fill_pso)) {
        fail("shader compile / compute PSO creation failed");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kDescriptorSets * kDescriptorsPerSet;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_heap)))) {
        fail("descriptor heap creation failed");
        return false;
    }
    m_heap->SetName(L"Flat3D FrameGen reprojected depth heap");
    m_descriptor_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    m_device = device;
    m_ready = true;
    m_status = "ready";
    log_message(LogLevel::INFO, "[Flat3D][framegen] depth reprojection pass ready (one eye's depth reprojected into the "
                                "other eye's view - Native Stereo Fix left eye - holes from the farther neighbour)");
    return true;
}

bool DepthReprojector::ready() const {
    std::scoped_lock lock{m_mtx};
    return m_ready;
}

const char* DepthReprojector::status() const {
    std::scoped_lock lock{m_mtx};
    return m_status;
}

void DepthReprojector::shutdown() {
    std::scoped_lock lock{m_mtx};
    m_splat.Reset();
    m_out.Reset();
    m_w = m_h = 0;
    m_graveyard.clear();
    m_clear_pso.Reset();
    m_splat_pso.Reset();
    m_fill_pso.Reset();
    m_root_sig.Reset();
    m_heap.Reset();
    m_device = nullptr;
    m_ready = false;
    m_attempted = false;
    m_status = "not initialised";
    m_last_fail_logged = nullptr;
}

ID3D12Resource* DepthReprojector::output() const {
    std::scoped_lock lock{m_mtx};
    return m_out.Get();
}

uint64_t DepthReprojector::reprojections() const {
    std::scoped_lock lock{m_mtx};
    return m_count;
}

bool DepthReprojector::ensure_textures(uint32_t w, uint32_t h) {
    if (m_splat != nullptr && m_out != nullptr && m_w == w && m_h == h) {
        return true;
    }
    bury(m_splat);
    bury(m_out);
    m_w = m_h = 0;
    m_splat = make_texture(m_device, w, h, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"Flat3D FrameGen reprojected depth splat");
    m_out = make_texture(m_device, w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"Flat3D FrameGen reprojected depth");
    if (m_splat == nullptr || m_out == nullptr) {
        m_splat.Reset();
        m_out.Reset();
        return false;
    }
    m_w = w;
    m_h = h;
    return true;
}

bool DepthReprojector::reproject(ID3D12GraphicsCommandList* cmd, uint32_t frame, int src_eye, int dst_eye,
                                 ID3D12Resource* src_depth, D3D12_RESOURCE_STATES src_state, uint32_t w, uint32_t h) {
    std::scoped_lock lock{m_mtx};
    if (!m_ready) {
        return false;
    }
    if (cmd == nullptr || src_depth == nullptr || w == 0 || h == 0 || src_eye < 0 || src_eye > 1 || dst_eye < 0 ||
        dst_eye > 1 || src_eye == dst_eye) {
        fail("invalid arguments");
        return false;
    }
    const auto sd = src_depth->GetDesc();
    if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sd.Format != DXGI_FORMAT_R32_FLOAT || sd.Width != w ||
        sd.Height != h) {
        fail("source is not the eye-size R32_FLOAT normalised depth");
        return false;
    }

    CameraRecord src{}, dst{};
    if (!camera_ring().find(frame, src_eye, src)) {
        fail("no camera record of the source eye (NSF: right) for the frame");
        return false;
    }
    if (!camera_ring().find(frame, dst_eye, dst)) {
        fail("no camera record of the target eye (NSF: left) for the frame");
        return false;
    }
    if (!(src.near_m > 0.0f) || src.projection.m[0] == 0.0f || src.projection.m[5] == 0.0f) {
        fail("source eye's camera record has no usable projection / near plane");
        return false;
    }

    M4d dst_world_to_view{};
    if (!inverse(to_d(dst.view_to_world), dst_world_to_view)) {
        fail("target eye's camera matrix is singular");
        return false;
    }
    const M4d reproj = mul(to_d(dst.projection), mul(dst_world_to_view, to_d(src.view_to_world)));

    // Replaced textures stay alive for a few rounds of the descriptor ring.
    m_graveyard.erase(std::remove_if(m_graveyard.begin(), m_graveyard.end(),
                                     [&](const auto& it) { return m_count - it.first > kDescriptorSets; }),
                      m_graveyard.end());
    if (!ensure_textures(w, h)) {
        fail("texture creation failed");
        return false;
    }

    ReprojectConstants k{};
    for (int i = 0; i < 16; ++i) {
        k.reproj[i] = (float)reproj.m[i];
    }
    k.src_proj[0] = src.projection.m[0];
    k.src_proj[1] = src.projection.m[5];
    k.src_proj[2] = src.projection.m[2 * 4];
    k.src_proj[3] = src.projection.m[2 * 4 + 1];
    k.w = w;
    k.h = h;
    k.inv_near = 1.0f / src.near_m;
    k.search = kHoleSearch;

    const uint32_t set = m_set;
    m_set = (m_set + 1) % kDescriptorSets;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)set * kDescriptorsPerSet * m_descriptor_size;
    gpu.ptr += (UINT64)set * kDescriptorsPerSet * m_descriptor_size;
    const auto at = [&](uint32_t i) {
        D3D12_CPU_DESCRIPTOR_HANDLE hnd = cpu;
        hnd.ptr += (SIZE_T)i * m_descriptor_size;
        return hnd;
    };

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    m_device->CreateShaderResourceView(src_depth, &srv, at(0));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R32_UINT;
    m_device->CreateUnorderedAccessView(m_splat.Get(), nullptr, &uav, at(1));
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    m_device->CreateUnorderedAccessView(m_out.Get(), nullptr, &uav, at(2));

    constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const bool src_transition = (src_state & kRead) == 0;
    if (src_transition) {
        transition(cmd, src_depth, src_state, kRead);
    }
    transition(cmd, m_out.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    D3D12_RESOURCE_BARRIER uav_barrier{};
    uav_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav_barrier.UAV.pResource = m_splat.Get();

    ID3D12DescriptorHeap* heaps[] = {m_heap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(m_root_sig.Get());
    cmd->SetComputeRoot32BitConstants(0, kReprojectRootConstants, &k, 0);
    cmd->SetComputeRootDescriptorTable(1, gpu);
    const UINT gx = (w + 7) / 8, gy = (h + 7) / 8;
    // The previous use of the splat (any frame) finished before the clear.
    cmd->ResourceBarrier(1, &uav_barrier);
    cmd->SetPipelineState(m_clear_pso.Get());
    cmd->Dispatch(gx, gy, 1);
    cmd->ResourceBarrier(1, &uav_barrier);
    cmd->SetPipelineState(m_splat_pso.Get());
    cmd->Dispatch(gx, gy, 1);
    cmd->ResourceBarrier(1, &uav_barrier);
    cmd->SetPipelineState(m_fill_pso.Get());
    cmd->Dispatch(gx, gy, 1);

    transition(cmd, m_out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    if (src_transition) {
        transition(cmd, src_depth, kRead, src_state);
    }

    ++m_count;
    m_status = "ready";
    m_last_fail_logged = nullptr;
    return true;
}

} // namespace vrmod::flat3d::framegen
