// ffx_fg_harness - Phase 0 proof for per-eye AMD FSR 3.1 frame generation on
// caller-owned D3D12 textures with no FSR swapchain proxy, two independent
// contexts, no window and no swapchain.
//
// Parent mode (default) runs every test case as a child process, so each case
// gets a clean module list and a fresh D3D12 device, and collects the RESULT
// lines into out/harness_log.txt. Child mode: --child <case>.
//
// The FSR DLLs are loaded by full path with LoadLibraryW and resolved with
// GetProcAddress (no import library), exactly as the UU3D integration will.
// All log text is ASCII.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>
#include <psapi.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "api/include/ffx_api.h"
#include "api/include/ffx_api_types.h"
#include "api/include/dx12/ffx_api_dx12.h"
#include "framegeneration/include/ffx_framegeneration.h"

// mode C: the real UU3D modules (src/mods/vr/flat3d)
#include "Flat3DFrameGen.hpp"
#include "Flat3DFrameGenInputs.hpp"
#include <thread>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

extern "C" {
extern const unsigned ffxh_vt_Dispatch, ffxh_vt_CopyTextureRegion, ffxh_vt_CopyResource, ffxh_vt_SetPipelineState,
    ffxh_vt_ResourceBarrier, ffxh_vt_SetDescriptorHeaps, ffxh_vt_SetComputeRootSignature,
    ffxh_vt_SetGraphicsRootSignature, ffxh_vt_SetComputeRootDescriptorTable, ffxh_vt_SetComputeRootConstantBufferView,
    ffxh_vt_SetComputeRoot32BitConstants, ffxh_vt_ClearUnorderedAccessViewFloat, ffxh_vt_ClearUnorderedAccessViewUint,
    ffxh_vt_OMSetRenderTargets, ffxh_vt_RSSetViewports, ffxh_vt_DiscardResource, ffxh_vt_Barrier;
extern const unsigned ffxh_vt_count[11];
}

// ---------------------------------------------------------------------------------------------
// logging / small utils
// ---------------------------------------------------------------------------------------------
static FILE* g_master_log = nullptr;

static void say(const char* fmt, ...) {
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stdout);
    fflush(stdout);
    if (g_master_log) {
        fputs(buf, g_master_log);
        fflush(g_master_log);
    }
}

static std::string w2a(const std::wstring& w) {
    std::string s;
    s.reserve(w.size());
    for (wchar_t c : w) s.push_back((c >= 32 && c < 127) ? (char)c : '?');
    return s;
}
static std::string w2a(const wchar_t* w) { return w ? w2a(std::wstring(w)) : std::string("(null)"); }
static std::wstring a2w(const std::string& s) { return std::wstring(s.begin(), s.end()); }

static std::wstring norm_path(std::wstring p) {
    std::replace(p.begin(), p.end(), L'/', L'\\');
    return p;
}

static double now_ms() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static std::string file_version(const std::wstring& path) {
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (!size) return "?";
    std::vector<uint8_t> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return "?";
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", (void**)&ffi, &len) || !ffi) return "?";
    char s[64];
    snprintf(s, sizeof(s), "%u.%u.%u.%u", HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
             HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
    return s;
}

static int list_ffx_modules(const char* tag) {
    HMODULE mods[2048];
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) return 0;
    int n = 0;
    for (DWORD i = 0; i < needed / sizeof(HMODULE); ++i) {
        wchar_t p[MAX_PATH * 2];
        if (!GetModuleFileNameW(mods[i], p, MAX_PATH * 2)) continue;
        std::wstring ps(p), low(p);
        for (auto& c : low) c = (wchar_t)towlower(c);
        if (low.find(L"amd_fidelityfx") == std::wstring::npos) continue;
        say("  [modules %s] %p %s (FileVersion %s)\n", tag, (void*)mods[i], w2a(ps).c_str(), file_version(ps).c_str());
        ++n;
    }
    if (!n) say("  [modules %s] no amd_fidelityfx module loaded\n", tag);
    return n;
}

static std::string module_path(HMODULE m) {
    if (!m) return "(null)";
    wchar_t p[MAX_PATH * 2];
    if (!GetModuleFileNameW(m, p, MAX_PATH * 2)) return "?";
    return w2a(p);
}

// ---------------------------------------------------------------------------------------------
// options
// ---------------------------------------------------------------------------------------------
struct Options {
    std::wstring dll_dir;
    std::wstring out_dir;
    std::wstring decoy_dir;
    std::wstring self_exe;
    bool debug_layer = false;
    std::string child;
    std::string only;
};
static Options g_opt;

// ---------------------------------------------------------------------------------------------
// ffx function table (resolved from a module with GetProcAddress)
// ---------------------------------------------------------------------------------------------
struct Ffx {
    HMODULE mod = nullptr;
    PfnFfxCreateContext CreateContext = nullptr;
    PfnFfxDestroyContext DestroyContext = nullptr;
    PfnFfxConfigure Configure = nullptr;
    PfnFfxQuery Query = nullptr;
    PfnFfxDispatch Dispatch = nullptr;
    bool resolve(HMODULE m) {
        mod = m;
        if (!m) return false;
        CreateContext = (PfnFfxCreateContext)GetProcAddress(m, "ffxCreateContext");
        DestroyContext = (PfnFfxDestroyContext)GetProcAddress(m, "ffxDestroyContext");
        Configure = (PfnFfxConfigure)GetProcAddress(m, "ffxConfigure");
        Query = (PfnFfxQuery)GetProcAddress(m, "ffxQuery");
        Dispatch = (PfnFfxDispatch)GetProcAddress(m, "ffxDispatch");
        say("  resolved exports from %s: create=%p destroy=%p configure=%p query=%p dispatch=%p\n",
             module_path(m).c_str(), (void*)CreateContext, (void*)DestroyContext, (void*)Configure, (void*)Query,
             (void*)Dispatch);
        return CreateContext && DestroyContext && Configure && Query && Dispatch;
    }
};

static std::map<std::string, int> g_ffx_msg_seen;
static int g_ffx_msg_errors = 0, g_ffx_msg_warnings = 0;
static void ffx_message_cb(uint32_t type, const wchar_t* message) {
    std::string s = w2a(message);
    if (type == FFX_API_MESSAGE_TYPE_ERROR) ++g_ffx_msg_errors; else ++g_ffx_msg_warnings;
    int& n = g_ffx_msg_seen[s];
    if (n++ < 2) say("  [ffx-msg] %s: %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "ERROR" : "WARNING", s.c_str());
}

// ---------------------------------------------------------------------------------------------
// D3D12 device without window / swapchain
// ---------------------------------------------------------------------------------------------
struct Gpu {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> ca;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12InfoQueue> iq;
    HANDLE ev = nullptr;
    UINT64 fv = 0;
    UINT64 ts_freq = 0;
    int dbg_errors = 0, dbg_warnings = 0;
    std::map<int, int> dbg_seen;
    bool removed = false;

    bool init(bool debug) {
        if (debug) {
            ComPtr<ID3D12Debug> d;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) {
                d->EnableDebugLayer();
                say("  D3D12 debug layer enabled\n");
            } else {
                say("  D3D12 debug layer NOT available\n");
            }
        }
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
        if (FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
            return false;
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        LARGE_INTEGER umd{};
        std::string drv = "?";
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
            char b[64];
            snprintf(b, sizeof(b), "%u.%u.%u.%u", HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart),
                     LOWORD(umd.LowPart));
            drv = b;
        }
        say("  adapter: %s vendor=0x%04x device=0x%04x vram=%llu MB umd=%s\n", w2a(ad.Description).c_str(), ad.VendorId,
             ad.DeviceId, (unsigned long long)(ad.DedicatedVideoMemory >> 20), drv.c_str());
        HRESULT hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
        if (FAILED(hr)) {
            say("  D3D12CreateDevice failed hr=0x%08x\n", (unsigned)hr);
            return false;
        }
        if (debug && SUCCEEDED(dev.As(&iq))) {
            iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE);
            iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return false;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)))) return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), nullptr, IID_PPV_ARGS(&cl))))
            return false;
        cl->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        q->GetTimestampFrequency(&ts_freq);
        return true;
    }

    void begin() {
        ca->Reset();
        cl->Reset(ca.Get(), nullptr);
    }

    bool submit_wait(const char* tag) {
        HRESULT hr = cl->Close();
        if (FAILED(hr)) say("  [%s] command list Close failed hr=0x%08x\n", tag, (unsigned)hr);
        ID3D12CommandList* lists[] = {cl.Get()};
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence.Get(), ++fv);
        fence->SetEventOnCompletion(fv, ev);
        DWORD w = WaitForSingleObject(ev, 30000);
        HRESULT rr = dev->GetDeviceRemovedReason();
        if (w != WAIT_OBJECT_0 || FAILED(rr)) {
            say("  [%s] GPU wait=%lu device_removed_reason=0x%08x\n", tag, w, (unsigned)rr);
            removed = true;
            return false;
        }
        return true;
    }

    void drain(const char* tag) {
        if (!iq) return;
        UINT64 n = iq->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = (D3D12_MESSAGE*)buf.data();
            if (FAILED(iq->GetMessage(i, m, &len))) continue;
            if (m->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue;
            const char* sev = m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION"
                              : m->Severity == D3D12_MESSAGE_SEVERITY_ERROR    ? "ERROR"
                                                                               : "WARNING";
            if (m->Severity == D3D12_MESSAGE_SEVERITY_WARNING) ++dbg_warnings; else ++dbg_errors;
            int& seen = dbg_seen[(int)m->ID];
            if (seen++ < 2) say("  [d3d12-debug %s] %s id=%d %s\n", tag, sev, (int)m->ID, m->pDescription);
        }
        iq->ClearStoredMessages();
    }

    UINT64 local_usage() {
        ComPtr<IDXGIAdapter3> a3;
        if (FAILED(adapter.As(&a3))) return 0;
        DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
        if (FAILED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) return 0;
        return mi.CurrentUsage;
    }

    void print_caps() {
        D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
        dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o));
        D3D_SHADER_MODEL models[] = {D3D_SHADER_MODEL_6_7, D3D_SHADER_MODEL_6_6, D3D_SHADER_MODEL_6_5,
                                     D3D_SHADER_MODEL_6_4, D3D_SHADER_MODEL_6_2, D3D_SHADER_MODEL_6_0};
        D3D_SHADER_MODEL sm_found = D3D_SHADER_MODEL_5_1;
        for (auto m : models) {
            D3D12_FEATURE_DATA_SHADER_MODEL sm{m};
            if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
                sm_found = sm.HighestShaderModel;
                break;
            }
        }
        say("  caps: TypedUAVLoadAdditionalFormats=%d highest_shader_model=0x%x\n", (int)o.TypedUAVLoadAdditionalFormats,
             (unsigned)sm_found);
        DXGI_FORMAT fmts[] = {DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
                              DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT};
        const char* names[] = {"R16G16B16A16_UNORM", "R8G8B8A8_UNORM", "B8G8R8A8_UNORM", "R10G10B10A2_UNORM",
                               "R16G16B16A16_FLOAT", "R11G11B10_FLOAT"};
        for (int i = 0; i < 6; ++i) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT fsup{fmts[i]};
            dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fsup, sizeof(fsup));
            say("  caps: %-20s uav_typed_load=%d uav_typed_store=%d\n", names[i],
                 (fsup.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) ? 1 : 0,
                 (fsup.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ? 1 : 0);
        }
    }
};

static ComPtr<ID3D12Resource> make_tex(ID3D12Device* d, UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl,
                                       D3D12_RESOURCE_STATES st, HRESULT* phr = nullptr) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = f;
    rd.SampleDesc.Count = 1;
    rd.Flags = fl;
    ComPtr<ID3D12Resource> r;
    HRESULT hr = d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
    if (phr) *phr = hr;
    return SUCCEEDED(hr) ? r : nullptr;
}

static ComPtr<ID3D12Resource> make_buf(ID3D12Device* d, UINT64 size, D3D12_HEAP_TYPE ht, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = ht;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
    return r;
}

struct Tracked {
    ID3D12Resource* r = nullptr;
    D3D12_RESOURCE_STATES s = D3D12_RESOURCE_STATE_COMMON;
};
static void transition(ID3D12GraphicsCommandList* cl, Tracked& t, D3D12_RESOURCE_STATES to) {
    if (!t.r || t.s == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = t.r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = t.s;
    b.Transition.StateAfter = to;
    cl->ResourceBarrier(1, &b);
    t.s = to;
}

static D3D12_RESOURCE_STATES d3d_state(uint32_t s) {
    switch (s) {
    case FFX_API_RESOURCE_STATE_COMMON: return D3D12_RESOURCE_STATE_COMMON;
    case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    case FFX_API_RESOURCE_STATE_COMPUTE_READ: return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_PIXEL_READ: return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ:
        return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_COPY_SRC: return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case FFX_API_RESOURCE_STATE_COPY_DEST: return D3D12_RESOURCE_STATE_COPY_DEST;
    case FFX_API_RESOURCE_STATE_GENERIC_READ: return D3D12_RESOURCE_STATE_GENERIC_READ;
    case FFX_API_RESOURCE_STATE_RENDER_TARGET: return D3D12_RESOURCE_STATE_RENDER_TARGET;
    default: return D3D12_RESOURCE_STATE_COMMON;
    }
}
static const char* ffx_state_name(uint32_t s) {
    switch (s) {
    case FFX_API_RESOURCE_STATE_COMMON: return "COMMON";
    case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS: return "UNORDERED_ACCESS";
    case FFX_API_RESOURCE_STATE_COMPUTE_READ: return "COMPUTE_READ";
    case FFX_API_RESOURCE_STATE_PIXEL_READ: return "PIXEL_READ";
    case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ: return "PIXEL_COMPUTE_READ";
    case FFX_API_RESOURCE_STATE_COPY_SRC: return "COPY_SRC";
    case FFX_API_RESOURCE_STATE_COPY_DEST: return "COPY_DEST";
    case FFX_API_RESOURCE_STATE_GENERIC_READ: return "GENERIC_READ";
    case FFX_API_RESOURCE_STATE_RENDER_TARGET: return "RENDER_TARGET";
    default: return "?";
    }
}

static const char* dxgi_name(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "R8G8B8A8_TYPELESS";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "B8G8R8A8_TYPELESS";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return "R10G10B10A2_TYPELESS";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "R16G16B16A16_TYPELESS";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
    case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
    case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_FLOAT";
    default: return "other";
    }
}

// ---------------------------------------------------------------------------------------------
// pixel formats (CPU encode / decode)
// ---------------------------------------------------------------------------------------------
static uint16_t f2h(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    uint32_t ex = (x >> 23) & 0xffu;
    uint32_t man = x & 0x7fffffu;
    if (ex == 0xff) return (uint16_t)(sign | 0x7c00u | (man ? 0x200u : 0u));
    int e = (int)ex - 127 + 15;
    if (e >= 31) return (uint16_t)(sign | 0x7c00u);
    if (e <= 0) {
        if (e < -10) return (uint16_t)sign;
        man |= 0x800000u;
        uint32_t shift = (uint32_t)(14 - e);
        uint32_t hm = man >> shift;
        uint32_t rem = man & ((1u << shift) - 1u);
        uint32_t half = 1u << (shift - 1u);
        if (rem > half || (rem == half && (hm & 1u))) ++hm;
        return (uint16_t)(sign | hm);
    }
    uint32_t hm = man >> 13;
    uint32_t rem = man & 0x1fffu;
    uint32_t h = sign | ((uint32_t)e << 10) | hm;
    if (rem > 0x1000u || (rem == 0x1000u && (hm & 1u))) ++h;
    return (uint16_t)h;
}
static float h2f(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t ex = (h >> 10) & 0x1fu;
    uint32_t man = h & 0x3ffu;
    uint32_t x;
    if (ex == 0) {
        if (man == 0) {
            x = sign;
        } else {
            int e = -1;
            do {
                ++e;
                man <<= 1;
            } while (!(man & 0x400u));
            man &= 0x3ffu;
            x = sign | ((uint32_t)(127 - 15 - e) << 23) | (man << 13);
        }
    } else if (ex == 31) {
        x = sign | 0x7f800000u | (man << 13);
    } else {
        x = sign | ((ex + 127 - 15) << 23) | (man << 13);
    }
    float f;
    memcpy(&f, &x, 4);
    return f;
}
static uint32_t small_float_pack(float v, int mbits) {
    if (!(v > 0.f)) return 0;
    int ex;
    float m = frexpf(v, &ex);
    int E = ex - 1 + 15;
    uint32_t mmax = (1u << mbits) - 1u;
    if (E <= 0) {
        uint32_t mant = (uint32_t)lroundf(v / ldexpf(1.f, -14) * (float)(1u << mbits));
        if (mant > mmax) return (1u << mbits);
        return mant;
    }
    uint32_t mant = (uint32_t)lroundf((2.f * m - 1.f) * (float)(1u << mbits));
    if (mant > mmax) {
        mant = 0;
        ++E;
    }
    if (E >= 31) {
        E = 30;
        mant = mmax;
    }
    return ((uint32_t)E << mbits) | mant;
}
static float small_float_unpack(uint32_t v, int mbits) {
    uint32_t E = (v >> mbits) & 0x1fu, m = v & ((1u << mbits) - 1u);
    if (E == 0) return ldexpf((float)m / (float)(1u << mbits), -14);
    if (E == 31) return m ? NAN : INFINITY;
    return ldexpf(1.f + (float)m / (float)(1u << mbits), (int)E - 15);
}

enum class Enc { RGBA8, BGRA8, RGB10A2, RGBA16F, R11G11B10F };
struct ColorFmt {
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    Enc enc = Enc::RGBA8;
    UINT bpp = 4;
};
static bool color_fmt_info(DXGI_FORMAT f, ColorFmt& o) {
    o.dxgi = f;
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: o.enc = Enc::RGBA8; o.bpp = 4; return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: o.enc = Enc::BGRA8; o.bpp = 4; return true;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: o.enc = Enc::RGB10A2; o.bpp = 4; return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: o.enc = Enc::RGBA16F; o.bpp = 8; return true;
    case DXGI_FORMAT_R11G11B10_FLOAT: o.enc = Enc::R11G11B10F; o.bpp = 4; return true;
    default: return false;
    }
}
static inline float clamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }
static inline uint8_t q8(float v) { return (uint8_t)lroundf(clamp01(v) * 255.f); }
static void encode_px(Enc e, const float* c, uint8_t* d) {
    switch (e) {
    case Enc::RGBA8: d[0] = q8(c[0]); d[1] = q8(c[1]); d[2] = q8(c[2]); d[3] = q8(c[3]); break;
    case Enc::BGRA8: d[0] = q8(c[2]); d[1] = q8(c[1]); d[2] = q8(c[0]); d[3] = q8(c[3]); break;
    case Enc::RGB10A2: {
        uint32_t r = (uint32_t)lroundf(clamp01(c[0]) * 1023.f), g = (uint32_t)lroundf(clamp01(c[1]) * 1023.f),
                 b = (uint32_t)lroundf(clamp01(c[2]) * 1023.f), a = (uint32_t)lroundf(clamp01(c[3]) * 3.f);
        uint32_t v = r | (g << 10) | (b << 20) | (a << 30);
        memcpy(d, &v, 4);
        break;
    }
    case Enc::RGBA16F: {
        uint16_t h[4] = {f2h(c[0]), f2h(c[1]), f2h(c[2]), f2h(c[3])};
        memcpy(d, h, 8);
        break;
    }
    case Enc::R11G11B10F: {
        uint32_t v = small_float_pack(c[0], 6) | (small_float_pack(c[1], 6) << 11) | (small_float_pack(c[2], 5) << 22);
        memcpy(d, &v, 4);
        break;
    }
    }
}
static void decode_px(Enc e, const uint8_t* s, float* c) {
    switch (e) {
    case Enc::RGBA8: c[0] = s[0] / 255.f; c[1] = s[1] / 255.f; c[2] = s[2] / 255.f; c[3] = s[3] / 255.f; break;
    case Enc::BGRA8: c[0] = s[2] / 255.f; c[1] = s[1] / 255.f; c[2] = s[0] / 255.f; c[3] = s[3] / 255.f; break;
    case Enc::RGB10A2: {
        uint32_t v;
        memcpy(&v, s, 4);
        c[0] = (v & 1023u) / 1023.f;
        c[1] = ((v >> 10) & 1023u) / 1023.f;
        c[2] = ((v >> 20) & 1023u) / 1023.f;
        c[3] = (v >> 30) / 3.f;
        break;
    }
    case Enc::RGBA16F: {
        uint16_t h[4];
        memcpy(h, s, 8);
        for (int i = 0; i < 4; ++i) c[i] = h2f(h[i]);
        break;
    }
    case Enc::R11G11B10F: {
        uint32_t v;
        memcpy(&v, s, 4);
        c[0] = small_float_unpack(v & 0x7ffu, 6);
        c[1] = small_float_unpack((v >> 11) & 0x7ffu, 6);
        c[2] = small_float_unpack((v >> 22) & 0x3ffu, 5);
        c[3] = 1.f;
        break;
    }
    }
}

static bool write_bmp(const std::wstring& path, int w, int h, const std::function<void(int, int, float*)>& px) {
    int row_bytes = (w * 3 + 3) & ~3;
    std::vector<uint8_t> row((size_t)row_bytes, 0);
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    BITMAPFILEHEADER bf{};
    BITMAPINFOHEADER bi{};
    bf.bfType = 0x4D42;
    bf.bfOffBits = sizeof(bf) + sizeof(bi);
    bf.bfSize = bf.bfOffBits + (DWORD)row_bytes * (DWORD)h;
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = h;
    bi.biPlanes = 1;
    bi.biBitCount = 24;
    bi.biCompression = BI_RGB;
    bi.biSizeImage = (DWORD)row_bytes * (DWORD)h;
    fwrite(&bf, sizeof(bf), 1, f);
    fwrite(&bi, sizeof(bi), 1, f);
    for (int y = h - 1; y >= 0; --y) {
        for (int x = 0; x < w; ++x) {
            float c[4] = {0, 0, 0, 1};
            px(x, y, c);
            row[(size_t)x * 3 + 0] = q8(c[2]);
            row[(size_t)x * 3 + 1] = q8(c[1]);
            row[(size_t)x * 3 + 2] = q8(c[0]);
        }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
    return true;
}

// ---------------------------------------------------------------------------------------------
// synthetic per-eye scene. Time is in half-frame units (t2): real frame f is t2 = 2f, the
// ideal midpoint between f-1 and f is t2 = 2f-1. All motion is an integer number of pixels per
// half frame, so the ideal midpoint frame is exactly defined.
//   eye 0: magenta square moving right 24*s px/frame, static background (static camera)
//   eye 1: yellow square moving 6*s right + 16*s down per frame, background panning 8*s px/frame
// ---------------------------------------------------------------------------------------------
static inline float hnoise(int a, int b) {
    uint32_t h = (uint32_t)a * 73856093u ^ (uint32_t)b * 19349663u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return ((float)(h & 0xffffu) / 65535.0f) * 2.f - 1.f;
}

struct Scene {
    int W = 0, H = 0, s = 1, S = 160;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int u0 = 32, umax = 0;
    std::vector<float> fu1, fu2, fu3, gv1, gv2, gv3;
    float z_obj = 0.05f, z_bg = 0.002f;

    void init(int w, int h, int frames, float cam_near) {
        W = w;
        H = h;
        s = std::max(1, w / 1920);
        S = (h >= 1080) ? 160 * s : 96;
        x0 = (int)(0.12f * W);
        y0 = (int)(0.40f * H);
        x1 = (int)(0.55f * W);
        y1 = (int)(0.10f * H);
        u0 = 32 * s;  // pattern origin offset so negative pans (t2 < 0) stay in range
        umax = W + 8 * s * (frames + 4) + 64 + u0;
        fu1.resize(umax); fu2.resize(umax); fu3.resize(umax);
        for (int u = 0; u < umax; ++u) {
            fu1[u] = sinf(u * 0.071f);
            fu2[u] = sinf(u * 0.043f + 1.f);
            fu3[u] = cosf(u * 0.029f);
        }
        gv1.resize(H); gv2.resize(H); gv3.resize(H);
        for (int v = 0; v < H; ++v) {
            gv1[v] = sinf(v * 0.057f);
            gv2[v] = cosf(v * 0.033f + 0.5f);
            gv3[v] = sinf(v * 0.081f + 2.f);
        }
        // reversed-Z, infinite far: device z = near / viewZ (UE units: cm)
        z_obj = cam_near / 200.f;  // 2 m
        z_bg = cam_near / 5000.f;  // 50 m
    }
    void obj_pos(int eye, int t2, int& ox, int& oy) const {
        if (eye == 0) {
            ox = x0 + 12 * s * t2;
            oy = y0;
        } else {
            ox = x1 + 3 * s * t2;
            oy = y1 + 8 * s * t2;
        }
    }
    int pan(int eye, int t2) const { return eye == 1 ? 4 * s * t2 : 0; }
    void bg(int u, int v, float* c) const {
        u = std::clamp(u + u0, 0, umax - 1);
        float chk = (((u / 24) + (v / 24)) & 1) ? 1.f : -1.f;
        float n = hnoise(u >> 3, v >> 3);
        c[0] = 0.41f + 0.05f * fu1[u] + 0.04f * gv1[v] + 0.05f * chk + 0.03f * n;
        c[1] = 0.40f + 0.04f * fu2[u] + 0.05f * gv2[v] + 0.03f * chk + 0.03f * n;
        c[2] = 0.42f + 0.03f * fu3[u] - 0.04f * gv3[v] + 0.04f * chk - 0.03f * n;
        c[3] = 1.f;
    }
    bool obj(int eye, int t2, int x, int y, float* c) const {
        int ox, oy;
        obj_pos(eye, t2, ox, oy);
        int lx = x - ox, ly = y - oy;
        if (lx < 0 || ly < 0 || lx >= S || ly >= S) return false;
        if (c) {
            int st1 = ((lx >> 3) + (ly >> 3)) & 1;
            int st2 = ((lx >> 4) ^ (ly >> 4)) & 1;
            if (eye == 0) {
                c[0] = 0.82f + 0.16f * st1;
                c[1] = 0.08f + 0.06f * st2;
                c[2] = 0.50f + 0.12f * st2;
            } else {
                c[0] = 0.84f + 0.14f * st2;
                c[1] = 0.80f + 0.15f * st1;
                c[2] = 0.04f + 0.05f * st2;
            }
            c[3] = 1.f;
        }
        return true;
    }
    void color(int eye, int t2, int x, int y, float* c) const {
        if (!obj(eye, t2, x, y, c)) bg(x + pan(eye, t2), y, c);
    }
    float depth(int eye, int t2, int x, int y) const { return obj(eye, t2, x, y, nullptr) ? z_obj : z_bg; }
    // motion vector (pixels) of the real frame at t2 back to the real frame at t2-2 (current -> previous)
    void mv_px(int eye, int t2, int x, int y, float& mx, float& my) const {
        if (obj(eye, t2, x, y, nullptr)) {
            int ax, ay, bx, by;
            obj_pos(eye, t2, ax, ay);
            obj_pos(eye, t2 - 2, bx, by);
            mx = (float)(bx - ax);
            my = (float)(by - ay);
        } else {
            mx = (float)(pan(eye, t2) - pan(eye, t2 - 2));
            my = 0.f;
        }
    }
    static int classify(const float* c) {
        if (c[1] > 0.9f && c[0] < 0.1f && c[2] < 0.1f) return 3;  // sentinel green
        if (c[0] > 0.7f && c[1] < 0.3f && c[2] > 0.35f && c[2] < 0.75f) return 1;  // eye 0 object
        if (c[0] > 0.7f && c[1] > 0.65f && c[2] < 0.25f) return 2;  // eye 1 object
        return 0;
    }
};

// ---------------------------------------------------------------------------------------------
// command list call counting (per-object vtable swap, only around the ffx calls)
// ---------------------------------------------------------------------------------------------
struct CallCounts {
    int heaps = 0, csig = 0, gsig = 0, pso = 0, barrier_calls = 0, barriers = 0, dispatch = 0, copy_res = 0, copy_tex = 0,
        clear_f = 0, clear_u = 0, cs_table = 0, cs_cbv = 0, cs_32 = 0, om_rt = 0, rs_vp = 0, discard = 0, enh_barrier = 0;
    void* last_heap = nullptr;
    void* last_csig = nullptr;
    void* last_pso = nullptr;
};
namespace hook {
static void** g_orig = nullptr;
static std::vector<void*> g_vt;
static CallCounts g_cc;
template <typename F> static F orig(unsigned idx) { return reinterpret_cast<F>(g_orig[idx]); }
using GCL = ID3D12GraphicsCommandList;
typedef void(STDMETHODCALLTYPE* PFN_SetPso)(GCL*, ID3D12PipelineState*);
typedef void(STDMETHODCALLTYPE* PFN_Barrier)(GCL*, UINT, const D3D12_RESOURCE_BARRIER*);
typedef void(STDMETHODCALLTYPE* PFN_Heaps)(GCL*, UINT, ID3D12DescriptorHeap* const*);
typedef void(STDMETHODCALLTYPE* PFN_RootSig)(GCL*, ID3D12RootSignature*);
typedef void(STDMETHODCALLTYPE* PFN_Dispatch)(GCL*, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_CopyRes)(GCL*, ID3D12Resource*, ID3D12Resource*);
typedef void(STDMETHODCALLTYPE* PFN_CopyTex)(GCL*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                              const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
typedef void(STDMETHODCALLTYPE* PFN_Table)(GCL*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
typedef void(STDMETHODCALLTYPE* PFN_Cbv)(GCL*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
typedef void(STDMETHODCALLTYPE* PFN_32)(GCL*, UINT, UINT, const void*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_ClearF)(GCL*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*,
                                             const FLOAT*, UINT, const D3D12_RECT*);
typedef void(STDMETHODCALLTYPE* PFN_ClearU)(GCL*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*,
                                             const UINT*, UINT, const D3D12_RECT*);
typedef void(STDMETHODCALLTYPE* PFN_OMRT)(GCL*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE*);
typedef void(STDMETHODCALLTYPE* PFN_VP)(GCL*, UINT, const D3D12_VIEWPORT*);
typedef void(STDMETHODCALLTYPE* PFN_Discard)(GCL*, ID3D12Resource*, const D3D12_DISCARD_REGION*);
typedef void(STDMETHODCALLTYPE* PFN_EnhBarrier)(GCL*, UINT32, const void*);

static void STDMETHODCALLTYPE h_pso(GCL* s, ID3D12PipelineState* p) { g_cc.pso++; g_cc.last_pso = p; orig<PFN_SetPso>(ffxh_vt_SetPipelineState)(s, p); }
static void STDMETHODCALLTYPE h_barrier(GCL* s, UINT n, const D3D12_RESOURCE_BARRIER* b) { g_cc.barrier_calls++; g_cc.barriers += (int)n; orig<PFN_Barrier>(ffxh_vt_ResourceBarrier)(s, n, b); }
static void STDMETHODCALLTYPE h_heaps(GCL* s, UINT n, ID3D12DescriptorHeap* const* h) { g_cc.heaps++; g_cc.last_heap = n ? (void*)h[0] : nullptr; orig<PFN_Heaps>(ffxh_vt_SetDescriptorHeaps)(s, n, h); }
static void STDMETHODCALLTYPE h_csig(GCL* s, ID3D12RootSignature* r) { g_cc.csig++; g_cc.last_csig = r; orig<PFN_RootSig>(ffxh_vt_SetComputeRootSignature)(s, r); }
static void STDMETHODCALLTYPE h_gsig(GCL* s, ID3D12RootSignature* r) { g_cc.gsig++; orig<PFN_RootSig>(ffxh_vt_SetGraphicsRootSignature)(s, r); }
static void STDMETHODCALLTYPE h_dispatch(GCL* s, UINT x, UINT y, UINT z) { g_cc.dispatch++; orig<PFN_Dispatch>(ffxh_vt_Dispatch)(s, x, y, z); }
static void STDMETHODCALLTYPE h_copyres(GCL* s, ID3D12Resource* d, ID3D12Resource* r) { g_cc.copy_res++; orig<PFN_CopyRes>(ffxh_vt_CopyResource)(s, d, r); }
static void STDMETHODCALLTYPE h_copytex(GCL* s, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* r, const D3D12_BOX* b) { g_cc.copy_tex++; orig<PFN_CopyTex>(ffxh_vt_CopyTextureRegion)(s, d, x, y, z, r, b); }
static void STDMETHODCALLTYPE h_table(GCL* s, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { g_cc.cs_table++; orig<PFN_Table>(ffxh_vt_SetComputeRootDescriptorTable)(s, i, h); }
static void STDMETHODCALLTYPE h_cbv(GCL* s, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) { g_cc.cs_cbv++; orig<PFN_Cbv>(ffxh_vt_SetComputeRootConstantBufferView)(s, i, a); }
static void STDMETHODCALLTYPE h_32(GCL* s, UINT i, UINT n, const void* d, UINT o) { g_cc.cs_32++; orig<PFN_32>(ffxh_vt_SetComputeRoot32BitConstants)(s, i, n, d, o); }
static void STDMETHODCALLTYPE h_clearf(GCL* s, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const FLOAT* v, UINT n, const D3D12_RECT* rc) { g_cc.clear_f++; orig<PFN_ClearF>(ffxh_vt_ClearUnorderedAccessViewFloat)(s, g, c, r, v, n, rc); }
static void STDMETHODCALLTYPE h_clearu(GCL* s, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const UINT* v, UINT n, const D3D12_RECT* rc) { g_cc.clear_u++; orig<PFN_ClearU>(ffxh_vt_ClearUnorderedAccessViewUint)(s, g, c, r, v, n, rc); }
static void STDMETHODCALLTYPE h_omrt(GCL* s, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* r, BOOL b, const D3D12_CPU_DESCRIPTOR_HANDLE* d) { g_cc.om_rt++; orig<PFN_OMRT>(ffxh_vt_OMSetRenderTargets)(s, n, r, b, d); }
static void STDMETHODCALLTYPE h_vp(GCL* s, UINT n, const D3D12_VIEWPORT* v) { g_cc.rs_vp++; orig<PFN_VP>(ffxh_vt_RSSetViewports)(s, n, v); }
static void STDMETHODCALLTYPE h_discard(GCL* s, ID3D12Resource* r, const D3D12_DISCARD_REGION* d) { g_cc.discard++; orig<PFN_Discard>(ffxh_vt_DiscardResource)(s, r, d); }
static void STDMETHODCALLTYPE h_enh(GCL* s, UINT32 n, const void* g) { g_cc.enh_barrier++; orig<PFN_EnhBarrier>(ffxh_vt_Barrier)(s, n, g); }

static unsigned vt_count(GCL* cl, bool& qi_same) {
    const IID iids[] = {__uuidof(ID3D12GraphicsCommandList1), __uuidof(ID3D12GraphicsCommandList2),
                        __uuidof(ID3D12GraphicsCommandList3), __uuidof(ID3D12GraphicsCommandList4),
                        __uuidof(ID3D12GraphicsCommandList5), __uuidof(ID3D12GraphicsCommandList6),
                        __uuidof(ID3D12GraphicsCommandList7), __uuidof(ID3D12GraphicsCommandList8),
                        __uuidof(ID3D12GraphicsCommandList9), __uuidof(ID3D12GraphicsCommandList10)};
    unsigned n = ffxh_vt_count[0];
    qi_same = true;
    for (int i = 0; i < 10; ++i) {
        IUnknown* p = nullptr;
        if (FAILED(cl->QueryInterface(iids[i], (void**)&p)) || !p) break;
        if ((void*)p != (void*)cl) qi_same = false;
        p->Release();
        n = ffxh_vt_count[i + 1];
    }
    return n;
}
static void install(GCL* cl) {
    bool same = true;
    unsigned n = vt_count(cl, same);
    g_orig = *(void***)cl;
    g_vt.assign(g_orig, g_orig + n);
    g_vt[ffxh_vt_SetPipelineState] = (void*)&h_pso;
    g_vt[ffxh_vt_ResourceBarrier] = (void*)&h_barrier;
    g_vt[ffxh_vt_SetDescriptorHeaps] = (void*)&h_heaps;
    g_vt[ffxh_vt_SetComputeRootSignature] = (void*)&h_csig;
    g_vt[ffxh_vt_SetGraphicsRootSignature] = (void*)&h_gsig;
    g_vt[ffxh_vt_Dispatch] = (void*)&h_dispatch;
    g_vt[ffxh_vt_CopyResource] = (void*)&h_copyres;
    g_vt[ffxh_vt_CopyTextureRegion] = (void*)&h_copytex;
    g_vt[ffxh_vt_SetComputeRootDescriptorTable] = (void*)&h_table;
    g_vt[ffxh_vt_SetComputeRootConstantBufferView] = (void*)&h_cbv;
    g_vt[ffxh_vt_SetComputeRoot32BitConstants] = (void*)&h_32;
    g_vt[ffxh_vt_ClearUnorderedAccessViewFloat] = (void*)&h_clearf;
    g_vt[ffxh_vt_ClearUnorderedAccessViewUint] = (void*)&h_clearu;
    g_vt[ffxh_vt_OMSetRenderTargets] = (void*)&h_omrt;
    g_vt[ffxh_vt_RSSetViewports] = (void*)&h_vp;
    g_vt[ffxh_vt_DiscardResource] = (void*)&h_discard;
    if (n > ffxh_vt_Barrier) g_vt[ffxh_vt_Barrier] = (void*)&h_enh;
    g_cc = CallCounts{};
    *(void***)cl = g_vt.data();
    say("  [cmdlist] call counter installed: vtable entries=%u qi_returns_same_object=%d\n", n, same ? 1 : 0);
}
static void uninstall(GCL* cl) {
    if (g_orig) *(void***)cl = g_orig;
    g_orig = nullptr;
}
}  // namespace hook

// ---------------------------------------------------------------------------------------------
// FG case
// ---------------------------------------------------------------------------------------------
struct CaseCfg {
    std::string name;
    UINT W = 960, H = 540;
    int frames = 8;
    int eyes = 2;
    DXGI_FORMAT color_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_RESOURCE_FLAGS color_flags = D3D12_RESOURCE_FLAG_NONE;
    uint32_t color_desc_fmt = 0;  // 0 = from resource
    uint32_t bb_fmt = 0;          // 0 = same as color description format
    DXGI_FORMAT out_fmt = DXGI_FORMAT_UNKNOWN;  // UNKNOWN = color format
    D3D12_RESOURCE_FLAGS out_flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    uint32_t color_state = FFX_API_RESOURCE_STATE_COMPUTE_READ;
    uint32_t out_state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    uint32_t depth_state = FFX_API_RESOURCE_STATE_COMPUTE_READ;
    uint32_t mv_state = FFX_API_RESOURCE_STATE_COMPUTE_READ;
    DXGI_FORMAT depth_fmt = DXGI_FORMAT_R32_FLOAT;
    D3D12_RESOURCE_FLAGS depth_flags = D3D12_RESOURCE_FLAG_NONE;
    uint32_t depth_desc_fmt = 0;
    DXGI_FORMAT mv_fmt = DXGI_FORMAT_R16G16_FLOAT;
    int mv_mode = 0;  // 0 uv (scale = renderSize), 1 pixels (scale = 1), 2 uv sign flipped, 3 zero
    bool hdr = false;
    uint32_t transfer = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    float min_lum = 0.0001f, max_lum = 1000.f;
    float cam_near = 10.f, cam_far = 1.0e6f, meters = 0.01f;
    bool one_context = false, configure_every_frame = true, no_version_struct = false, skip_prepare = false,
         probe_configure_noflag = false;
    int reset_frame = -1, gap_frame = -1, num_generated = 1;
    bool count_calls = false;
    int count_frame = 3;
    bool save_images = false;
    int save_frame = 6;
    bool timing = false;
    bool debug_check = false;
    float alpha_in = 1.f;  // alpha written into the input colour
    std::string expect = "pass";  // pass | fail | info
};

struct EyeRes {
    ComPtr<ID3D12Resource> color, depth, mv, gen, gen2, rb_gen, rb_gen2;
    Tracked t_color, t_depth, t_mv, t_gen, t_gen2;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp_color{}, fp_depth{}, fp_mv{}, fp_sentinel{}, fp_rb{};
};

static D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint(ID3D12Device* dev, ID3D12Resource* r, UINT64& offset) {
    D3D12_RESOURCE_DESC d = r->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    offset = (offset + 511) & ~511ull;
    dev->GetCopyableFootprints(&d, 0, 1, offset, &fp, &rows, &row_size, &total);
    offset += total;
    return fp;
}

static void copy_buf_to_tex(ID3D12GraphicsCommandList* cl, ID3D12Resource* buf, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
                            ID3D12Resource* tex) {
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = buf;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp;
    dst.pResource = tex;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}
static void copy_tex_to_buf(ID3D12GraphicsCommandList* cl, ID3D12Resource* tex, ID3D12Resource* buf,
                            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    dst.pResource = buf;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}

struct FrameStats {
    long own = 0, other = 0, sentinel = 0;
    double sx = 0, sy = 0;
    double alpha_sum = 0, alpha_min = 1e9, alpha_max = -1e9;
    double ae_gen = 0, ae_prev = 0, ae_curr = 0, ae_gp = 0, ae_gc = 0;
};

// q(): quantise a scene value through the input colour format
static inline void quant(const ColorFmt& cf, float* c) {
    uint8_t tmp[8];
    encode_px(cf.enc, c, tmp);
    decode_px(cf.enc, tmp, c);
}

static FrameStats analyze(const Scene& sc, const ColorFmt& cf, const ColorFmt& of, int eye, int f, const uint8_t* gen,
                          UINT pitch) {
    FrameStats st;
    const int t_ideal = 2 * f - 1, t_prev = 2 * f - 2, t_curr = 2 * f;
    for (int y = 0; y < sc.H; ++y) {
        const uint8_t* row = gen + (size_t)y * pitch;
        for (int x = 0; x < sc.W; ++x) {
            float g[4], id[4], pv[4], cu[4];
            decode_px(of.enc, row + (size_t)x * of.bpp, g);
            sc.color(eye, t_ideal, x, y, id);
            quant(cf, id);
            sc.color(eye, t_prev, x, y, pv);
            quant(cf, pv);
            sc.color(eye, t_curr, x, y, cu);
            quant(cf, cu);
            st.alpha_sum += g[3];
            st.alpha_min = std::min(st.alpha_min, (double)g[3]);
            st.alpha_max = std::max(st.alpha_max, (double)g[3]);
            int cls = Scene::classify(g);
            if (cls == 3) st.sentinel++;
            if (cls == eye + 1) {
                st.own++;
                st.sx += x;
                st.sy += y;
            } else if (cls == 2 - eye) {
                st.other++;
            }
            for (int k = 0; k < 3; ++k) {
                st.ae_gen += fabs(g[k] - id[k]);
                st.ae_prev += fabs(pv[k] - id[k]);
                st.ae_curr += fabs(cu[k] - id[k]);
                st.ae_gp += fabs(g[k] - pv[k]);
                st.ae_gc += fabs(g[k] - cu[k]);
            }
        }
    }
    double n = (double)sc.W * sc.H * 3.0;
    st.alpha_sum /= (double)sc.W * sc.H;
    st.ae_gen /= n;
    st.ae_prev /= n;
    st.ae_curr /= n;
    st.ae_gp /= n;
    st.ae_gc /= n;
    return st;
}

static ffxReturnCode_t create_fg(Ffx& fx, ID3D12Device* dev, const CaseCfg& cfg, uint32_t bb, uint32_t flags, ffxContext& ctx,
                                 ffxCreateBackendDX12Desc& be, ffxCreateContextDescFrameGenerationVersion& ver,
                                 ffxCreateContextDescFrameGeneration& cd) {
    be = {};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    be.device = dev;
    ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    ver.version = FFX_FRAMEGENERATION_VERSION;
    cd = {};
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    cd.flags = flags;
    cd.displaySize = {cfg.W, cfg.H};
    cd.maxRenderSize = {cfg.W, cfg.H};
    cd.backBufferFormat = bb;
    if (cfg.no_version_struct) {
        cd.header.pNext = &be.header;
    } else {
        cd.header.pNext = &ver.header;
        ver.header.pNext = &be.header;
    }
    ctx = nullptr;
    return fx.CreateContext(&ctx, &cd.header, nullptr);
}

static std::string provider_version(Ffx& fx, ffxContext* ctx) {
    ffxQueryGetProviderVersion q{};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    ffxReturnCode_t rc = fx.Query(ctx, &q.header);
    char b[256];
    snprintf(b, sizeof(b), "rc=%u id=0x%016llx name=%s", rc, (unsigned long long)q.versionId,
             q.versionName ? q.versionName : "(null)");
    return b;
}

static void list_versions(Ffx& fx, ID3D12Device* dev) {
    ffxQueryDescGetVersions q{};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    q.device = dev;
    uint64_t count = 0;
    q.outputCount = &count;
    ffxReturnCode_t rc = fx.Query(nullptr, &q.header);
    say("  ffxQueryDescGetVersions(FRAMEGENERATION): rc=%u count=%llu\n", rc, (unsigned long long)count);
    if (rc != FFX_API_RETURN_OK || !count) return;
    std::vector<uint64_t> ids((size_t)count);
    std::vector<const char*> names((size_t)count);
    q.versionIds = ids.data();
    q.versionNames = names.data();
    rc = fx.Query(nullptr, &q.header);
    for (uint64_t i = 0; i < count; ++i)
        say("    version[%llu] id=0x%016llx name=%s\n", (unsigned long long)i, (unsigned long long)ids[(size_t)i],
             names[(size_t)i] ? names[(size_t)i] : "(null)");
}

struct RcTracker {
    std::map<std::string, std::pair<int, ffxReturnCode_t>> fails;
    void note(const char* what, ffxReturnCode_t rc) {
        if (rc == FFX_API_RETURN_OK) return;
        auto& e = fails[what];
        if (e.first++ < 2) say("  [ffx-rc] %s returned %u\n", what, rc);
        e.second = rc;
    }
    int total() const {
        int n = 0;
        for (auto& kv : fails) n += kv.second.first;
        return n;
    }
    std::string summary() const {
        std::string s;
        for (auto& kv : fails) {
            char b[96];
            snprintf(b, sizeof(b), "%s%s:rc%u x%d", s.empty() ? "" : ",", kv.first.c_str(), kv.second.second, kv.second.first);
            s += b;
        }
        return s.empty() ? "none" : s;
    }
};

// returns 0 PASS, 1 FAIL, 2 ERROR
static int run_fg_case(const CaseCfg& cfg, Ffx& fx, Gpu& gpu) {
    ID3D12Device* dev = gpu.dev.Get();
    ID3D12GraphicsCommandList* cl = gpu.cl.Get();
    const UINT W = cfg.W, H = cfg.H;
    ColorFmt cf, of;
    const DXGI_FORMAT out_fmt = cfg.out_fmt == DXGI_FORMAT_UNKNOWN ? cfg.color_fmt : cfg.out_fmt;
    if (!color_fmt_info(cfg.color_fmt, cf) || !color_fmt_info(out_fmt, of)) {
        say("  unsupported colour format in harness\n");
        return 2;
    }
    const uint32_t color_desc = cfg.color_desc_fmt ? cfg.color_desc_fmt : ffxApiGetSurfaceFormatDX12(cfg.color_fmt);
    const uint32_t bb = cfg.bb_fmt ? cfg.bb_fmt : color_desc;
    const int nctx = cfg.one_context ? 1 : cfg.eyes;
    uint32_t create_flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
    if (cfg.hdr) create_flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
    if (cfg.debug_check) create_flags |= FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING;
    const uint32_t disp_flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;

    say("  case %s: %ux%u frames=%d eyes=%d contexts=%d color=%s(desc ffx %u, bb ffx %u, state %s) out=%s(flags 0x%x, state %s)\n",
         cfg.name.c_str(), W, H, cfg.frames, cfg.eyes, nctx, dxgi_name(cfg.color_fmt), color_desc, bb,
         ffx_state_name(cfg.color_state), dxgi_name(out_fmt), (unsigned)cfg.out_flags, ffx_state_name(cfg.out_state));
    say("  case %s: depth=%s(flags 0x%x, desc ffx %u, state %s) mv=%s(mode %d, state %s) near=%g far=%g meters=%g hdr=%d transfer=%u create_flags=0x%x\n",
         cfg.name.c_str(), dxgi_name(cfg.depth_fmt), (unsigned)cfg.depth_flags, cfg.depth_desc_fmt, ffx_state_name(cfg.depth_state),
         dxgi_name(cfg.mv_fmt), cfg.mv_mode, ffx_state_name(cfg.mv_state), cfg.cam_near, cfg.cam_far, cfg.meters, cfg.hdr ? 1 : 0,
         cfg.transfer, create_flags);

    Scene sc;
    sc.init((int)W, (int)H, cfg.frames, cfg.cam_near);
    RcTracker rct;

    list_versions(fx, dev);

    // memory estimate before creation (null context)
    FfxApiEffectMemoryUsage mem_v2{};
    {
        ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2;
        q.device = dev;
        q.maxRenderSize = {W, H};
        q.displaySize = {W, H};
        q.createFlags = create_flags;
        q.dispatchFlags = disp_flags;
        q.backBufferFormat = bb;
        q.hudlessBackBufferFormat = FFX_API_SURFACE_FORMAT_UNKNOWN;
        q.gpuMemoryUsageFrameGeneration = &mem_v2;
        ffxReturnCode_t rc = fx.Query(nullptr, &q.header);
        say("  memory query V2 (no context): rc=%u total=%.1f MB aliasable=%.1f MB\n", rc, mem_v2.totalUsageInBytes / 1048576.0,
             mem_v2.aliasableUsageInBytes / 1048576.0);
    }

    const UINT64 mem_before = gpu.local_usage();
    std::vector<ffxContext> ctx((size_t)nctx, nullptr);
    std::vector<ffxCreateBackendDX12Desc> be((size_t)nctx);
    std::vector<ffxCreateContextDescFrameGenerationVersion> ver((size_t)nctx);
    std::vector<ffxCreateContextDescFrameGeneration> cd((size_t)nctx);
    std::vector<double> create_ms((size_t)nctx, 0.0);
    std::string provider = "?";
    for (int i = 0; i < nctx; ++i) {
        double t0 = now_ms();
        ffxReturnCode_t rc = create_fg(fx, dev, cfg, bb, create_flags, ctx[(size_t)i], be[(size_t)i], ver[(size_t)i], cd[(size_t)i]);
        create_ms[(size_t)i] = now_ms() - t0;
        say("  ffxCreateContext(frame generation) ctx%d: rc=%u ctx=%p cpu=%.2f ms\n", i, rc, ctx[(size_t)i], create_ms[(size_t)i]);
        if (rc != FFX_API_RETURN_OK || !ctx[(size_t)i]) {
            list_ffx_modules("after-failed-create");
            say("RESULT case=%s verdict=ERROR create_rc=%u\n", cfg.name.c_str(), rc);
            for (int j = 0; j < i; ++j) fx.DestroyContext(&ctx[(size_t)j], nullptr);
            return 2;
        }
        provider = provider_version(fx, &ctx[(size_t)i]);
        say("  provider ctx%d: %s\n", i, provider.c_str());
        ffxConfigureDescGlobalDebug dbg{};
        dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
        dbg.effectId = FFX_API_EFFECT_ID_FRAMEGENERATION;
        dbg.fpMessage = ffx_message_cb;
        dbg.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE;
        ffxReturnCode_t drc = fx.Configure(&ctx[(size_t)i], &dbg.header);
        if (i == 0) say("  ffxConfigure(ctx, GlobalDebug) rc=%u\n", drc);
    }
    const UINT64 mem_after_create = gpu.local_usage();
    std::vector<FfxApiEffectMemoryUsage> mem_ctx((size_t)nctx);
    for (int i = 0; i < nctx; ++i) {
        ffxQueryDescFrameGenerationGetGPUMemoryUsage q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
        q.gpuMemoryUsageFrameGeneration = &mem_ctx[(size_t)i];
        ffxReturnCode_t rc = fx.Query(&ctx[(size_t)i], &q.header);
        say("  memory query ctx%d: rc=%u total=%.1f MB aliasable=%.1f MB\n", i, rc, mem_ctx[(size_t)i].totalUsageInBytes / 1048576.0,
             mem_ctx[(size_t)i].aliasableUsageInBytes / 1048576.0);
    }
    say("  DXGI local usage: before=%.1f MB after_create=%.1f MB delta=%.1f MB (%d contexts)\n", mem_before / 1048576.0,
         mem_after_create / 1048576.0, ((double)mem_after_create - (double)mem_before) / 1048576.0, nctx);
    list_ffx_modules("after-create");

    if (cfg.probe_configure_noflag) {
        ffxConfigureDescFrameGeneration c{};
        c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        c.frameGenerationEnabled = true;
        c.flags = 0;
        c.generationRect = {0, 0, (int32_t)W, (int32_t)H};
        c.frameID = 0;
        ffxReturnCode_t rc = fx.Configure(&ctx[0], &c.header);
        say("  PROBE ffxConfigure without NO_SWAPCHAIN_CONTEXT_NOTIFY and swapChain=null: rc=%u\n", rc);
        say("RESULT case=%s probe_configure_without_flag_rc=%u\n", cfg.name.c_str(), rc);
    }

    // ---- resources
    EyeRes er[2];
    UINT64 up_size = 0;
    UINT64 rb_size_gen = 0;
    for (int e = 0; e < cfg.eyes; ++e) {
        EyeRes& r = er[e];
        HRESULT hr = S_OK;
        r.color = make_tex(dev, W, H, cfg.color_fmt, cfg.color_flags, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!r.color) { say("  create colour texture failed hr=0x%08x\n", (unsigned)hr); return 2; }
        r.depth = make_tex(dev, W, H, cfg.depth_fmt, cfg.depth_flags, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!r.depth) { say("  create depth texture failed hr=0x%08x\n", (unsigned)hr); return 2; }
        r.mv = make_tex(dev, W, H, cfg.mv_fmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!r.mv) { say("  create mv texture failed hr=0x%08x\n", (unsigned)hr); return 2; }
        r.gen = make_tex(dev, W, H, out_fmt, cfg.out_flags, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!r.gen) {
            say("  create output texture %s flags 0x%x failed hr=0x%08x\n", dxgi_name(out_fmt), (unsigned)cfg.out_flags, (unsigned)hr);
            say("RESULT case=%s verdict=ERROR output_create_hr=0x%08x\n", cfg.name.c_str(), (unsigned)hr);
            return 2;
        }
        if (cfg.num_generated > 1) r.gen2 = make_tex(dev, W, H, out_fmt, cfg.out_flags, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        r.color->SetName(L"harness_color");
        r.gen->SetName(L"harness_generated");
        r.t_color = {r.color.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        r.t_depth = {r.depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        r.t_mv = {r.mv.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        r.t_gen = {r.gen.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        r.t_gen2 = {r.gen2.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        r.fp_color = footprint(dev, r.color.Get(), up_size);
        r.fp_depth = footprint(dev, r.depth.Get(), up_size);
        r.fp_mv = footprint(dev, r.mv.Get(), up_size);
        r.fp_sentinel = footprint(dev, r.gen.Get(), up_size);
        UINT64 rb = 0;
        r.fp_rb = footprint(dev, r.gen.Get(), rb);
        rb_size_gen = rb;
    }
    ComPtr<ID3D12Resource> upload = make_buf(dev, up_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!upload) { say("  upload buffer failed\n"); return 2; }
    uint8_t* up = nullptr;
    D3D12_RANGE no_read{0, 0};
    upload->Map(0, &no_read, (void**)&up);
    for (int e = 0; e < cfg.eyes; ++e) {
        er[e].rb_gen = make_buf(dev, rb_size_gen, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (cfg.num_generated > 1) er[e].rb_gen2 = make_buf(dev, rb_size_gen, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        // sentinel (pure green) written once
        const auto& fp = er[e].fp_sentinel;
        float green[4] = {0.f, 1.f, 0.f, 1.f};
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) encode_px(of.enc, green, up + fp.Offset + (size_t)y * fp.Footprint.RowPitch + (size_t)x * of.bpp);
    }
    ComPtr<ID3D12QueryHeap> qh;
    {
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = 8;
        dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&qh));
    }
    ComPtr<ID3D12Resource> ts_rb = make_buf(dev, 8 * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    // caller-side state for the "does ffx change my bindings" check
    ComPtr<ID3D12DescriptorHeap> my_heap;
    ComPtr<ID3D12RootSignature> my_sig;
    if (cfg.count_calls) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 16;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&my_heap));
        D3D12_ROOT_SIGNATURE_DESC rs{};
        ComPtr<ID3DBlob> blob, err;
        if (SUCCEEDED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
            dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&my_sig));
    }

    // ---- frame loop
    std::vector<uint64_t> frame_id((size_t)nctx, 0);
    int frames_checked = 0, frames_ok = 0;
    double gpu_prep_sum[2] = {0, 0}, gpu_disp_sum[2] = {0, 0};
    int gpu_samples = 0;
    double cpu_first[2] = {0, 0}, cpu_steady_sum = 0;
    int cpu_steady_n = 0;
    bool multi_second_written = false;
    std::string reset_notes;

    for (int f = 0; f < cfg.frames; ++f) {
        gpu.begin();
        for (int e = 0; e < cfg.eyes; ++e) {
            EyeRes& r = er[e];
            const int t2 = 2 * f;
            for (UINT y = 0; y < H; ++y) {
                uint8_t* crow = up + r.fp_color.Offset + (size_t)y * r.fp_color.Footprint.RowPitch;
                float* drow = (float*)(up + r.fp_depth.Offset + (size_t)y * r.fp_depth.Footprint.RowPitch);
                uint8_t* mrow = up + r.fp_mv.Offset + (size_t)y * r.fp_mv.Footprint.RowPitch;
                for (UINT x = 0; x < W; ++x) {
                    float c[4];
                    sc.color(e, t2, (int)x, (int)y, c);
                    c[3] = cfg.alpha_in;
                    encode_px(cf.enc, c, crow + (size_t)x * cf.bpp);
                    drow[x] = sc.depth(e, t2, (int)x, (int)y);
                    float mx, my;
                    sc.mv_px(e, t2, (int)x, (int)y, mx, my);
                    float vx = mx / (float)W, vy = my / (float)H;
                    if (cfg.mv_mode == 1) { vx = mx; vy = my; }
                    else if (cfg.mv_mode == 2) { vx = -vx; vy = -vy; }
                    else if (cfg.mv_mode == 3) { vx = 0; vy = 0; }
                    if (cfg.mv_fmt == DXGI_FORMAT_R32G32_FLOAT) {
                        float* m = (float*)(mrow + (size_t)x * 8);
                        m[0] = vx;
                        m[1] = vy;
                    } else {
                        uint16_t* m = (uint16_t*)(mrow + (size_t)x * 4);
                        m[0] = f2h(vx);
                        m[1] = f2h(vy);
                    }
                }
            }
            transition(cl, r.t_color, D3D12_RESOURCE_STATE_COPY_DEST);
            transition(cl, r.t_depth, D3D12_RESOURCE_STATE_COPY_DEST);
            transition(cl, r.t_mv, D3D12_RESOURCE_STATE_COPY_DEST);
            transition(cl, r.t_gen, D3D12_RESOURCE_STATE_COPY_DEST);
            transition(cl, r.t_gen2, D3D12_RESOURCE_STATE_COPY_DEST);
            copy_buf_to_tex(cl, upload.Get(), r.fp_color, r.color.Get());
            copy_buf_to_tex(cl, upload.Get(), r.fp_depth, r.depth.Get());
            copy_buf_to_tex(cl, upload.Get(), r.fp_mv, r.mv.Get());
            copy_buf_to_tex(cl, upload.Get(), r.fp_sentinel, r.gen.Get());
            if (r.gen2) copy_buf_to_tex(cl, upload.Get(), r.fp_sentinel, r.gen2.Get());
            transition(cl, r.t_color, d3d_state(cfg.color_state));
            transition(cl, r.t_depth, d3d_state(cfg.depth_state));
            transition(cl, r.t_mv, d3d_state(cfg.mv_state));
            transition(cl, r.t_gen, d3d_state(cfg.out_state));
            transition(cl, r.t_gen2, d3d_state(cfg.out_state));
        }

        const bool counting = cfg.count_calls && f == cfg.count_frame;
        if (counting) {
            ID3D12DescriptorHeap* hp[] = {my_heap.Get()};
            cl->SetDescriptorHeaps(1, hp);
            cl->SetComputeRootSignature(my_sig.Get());
            hook::install(cl);
        }

        double cpu_frame = 0;
        for (int e = 0; e < cfg.eyes; ++e) {
            EyeRes& r = er[e];
            const int ci = cfg.one_context ? 0 : e;
            uint64_t id;
            if (cfg.one_context) id = (uint64_t)(2 * f + e);
            else id = (uint64_t)f + ((cfg.gap_frame >= 0 && f >= cfg.gap_frame) ? 1u : 0u);
            frame_id[(size_t)ci] = id;
            const bool reset = (f == cfg.reset_frame);

            cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(3 * e + 0));
            double t0 = now_ms();
            if (cfg.configure_every_frame || f == 0) {
                ffxConfigureDescFrameGeneration c{};
                c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
                c.swapChain = nullptr;
                c.frameGenerationEnabled = true;
                c.allowAsyncWorkloads = false;
                c.HUDLessColor = FfxApiResource{};
                c.flags = disp_flags;
                c.onlyPresentGenerated = false;
                c.generationRect = {0, 0, (int32_t)W, (int32_t)H};
                c.frameID = id;
                rct.note("configure", fx.Configure(&ctx[(size_t)ci], &c.header));
            }
            FfxApiResource color_res = ffxApiGetResourceDX12(r.color.Get(), cfg.color_state);
            if (cfg.color_desc_fmt) color_res.description.format = cfg.color_desc_fmt;
            FfxApiResource depth_res = ffxApiGetResourceDX12(r.depth.Get(), cfg.depth_state);
            if (cfg.depth_desc_fmt) depth_res.description.format = cfg.depth_desc_fmt;
            FfxApiResource mv_res = ffxApiGetResourceDX12(r.mv.Get(), cfg.mv_state);
            if (!cfg.skip_prepare) {
                ffxDispatchDescFrameGenerationPrepareV2 p{};
                p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
                p.frameID = id;
                p.flags = disp_flags;
                p.commandList = cl;
                p.renderSize = {W, H};
                p.jitterOffset = {0.f, 0.f};
                p.motionVectorScale = (cfg.mv_mode == 1) ? FfxApiFloatCoords2D{1.f, 1.f} : FfxApiFloatCoords2D{(float)W, (float)H};
                p.frameTimeDelta = 1000.f / 60.f;
                p.reset = reset;
                p.cameraNear = cfg.cam_near;
                p.cameraFar = cfg.cam_far;
                p.cameraFovAngleVertical = 1.0471976f;
                p.viewSpaceToMetersFactor = cfg.meters;
                p.depth = depth_res;
                p.motionVectors = mv_res;
                const float pan_world = (float)sc.pan(e, 2 * f);
                p.cameraPosition[0] = pan_world; p.cameraPosition[1] = 0.f; p.cameraPosition[2] = 0.f;
                p.cameraUp[0] = 0.f; p.cameraUp[1] = 1.f; p.cameraUp[2] = 0.f;
                p.cameraRight[0] = 1.f; p.cameraRight[1] = 0.f; p.cameraRight[2] = 0.f;
                p.cameraForward[0] = 0.f; p.cameraForward[1] = 0.f; p.cameraForward[2] = 1.f;
                rct.note("prepare", fx.Dispatch(&ctx[(size_t)ci], &p.header));
            }
            cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(3 * e + 1));
            {
                ffxDispatchDescFrameGeneration d{};
                d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
                d.commandList = cl;
                d.presentColor = color_res;
                d.outputs[0] = ffxApiGetResourceDX12(r.gen.Get(), cfg.out_state);
                if (r.gen2) d.outputs[1] = ffxApiGetResourceDX12(r.gen2.Get(), cfg.out_state);
                d.numGeneratedFrames = (uint32_t)cfg.num_generated;
                d.reset = reset;
                d.backbufferTransferFunction = cfg.transfer;
                d.minMaxLuminance[0] = cfg.min_lum;
                d.minMaxLuminance[1] = cfg.max_lum;
                d.generationRect = {0, 0, (int32_t)W, (int32_t)H};
                d.frameID = id;
                rct.note("dispatch", fx.Dispatch(&ctx[(size_t)ci], &d.header));
            }
            double dt = now_ms() - t0;
            cpu_frame += dt;
            if (f == 0) cpu_first[e] = dt;
            cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(3 * e + 2));
        }
        if (f >= 2) {
            cpu_steady_sum += cpu_frame;
            ++cpu_steady_n;
        }
        if (counting) {
            hook::uninstall(cl);
            const auto& c = hook::g_cc;
            say("  [cmdlist] calls made by ffx during prepare+dispatch of %d contexts (frame %d):\n", cfg.eyes, f);
            say("    SetDescriptorHeaps=%d SetComputeRootSignature=%d SetGraphicsRootSignature=%d SetPipelineState=%d Dispatch=%d\n",
                 c.heaps, c.csig, c.gsig, c.pso, c.dispatch);
            say("    ResourceBarrier calls=%d barriers=%d enhanced Barrier=%d CopyResource=%d CopyTextureRegion=%d DiscardResource=%d\n",
                 c.barrier_calls, c.barriers, c.enh_barrier, c.copy_res, c.copy_tex, c.discard);
            say("    ClearUAVFloat=%d ClearUAVUint=%d SetComputeRootDescriptorTable=%d SetComputeRootCBV=%d SetComputeRoot32BitConstants=%d OMSetRenderTargets=%d RSSetViewports=%d\n",
                 c.clear_f, c.clear_u, c.cs_table, c.cs_cbv, c.cs_32, c.om_rt, c.rs_vp);
            say("    caller heap=%p last heap set by ffx=%p -> %s; caller compute root sig=%p last set by ffx=%p -> %s; last PSO set by ffx=%p\n",
                 (void*)my_heap.Get(), c.last_heap, c.last_heap == (void*)my_heap.Get() ? "restored" : "NOT restored",
                 (void*)my_sig.Get(), c.last_csig, c.last_csig == (void*)my_sig.Get() ? "restored" : "NOT restored", c.last_pso);
            say("RESULT case=%s cmdlist_heaps=%d cmdlist_csig=%d cmdlist_gsig=%d cmdlist_pso=%d cmdlist_dispatch=%d cmdlist_barriers=%d heap_restored=%d csig_restored=%d om_rt=%d rs_vp=%d\n",
                 cfg.name.c_str(), c.heaps, c.csig, c.gsig, c.pso, c.dispatch, c.barriers, c.last_heap == (void*)my_heap.Get() ? 1 : 0,
                 c.last_csig == (void*)my_sig.Get() ? 1 : 0, c.om_rt, c.rs_vp);
        }

        for (int e = 0; e < cfg.eyes; ++e) {
            EyeRes& r = er[e];
            transition(cl, r.t_gen, D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy_tex_to_buf(cl, r.gen.Get(), r.rb_gen.Get(), r.fp_rb);
            if (r.gen2) {
                transition(cl, r.t_gen2, D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_tex_to_buf(cl, r.gen2.Get(), r.rb_gen2.Get(), r.fp_rb);
            }
        }
        cl->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, (UINT)(3 * cfg.eyes), ts_rb.Get(), 0);
        char tag[64];
        snprintf(tag, sizeof(tag), "frame %d", f);
        if (!gpu.submit_wait(tag)) {
            gpu.drain(tag);
            say("RESULT case=%s verdict=ERROR device_lost_at_frame=%d ffx_rc=%s\n", cfg.name.c_str(), f, rct.summary().c_str());
            return 2;
        }
        gpu.drain(tag);

        {
            UINT64* ts = nullptr;
            D3D12_RANGE rr{0, 8 * sizeof(UINT64)};
            ts_rb->Map(0, &rr, (void**)&ts);
            if (f >= 2) {
                for (int e = 0; e < cfg.eyes; ++e) {
                    gpu_prep_sum[e] += (double)(ts[3 * e + 1] - ts[3 * e + 0]) * 1000.0 / (double)gpu.ts_freq;
                    gpu_disp_sum[e] += (double)(ts[3 * e + 2] - ts[3 * e + 1]) * 1000.0 / (double)gpu.ts_freq;
                }
                ++gpu_samples;
            }
            D3D12_RANGE nw{0, 0};
            ts_rb->Unmap(0, &nw);
        }

        // ---- analysis
        for (int e = 0; e < cfg.eyes; ++e) {
            EyeRes& r = er[e];
            uint8_t* g = nullptr;
            D3D12_RANGE rr{0, (SIZE_T)rb_size_gen};
            r.rb_gen->Map(0, &rr, (void**)&g);
            const uint8_t* gen = g + r.fp_rb.Offset;
            const UINT pitch = r.fp_rb.Footprint.RowPitch;
            FrameStats st = analyze(sc, cf, of, e, f, gen, pitch);
            int ex, ey, px, py, cx, cy;
            sc.obj_pos(e, 2 * f - 1, ex, ey);
            sc.obj_pos(e, 2 * f - 2, px, py);
            sc.obj_pos(e, 2 * f, cx, cy);
            const double half = (sc.S - 1) * 0.5;
            const double mx = st.own ? st.sx / st.own : -1, my = st.own ? st.sy / st.own : -1;
            const double err = st.own ? hypot(mx - (ex + half), my - (ey + half)) : 1e9;
            const double d_prev = st.own ? hypot(mx - (px + half), my - (py + half)) : 1e9;
            const double d_curr = st.own ? hypot(mx - (cx + half), my - (cy + half)) : 1e9;
            const double disp = hypot((double)(cx - px), (double)(cy - py));
            const double tol = std::max(2.0, 0.2 * disp);
            const long area = (long)sc.S * sc.S;
            const bool special = (f == 0) || (f == cfg.reset_frame) || (f == cfg.gap_frame);
            bool pass = st.own > area / 2 && err <= tol && st.other < area / 100 && st.ae_gen < std::min(st.ae_prev, st.ae_curr) &&
                        st.sentinel < (long)(W * H / 1000);
            say("  f=%2d eye=%d own_px=%6ld other_px=%5ld sentinel_px=%7ld centroid=(%.1f,%.1f) err_mid=%.2f d_prev=%.2f d_curr=%.2f tol=%.2f mae_gen=%.5f mae_prev=%.5f mae_curr=%.5f gen_vs_prev=%.5f gen_vs_curr=%.5f %s%s\n",
                 f, e, st.own, st.other, st.sentinel, mx, my, err, d_prev, d_curr, tol, st.ae_gen, st.ae_prev, st.ae_curr, st.ae_gp,
                 st.ae_gc, special ? "(reset/edge frame, not scored) " : "", pass ? "PASS" : "FAIL");
            if (special && f > 0) {
                char b[160];
                snprintf(b, sizeof(b), "%sf%d.eye%d:gen_vs_prev=%.4f,gen_vs_curr=%.4f,sentinel=%ld", reset_notes.empty() ? "" : ";", f, e,
                         st.ae_gp, st.ae_gc, st.sentinel);
                reset_notes += b;
            }
            if (f == 0 && e == 0) say("  frame 0 (reset, no history): gen_vs_curr=%.5f sentinel_px=%ld\n", st.ae_gc, st.sentinel);
            if (f == 3 && e == 0)
                say("RESULT case=%s output_alpha_mean=%.4f min=%.4f max=%.4f (input alpha %.2f, output format %s)\n", cfg.name.c_str(),
                    st.alpha_sum, st.alpha_min, st.alpha_max, cfg.alpha_in, dxgi_name(out_fmt));
            if (!special && f >= 1) {
                ++frames_checked;
                if (pass) ++frames_ok;
            }
            if (cfg.save_images && f == cfg.save_frame) {
                fs::path dir = fs::path(g_opt.out_dir) / L"images";
                fs::create_directories(dir);
                auto base = (dir / a2w(cfg.name + "_eye" + std::to_string(e) + "_f" + std::to_string(f))).wstring();
                auto gen_px = [&](int x, int y, float* c) { decode_px(of.enc, gen + (size_t)y * pitch + (size_t)x * of.bpp, c); };
                auto scene_px = [&](int t2) {
                    return [&, t2](int x, int y, float* c) {
                        sc.color(e, t2, x, y, c);
                        quant(cf, c);
                    };
                };
                write_bmp(base + L"_gen.bmp", (int)W, (int)H, gen_px);
                write_bmp(base + L"_prev.bmp", (int)W, (int)H, scene_px(2 * f - 2));
                write_bmp(base + L"_curr.bmp", (int)W, (int)H, scene_px(2 * f));
                write_bmp(base + L"_ideal.bmp", (int)W, (int)H, scene_px(2 * f - 1));
                // 2x2 grid at half resolution: prev | generated / current | ideal midpoint
                const int hw = (int)W / 2, hh = (int)H / 2;
                write_bmp(base + L"_grid.bmp", (int)W, (int)H, [&](int x, int y, float* c) {
                    const int qx = x / hw, qy = y / hh;
                    const int sx = (x % hw) * 2, sy = (y % hh) * 2;
                    if (qx == 1 && qy == 0) gen_px(sx, sy, c);
                    else {
                        int t2 = (qx == 0 && qy == 0) ? 2 * f - 2 : (qx == 0 ? 2 * f : 2 * f - 1);
                        sc.color(e, t2, sx, sy, c);
                        quant(cf, c);
                    }
                    if ((x % hw) < 2 || (y % hh) < 2) { c[0] = c[1] = c[2] = 1.f; }
                });
                say("  saved images %s_{prev,gen,curr,ideal,grid}.bmp\n", w2a(base).c_str());
            }
            D3D12_RANGE nw{0, 0};
            r.rb_gen->Unmap(0, &nw);
            if (r.rb_gen2) {
                uint8_t* g2 = nullptr;
                r.rb_gen2->Map(0, &rr, (void**)&g2);
                long untouched = 0;
                for (UINT y = 0; y < H; ++y)
                    for (UINT x = 0; x < W; ++x) {
                        float c[4];
                        decode_px(of.enc, g2 + r.fp_rb.Offset + (size_t)y * pitch + (size_t)x * of.bpp, c);
                        if (Scene::classify(c) == 3) ++untouched;
                    }
                if (untouched != (long)(W * H)) multi_second_written = true;
                if (f == 2) say("  outputs[1] (numGeneratedFrames=%d): %ld of %u pixels still sentinel\n", cfg.num_generated, untouched, W * H);
                r.rb_gen2->Unmap(0, &nw);
            }
        }
    }

    // ---- teardown
    double destroy_ms = 0;
    for (int i = 0; i < nctx; ++i) {
        double t0 = now_ms();
        ffxReturnCode_t rc = fx.DestroyContext(&ctx[(size_t)i], nullptr);
        destroy_ms += now_ms() - t0;
        rct.note("destroy", rc);
    }
    const UINT64 mem_after_destroy = gpu.local_usage();
    upload->Unmap(0, nullptr);

    const bool pass = frames_checked > 0 && frames_ok == frames_checked && rct.total() == 0;
    say("RESULT case=%s verdict=%s frames_ok=%d/%d provider=\"%s\" ffx_rc_fail=%s d3d_debug_errors=%d d3d_debug_warnings=%d ffx_msg_errors=%d ffx_msg_warnings=%d\n",
         cfg.name.c_str(), pass ? "PASS" : "FAIL", frames_ok, frames_checked, provider.c_str(), rct.summary().c_str(), gpu.dbg_errors,
         gpu.dbg_warnings, g_ffx_msg_errors, g_ffx_msg_warnings);
    if (!reset_notes.empty()) say("RESULT case=%s reset_frames=%s\n", cfg.name.c_str(), reset_notes.c_str());
    if (cfg.num_generated > 1) say("RESULT case=%s outputs1_written=%d\n", cfg.name.c_str(), multi_second_written ? 1 : 0);
    if (cfg.timing && gpu_samples > 0) {
        say("RESULT case=%s res=%ux%u create_cpu_ms=%.1f,%.1f first_frame_cpu_ms=%.2f,%.2f steady_cpu_ms_both=%.3f gpu_prepare_ms=%.3f,%.3f gpu_dispatch_ms=%.3f,%.3f gpu_total_ms_per_eye=%.3f,%.3f destroy_cpu_ms=%.2f\n",
             cfg.name.c_str(), W, H, create_ms[0], nctx > 1 ? create_ms[1] : 0.0, cpu_first[0], cpu_first[1],
             cpu_steady_n ? cpu_steady_sum / cpu_steady_n : 0.0, gpu_prep_sum[0] / gpu_samples, gpu_prep_sum[1] / gpu_samples,
             gpu_disp_sum[0] / gpu_samples, gpu_disp_sum[1] / gpu_samples, (gpu_prep_sum[0] + gpu_disp_sum[0]) / gpu_samples,
             (gpu_prep_sum[1] + gpu_disp_sum[1]) / gpu_samples, destroy_ms);
        say("RESULT case=%s mem_query_ctx_mb=%.1f,%.1f mem_query_v2_mb=%.1f dxgi_delta_create_mb=%.1f dxgi_after_destroy_delta_mb=%.1f\n",
             cfg.name.c_str(), mem_ctx[0].totalUsageInBytes / 1048576.0, nctx > 1 ? mem_ctx[1].totalUsageInBytes / 1048576.0 : 0.0,
             mem_v2.totalUsageInBytes / 1048576.0, ((double)mem_after_create - (double)mem_before) / 1048576.0,
             ((double)mem_after_destroy - (double)mem_before) / 1048576.0);
    }
    return pass ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------
// Mode C: the REAL UU3D modules through their public API (Flat3DFrameGen.cpp backend,
// Flat3DFrameGenInputs.cpp camera ring + input-resolve compute pass). A CPU ray tracer renders
// a static world past a translating, rotating per-eye Flat3D camera (real view_to_world and
// off-axis reversed-Z projection matrices in metres, the stereo hook's layouts). The camera
// ring is fed from another thread, as the stereo hook does; depth and motion vectors come
// from the module's compute pass, not from the harness. Checks: the generated eye lands on
// the temporal midpoint, no cross-eye contamination, reset and camera-cut frames output the
// current frame, the contexts recreate on a size change, and the compute-pass motion vectors
// and depth match the analytic values (all pixels + named probes incl. a sky pixel).
// ---------------------------------------------------------------------------------------------
namespace fg = vrmod::flat3d::framegen;

namespace modc {

constexpr double kPi = 3.14159265358979323846;

struct V3 {
    double x = 0, y = 0, z = 0;
};
static V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static V3 operator*(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
static double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// Rotation as columns: right, up, back (RH, y up, the camera looks down -z).
struct Rot {
    V3 c0, c1, c2;
    V3 apply(V3 v) const { return c0 * v.x + c1 * v.y + c2 * v.z; }
    V3 apply_t(V3 v) const { return {dot(c0, v), dot(c1, v), dot(c2, v)}; }
};
// R = Ry(yaw) * Rx(pitch), the glm::yawPitchRoll order the stereo hook uses.
static Rot make_rot(double yaw_deg, double pitch_deg) {
    const double a = yaw_deg * kPi / 180.0, b = pitch_deg * kPi / 180.0;
    Rot r;
    r.c0 = {cos(a), 0.0, -sin(a)};
    r.c1 = {sin(a) * sin(b), cos(b), cos(a) * sin(b)};
    r.c2 = {sin(a) * cos(b), -sin(b), cos(a) * cos(b)};
    return r;
}

// One eye's camera, built like FFakeStereoRenderingHook's Flat3D projection branch:
// xs = 1/tan(hfov/2), ys = aspect/tan, shear = dir * separation, near in metres.
struct Cam {
    Rot R;
    V3 pos;
    double P00 = 1, P11 = 1, P20 = 0, P21 = 0, near_m = 0.1;

    fg::Mat4 view_to_world() const {
        const double v[16] = {R.c0.x, R.c0.y, R.c0.z, 0, R.c1.x, R.c1.y, R.c1.z, 0,
                              R.c2.x, R.c2.y, R.c2.z, 0, pos.x,  pos.y,  pos.z,  1};
        fg::Mat4 m;
        for (int i = 0; i < 16; ++i) m.m[i] = (float)v[i];
        return m;
    }
    // warp_proj layout: col0 (xs,0,0,0) col1 (0,ys,0,0) col2 (-shear,0,-1,-1) col3 (0,0,-near_m,0)
    fg::Mat4 projection() const {
        const double v[16] = {P00, 0, 0, 0, 0, P11, 0, 0, P20, P21, -1, -1, 0, 0, -near_m, 0};
        fg::Mat4 m;
        for (int i = 0; i < 16; ++i) m.m[i] = (float)v[i];
        return m;
    }
    // World ray through pixel position (px, py); view z = -1, so the ray parameter is the
    // forward distance D.
    V3 ray(double px, double py, int W, int H) const {
        const double nx = 2.0 * px / W - 1.0, ny = 1.0 - 2.0 * py / H;
        return R.apply({(nx + P20) / P00, (ny + P21) / P11, -1.0});
    }
    // Pixel position of a world point, or of a direction at infinity (is_dir).
    bool project(V3 p, bool is_dir, int W, int H, double& px, double& py) const {
        const V3 v = is_dir ? R.apply_t(p) : R.apply_t(p - pos);
        const double w = -v.z;
        if (w <= 1e-9) return false;
        const double nx = (P00 * v.x + P20 * v.z) / w, ny = (P11 * v.y + P21 * v.z) / w;
        px = (nx + 1.0) * 0.5 * W;
        py = (1.0 - ny) * 0.5 * H;
        return true;
    }
};

struct CamPath {
    V3 p0{0.0, 0.0, 0.0};
    V3 vel{-0.08, 0.0, -0.15};             // metres per frame: strafe left + forward
    double yaw0 = 0.0, yaw_rate = 1.5;     // degrees per frame, turning left
    double pitch0 = 0.0, pitch_rate = 0.2; // degrees per frame, tilting up
    double ipd = 0.064, separation = 0.03, tan_half_h = 1.0, near_m = 0.1;
    double cut_t = 1e9; // camera cut (teleport) from this time on
    V3 cut_offset{5.0, 0.0, 3.0};

    Cam at(int eye, double t, int W, int H) const {
        Cam c;
        c.R = make_rot(yaw0 + yaw_rate * t, pitch0 + pitch_rate * t);
        V3 p = p0 + vel * t;
        if (t >= cut_t) p = p + cut_offset;
        c.pos = p + c.R.c0 * (eye == 0 ? -0.5 * ipd : 0.5 * ipd);
        const double aspect = (double)W / (double)H;
        const double shear = (eye == 0 ? -1.0 : 1.0) * separation;
        c.P00 = 1.0 / tan_half_h;
        c.P11 = aspect / tan_half_h;
        c.P20 = -shear;
        c.P21 = 0.0;
        c.near_m = near_m;
        return c;
    }
};

struct Box {
    V3 lo, hi;
    int mat;
    int only_eye;
};
static const Box kBoxes[] = {
    {{-300.0, -1.65, -500.0}, {300.0, -1.5, 60.0}, 0, -1}, // ground
    {{0.3, -1.3, -3.8}, {1.1, -0.5, -3.0}, 1, -1},         // near, red/white
    {{-3.6, -1.3, -10.0}, {-1.6, 0.7, -8.0}, 2, -1},       // mid, blue/cyan
    {{3.0, -2.0, -44.0}, {11.0, 6.0, -36.0}, 3, -1},       // far, olive
    {{-47.0, -6.0, -142.0}, {-23.0, 18.0, -118.0}, 4, -1}, // very far, grey
    {{-1.55, -0.35, -6.35}, {-0.85, 0.35, -5.65}, 5, 0},   // eye 0 only: magenta
    {{0.15, 0.45, -7.35}, {0.85, 1.15, -6.65}, 6, 1},      // eye 1 only: yellow
};
static const char* kMatName[] = {"ground", "near", "mid", "far", "veryfar", "eye0obj", "eye1obj", "mover"};

static bool hit_box(const Box& b, V3 o, V3 d, double& t) {
    double t0 = 1e-6, t1 = 1e30;
    const double oo[3] = {o.x, o.y, o.z}, dd[3] = {d.x, d.y, d.z};
    const double lo[3] = {b.lo.x, b.lo.y, b.lo.z}, hi[3] = {b.hi.x, b.hi.y, b.hi.z};
    for (int i = 0; i < 3; ++i) {
        if (fabs(dd[i]) < 1e-15) {
            if (oo[i] < lo[i] || oo[i] > hi[i]) return false;
            continue;
        }
        double a = (lo[i] - oo[i]) / dd[i], c = (hi[i] - oo[i]) / dd[i];
        if (a > c) std::swap(a, c);
        t0 = std::max(t0, a);
        t1 = std::min(t1, c);
        if (t0 > t1) return false;
    }
    t = t0;
    return true;
}

static inline int ifloor(double v) { return (int)floor(v); }

static void surface_color(int mat, V3 p, float* c) {
    bool s = false;
    switch (mat) {
    case 0: {
        s = ((ifloor(p.x) + ifloor(p.z)) & 1) != 0;
        const float n = 0.04f * hnoise(ifloor(p.x * 6.0), ifloor(p.z * 6.0));
        c[0] = (s ? 0.46f : 0.36f) + n;
        c[1] = (s ? 0.42f : 0.30f) + n;
        c[2] = (s ? 0.36f : 0.24f) + n;
        break;
    }
    case 1:
        s = (ifloor((p.x + p.y + p.z) * 5.0) & 1) != 0;
        c[0] = s ? 0.80f : 0.90f; c[1] = s ? 0.16f : 0.88f; c[2] = s ? 0.12f : 0.84f;
        break;
    case 2:
        s = ((ifloor(p.x * 2.0) + ifloor(p.y * 2.0) + ifloor(p.z * 2.0)) & 1) != 0;
        c[0] = s ? 0.15f : 0.20f; c[1] = s ? 0.30f : 0.70f; c[2] = s ? 0.75f : 0.80f;
        break;
    case 3:
        s = (ifloor(p.y * 1.5) & 1) != 0;
        c[0] = s ? 0.45f : 0.32f; c[1] = s ? 0.58f : 0.45f; c[2] = s ? 0.20f : 0.15f;
        break;
    case 4:
        s = (ifloor(p.x * 0.5) & 1) != 0;
        c[0] = s ? 0.55f : 0.40f; c[1] = s ? 0.55f : 0.40f; c[2] = s ? 0.58f : 0.44f;
        break;
    case 5:
        s = (ifloor((p.x - p.y) * 8.0) & 1) != 0;
        c[0] = s ? 0.86f : 0.95f; c[1] = s ? 0.10f : 0.18f; c[2] = s ? 0.52f : 0.62f;
        break;
    case 7: // the moving box of the motion vector cases: green
        s = ((ifloor(p.x * 6.0) + ifloor(p.y * 6.0) + ifloor(p.z * 6.0)) & 1) != 0;
        c[0] = s ? 0.10f : 0.18f; c[1] = s ? 0.85f : 0.95f; c[2] = s ? 0.20f : 0.30f;
        break;
    default:
        s = (ifloor((p.x + p.y) * 8.0) & 1) != 0;
        c[0] = s ? 0.90f : 0.96f; c[1] = s ? 0.84f : 0.92f; c[2] = s ? 0.08f : 0.16f;
        break;
    }
    c[3] = 1.f;
}

static void sky_color(V3 d, float* c) {
    const double l = sqrt(dot(d, d));
    const double el = asin(std::clamp(d.y / l, -1.0, 1.0)), az = atan2(d.x, -d.z);
    c[0] = (float)(0.30 + 0.06 * sin(az * 14.0) + 0.04 * sin(az * 5.0 + el * 9.0));
    c[1] = (float)(0.50 + 0.06 * sin(el * 30.0) + 0.03 * sin(az * 23.0));
    c[2] = (float)std::clamp(0.86 - 0.12 * el + 0.04 * sin(az * 9.0 - el * 13.0), 0.0, 1.0);
    c[3] = 1.f;
}

// eye-unique objects: 1 = eye 0 magenta, 2 = eye 1 yellow; 3 = the moving box (both eyes)
static int classify(const float* c) {
    if (c[0] > 0.7f && c[1] < 0.3f && c[2] > 0.35f && c[2] < 0.75f) return 1;
    if (c[0] > 0.7f && c[1] > 0.65f && c[2] < 0.25f) return 2;
    if (c[1] > 0.75f && c[0] < 0.3f && c[2] < 0.4f) return 3;
    return 0;
}

struct Image {
    int W = 0, H = 0;
    std::vector<float> rgb;   // W*H*3, quantised to 8 bit like the RGBA8 eye texture
    std::vector<float> depth; // reversed-Z device depth near/D, 0 = sky
    std::vector<V3> hit;      // world point, or the ray direction for sky
    std::vector<uint8_t> mat; // material, 255 = sky
};

// View-dependent shading (the AFW cases only; 0 everywhere else): a glossy sheen on the near and
// mid boxes whose phase follows the direction from the surface point to the eye, so the two eyes
// (and a warp of one eye into the other) disagree on it, as reflections and speculars do.
static double g_view_dep_amp = 0.0;

static void render(const Cam& c, int eye, int W, int H, Image& img, bool with_hits, const Box* mover = nullptr) {
    img.W = W;
    img.H = H;
    img.rgb.assign((size_t)W * H * 3, 0.f);
    if (with_hits) {
        img.depth.assign((size_t)W * H, 0.f);
        img.hit.assign((size_t)W * H, V3{});
        img.mat.assign((size_t)W * H, 255);
    }
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const V3 d = c.ray(x + 0.5, y + 0.5, W, H);
            double best = 1e30;
            int bm = -1;
            for (const Box& b : kBoxes) {
                if (b.only_eye >= 0 && b.only_eye != eye) continue;
                double t;
                if (hit_box(b, c.pos, d, t) && t < best) {
                    best = t;
                    bm = b.mat;
                }
            }
            if (mover != nullptr) {
                double t;
                if (hit_box(*mover, c.pos, d, t) && t < best) {
                    best = t;
                    bm = mover->mat;
                }
            }
            float col[4];
            const size_t i = (size_t)y * W + x;
            if (bm >= 0) {
                const V3 p = c.pos + d * best;
                surface_color(bm, p, col);
                if (g_view_dep_amp > 0.0 && (bm == 1 || bm == 2)) {
                    const V3 v = c.pos - p;
                    const double s = g_view_dep_amp * sin(60.0 * atan2(v.x, v.z));
                    for (int k = 0; k < 3; ++k) col[k] = (float)std::clamp((double)col[k] + s, 0.0, 1.0);
                }
                if (with_hits) {
                    img.depth[i] = (float)(c.near_m / best);
                    img.hit[i] = p;
                    img.mat[i] = (uint8_t)bm;
                }
            } else {
                sky_color(d, col);
                if (with_hits) img.hit[i] = d;
            }
            for (int k = 0; k < 3; ++k) img.rgb[i * 3 + k] = q8(col[k]) / 255.f;
        }
    }
}

static double mae(const std::vector<float>& a, const std::vector<float>& b) {
    double s = 0;
    for (size_t i = 0; i < a.size(); ++i) s += fabs((double)a[i] - b[i]);
    return a.empty() ? 0.0 : s / (double)a.size();
}

struct Blob {
    long n[4]{};
    double sx[4]{}, sy[4]{};
    double cx(int k) const { return n[k] ? sx[k] / n[k] : -1; }
    double cy(int k) const { return n[k] ? sy[k] / n[k] : -1; }
};
static Blob blobs(const std::vector<float>& rgb, int W, int H) {
    Blob b;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float* c = &rgb[((size_t)y * W + x) * 3];
            const int k = classify(c);
            b.n[k]++;
            b.sx[k] += x;
            b.sy[k] += y;
        }
    return b;
}

struct ModCfg {
    std::string name;
    int W = 960, H = 540;
    int frames = 14;
    int reset_frame = -1, cut_frame = -1;
    int resize_frame = -1, W2 = 0, H2 = 0;
    // 0: double-wide R32_TYPELESS + DSV flag holding both eyes (Native Stereo layout, sub-rects)
    // 1: eye 0 D32_FLOAT typed (staging-copy path), eye 1 R24G8_TYPELESS (D24 plane SRV)
    // 2: eye 0 R32G8X24_TYPELESS (D32S8 plane SRV), eye 1 R32_FLOAT holding FORWARD-Z depth
    int layout = 0;
    DXGI_FORMAT color_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_RESOURCE_STATES color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES out_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    bool full_analysis = true;
    bool save_images = false;
    int save_frame = 6;
    int probe_frame = 3;
};

static bool make_mod_case(const std::string& n, ModCfg& c) {
    c = ModCfg{};
    c.name = n;
    if (n == "module-dw-r32") { c.frames = 14; c.reset_frame = 5; c.cut_frame = 9; c.save_images = true; return true; }
    if (n == "module-formats") {
        c.frames = 8; c.layout = 1; c.color_fmt = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        c.color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE; // FFX cannot express it
        return true;
    }
    if (n == "module-formats2") { c.frames = 8; c.layout = 2; c.out_state = D3D12_RESOURCE_STATE_COMMON; return true; }
    if (n == "module-recreate") { c.frames = 12; c.resize_frame = 6; c.W2 = 1280; c.H2 = 720; return true; }
    // an older same-name provider is already loaded (a game's copy): the module's full-path load must still win
    if (n == "module-decoy") { c.frames = 6; return true; }
    if (n == "module-1080p") { c.W = 1920; c.H = 1080; c.frames = 12; c.full_analysis = false; return true; }
    if (n == "module-2160p") { c.W = 3840; c.H = 2160; c.frames = 8; c.full_analysis = false; return true; }
    return false;
}

struct DepthTex {
    ComPtr<ID3D12Resource> tex;
    Tracked t;
    D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COMMON;
    bool d24 = false;       // plane 0 holds 24-bit UNORM depth in a 32-bit texel
    bool forward_z = false; // stores 1 - d
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
};

struct ModGpu {
    ComPtr<ID3D12Resource> color[2], gen[2], upload, rb_gen[2], rb_mv[2], rb_depth[2];
    Tracked t_color[2], t_gen[2];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp_color[2]{}, fp_rb_gen{}, fp_rb_mv{}, fp_rb_depth{};
    std::vector<DepthTex> depth;
    fg::DepthSource src[2];
    int src_tex[2]{0, 0};
    uint8_t* up = nullptr;
};

static bool build_gpu(Gpu& gpu, const ModCfg& cfg, int W, int H, ModGpu& g) {
    ID3D12Device* dev = gpu.dev.Get();
    if (g.upload && g.up) g.upload->Unmap(0, nullptr);
    g = ModGpu{};
    HRESULT hr = S_OK;
    UINT64 up_size = 0;
    for (int e = 0; e < 2; ++e) {
        g.color[e] = make_tex(dev, W, H, cfg.color_fmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        g.gen[e] = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!g.color[e] || !g.gen[e]) {
            say("  eye texture creation failed hr=0x%08x\n", (unsigned)hr);
            return false;
        }
        g.color[e]->SetName(L"modc_color");
        g.gen[e]->SetName(L"modc_generated");
        g.t_color[e] = {g.color[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        g.t_gen[e] = {g.gen[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        g.fp_color[e] = footprint(dev, g.color[e].Get(), up_size);
    }
    auto add_depth = [&](UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES rest, bool d24,
                         bool fwd) -> bool {
        DepthTex d;
        d.tex = make_tex(dev, w, h, f, fl, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!d.tex) {
            say("  depth texture %s creation failed hr=0x%08x\n", dxgi_name(f), (unsigned)hr);
            return false;
        }
        d.tex->SetName(L"modc_depth_source");
        d.t = {d.tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        d.rest = rest;
        d.d24 = d24;
        d.forward_z = fwd;
        d.fp = footprint(dev, d.tex.Get(), up_size); // subresource 0 = the depth plane
        g.depth.push_back(std::move(d));
        return true;
    };
    constexpr auto kPool = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; // UE's pooled SceneDepthZ rest state
    bool ok = true;
    if (cfg.layout == 0) {
        ok = add_depth(2 * W, H, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, kPool, false, false);
        g.src_tex[0] = g.src_tex[1] = 0;
        g.src[0].x = 0; g.src[0].y = 0; g.src[0].w = W; g.src[0].h = H;
        g.src[1].x = W; g.src[1].y = 0; g.src[1].w = W; g.src[1].h = H;
    } else if (cfg.layout == 1) {
        ok = add_depth(W, H, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, false, false) &&
             add_depth(W, H, DXGI_FORMAT_R24G8_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_READ, true, false);
        g.src_tex[0] = 0;
        g.src_tex[1] = 1;
    } else {
        ok = add_depth(W, H, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                       D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false, false) &&
             add_depth(W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false, true);
        g.src_tex[0] = 0;
        g.src_tex[1] = 1;
    }
    if (!ok) return false;
    for (int e = 0; e < 2; ++e) {
        const DepthTex& d = g.depth[(size_t)g.src_tex[e]];
        g.src[e].texture = d.tex.Get();
        g.src[e].state = d.rest;
        g.src[e].reversed_z = !d.forward_z;
    }
    g.upload = make_buf(dev, up_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!g.upload) return false;
    D3D12_RANGE no_read{0, 0};
    g.upload->Map(0, &no_read, (void**)&g.up);
    // readbacks: generated RGBA8, motion R16G16_FLOAT, depth R32_FLOAT (resolver output formats)
    ComPtr<ID3D12Resource> probe_mv = make_tex(dev, W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    ComPtr<ID3D12Resource> probe_d = make_tex(dev, W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    UINT64 s_gen = 0, s_mv = 0, s_d = 0;
    g.fp_rb_gen = footprint(dev, g.gen[0].Get(), s_gen);
    g.fp_rb_mv = footprint(dev, probe_mv.Get(), s_mv);
    g.fp_rb_depth = footprint(dev, probe_d.Get(), s_d);
    for (int e = 0; e < 2; ++e) {
        g.rb_gen[e] = make_buf(dev, s_gen, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        g.rb_mv[e] = make_buf(dev, s_mv, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        g.rb_depth[e] = make_buf(dev, s_d, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!g.rb_gen[e] || !g.rb_mv[e] || !g.rb_depth[e]) return false;
    }
    return true;
}

// value the depth source holds for device depth d (what the resolve pass must reproduce)
static float stored_depth(const DepthTex& d, float v, uint32_t* raw24) {
    if (d.d24) {
        const uint32_t q = (uint32_t)lround((double)v * 16777215.0);
        if (raw24) *raw24 = q;
        return (float)((double)q / 16777215.0);
    }
    return d.forward_z ? 1.0f - v : v;
}

struct EyeTotals {
    int scored = 0, ok = 0;
    double mae_ratio_sum = 0; // mae_gen / min(mae_prev, mae_curr)
    double err_mid_sum = 0;
    double mv_mean_sum = 0, mv_max = 0, depth_max = 0;
    long mv_bad = 0, contam_max = 0;
    double t_resolve = 0, t_fsr = 0;
    int t_n = 0;
};

static int run_module_case(const std::string& name, Gpu& gpu) {
    ModCfg cfg;
    if (!make_mod_case(name, cfg)) {
        say("  unknown module case\n");
        return 2;
    }
    fg::set_log_sink([](fg::LogLevel l, const char* m) {
        say("  [module %s] %s\n", l == fg::LogLevel::ERR ? "ERROR" : (l == fg::LogLevel::WARN ? "WARN" : "info"), m);
    });
    ID3D12Device* dev = gpu.dev.Get();
    ID3D12GraphicsCommandList* cl = gpu.cl.Get();

    if (name == "module-decoy") {
        const std::wstring decoy = g_opt.out_dir + L"\\decoy\\amd_fidelityfx_framegeneration_dx12.dll";
        HMODULE m = LoadLibraryW(decoy.c_str());
        say("  LoadLibraryW(decoy provider, the game's copy: %s) -> %p\n", w2a(decoy).c_str(), (void*)m);
        list_ffx_modules("decoy-preloaded");
        if (!m) {
            say("RESULT case=%s verdict=ERROR decoy_not_loaded\n", name.c_str());
            return 2;
        }
    }
    fg::Backend be;
    if (!be.load(g_opt.dll_dir.c_str())) {
        say("RESULT case=%s verdict=ERROR backend_load_failed status=\"%s\"\n", name.c_str(), be.status().c_str());
        return 2;
    }
    list_ffx_modules("after-module-load");
    fg::InputResolver res;
    if (!res.init(dev)) {
        say("RESULT case=%s verdict=ERROR resolver_init_failed status=\"%s\"\n", name.c_str(), res.status());
        return 2;
    }

    int W = cfg.W, H = cfg.H;
    ModGpu g;
    if (!build_gpu(gpu, cfg, W, H, g)) {
        say("RESULT case=%s verdict=ERROR gpu_resources\n", name.c_str());
        return 2;
    }
    ComPtr<ID3D12QueryHeap> qh;
    {
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = 6;
        dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&qh));
    }
    ComPtr<ID3D12Resource> ts_rb = make_buf(dev, 6 * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    CamPath path;
    if (cfg.cut_frame >= 0) path.cut_t = (double)cfg.cut_frame;
    const uint32_t key_base = 100000; // engine frame numbers are arbitrary; the ring is keyed by them
    fg::CameraRing& ring = fg::camera_ring();
    ring.clear();

    say("  module case %s: %dx%d frames=%d layout=%d color=%s color_state=0x%x out_state=0x%x reset=%d cut=%d resize=%d->%dx%d\n",
        name.c_str(), W, H, cfg.frames, cfg.layout, dxgi_name(cfg.color_fmt), (unsigned)cfg.color_state, (unsigned)cfg.out_state,
        cfg.reset_frame, cfg.cut_frame, cfg.resize_frame, cfg.W2, cfg.H2);

    Image cur[2], prev[2];
    EyeTotals tot[2];
    int fails = 0;
    int first_frame_at_size = 0;
    bool resize_checked = cfg.resize_frame < 0;

    for (int f = 0; f < cfg.frames; ++f) {
        if (f == cfg.resize_frame) {
            const bool nr = be.needs_recreate(dev, (uint32_t)cfg.W2, (uint32_t)cfg.H2, cfg.color_fmt, fg::ColorTransfer::SRGB);
            const auto st0 = be.stats();
            W = cfg.W2;
            H = cfg.H2;
            if (!build_gpu(gpu, cfg, W, H, g)) {
                say("RESULT case=%s verdict=ERROR gpu_resources_resize\n", name.c_str());
                return 2;
            }
            // the harness waits for the GPU every frame, so the recreate is GPU-idle safe
            const bool ok = be.ensure(dev, (uint32_t)W, (uint32_t)H, cfg.color_fmt, fg::ColorTransfer::SRGB);
            const auto st1 = be.stats();
            resize_checked = nr && ok && st1.creates == st0.creates + 1 && be.next_frame_id(0) == 0 && be.next_frame_id(1) == 0;
            say("RESULT case=%s resize_frame=%d needs_recreate=%d ensure=%d creates=%u->%u next_frame_id=%llu,%llu recreate_cpu_ms=%.1f %s\n",
                name.c_str(), f, nr ? 1 : 0, ok ? 1 : 0, st0.creates, st1.creates, (unsigned long long)be.next_frame_id(0),
                (unsigned long long)be.next_frame_id(1), st1.last_create_ms, resize_checked ? "PASS" : "FAIL");
            first_frame_at_size = f;
            prev[0] = Image{};
            prev[1] = Image{};
        }
        if (!be.ensure(dev, (uint32_t)W, (uint32_t)H, cfg.color_fmt, fg::ColorTransfer::SRGB)) {
            say("RESULT case=%s verdict=ERROR ensure_failed status=\"%s\"\n", name.c_str(), be.status().c_str());
            return 2;
        }
        if (f == 0) {
            say("  backend: provider=%s mem_ctx_mb=%.1f,%.1f create_cpu_ms=%.1f status=\"%s\"\n", be.provider_version().c_str(),
                be.context_memory_bytes(0) / 1048576.0, be.context_memory_bytes(1) / 1048576.0, be.stats().last_create_ms,
                be.status().c_str());
        }

        Cam cams[2];
        for (int e = 0; e < 2; ++e) {
            cams[e] = path.at(e, (double)f, W, H);
            render(cams[e], e, W, H, cur[e], true);
        }
        // camera ring push from another thread (the stereo hook's game-thread role); eye 1 pushes
        // projection before view to cover both orders
        const uint32_t key = key_base + (uint32_t)f;
        std::thread pusher([&] {
            for (int e = 0; e < 2; ++e) {
                const fg::Mat4 v = cams[e].view_to_world(), p = cams[e].projection();
                if (e == 0) {
                    ring.push_view(key, e, v.m);
                    ring.push_projection(key, e, p.m, (float)cams[e].near_m);
                } else {
                    ring.push_projection(key, e, p.m, (float)cams[e].near_m);
                    ring.push_view(key, e, v.m);
                }
            }
        });
        pusher.join();

        // ---- uploads
        for (int e = 0; e < 2; ++e) {
            const auto& fp = g.fp_color[e];
            for (int y = 0; y < H; ++y) {
                uint8_t* row = g.up + fp.Offset + (size_t)y * fp.Footprint.RowPitch;
                for (int x = 0; x < W; ++x) {
                    const float* c = &cur[e].rgb[((size_t)y * W + x) * 3];
                    row[x * 4 + 0] = q8(c[0]); row[x * 4 + 1] = q8(c[1]); row[x * 4 + 2] = q8(c[2]); row[x * 4 + 3] = 255;
                }
            }
        }
        for (int e = 0; e < 2; ++e) {
            const DepthTex& d = g.depth[(size_t)g.src_tex[e]];
            const uint32_t x0 = g.src[e].w ? g.src[e].x : 0;
            for (int y = 0; y < H; ++y) {
                uint8_t* row = g.up + d.fp.Offset + (size_t)y * d.fp.Footprint.RowPitch;
                for (int x = 0; x < W; ++x) {
                    const float v = cur[e].depth[(size_t)y * W + x];
                    uint32_t raw = 0;
                    const float s = stored_depth(d, v, &raw);
                    if (d.d24) memcpy(row + (size_t)(x0 + x) * 4, &raw, 4);
                    else memcpy(row + (size_t)(x0 + x) * 4, &s, 4);
                }
            }
        }

        gpu.begin();
        for (int e = 0; e < 2; ++e) {
            transition(cl, g.t_color[e], D3D12_RESOURCE_STATE_COPY_DEST);
            copy_buf_to_tex(cl, g.upload.Get(), g.fp_color[e], g.color[e].Get());
            transition(cl, g.t_color[e], cfg.color_state);
            transition(cl, g.t_gen[e], cfg.out_state);
        }
        for (auto& d : g.depth) {
            transition(cl, d.t, D3D12_RESOURCE_STATE_COPY_DEST);
            copy_buf_to_tex(cl, g.upload.Get(), d.fp, d.tex.Get());
            transition(cl, d.t, d.rest);
        }

        fg::EyeInputs in[2];
        bool resolved[2]{}, dispatched[2]{};
        for (int e = 0; e < 2; ++e) {
            cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(3 * e + 0));
            resolved[e] = res.resolve_eye(cl, e, key, g.src[e], (uint32_t)W, (uint32_t)H, in[e]);
            cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(3 * e + 1));
            if (resolved[e])
                dispatched[e] = be.dispatch_eye(cl, e, g.color[e].Get(), cfg.color_state, g.gen[e].Get(), cfg.out_state, in[e],
                                                f == cfg.reset_frame);
            cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(3 * e + 2));
        }
        // readbacks (resolver outputs rest in NON_PIXEL_SHADER_RESOURCE)
        for (int e = 0; e < 2; ++e) {
            transition(cl, g.t_gen[e], D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy_tex_to_buf(cl, g.gen[e].Get(), g.rb_gen[e].Get(), g.fp_rb_gen);
            transition(cl, g.t_gen[e], cfg.out_state);
            if (resolved[e]) {
                Tracked tm{res.motion_texture(e), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                Tracked td{res.depth_texture(e), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                transition(cl, tm, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(cl, td, D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_tex_to_buf(cl, tm.r, g.rb_mv[e].Get(), g.fp_rb_mv);
                copy_tex_to_buf(cl, td.r, g.rb_depth[e].Get(), g.fp_rb_depth);
                transition(cl, tm, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                transition(cl, td, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
        cl->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 6, ts_rb.Get(), 0);
        char tag[64];
        snprintf(tag, sizeof(tag), "module frame %d", f);
        if (!gpu.submit_wait(tag)) {
            gpu.drain(tag);
            say("RESULT case=%s verdict=ERROR device_lost_at_frame=%d backend_status=\"%s\"\n", name.c_str(), f, be.status().c_str());
            return 2;
        }
        gpu.drain(tag);
        if (!resolved[0] || !resolved[1] || !dispatched[0] || !dispatched[1]) {
            say("RESULT case=%s verdict=ERROR frame=%d resolved=%d,%d dispatched=%d,%d resolver=\"%s\" backend=\"%s\"\n", name.c_str(), f,
                resolved[0], resolved[1], dispatched[0], dispatched[1], res.status(), be.status().c_str());
            return 2;
        }

        double ts_ms[2][2]{};
        {
            UINT64* ts = nullptr;
            D3D12_RANGE rr{0, 6 * sizeof(UINT64)};
            ts_rb->Map(0, &rr, (void**)&ts);
            for (int e = 0; e < 2; ++e) {
                ts_ms[e][0] = (double)(ts[3 * e + 1] - ts[3 * e + 0]) * 1000.0 / (double)gpu.ts_freq;
                ts_ms[e][1] = (double)(ts[3 * e + 2] - ts[3 * e + 1]) * 1000.0 / (double)gpu.ts_freq;
            }
            D3D12_RANGE nw{0, 0};
            ts_rb->Unmap(0, &nw);
        }

        // ---- analysis
        const bool is_reset = f == cfg.reset_frame || f == cfg.cut_frame || f == first_frame_at_size;
        for (int e = 0; e < 2; ++e) {
            if (f - first_frame_at_size >= 2) {
                tot[e].t_resolve += ts_ms[e][0];
                tot[e].t_fsr += ts_ms[e][1];
                tot[e].t_n++;
            }
            uint8_t* pg = nullptr;
            float* pd = nullptr;
            uint16_t* pm = nullptr;
            g.rb_gen[e]->Map(0, nullptr, (void**)&pg);
            g.rb_mv[e]->Map(0, nullptr, (void**)&pm);
            g.rb_depth[e]->Map(0, nullptr, (void**)&pd);
            std::vector<float> gen((size_t)W * H * 3);
            for (int y = 0; y < H; ++y) {
                const uint8_t* row = pg + g.fp_rb_gen.Offset + (size_t)y * g.fp_rb_gen.Footprint.RowPitch;
                for (int x = 0; x < W; ++x)
                    for (int k = 0; k < 3; ++k) gen[((size_t)y * W + x) * 3 + k] = row[x * 4 + k] / 255.f;
            }
            // motion vectors + depth vs analytic (the previous camera = this eye's previous resolve)
            const bool have_prev_cam = f > 0;
            const Cam prev_cam = path.at(e, (double)(f - 1), W, H);
            double mv_sum = 0, mv_max = 0, d_max = 0;
            long mv_n = 0, mv_bad = 0, mv_skip = 0;
            const DepthTex& dsrc = g.depth[(size_t)g.src_tex[e]];
            for (int y = 0; y < H; ++y) {
                const uint16_t* mrow = (const uint16_t*)((const uint8_t*)pm + g.fp_rb_mv.Offset + (size_t)y * g.fp_rb_mv.Footprint.RowPitch);
                const float* drow = (const float*)((const uint8_t*)pd + g.fp_rb_depth.Offset + (size_t)y * g.fp_rb_depth.Footprint.RowPitch);
                for (int x = 0; x < W; ++x) {
                    const size_t i = (size_t)y * W + x;
                    float exp_d = stored_depth(dsrc, cur[e].depth[i], nullptr);
                    if (dsrc.forward_z) exp_d = 1.0f - exp_d;
                    d_max = std::max(d_max, (double)fabs(drow[x] - exp_d));
                    if (!have_prev_cam || f == cfg.cut_frame || f == first_frame_at_size) continue;
                    double px, py;
                    if (!prev_cam.project(cur[e].hit[i], cur[e].mat[i] == 255, W, H, px, py)) {
                        ++mv_skip;
                        continue;
                    }
                    const double ex = px - (x + 0.5), ey = py - (y + 0.5);
                    const double gx = h2f(mrow[x * 2 + 0]), gy = h2f(mrow[x * 2 + 1]);
                    const double err = hypot(gx - ex, gy - ey);
                    const double tol = 0.05 + 0.002 * hypot(ex, ey);
                    mv_sum += err;
                    mv_max = std::max(mv_max, err);
                    ++mv_n;
                    if (err > tol) ++mv_bad;
                }
            }
            const double mv_mean = mv_n ? mv_sum / mv_n : 0.0;
            // named probes: the pixel of each material nearest its centroid, plus a sky pixel
            if (f == cfg.probe_frame && have_prev_cam) {
                for (int m = 0; m <= 7; ++m) {
                    const uint8_t want = m == 7 ? 255 : (uint8_t)m;
                    if (m == 5 || m == 6) continue; // eye-unique objects are covered by the midpoint check
                    double sx = 0, sy = 0;
                    long n = 0;
                    for (int y = 0; y < H; ++y)
                        for (int x = 0; x < W; ++x)
                            if (cur[e].mat[(size_t)y * W + x] == want) { sx += x; sy += y; ++n; }
                    if (!n) continue;
                    sx /= n; sy /= n;
                    int bx = -1, by = -1;
                    double bd = 1e30;
                    for (int y = 0; y < H; ++y)
                        for (int x = 0; x < W; ++x)
                            if (cur[e].mat[(size_t)y * W + x] == want) {
                                const double dd = (x - sx) * (x - sx) + (y - sy) * (y - sy);
                                if (dd < bd) { bd = dd; bx = x; by = y; }
                            }
                    const size_t i = (size_t)by * W + bx;
                    double px, py;
                    if (!prev_cam.project(cur[e].hit[i], want == 255, W, H, px, py)) continue;
                    const double ex = px - (bx + 0.5), ey = py - (by + 0.5);
                    const uint16_t* mrow = (const uint16_t*)((const uint8_t*)pm + g.fp_rb_mv.Offset + (size_t)by * g.fp_rb_mv.Footprint.RowPitch);
                    const float* drow = (const float*)((const uint8_t*)pd + g.fp_rb_depth.Offset + (size_t)by * g.fp_rb_depth.Footprint.RowPitch);
                    const double gx = h2f(mrow[bx * 2]), gy = h2f(mrow[bx * 2 + 1]);
                    const double dist = cur[e].depth[i] > 0.f ? cams[e].near_m / cur[e].depth[i] : INFINITY;
                    say("RESULT case=%s probe eye=%d f=%d mat=%-7s px=(%d,%d) dist_m=%.2f depth_gpu=%.7f mv_expected=(%.4f,%.4f) mv_gpu=(%.4f,%.4f) err=%.4f\n",
                        name.c_str(), e, f, want == 255 ? "sky" : kMatName[want], bx, by, dist, drow[bx], ex, ey, gx, gy, hypot(gx - ex, gy - ey));
                }
            }
            D3D12_RANGE nw{0, 0};
            g.rb_mv[e]->Unmap(0, &nw);
            g.rb_depth[e]->Unmap(0, &nw);
            g.rb_gen[e]->Unmap(0, &nw);

            const bool was_reset = be.last_dispatch_was_reset(e);
            const double gen_vs_curr = mae(gen, cur[e].rgb);
            const double d_tol = dsrc.d24 ? 1.5e-7 : (dsrc.forward_z ? 1.5e-7 : 0.0);
            const bool depth_ok = d_max <= d_tol;
            tot[e].depth_max = std::max(tot[e].depth_max, d_max);

            if (is_reset) {
                const bool hint_ok = (f == cfg.cut_frame) ? in[e].reset_hint : true;
                const bool pass = was_reset && gen_vs_curr < 0.002 && hint_ok && depth_ok;
                say("  f=%2d eye=%d RESET-FRAME (%s) was_reset=%d reset_hint=%d gen_vs_curr=%.5f depth_max_err=%.2e %s\n", f, e,
                    f == cfg.cut_frame ? "camera cut" : (f == cfg.reset_frame ? "reset flag" : "new context"), was_reset ? 1 : 0,
                    in[e].reset_hint ? 1 : 0, gen_vs_curr, d_max, pass ? "PASS" : "FAIL");
                if (!pass) ++fails;
                if (f == cfg.reset_frame || f == cfg.cut_frame)
                    say("RESULT case=%s reset_frame f=%d eye=%d kind=%s was_reset=%d reset_hint=%d gen_vs_curr=%.5f %s\n", name.c_str(), f, e,
                        f == cfg.cut_frame ? "camera_cut" : "reset_flag", was_reset ? 1 : 0, in[e].reset_hint ? 1 : 0, gen_vs_curr,
                        pass ? "PASS" : "FAIL");
            } else {
                const bool mv_ok = mv_mean < 0.05 && mv_bad == 0;
                tot[e].mv_mean_sum += mv_mean;
                tot[e].mv_max = std::max(tot[e].mv_max, mv_max);
                tot[e].mv_bad += mv_bad;
                bool pass = mv_ok && depth_ok && !was_reset && !in[e].reset_hint;
                if (cfg.full_analysis) {
                    Image ideal;
                    render(path.at(e, f - 0.5, W, H), e, W, H, ideal, false);
                    const double m_gen = mae(gen, ideal.rgb), m_prev = mae(prev[e].rgb, ideal.rgb), m_curr = mae(cur[e].rgb, ideal.rgb);
                    const Blob bg = blobs(gen, W, H), bi = blobs(ideal.rgb, W, H), bp = blobs(prev[e].rgb, W, H), bc = blobs(cur[e].rgb, W, H);
                    const int own = e + 1, other = 2 - e;
                    const double err_mid = bg.n[own] ? hypot(bg.cx(own) - bi.cx(own), bg.cy(own) - bi.cy(own)) : 1e9;
                    const double disp = hypot(bc.cx(own) - bp.cx(own), bc.cy(own) - bp.cy(own));
                    const double tol = std::max(2.0, 0.2 * disp);
                    const bool mid_ok = bi.n[own] > 0 && bg.n[own] > bi.n[own] / 2 && err_mid <= tol &&
                                        bg.n[other] < std::max(10L, bi.n[own] / 100) && m_gen < std::min(m_prev, m_curr);
                    pass = pass && mid_ok;
                    tot[e].mae_ratio_sum += m_gen / std::max(1e-9, std::min(m_prev, m_curr));
                    tot[e].err_mid_sum += err_mid;
                    tot[e].contam_max = std::max(tot[e].contam_max, bg.n[other]);
                    say("  f=%2d eye=%d own_px=%6ld(ideal %6ld) other_px=%ld centroid_err=%.2f tol=%.2f disp=%.1f mae_gen=%.5f mae_prev=%.5f mae_curr=%.5f "
                        "mv_mean=%.4f mv_max=%.4f mv_bad=%ld mv_n=%ld mv_skip=%ld depth_max_err=%.2e resolve_ms=%.3f fsr_ms=%.3f %s\n",
                        f, e, bg.n[own], bi.n[own], bg.n[other], err_mid, tol, disp, m_gen, m_prev, m_curr, mv_mean, mv_max, mv_bad, mv_n,
                        mv_skip, d_max, ts_ms[e][0], ts_ms[e][1], pass ? "PASS" : "FAIL");
                    if (cfg.save_images && f == cfg.save_frame) {
                        fs::path dir = fs::path(g_opt.out_dir) / L"images";
                        fs::create_directories(dir);
                        const auto base = (dir / a2w(name + "_eye" + std::to_string(e) + "_f" + std::to_string(f))).wstring();
                        const int hw = W / 2, hh = H / 2;
                        write_bmp(base + L"_grid.bmp", W, H, [&](int x, int y, float* c) {
                            const int qx = x / hw, qy = y / hh, sx2 = (x % hw) * 2, sy2 = (y % hh) * 2;
                            const std::vector<float>& src = (qx == 1 && qy == 0) ? gen : (qx == 0 && qy == 0) ? prev[e].rgb
                                                          : (qx == 0) ? cur[e].rgb : ideal.rgb;
                            for (int k = 0; k < 3; ++k) c[k] = src[((size_t)sy2 * W + sx2) * 3 + k];
                            if ((x % hw) < 2 || (y % hh) < 2) c[0] = c[1] = c[2] = 1.f;
                        });
                        say("  saved %s_grid.bmp (prev | generated / current | ideal midpoint)\n", w2a(base).c_str());
                    }
                } else {
                    say("  f=%2d eye=%d mv_mean=%.4f mv_max=%.4f mv_bad=%ld mv_n=%ld mv_skip=%ld depth_max_err=%.2e resolve_ms=%.3f fsr_ms=%.3f %s\n",
                        f, e, mv_mean, mv_max, mv_bad, mv_n, mv_skip, d_max, ts_ms[e][0], ts_ms[e][1], pass ? "PASS" : "FAIL");
                }
                tot[e].scored++;
                if (pass) tot[e].ok++;
                else ++fails;
            }
        }
        for (int e = 0; e < 2; ++e) prev[e].rgb = cur[e].rgb;
    }

    // refusal checks (nothing may be recorded): an sRGB-typed color resource, an output without UAV
    if (name == "module-formats") {
        ComPtr<ID3D12Resource> srgb = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ComPtr<ID3D12Resource> no_uav = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        fg::EyeInputs in{};
        gpu.begin();
        const uint32_t key = key_base + (uint32_t)(cfg.frames - 1);
        const bool r_ok = res.resolve_eye(cl, 0, key, g.src[0], (uint32_t)W, (uint32_t)H, in);
        const uint64_t id_before = be.next_frame_id(0);
        const bool d_srgb = be.dispatch_eye(cl, 0, srgb.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, g.gen[0].Get(),
                                            cfg.out_state, in, false);
        const bool d_nouav = be.dispatch_eye(cl, 0, g.color[0].Get(), cfg.color_state, no_uav.Get(),
                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, in, false);
        gpu.submit_wait("refusal checks");
        gpu.drain("refusal checks");
        const bool ok = r_ok && !d_srgb && !d_nouav && be.next_frame_id(0) == id_before && be.available();
        say("RESULT case=%s refusal srgb_color_refused=%d no_uav_output_refused=%d frame_id_unchanged=%d still_available=%d %s\n",
            name.c_str(), d_srgb ? 0 : 1, d_nouav ? 0 : 1, be.next_frame_id(0) == id_before ? 1 : 0, be.available() ? 1 : 0,
            ok ? "PASS" : "FAIL");
        if (!ok) ++fails;
    }

    const auto st = be.stats();
    for (int e = 0; e < 2; ++e) {
        const EyeTotals& t = tot[e];
        say("RESULT case=%s eye=%d frames_ok=%d/%d mean_mae_ratio_gen_vs_best_real=%.3f mean_centroid_err_px=%.2f mv_mean_err_px=%.4f mv_max_err_px=%.4f "
            "mv_bad_px=%ld depth_max_err=%.2e contamination_max_px=%ld gpu_resolve_ms=%.3f gpu_fsr_ms=%.3f dispatches=%llu resets=%llu\n",
            name.c_str(), e, t.ok, t.scored, t.scored ? t.mae_ratio_sum / t.scored : 0.0, t.scored ? t.err_mid_sum / t.scored : 0.0,
            t.scored ? t.mv_mean_sum / t.scored : 0.0, t.mv_max, t.mv_bad, t.depth_max, t.contam_max, t.t_n ? t.t_resolve / t.t_n : 0.0,
            t.t_n ? t.t_fsr / t.t_n : 0.0, (unsigned long long)st.dispatches[e], (unsigned long long)st.resets[e]);
    }
    const std::string final_status = be.status();
    const bool healthy = be.available();
    be.shutdown(); // GPU idle: the harness waited for the last frame
    res.shutdown();
    if (g.upload && g.up) g.upload->Unmap(0, nullptr);
    gpu.drain("module teardown");
    const bool pass = fails == 0 && resize_checked && gpu.dbg_errors == 0 && gpu.dbg_warnings == 0 && healthy;
    say("RESULT case=%s verdict=%s fails=%d provider=%s backend_status=\"%s\" d3d_debug_errors=%d d3d_debug_warnings=%d last_res=%dx%d\n",
        name.c_str(), pass ? "PASS" : "FAIL", fails, be.provider_version().c_str(), final_status.c_str(), gpu.dbg_errors, gpu.dbg_warnings, W, H);
    fg::set_log_sink(nullptr);
    return pass ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------
// Mode C, motion vector tiers (phase 3): the module's tier 1 (DLSS-style motion vectors through
// dlss_mv_ring().capture, the NGX hook's path) and tier 2 (UE-encoded velocity through the real
// velocity_harvest().on_barriers barrier harvest) decoded by the resolve pass, with a moving
// object over a moving camera. The synthetic game inputs are built the way UE builds them with
// the ghosting fix active: the camera part relative to the eye's own previous draw, the object
// part over ONE engine frame (UE's previous transform is per frame). AFR (eye history two engine
// frames old, object span 2) and Synced Sequential (one tick, span 1) cadences. Checks: decoded
// vectors vs the true motion of every pixel over the eye's history (static and moving pixels
// separately), and the generated eye's moving object on the temporal midpoint.
// ---------------------------------------------------------------------------------------------
struct MvCfg {
    std::string name;
    int W = 960, H = 540;
    double render_scale = 0.75; // the motion sources are at render resolution
    int steps = 14;             // presents (one eye dispatch each); the mover leaves the view after ~15 AFR frames
    bool afr = true;
    // Native Stereo (phase 4): both eyes every engine frame, both dispatched on ONE command list
    // per frame; one double-wide depth (left eye in the left half), DLSS motion vectors of both
    // views in one double-wide texture captured once per view (keyed by view), UE velocity of
    // both views in one double-wide target captured whole (both_views) and cropped per eye half.
    bool native = false;
    int tier = 1;               // 0 camera only (baseline), 1 DLSS, 2 UE velocity
    // Native Stereo Fix: the right eye's scene pass leaves no motion source of its own (no DLSS
    // capture of view 1, its half of the velocity target never offered): it is resolved on the
    // camera tier and takes the LEFT eye's object motion through depth
    // (InputResolver::borrow_object_motion). Its vectors are checked against the truth like the
    // left eye's, mover included.
    bool nsf_borrow = false;
};

static bool make_mv_case(const std::string& n, MvCfg& c) {
    c = MvCfg{};
    c.name = n;
    if (n == "module-mv-dlss-afr") { c.tier = 1; return true; }
    if (n == "module-mv-uevel-afr") { c.tier = 2; return true; }
    if (n == "module-mv-camera-afr") { c.tier = 0; return true; }
    if (n == "module-mv-dlss-synced") { c.tier = 1; c.afr = false; return true; }
    if (n == "module-mv-uevel-synced") { c.tier = 2; c.afr = false; return true; }
    if (n == "module-mv-dlss-native") { c.tier = 1; c.afr = false; c.native = true; c.steps = 10; return true; }
    if (n == "module-mv-uevel-native") { c.tier = 2; c.afr = false; c.native = true; c.steps = 10; return true; }
    if (n == "module-mv-camera-native") { c.tier = 0; c.afr = false; c.native = true; c.steps = 10; return true; }
    if (n == "module-mv-dlss-nsf") { c.tier = 1; c.afr = false; c.native = true; c.nsf_borrow = true; c.steps = 10; return true; }
    if (n == "module-mv-uevel-nsf") { c.tier = 2; c.afr = false; c.native = true; c.nsf_borrow = true; c.steps = 10; return true; }
    return false;
}

// The moving box (both eyes), metres per engine frame.
static const V3 kMoverLo0{-1.7, -1.45, -5.0}, kMoverHi0{-0.95, -0.7, -4.25};
static const V3 kMoverVel{0.10, 0.0, 0.0};
static Box mover_at(double t) {
    Box b{};
    b.lo = kMoverLo0 + kMoverVel * t;
    b.hi = kMoverHi0 + kMoverVel * t;
    b.mat = 7;
    b.only_eye = -1;
    return b;
}

// Ray cast against the static world and the mover: material (255 = sky) and the hit / ray direction.
static int cast(const Cam& c, int eye, double px, double py, int W, int H, const Box& mover, V3& hit) {
    const V3 d = c.ray(px, py, W, H);
    double best = 1e30;
    int bm = -1;
    for (const Box& b : kBoxes) {
        if (b.only_eye >= 0 && b.only_eye != eye) continue;
        double t;
        if (hit_box(b, c.pos, d, t) && t < best) { best = t; bm = b.mat; }
    }
    double t;
    if (hit_box(mover, c.pos, d, t) && t < best) { best = t; bm = mover.mat; }
    if (bm < 0) { hit = d; return 255; }
    hit = c.pos + d * best;
    return bm;
}

static uint16_t unorm16(double v) { return (uint16_t)lround(std::clamp(v, 0.0, 1.0) * 65535.0); }

static int run_mv_case(const std::string& name, Gpu& gpu) {
    MvCfg cfg;
    if (!make_mv_case(name, cfg)) {
        say("  unknown mv case\n");
        return 2;
    }
    fg::set_log_sink([](fg::LogLevel l, const char* m) {
        say("  [module %s] %s\n", l == fg::LogLevel::ERR ? "ERROR" : (l == fg::LogLevel::WARN ? "WARN" : "info"), m);
    });
    ID3D12Device* dev = gpu.dev.Get();
    ID3D12GraphicsCommandList* cl = gpu.cl.Get();
    fg::Backend be;
    if (!be.load(g_opt.dll_dir.c_str())) {
        say("RESULT case=%s verdict=ERROR backend_load_failed status=\"%s\"\n", name.c_str(), be.status().c_str());
        return 2;
    }
    fg::InputResolver res;
    if (!res.init(dev)) {
        say("RESULT case=%s verdict=ERROR resolver_init_failed status=\"%s\"\n", name.c_str(), res.status());
        return 2;
    }
    const int W = cfg.W, H = cfg.H;
    const int RW = (int)lround(W * cfg.render_scale), RH = (int)lround(H * cfg.render_scale);
    // DLSS MV texture: the view region sits at a non-zero subrect base inside a larger texture
    // (as UE's family-sized velocity does); UE velocity: double-wide, the view in the left half.
    const int MVX = 8, MVY = 4, MVW = 2 * RW + 16, MVH = RH + 8;
    const int VW = 2 * RW, VH = RH;

    HRESULT hr = S_OK;
    ComPtr<ID3D12Resource> color[2], gen[2], depth[2], rb_gen[2], rb_mv[2];
    Tracked t_color[2], t_gen[2], t_depth[2];
    UINT64 up_size = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp_color[2]{}, fp_depth[2]{}, fp_dlss{}, fp_vel{}, fp_rb_gen{}, fp_rb_mv{};
    constexpr auto kDepthRest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    for (int e = 0; e < 2; ++e) {
        color[e] = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        gen[e] = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &hr);
        depth[e] = make_tex(dev, W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!color[e] || !gen[e] || !depth[e]) {
            say("RESULT case=%s verdict=ERROR textures hr=0x%08x\n", name.c_str(), (unsigned)hr);
            return 2;
        }
        t_color[e] = {color[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        t_gen[e] = {gen[e].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        t_depth[e] = {depth[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        fp_color[e] = footprint(dev, color[e].Get(), up_size);
        fp_depth[e] = footprint(dev, depth[e].Get(), up_size);
    }
    ComPtr<ID3D12Resource> dlss_mv = make_tex(dev, MVW, MVH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                              D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    ComPtr<ID3D12Resource> velocity = make_tex(dev, VW, VH, DXGI_FORMAT_R16G16B16A16_UNORM,
                                               D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!dlss_mv || !velocity) {
        say("RESULT case=%s verdict=ERROR motion textures hr=0x%08x\n", name.c_str(), (unsigned)hr);
        return 2;
    }
    // A post-process-like target of the same shape and format, transitioned the same way AFTER
    // the velocity target each frame: the harvest must keep the first target of the frame.
    // (created with the clear value it is cleared to: no debug-layer perf warning)
    ComPtr<ID3D12Resource> decoy;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = velocity->GetDesc();
        D3D12_CLEAR_VALUE cv{};
        cv.Format = rd.Format;
        for (float& v : cv.Color) v = 0.9f;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                          IID_PPV_ARGS(&decoy));
    }
    if (!decoy) {
        say("RESULT case=%s verdict=ERROR decoy texture\n", name.c_str());
        return 2;
    }
    {
        // garbage (never decoded if the harvest keeps the right target): clear to 0.9
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        ComPtr<ID3D12DescriptorHeap> rtv;
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv));
        dev->CreateRenderTargetView(decoy.Get(), nullptr, rtv->GetCPUDescriptorHandleForHeapStart());
        gpu.begin();
        const float c[4]{0.9f, 0.9f, 0.9f, 0.9f};
        cl->ClearRenderTargetView(rtv->GetCPUDescriptorHandleForHeapStart(), c, 0, nullptr);
        gpu.submit_wait("decoy clear");
    }
    Tracked t_decoy{decoy.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET};
    dlss_mv->SetName(L"mv_case_dlss_motion_vectors");
    velocity->SetName(L"mv_case_ue_velocity");
    decoy->SetName(L"mv_case_decoy_target");
    Tracked t_dlss{dlss_mv.Get(), D3D12_RESOURCE_STATE_COPY_DEST}, t_vel{velocity.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
    fp_dlss = footprint(dev, dlss_mv.Get(), up_size);
    fp_vel = footprint(dev, velocity.Get(), up_size);
    // Native: the engine's ONE double-wide depth (left eye in the left half), cropped per eye.
    ComPtr<ID3D12Resource> depth_dw;
    Tracked t_depth_dw{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp_depth_dw{};
    if (cfg.native) {
        depth_dw = make_tex(dev, 2 * W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!depth_dw) {
            say("RESULT case=%s verdict=ERROR double-wide depth hr=0x%08x\n", name.c_str(), (unsigned)hr);
            return 2;
        }
        depth_dw->SetName(L"mv_case_double_wide_depth");
        t_depth_dw = {depth_dw.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        fp_depth_dw = footprint(dev, depth_dw.Get(), up_size);
    }
    ComPtr<ID3D12Resource> upload = make_buf(dev, up_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* up = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (!upload || FAILED(upload->Map(0, &no_read, (void**)&up))) {
        say("RESULT case=%s verdict=ERROR upload\n", name.c_str());
        return 2;
    }
    {
        ComPtr<ID3D12Resource> probe_mv = make_tex(dev, W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        UINT64 s_gen = 0, s_mv = 0;
        fp_rb_gen = footprint(dev, gen[0].Get(), s_gen);
        fp_rb_mv = footprint(dev, probe_mv.Get(), s_mv);
        for (int e = 0; e < 2; ++e) {
            rb_gen[e] = make_buf(dev, s_gen, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            rb_mv[e] = make_buf(dev, s_mv, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        }
    }
    if (!be.ensure(dev, (uint32_t)W, (uint32_t)H, DXGI_FORMAT_R8G8B8A8_UNORM, fg::ColorTransfer::SRGB)) {
        say("RESULT case=%s verdict=ERROR ensure_failed status=\"%s\"\n", name.c_str(), be.status().c_str());
        return 2;
    }

    CamPath path;
    const uint32_t key_base = 200000;
    fg::CameraRing& ring = fg::camera_ring();
    ring.clear();
    fg::dlss_mv_ring().set_enabled(cfg.tier == 1);
    fg::VelocityHarvest::Config hc{};
    hc.enabled = cfg.tier == 2;
    hc.target_w = (uint32_t)(2 * W); // the engine's double-wide stereo target
    hc.target_h = (uint32_t)H;
    hc.eyes_in_target = 2;
    hc.both_views = cfg.native;
    fg::velocity_harvest().configure(hc);
    const float span = cfg.afr ? 2.0f : 1.0f;
    const char* cadence = cfg.native ? "native" : cfg.afr ? "afr" : "synced";
    say("  mv case %s: eye %dx%d render %dx%d cadence=%s tier=%s span=%.0f dlss_tex=%dx%d@(%d,%d) velocity_tex=%dx%d\n", name.c_str(),
        W, H, RW, RH, cadence, cfg.tier == 1 ? "dlss" : cfg.tier == 2 ? "ue-velocity" : "camera", span, MVW, MVH,
        MVX, MVY, VW, VH);

    Image cur[2], prev[2];
    bool first[2]{true, true};
    int fails = 0, scored = 0, tier_mismatch = 0, borrow_fail = 0;
    double st_err_sum = 0, mo_err_sum = 0, mid_err_sum = 0, mid_cam_sum = 0;
    double mo_err_eye[2]{};
    long mo_n_eye[2]{};
    long st_n = 0, st_bad = 0, mo_n = 0, mo_bad = 0;

    std::vector<uint8_t> rmat_eye[2]{std::vector<uint8_t>((size_t)RW * RH), std::vector<uint8_t>((size_t)RW * RH)};
    for (int s = 0; s < cfg.steps; ++s) {
        // AFR: one eye per engine frame, its history two frames old. Synced: both eyes per tick,
        // one eye per present (stash / publish), the history one tick old. Native: both eyes every
        // engine frame, both resolved + dispatched on this present's one command list, the
        // history one engine frame old.
        int eyes[2]{s & 1, -1};
        int n_eyes = 1;
        if (cfg.native) {
            eyes[0] = 0;
            eyes[1] = 1;
            n_eyes = 2;
        }
        const double tc = (cfg.native || cfg.afr) ? (double)s : (double)(s / 2);
        const double tp = tc - (cfg.afr ? 2.0 : 1.0); // the eye's previous draw
        const double t_obj_prev = tc - 1.0;           // UE's previous object transform: one engine frame
        const uint32_t key = key_base + (uint32_t)s;
        const Box mover = mover_at(tc);
        Cam cams[2], cams_prev[2];
        for (int k = 0; k < n_eyes; ++k) {
            const int e = eyes[k];
            cams[e] = path.at(e, tc, W, H);
            cams_prev[e] = path.at(e, tp, W, H);
            render(cams[e], e, W, H, cur[e], true, &mover);
            const fg::Mat4 v = cams[e].view_to_world(), p = cams[e].projection();
            ring.push_view(key, e, v.m);
            ring.push_projection(key, e, p.m, (float)cams[e].near_m);
        }

        // ---- synthetic game motion sources at render resolution
        // DLSS: raw = (previous - current render pixels) / render size, MV scale = render size.
        // UE: EncodeVelocityToTexture of V = NDC current - previous (y up), written for the mover only.
        // AFR / Synced: the one view at the subrect base (DLSS) / in the left half (UE velocity, the
        // right half is garbage). Native: view e at x + e * RW in both (UE's view rects side by side).
        const float mv_scale[2]{(float)RW, (float)RH};
        for (int y = 0; y < MVH; ++y) {
            uint16_t* row = (uint16_t*)(up + fp_dlss.Offset + (size_t)y * fp_dlss.Footprint.RowPitch);
            for (int x = 0; x < MVW; ++x) { row[x * 2] = f2h(9000.f); row[x * 2 + 1] = f2h(-9000.f); } // garbage outside the view
        }
        for (int y = 0; y < VH; ++y) {
            uint16_t* row = (uint16_t*)(up + fp_vel.Offset + (size_t)y * fp_vel.Footprint.RowPitch);
            for (int x = 0; x < VW; ++x)
                for (int k = 0; k < 4; ++k) row[x * 4 + k] = (!cfg.native && x >= RW) ? unorm16(0.9) : 0; // AFR right half: garbage
        }
        for (int k = 0; k < n_eyes; ++k) {
            const int e = eyes[k];
            const int ox = cfg.native ? e * RW : 0;
            const Cam& cam = cams[e];
            const Cam& cam_prev = cams_prev[e];
            for (int ry = 0; ry < RH; ++ry) {
                uint16_t* drow = (uint16_t*)(up + fp_dlss.Offset + (size_t)(ry + MVY) * fp_dlss.Footprint.RowPitch);
                uint16_t* vrow = (uint16_t*)(up + fp_vel.Offset + (size_t)ry * fp_vel.Footprint.RowPitch);
                for (int rx = 0; rx < RW; ++rx) {
                    V3 hit;
                    const int m = cast(cam, e, rx + 0.5, ry + 0.5, RW, RH, mover, hit);
                    rmat_eye[e][(size_t)ry * RW + rx] = (uint8_t)m;
                    const bool is_mover = m == 7;
                    const V3 prev_pt = is_mover ? hit - kMoverVel * (tc - t_obj_prev) : hit;
                    double ppx, ppy;
                    float mvx = 0.f, mvy = 0.f;
                    const bool ok = cam_prev.project(prev_pt, m == 255, RW, RH, ppx, ppy);
                    if (ok) {
                        mvx = (float)(ppx - (rx + 0.5));
                        mvy = (float)(ppy - (ry + 0.5));
                    }
                    drow[(rx + MVX + ox) * 2 + 0] = f2h(mvx / (float)RW);
                    drow[(rx + MVX + ox) * 2 + 1] = f2h(mvy / (float)RH);
                    if (is_mover && ok) {
                        const double cnx = (rx + 0.5) / RW * 2.0 - 1.0, cny = 1.0 - (ry + 0.5) / RH * 2.0;
                        const double pnx = ppx / RW * 2.0 - 1.0, pny = 1.0 - ppy / RH * 2.0;
                        const double vx = cnx - pnx, vy = cny - pny;
                        vrow[(rx + ox) * 4 + 0] = unorm16(vx * (0.499 * 0.5) + 32767.0 / 65535.0);
                        vrow[(rx + ox) * 4 + 1] = unorm16(vy * (0.499 * 0.5) + 32767.0 / 65535.0);
                        vrow[(rx + ox) * 4 + 2] = unorm16(0.5);
                        vrow[(rx + ox) * 4 + 3] = unorm16(0.5);
                    }
                }
            }
            // color + depth of this eye (Native: its half of the one double-wide depth)
            for (int y = 0; y < H; ++y) {
                uint8_t* row = up + fp_color[e].Offset + (size_t)y * fp_color[e].Footprint.RowPitch;
                float* drow = cfg.native ? (float*)(up + fp_depth_dw.Offset + (size_t)y * fp_depth_dw.Footprint.RowPitch) + e * W
                                         : (float*)(up + fp_depth[e].Offset + (size_t)y * fp_depth[e].Footprint.RowPitch);
                for (int x = 0; x < W; ++x) {
                    const float* c = &cur[e].rgb[((size_t)y * W + x) * 3];
                    row[x * 4 + 0] = q8(c[0]); row[x * 4 + 1] = q8(c[1]); row[x * 4 + 2] = q8(c[2]); row[x * 4 + 3] = 255;
                    drow[x] = cur[e].depth[(size_t)y * W + x];
                }
            }
        }

        gpu.begin();
        for (int k = 0; k < n_eyes; ++k) {
            const int e = eyes[k];
            transition(cl, t_color[e], D3D12_RESOURCE_STATE_COPY_DEST);
            copy_buf_to_tex(cl, upload.Get(), fp_color[e], color[e].Get());
            transition(cl, t_color[e], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            if (!cfg.native) {
                transition(cl, t_depth[e], D3D12_RESOURCE_STATE_COPY_DEST);
                copy_buf_to_tex(cl, upload.Get(), fp_depth[e], depth[e].Get());
                transition(cl, t_depth[e], kDepthRest);
            }
        }
        if (cfg.native) {
            transition(cl, t_depth_dw, D3D12_RESOURCE_STATE_COPY_DEST);
            copy_buf_to_tex(cl, upload.Get(), fp_depth_dw, depth_dw.Get());
            transition(cl, t_depth_dw, kDepthRest);
        }
        transition(cl, t_dlss, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_buf_to_tex(cl, upload.Get(), fp_dlss, dlss_mv.Get());
        transition(cl, t_dlss, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); // DLSS inputs are evaluated in NPSR
        transition(cl, t_vel, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_buf_to_tex(cl, upload.Get(), fp_vel, velocity.Get());
        transition(cl, t_vel, D3D12_RESOURCE_STATE_RENDER_TARGET); // "the velocity pass wrote it"

        // the game's own barrier leaving the velocity pass, then the module's post-original harvest
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = velocity.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            cl->ResourceBarrier(1, &b);
            t_vel.s = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            fg::velocity_harvest().on_barriers(cl, 1, &b, key);
            // the decoy, later in the same frame (a post-process buffer of the same shape)
            transition(cl, t_decoy, D3D12_RESOURCE_STATE_RENDER_TARGET);
            b.Transition.pResource = decoy.Get();
            cl->ResourceBarrier(1, &b);
            t_decoy.s = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            fg::velocity_harvest().on_barriers(cl, 1, &b, key);
        }
        // the NGX hook's DLSS copy (subrect base + render size); Native: one evaluate per view,
        // the right view at its own subrect base, keyed by view (the hook names it by position)
        if (fg::dlss_mv_ring().enabled()) {
            if (cfg.native) {
                for (int v = 0; v < (cfg.nsf_borrow ? 1 : 2); ++v) { // NSF: the left view's evaluate only
                    fg::dlss_mv_ring().capture(cl, dlss_mv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                               MVX + v * RW, MVY, RW, RH, key, mv_scale, v);
                }
            } else {
                fg::dlss_mv_ring().capture(cl, dlss_mv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, MVX, MVY, RW, RH,
                                           key, mv_scale);
            }
        }

        const fg::MotionTier want = cfg.tier == 1 ? fg::MotionTier::DLSS_INPUTS
                                  : cfg.tier == 2 ? fg::MotionTier::UE_VELOCITY
                                                  : fg::MotionTier::CAMERA_ONLY;
        fg::EyeInputs in_eye[2]{};
        bool resolved[2]{}, dispatched[2]{};
        // As the compositor does: every eye of the present is resolved first, then the masked
        // eye takes the other eye's object motion, then the eyes are dispatched.
        for (int k = 0; k < n_eyes; ++k) {
            const int e = eyes[k];
            // the compositor's tier pick (DLSS > UE velocity > camera); Native: the eye's view
            const bool masked = cfg.nsf_borrow && e == 1; // NSF right eye: no motion source of its own
            fg::MotionCapture capd{};
            fg::MotionInput mi{};
            const bool have_dlss = !masked && fg::dlss_mv_ring().find(key, capd, cfg.native ? e : -1);
            const bool have_vel = !masked && !have_dlss && fg::velocity_ring().find(key, capd);
            if (have_dlss || have_vel) {
                mi.tier = have_dlss ? fg::MotionTier::DLSS_INPUTS : fg::MotionTier::UE_VELOCITY;
                mi.texture = capd.texture.Get();
                mi.state = capd.state;
                mi.srv_format = capd.srv_format;
                mi.w = capd.w;
                mi.h = capd.h;
                if (have_vel && cfg.native) { // both views captured whole: the eye's half
                    mi.x = e == 0 ? 0 : capd.w / 2;
                    mi.w = capd.w / 2;
                }
                mi.scale[0] = capd.scale[0];
                mi.scale[1] = capd.scale[1];
                mi.object_span = span;
            }
            fg::DepthSource ds{};
            ds.texture = cfg.native ? depth_dw.Get() : depth[e].Get();
            ds.state = kDepthRest;
            ds.reversed_z = true;
            if (cfg.native) { // the eye's half of the double-wide depth
                ds.x = (uint32_t)(e * W);
                ds.w = (uint32_t)W;
                ds.h = (uint32_t)H;
            }
            resolved[e] = res.resolve_eye(cl, e, key, ds, (uint32_t)W, (uint32_t)H, in_eye[e],
                                          mi.tier != fg::MotionTier::CAMERA_ONLY ? &mi : nullptr);
        }
        if (cfg.nsf_borrow && resolved[0] && resolved[1] && !res.borrow_object_motion(cl, 1, key, in_eye[1])) {
            say("  step=%2d other-eye motion pass refused: %s\n", s, res.borrow_status());
            ++borrow_fail;
        }
        for (int k = 0; k < n_eyes; ++k) {
            const int e = eyes[k];
            if (resolved[e])
                dispatched[e] = be.dispatch_eye(cl, e, color[e].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, gen[e].Get(),
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, in_eye[e], first[e]);
            transition(cl, t_gen[e], D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy_tex_to_buf(cl, gen[e].Get(), rb_gen[e].Get(), fp_rb_gen);
            transition(cl, t_gen[e], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            if (resolved[e]) {
                Tracked tm{res.motion_texture(e), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                transition(cl, tm, D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_tex_to_buf(cl, tm.r, rb_mv[e].Get(), fp_rb_mv);
                transition(cl, tm, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
        char tag[64];
        snprintf(tag, sizeof(tag), "mv step %d", s);
        if (!gpu.submit_wait(tag)) {
            gpu.drain(tag);
            say("RESULT case=%s verdict=ERROR device_lost_at_step=%d\n", name.c_str(), s);
            return 2;
        }
        gpu.drain(tag);
        fg::advance_present_serial(); // the compositor bumps it once per present, after its lookups

        for (int k = 0; k < n_eyes; ++k) {
            const int e = eyes[k];
            const fg::EyeInputs& in = in_eye[e];
            const Cam& cam_prev = cams_prev[e];
            const std::vector<uint8_t>& rmat = rmat_eye[e];
            if (!resolved[e] || !dispatched[e]) {
                say("RESULT case=%s verdict=ERROR step=%d eye=%d resolved=%d dispatched=%d resolver=\"%s\" backend=\"%s\"\n",
                    name.c_str(), s, e, resolved[e], dispatched[e], res.status(), be.status().c_str());
                return 2;
            }
            if (in.tier != want) ++tier_mismatch;
            if (cfg.nsf_borrow && in.motion_from_other_eye != (e == 1 && cfg.tier != 0)) ++tier_mismatch;

            // ---- analysis (from each eye's second dispatch on: it has a history)
            if (!first[e]) {
                uint8_t* pg = nullptr;
                uint16_t* pm = nullptr;
                rb_gen[e]->Map(0, nullptr, (void**)&pg);
                rb_mv[e]->Map(0, nullptr, (void**)&pm);
                std::vector<float> genimg((size_t)W * H * 3);
                for (int y = 0; y < H; ++y) {
                    const uint8_t* row = pg + fp_rb_gen.Offset + (size_t)y * fp_rb_gen.Footprint.RowPitch;
                    for (int x = 0; x < W; ++x)
                        for (int c = 0; c < 3; ++c) genimg[((size_t)y * W + x) * 3 + c] = row[x * 4 + c] / 255.f;
                }
                // decoded vectors vs the TRUE motion over the eye's history (mover: tc - tp frames)
                double ses = 0, mes = 0;
                long sn = 0, sb = 0, mn = 0, mb = 0;
                for (int y = 1; y < H - 1; ++y) {
                    const uint16_t* mrow = (const uint16_t*)((const uint8_t*)pm + fp_rb_mv.Offset + (size_t)y * fp_rb_mv.Footprint.RowPitch);
                    for (int x = 1; x < W - 1; ++x) {
                        const size_t i = (size_t)y * W + x;
                        const uint8_t m = cur[e].mat[i];
                        // interior pixels only, and the render texel the pass samples must see the same surface
                        if (cur[e].mat[i - 1] != m || cur[e].mat[i + 1] != m || cur[e].mat[i - W] != m || cur[e].mat[i + W] != m) continue;
                        const int rx = std::min(RW - 1, (int)((x + 0.5) / W * RW)), ry = std::min(RH - 1, (int)((y + 0.5) / H * RH));
                        if (rmat[(size_t)ry * RW + rx] != m) continue;
                        const bool is_mover = m == 7;
                        if (is_mover && cfg.tier == 0) continue; // the camera tier does not know object motion
                        const V3 prev_pt = is_mover ? cur[e].hit[i] - kMoverVel * (tc - tp) : cur[e].hit[i];
                        double px, py;
                        if (!cam_prev.project(prev_pt, m == 255, W, H, px, py)) continue;
                        const double ex = px - (x + 0.5), ey = py - (y + 0.5);
                        const double gx = h2f(mrow[x * 2]), gy = h2f(mrow[x * 2 + 1]);
                        const double err = hypot(gx - ex, gy - ey);
                        const double mag = hypot(ex, ey);
                        // DLSS static pixels are point-sampled render-res vectors; the camera term is exact
                        const double tol = is_mover ? 0.75 + 0.05 * mag : (cfg.tier == 1 ? 0.75 + 0.03 * mag : 0.05 + 0.002 * mag);
                        if (is_mover) { mes += err; ++mn; if (err > tol) ++mb; }
                        else { ses += err; ++sn; if (err > tol) ++sb; }
                    }
                }
                D3D12_RANGE nw{0, 0};
                rb_mv[e]->Unmap(0, &nw);
                rb_gen[e]->Unmap(0, &nw);
                st_err_sum += ses; st_n += sn; st_bad += sb;
                mo_err_sum += mes; mo_n += mn; mo_bad += mb;
                mo_err_eye[e] += mes; mo_n_eye[e] += mn;

                // generated eye vs the ideal temporal midpoint (camera AND mover at the midpoint)
                const double tmid = 0.5 * (tc + tp);
                Image ideal;
                const Box mover_mid = mover_at(tmid);
                render(path.at(e, tmid, W, H), e, W, H, ideal, false, &mover_mid);
                const Blob bg = blobs(genimg, W, H), bi = blobs(ideal.rgb, W, H), bp = blobs(prev[e].rgb, W, H), bc = blobs(cur[e].rgb, W, H);
                const double m_gen = mae(genimg, ideal.rgb), m_prev = mae(prev[e].rgb, ideal.rgb), m_curr = mae(cur[e].rgb, ideal.rgb);
                const double mov_err = bg.n[3] ? hypot(bg.cx(3) - bi.cx(3), bg.cy(3) - bi.cy(3)) : 1e9;
                const double mov_disp = hypot(bc.cx(3) - bp.cx(3), bc.cy(3) - bp.cy(3));
                const double mov_tol = std::max(2.0, 0.2 * mov_disp);
                const int own = e + 1;
                const double own_err = bg.n[own] ? hypot(bg.cx(own) - bi.cx(own), bg.cy(own) - bi.cy(own)) : 1e9;
                const double own_tol = std::max(2.0, 0.2 * hypot(bc.cx(own) - bp.cx(own), bc.cy(own) - bp.cy(own)));
                const bool reset_now = be.last_dispatch_was_reset(e);
                const bool mid_ok = bi.n[3] > 0 && bg.n[3] > bi.n[3] / 2 && mov_err <= mov_tol && own_err <= own_tol &&
                                    m_gen < std::min(m_prev, m_curr) && !reset_now;
                const bool mv_ok = cfg.tier == 0 ? (sn > 0 && sb * 200 <= sn)
                                                 : (sn > 0 && mn > 0 && sb * 100 <= sn && mb * 20 <= mn && mes / mn < 1.0);
                const bool pass = mid_ok && mv_ok && in.tier == want;
                say("  step=%2d eye=%d t=%.0f hist=%.0f tier=%d static: n=%ld mean_err=%.3f bad=%ld | mover: n=%ld mean_err=%.3f bad=%ld | "
                    "mid: mover_err=%.2f tol=%.2f disp=%.1f own_err=%.2f mae_gen=%.5f prev=%.5f curr=%.5f reset=%d %s\n",
                    s, e, tc, tp, (int)in.tier, sn, sn ? ses / sn : 0.0, sb, mn, mn ? mes / mn : 0.0, mb, mov_err, mov_tol, mov_disp, own_err,
                    m_gen, m_prev, m_curr, reset_now ? 1 : 0, pass ? "PASS" : "FAIL");
                ++scored;
                mid_err_sum += mov_err;
                mid_cam_sum += mov_disp;
                if (!pass) ++fails;
            }
            prev[e].rgb = cur[e].rgb;
            first[e] = false;
        }
    }

    const auto dl = fg::dlss_mv_ring().stats();
    const auto vr = fg::velocity_ring().stats();
    const auto vc = fg::velocity_harvest().census();
    say("RESULT case=%s cadence=%s tier=%s span=%.0f scored=%d fails=%d tier_mismatch=%d static_mean_err_px=%.3f static_bad=%ld/%ld "
        "mover_mean_err_px=%.3f mover_bad=%ld/%ld mean_mover_midpoint_err_px=%.2f mean_mover_disp_px=%.1f dlss_captures=%llu "
        "velocity_captures=%llu velocity_candidates=%llu velocity_matched=%llu velocity_other_targets_ignored=%llu\n",
        name.c_str(), cadence, cfg.tier == 1 ? "dlss" : cfg.tier == 2 ? "ue-velocity" : "camera", span, scored, fails,
        tier_mismatch, st_n ? st_err_sum / st_n : 0.0, st_bad, st_n, mo_n ? mo_err_sum / mo_n : 0.0, mo_bad, mo_n,
        scored ? mid_err_sum / scored : 0.0, scored ? mid_cam_sum / scored : 0.0, (unsigned long long)dl.captures,
        (unsigned long long)vr.captures, (unsigned long long)vc.format_matches, (unsigned long long)vc.extent_matches,
        (unsigned long long)vc.other_targets);
    if (cfg.nsf_borrow) {
        say("RESULT case=%s nsf: right eye from the left eye's vectors: borrow_refused=%d status=\"%s\" "
            "mover_mean_err_px L=%.3f (n=%ld) R=%.3f (n=%ld)\n",
            name.c_str(), borrow_fail, res.borrow_status(), mo_n_eye[0] ? mo_err_eye[0] / mo_n_eye[0] : 0.0, mo_n_eye[0],
            mo_n_eye[1] ? mo_err_eye[1] / mo_n_eye[1] : 0.0, mo_n_eye[1]);
    }
    fg::dlss_mv_ring().set_enabled(false);
    fg::velocity_harvest().configure({});
    const bool healthy = be.available();
    be.shutdown();
    res.shutdown();
    upload->Unmap(0, nullptr);
    gpu.drain("mv teardown");
    // the decoy was offered once per step and must never have been captured
    const bool decoy_ok = cfg.tier != 2 || (vc.other_targets == (uint64_t)cfg.steps && vr.captures == (uint64_t)cfg.steps);
    const bool pass = fails == 0 && tier_mismatch == 0 && borrow_fail == 0 && scored > 0 && healthy && decoy_ok &&
                      gpu.dbg_errors == 0 && gpu.dbg_warnings == 0 && (!cfg.nsf_borrow || mo_n_eye[1] > 0);
    say("RESULT case=%s verdict=%s fails=%d decoy_ok=%d d3d_debug_errors=%d d3d_debug_warnings=%d\n", name.c_str(),
        pass ? "PASS" : "FAIL", fails, decoy_ok ? 1 : 0, gpu.dbg_errors, gpu.dbg_warnings);
    fg::set_log_sink(nullptr);
    return pass ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------
// Mode C, AFW-like eye streams (phase 5, experimental: frame generation on top of Alternate Frame
// Warping). Each engine frame renders ONE eye (alternating) and the other eye is a disparity warp
// of it - the PDAFW plugin's role, emulated on the CPU: forward warp with the true depth, nearest
// surface wins, the holes either left black or filled from the farther row neighbour. Each eye's
// FSR stream therefore alternates a true render and a warped image. The rendered eye's depth is its
// own; the warped eye's depth is the module's DepthReprojector output (the rendered eye's resolved
// depth reprojected into the warped eye's camera) and its motion vectors the camera tier on it.
// Baseline ("AFR-like"): the same per-eye stream timing with true renders only (each eye's own
// renders, one stream step apart, as AFR + frame generation interpolates them). Reported per pass:
// the generated frames' error against the ideal temporal midpoint and its ratio to the baseline,
// the warped frames' own error (what the real presents show). PASS / FAIL checks: the reprojected
// depth and the warped eye's motion vectors against the truth, every resolve / dispatch running,
// and a clean debug layer. The image quality numbers are measurements, not pass criteria.
// ---------------------------------------------------------------------------------------------
struct AfwPass {
    const char* name;
    bool afw;        // false: the AFR-like baseline (true renders only)
    bool fill;       // AFW: holes filled from the farther neighbour (else black)
    double view_dep; // g_view_dep_amp for this pass
};
static const AfwPass kAfwPasses[] = {
    {"baseline", false, true, 0.0},
    {"afw-fill", true, true, 0.0},
    {"afw-holes", true, false, 0.0},
    {"baseline-viewdep", false, true, 0.10},
    {"afw-fill-viewdep", true, true, 0.10},
};

// The plugin's warp, emulated: src (eye r, with hits) forward-warped into cam_w. Same +-0.55 px row
// footprint as the module's depth pass, nearest (forward distance) wins. hole = no sample landed.
static void cpu_warp(const Image& src, const Cam& cam_w, int W, int H, bool fill, std::vector<float>& rgb,
                     std::vector<uint8_t>& hole) {
    std::vector<double> dist((size_t)W * H, -1.0);
    rgb.assign((size_t)W * H * 3, 0.f);
    hole.assign((size_t)W * H, 1);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t i = (size_t)y * W + x;
            const bool sky = src.mat[i] == 255;
            double px, py;
            if (!cam_w.project(src.hit[i], sky, W, H, px, py) || !(py >= 0.0 && py < H)) continue;
            const double dd = sky ? 1e30 : -cam_w.R.apply_t(src.hit[i] - cam_w.pos).z;
            const int yy = (int)floor(py);
            const int x0 = std::max((int)ceil(px - 1.05), 0), x1 = std::min((int)floor(px + 0.05), W - 1);
            for (int xx = x0; xx <= x1; ++xx) {
                const size_t j = (size_t)yy * W + xx;
                if (dist[j] < 0.0 || dd < dist[j]) {
                    dist[j] = dd;
                    for (int k = 0; k < 3; ++k) rgb[j * 3 + k] = src.rgb[i * 3 + k];
                    hole[j] = 0;
                }
            }
        }
    }
    if (!fill) return;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t j = (size_t)y * W + x;
            if (!hole[j]) continue;
            int l = -1, r = -1;
            for (int k = 1; k <= 128 && x - k >= 0; ++k)
                if (!hole[(size_t)y * W + x - k]) { l = x - k; break; }
            for (int k = 1; k <= 128 && x + k < W; ++k)
                if (!hole[(size_t)y * W + x + k]) { r = x + k; break; }
            int s = -1;
            if (l >= 0 && r >= 0) s = dist[(size_t)y * W + l] >= dist[(size_t)y * W + r] ? l : r; // the farther one
            else s = l >= 0 ? l : r;
            if (s >= 0)
                for (int k = 0; k < 3; ++k) rgb[j * 3 + k] = rgb[((size_t)y * W + s) * 3 + k];
        }
    }
}

// Fraction of pixels whose largest channel error against ref exceeds 0.1 (a visible artifact;
// MAE dilutes local ones such as holes and shimmer at silhouettes).
static double bad_frac(const std::vector<float>& a, const std::vector<float>& ref) {
    long bad = 0;
    const size_t n = a.size() / 3;
    for (size_t i = 0; i < n; ++i) {
        float m = 0.f;
        for (int k = 0; k < 3; ++k) m = std::max(m, fabsf(a[i * 3 + k] - ref[i * 3 + k]));
        if (m > 0.1f) ++bad;
    }
    return n ? (double)bad / (double)n : 0.0;
}

static int run_afw_case(const std::string& name, Gpu& gpu) {
    fg::set_log_sink([](fg::LogLevel l, const char* m) {
        say("  [module %s] %s\n", l == fg::LogLevel::ERR ? "ERROR" : (l == fg::LogLevel::WARN ? "WARN" : "info"), m);
    });
    ID3D12Device* dev = gpu.dev.Get();
    ID3D12GraphicsCommandList* cl = gpu.cl.Get();
    fg::Backend be;
    if (!be.load(g_opt.dll_dir.c_str())) {
        say("RESULT case=%s verdict=ERROR backend_load_failed status=\"%s\"\n", name.c_str(), be.status().c_str());
        return 2;
    }
    fg::InputResolver res;
    fg::DepthReprojector rep;
    if (!res.init(dev) || !rep.init(dev)) {
        say("RESULT case=%s verdict=ERROR init_failed resolver=\"%s\" reprojector=\"%s\"\n", name.c_str(), res.status(),
            rep.status());
        return 2;
    }
    const int W = 960, H = 540, kSteps = 12;
    HRESULT hr = S_OK;
    ComPtr<ID3D12Resource> color[2], gen[2], depth[2], rb_gen[2], rb_rd, rb_mv;
    Tracked t_color[2], t_gen[2], t_depth[2];
    UINT64 up_size = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp_color[2]{}, fp_depth[2]{}, fp_rb_gen{}, fp_rb_d{}, fp_rb_mv{};
    constexpr auto kDepthRest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto kNpsr = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    for (int e = 0; e < 2; ++e) {
        color[e] = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        gen[e] = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &hr);
        depth[e] = make_tex(dev, W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!color[e] || !gen[e] || !depth[e]) {
            say("RESULT case=%s verdict=ERROR textures hr=0x%08x\n", name.c_str(), (unsigned)hr);
            return 2;
        }
        t_color[e] = {color[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        t_gen[e] = {gen[e].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        t_depth[e] = {depth[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        fp_color[e] = footprint(dev, color[e].Get(), up_size);
        fp_depth[e] = footprint(dev, depth[e].Get(), up_size);
    }
    ComPtr<ID3D12Resource> upload = make_buf(dev, up_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* up = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (!upload || FAILED(upload->Map(0, &no_read, (void**)&up))) {
        say("RESULT case=%s verdict=ERROR upload\n", name.c_str());
        return 2;
    }
    {
        ComPtr<ID3D12Resource> probe_d = make_tex(dev, W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        ComPtr<ID3D12Resource> probe_mv = make_tex(dev, W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        UINT64 s_gen = 0, s_d = 0, s_mv = 0;
        fp_rb_gen = footprint(dev, gen[0].Get(), s_gen);
        fp_rb_d = footprint(dev, probe_d.Get(), s_d);
        fp_rb_mv = footprint(dev, probe_mv.Get(), s_mv);
        for (int e = 0; e < 2; ++e) rb_gen[e] = make_buf(dev, s_gen, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        rb_rd = make_buf(dev, s_d, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        rb_mv = make_buf(dev, s_mv, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (!be.ensure(dev, (uint32_t)W, (uint32_t)H, DXGI_FORMAT_R8G8B8A8_UNORM, fg::ColorTransfer::SRGB)) {
        say("RESULT case=%s verdict=ERROR ensure_failed status=\"%s\"\n", name.c_str(), be.status().c_str());
        return 2;
    }
    say("  afw case %s: eye %dx%d steps=%d per pass, passes=%d (each eye's stream: one step = one engine frame of "
        "AFW + frame generation = two of AFR + frame generation)\n",
        name.c_str(), W, H, kSteps, (int)(sizeof(kAfwPasses) / sizeof(kAfwPasses[0])));

    CamPath path;
    fg::CameraRing& ring = fg::camera_ring();
    int fails = 0;
    double baseline_mae[2]{0.0, 0.0}; // [lambert, view-dependent]
    double baseline_bad[2]{0.0, 0.0};
    struct PassOut {
        double mae_gen = 0, mae_prev = 0, mae_cur = 0, mae_warped = 0, gen_worse = 0, bad_gen = 0, bad_warped = 0;
        long scored = 0, warped_n = 0;
        double d_agree = 0, d_agree_int = 0, d_agree_hole = 0, hole_frac = 0, edge_nearer = 0, edge_farther = 0, mv_mean = 0;
        long d_n = 0, mv_n = 0, mv_bad = 0;
    };
    std::vector<PassOut> outs;
    uint32_t key_base = 300000;
    for (const AfwPass& ps : kAfwPasses) {
        g_view_dep_amp = ps.view_dep;
        ring.clear();
        res.reset_eye(-1);
        key_base += 1000;
        PassOut po{};
        Image prev_in[2];
        for (int s = 0; s < kSteps; ++s) {
            const double t = (double)s;
            const uint32_t key = key_base + (uint32_t)s;
            const int r = s & 1, w = 1 - r; // AFW: rendered and warped eye of this engine frame
            Cam cams[2];
            Image truth[2], input[2];
            std::vector<uint8_t> hole;
            for (int e = 0; e < 2; ++e) {
                cams[e] = path.at(e, t, W, H);
                render(cams[e], -1, W, H, truth[e], true); // -1: the shared scene (no eye-unique objects)
                const fg::Mat4 v = cams[e].view_to_world(), p = cams[e].projection();
                ring.push_view(key, e, v.m); // AFW: the stereo hook pushes the warped eye's view of this frame too
                ring.push_projection(key, e, p.m, (float)cams[e].near_m);
            }
            input[0] = truth[0];
            input[1] = truth[1];
            if (ps.afw) {
                cpu_warp(truth[r], cams[w], W, H, ps.fill, input[w].rgb, hole);
                po.mae_warped += mae(input[w].rgb, truth[w].rgb);
                po.bad_warped += bad_frac(input[w].rgb, truth[w].rgb);
                ++po.warped_n;
            }
            for (int e = 0; e < 2; ++e) {
                for (int y = 0; y < H; ++y) {
                    uint8_t* row = up + fp_color[e].Offset + (size_t)y * fp_color[e].Footprint.RowPitch;
                    float* drow = (float*)(up + fp_depth[e].Offset + (size_t)y * fp_depth[e].Footprint.RowPitch);
                    for (int x = 0; x < W; ++x) {
                        const float* c = &input[e].rgb[((size_t)y * W + x) * 3];
                        row[x * 4 + 0] = q8(c[0]); row[x * 4 + 1] = q8(c[1]); row[x * 4 + 2] = q8(c[2]); row[x * 4 + 3] = 255;
                        drow[x] = truth[e].depth[(size_t)y * W + x]; // AFW: only the rendered eye's is used
                    }
                }
            }

            gpu.begin();
            for (int e = 0; e < 2; ++e) {
                transition(cl, t_color[e], D3D12_RESOURCE_STATE_COPY_DEST);
                copy_buf_to_tex(cl, upload.Get(), fp_color[e], color[e].Get());
                transition(cl, t_color[e], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                transition(cl, t_depth[e], D3D12_RESOURCE_STATE_COPY_DEST);
                copy_buf_to_tex(cl, upload.Get(), fp_depth[e], depth[e].Get());
                transition(cl, t_depth[e], kDepthRest);
            }
            fg::EyeInputs in[2]{};
            bool ok = true;
            const int order[2]{ps.afw ? r : 0, ps.afw ? w : 1};
            for (int k = 0; k < 2 && ok; ++k) {
                const int e = order[k];
                fg::DepthSource ds{};
                if (ps.afw && e == w) {
                    // the warped eye: the rendered eye's resolved depth reprojected into its camera
                    ok = rep.reproject(cl, key, r, w, res.depth_texture(r), kNpsr, (uint32_t)W, (uint32_t)H);
                    ds.texture = rep.output();
                    ds.state = kNpsr;
                } else {
                    ds.texture = depth[e].Get();
                    ds.state = kDepthRest;
                }
                ds.reversed_z = true;
                ok = ok && res.resolve_eye(cl, e, key, ds, (uint32_t)W, (uint32_t)H, in[e]);
                ok = ok && be.dispatch_eye(cl, e, color[e].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, gen[e].Get(),
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, in[e], s == 0);
            }
            if (!ok) {
                say("RESULT case=%s verdict=ERROR pass=%s step=%d resolver=\"%s\" reprojector=\"%s\" backend=\"%s\"\n",
                    name.c_str(), ps.name, s, res.status(), rep.status(), be.status().c_str());
                return 2;
            }
            for (int e = 0; e < 2; ++e) {
                transition(cl, t_gen[e], D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_tex_to_buf(cl, gen[e].Get(), rb_gen[e].Get(), fp_rb_gen);
                transition(cl, t_gen[e], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            if (ps.afw) {
                Tracked td{rep.output(), kNpsr}, tm{res.motion_texture(w), kNpsr};
                transition(cl, td, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(cl, tm, D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_tex_to_buf(cl, td.r, rb_rd.Get(), fp_rb_d);
                copy_tex_to_buf(cl, tm.r, rb_mv.Get(), fp_rb_mv);
                transition(cl, td, kNpsr);
                transition(cl, tm, kNpsr);
            }
            char tag[64];
            snprintf(tag, sizeof(tag), "afw %s step %d", ps.name, s);
            if (!gpu.submit_wait(tag)) {
                gpu.drain(tag);
                say("RESULT case=%s verdict=ERROR device_lost pass=%s step=%d\n", name.c_str(), ps.name, s);
                return 2;
            }
            gpu.drain(tag);
            fg::advance_present_serial();

            // ---- the warped eye's depth + camera motion vectors against the truth
            if (ps.afw) {
                float* pd = nullptr;
                uint16_t* pm = nullptr;
                rb_rd->Map(0, nullptr, (void**)&pd);
                rb_mv->Map(0, nullptr, (void**)&pm);
                long n = 0, agree = 0, nh = 0, agree_h = 0, holes = 0, mvn = 0, mvb = 0;
                long ni = 0, agree_i = 0, edge_nearer = 0, edge_farther = 0;
                double mvs = 0;
                const Cam prev_w = path.at(w, t - 1.0, W, H);
                // silhouettes: a material change within 2 px on the row in the truth (a forward
                // splat may fatten a foreground edge by up to one pixel there)
                const auto near_edge = [&](int x, int y) {
                    const uint8_t m = truth[w].mat[(size_t)y * W + x];
                    for (int k = -2; k <= 2; ++k) {
                        const int xx = std::clamp(x + k, 0, W - 1);
                        if (truth[w].mat[(size_t)y * W + xx] != m) return true;
                    }
                    return false;
                };
                for (int y = 0; y < H; ++y) {
                    const float* drow = (const float*)((const uint8_t*)pd + fp_rb_d.Offset + (size_t)y * fp_rb_d.Footprint.RowPitch);
                    const uint16_t* mrow = (const uint16_t*)((const uint8_t*)pm + fp_rb_mv.Offset + (size_t)y * fp_rb_mv.Footprint.RowPitch);
                    for (int x = 0; x < W; ++x) {
                        const size_t i = (size_t)y * W + x;
                        const double dt = truth[w].depth[i], dg = drow[x];
                        const bool both_sky = dt < 1e-9 && dg < 1e-9;
                        const bool good = both_sky || (dt > 1e-9 && dg > 1e-9 && fabs(1.0 / dg - 1.0 / dt) <= 0.01 / dt);
                        if (hole[i]) { ++holes; ++nh; agree_h += good ? 1 : 0; }
                        else {
                            ++n;
                            agree += good ? 1 : 0;
                            if (near_edge(x, y)) {
                                if (!good) ++(dg > dt ? edge_nearer : edge_farther);
                            } else {
                                ++ni;
                                agree_i += good ? 1 : 0;
                            }
                        }
                        // motion vectors where the depth is right, interior pixels, from the second step on
                        if (s == 0 || !good || x == 0 || y == 0 || x == W - 1 || y == H - 1) continue;
                        const uint8_t m = truth[w].mat[i];
                        if (truth[w].mat[i - 1] != m || truth[w].mat[i + 1] != m || truth[w].mat[i - W] != m ||
                            truth[w].mat[i + W] != m)
                            continue;
                        double px, py;
                        if (!prev_w.project(truth[w].hit[i], m == 255, W, H, px, py)) continue;
                        const double ex = px - (x + 0.5), ey = py - (y + 0.5);
                        const double err = hypot(h2f(mrow[x * 2]) - ex, h2f(mrow[x * 2 + 1]) - ey);
                        mvs += err;
                        ++mvn;
                        if (err > 0.05 + 0.01 * hypot(ex, ey)) ++mvb;
                    }
                }
                D3D12_RANGE nw{0, 0};
                rb_rd->Unmap(0, &nw);
                rb_mv->Unmap(0, &nw);
                po.d_agree += n ? (double)agree / n : 0.0;
                po.d_agree_int += ni ? (double)agree_i / ni : 1.0;
                po.d_agree_hole += nh ? (double)agree_h / nh : 1.0;
                po.hole_frac += (double)holes / ((double)W * H);
                po.edge_nearer += (double)edge_nearer / ((double)W * H);
                po.edge_farther += (double)edge_farther / ((double)W * H);
                ++po.d_n;
                po.mv_mean += mvs;
                po.mv_n += mvn;
                po.mv_bad += mvb;
                say("  pass=%-16s step=%2d rendered=%d warped=%d depth_agree=%.4f interior=%.5f edge_off_px: nearer=%ld farther=%ld "
                    "hole_px=%.4f hole_agree=%.3f wmv_mean=%.4f wmv_bad=%ld/%ld\n",
                    ps.name, s, r, w, n ? (double)agree / n : 0.0, ni ? (double)agree_i / ni : 1.0, edge_nearer, edge_farther,
                    (double)holes / ((double)W * H), nh ? (double)agree_h / nh : 1.0, mvn ? mvs / mvn : 0.0, mvb, mvn);
            }

            // ---- the generated eyes against the ideal temporal midpoint (from the second step on)
            if (s > 0) {
                for (int e = 0; e < 2; ++e) {
                    uint8_t* pg = nullptr;
                    rb_gen[e]->Map(0, nullptr, (void**)&pg);
                    std::vector<float> g((size_t)W * H * 3);
                    for (int y = 0; y < H; ++y) {
                        const uint8_t* row = pg + fp_rb_gen.Offset + (size_t)y * fp_rb_gen.Footprint.RowPitch;
                        for (int x = 0; x < W; ++x)
                            for (int c = 0; c < 3; ++c) g[((size_t)y * W + x) * 3 + c] = row[x * 4 + c] / 255.f;
                    }
                    D3D12_RANGE nw{0, 0};
                    rb_gen[e]->Unmap(0, &nw);
                    Image ideal;
                    render(path.at(e, t - 0.5, W, H), -1, W, H, ideal, false);
                    const double mg = mae(g, ideal.rgb), mp = mae(prev_in[e].rgb, ideal.rgb), mc = mae(input[e].rgb, ideal.rgb);
                    po.mae_gen += mg;
                    po.mae_prev += mp;
                    po.mae_cur += mc;
                    po.gen_worse += mg > std::min(mp, mc) ? 1.0 : 0.0;
                    const double bg = bad_frac(g, ideal.rgb);
                    po.bad_gen += bg;
                    ++po.scored;
                    say("  pass=%-16s step=%2d eye=%d stream=%s->%s mae_gen=%.5f bad_px_gen=%.4f mae_prev_input=%.5f "
                        "mae_cur_input=%.5f reset=%d\n",
                        ps.name, s, e, !ps.afw ? "real" : ((s - 1) & 1) == e ? "real" : "warped",
                        !ps.afw ? "real" : (s & 1) == e ? "real" : "warped", mg, bg, mp, mc, be.last_dispatch_was_reset(e) ? 1 : 0);
                    if (s == 6 && (ps.afw || ps.view_dep == 0.0)) {
                        fs::path dir = fs::path(g_opt.out_dir) / L"images";
                        fs::create_directories(dir);
                        const auto base = (dir / a2w(name + "_" + ps.name + "_eye" + std::to_string(e) + "_s6")).wstring();
                        const int hw = W / 2, hh = H / 2;
                        write_bmp(base + L"_grid.bmp", W, H, [&](int x, int y, float* c) {
                            const int qx = x / hw, qy = y / hh, sx2 = (x % hw) * 2, sy2 = (y % hh) * 2;
                            const std::vector<float>& src = (qx == 1 && qy == 0) ? g : (qx == 0 && qy == 0) ? prev_in[e].rgb
                                                          : (qx == 0) ? input[e].rgb : ideal.rgb;
                            for (int k = 0; k < 3; ++k) c[k] = src[((size_t)sy2 * W + sx2) * 3 + k];
                            if ((x % hw) < 2 || (y % hh) < 2) c[0] = c[1] = c[2] = 1.f;
                        });
                    }
                }
            }
            for (int e = 0; e < 2; ++e) prev_in[e].rgb = input[e].rgb;
        }
        outs.push_back(po);
        const double mg = po.scored ? po.mae_gen / po.scored : 0.0;
        const double bgen = po.scored ? po.bad_gen / po.scored : 0.0;
        if (!ps.afw) {
            baseline_mae[ps.view_dep > 0.0 ? 1 : 0] = mg;
            baseline_bad[ps.view_dep > 0.0 ? 1 : 0] = bgen;
        }
        const double base = baseline_mae[ps.view_dep > 0.0 ? 1 : 0];
        const double base_bad = baseline_bad[ps.view_dep > 0.0 ? 1 : 0];
        const double d_agree = po.d_n ? po.d_agree / po.d_n : 1.0;
        const double d_int = po.d_n ? po.d_agree_int / po.d_n : 1.0;
        const double wmv_bad = po.mv_n ? (double)po.mv_bad / po.mv_n : 0.0;
        say("RESULT case=%s pass=%s scored=%ld mae_gen=%.5f ratio_vs_baseline=%.2f bad_px_gen=%.4f bad_ratio_vs_baseline=%.2f "
            "mae_prev_input=%.5f mae_cur_input=%.5f gen_worse_than_best_input=%.0f%% warped_frame_mae=%.5f "
            "warped_frame_bad_px=%.4f depth_agree=%.4f depth_agree_interior=%.5f "
            "silhouette_off_px_nearer=%.4f farther=%.4f hole_px=%.4f hole_agree=%.3f wmv_mean_err_px=%.4f wmv_bad=%.4f\n",
            name.c_str(), ps.name, po.scored, mg, base > 0.0 ? mg / base : 0.0, bgen, base_bad > 0.0 ? bgen / base_bad : 0.0,
            po.scored ? po.mae_prev / po.scored : 0.0, po.scored ? po.mae_cur / po.scored : 0.0,
            po.scored ? 100.0 * po.gen_worse / po.scored : 0.0, po.warped_n ? po.mae_warped / po.warped_n : 0.0,
            po.warped_n ? po.bad_warped / po.warped_n : 0.0, d_agree, d_int, po.d_n ? po.edge_nearer / po.d_n : 0.0,
            po.d_n ? po.edge_farther / po.d_n : 0.0, po.d_n ? po.hole_frac / po.d_n : 0.0,
            po.d_n ? po.d_agree_hole / po.d_n : 1.0, po.mv_n ? po.mv_mean / po.mv_n : 0.0, wmv_bad);
        if (ps.afw && (d_int < 0.995 || wmv_bad > 0.005)) {
            say("  pass=%s FAIL: reprojected depth agree off silhouettes %.5f (need >= 0.995) / warped-eye motion vectors "
                "bad %.4f (need <= 0.005)\n",
                ps.name, d_int, wmv_bad);
            ++fails;
        }
    }
    g_view_dep_amp = 0.0;
    const bool healthy = be.available();
    const auto reprojections = rep.reprojections();
    be.shutdown();
    res.shutdown();
    rep.shutdown();
    upload->Unmap(0, nullptr);
    gpu.drain("afw teardown");
    const bool pass = fails == 0 && healthy && gpu.dbg_errors == 0 && gpu.dbg_warnings == 0;
    say("RESULT case=%s verdict=%s fails=%d reprojections=%llu d3d_debug_errors=%d d3d_debug_warnings=%d\n", name.c_str(),
        pass ? "PASS" : "FAIL", fails, (unsigned long long)reprojections, gpu.dbg_errors, gpu.dbg_warnings);
    fg::set_log_sink(nullptr);
    return pass ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------
// Mode C, Native Stereo Fix (both eyes rendered every engine frame, but every depth source holds
// the RIGHT eye's depth at Present). Per step both eyes are true renders; the right eye's FSR
// stream uses its own depth, the left eye's either its own true depth ("true-left": what the DSV
// Observer's first-pass copy or the first of two DLSS evaluates gives) or the module's
// DepthReprojector output ("reproj-left": the right eye's resolved depth reprojected into the
// left eye's camera, holes from the farther neighbour - what the compositor falls back to). Both
// eyes camera-only motion vectors, right eye resolved and dispatched first. Reported per pass:
// the reprojected depth against the true left depth (all / off silhouettes / disoccluded), the
// left eye's camera motion vectors against the truth, and both eyes' generated frames against the
// ideal temporal midpoint with the left eye's ratio to the true-left pass. PASS / FAIL: the
// reprojected depth and the left eye's motion vectors (same bounds as the AFW case), every
// resolve / reprojection / dispatch running, a clean debug layer. Image numbers are measurements.
// ---------------------------------------------------------------------------------------------
static int run_nsf_case(const std::string& name, Gpu& gpu) {
    fg::set_log_sink([](fg::LogLevel l, const char* m) {
        say("  [module %s] %s\n", l == fg::LogLevel::ERR ? "ERROR" : (l == fg::LogLevel::WARN ? "WARN" : "info"), m);
    });
    ID3D12Device* dev = gpu.dev.Get();
    ID3D12GraphicsCommandList* cl = gpu.cl.Get();
    fg::Backend be;
    if (!be.load(g_opt.dll_dir.c_str())) {
        say("RESULT case=%s verdict=ERROR backend_load_failed status=\"%s\"\n", name.c_str(), be.status().c_str());
        return 2;
    }
    fg::InputResolver res;
    fg::DepthReprojector rep;
    if (!res.init(dev) || !rep.init(dev)) {
        say("RESULT case=%s verdict=ERROR init_failed resolver=\"%s\" reprojector=\"%s\"\n", name.c_str(), res.status(),
            rep.status());
        return 2;
    }
    const int W = 960, H = 540, kSteps = 12;
    HRESULT hr = S_OK;
    ComPtr<ID3D12Resource> color[2], gen[2], depth[2], rb_gen[2], rb_rd, rb_mv;
    Tracked t_color[2], t_gen[2], t_depth[2];
    UINT64 up_size = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp_color[2]{}, fp_depth[2]{}, fp_rb_gen{}, fp_rb_d{}, fp_rb_mv{};
    constexpr auto kDepthRest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto kNpsr = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    for (int e = 0; e < 2; ++e) {
        color[e] = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        gen[e] = make_tex(dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &hr);
        depth[e] = make_tex(dev, W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
        if (!color[e] || !gen[e] || !depth[e]) {
            say("RESULT case=%s verdict=ERROR textures hr=0x%08x\n", name.c_str(), (unsigned)hr);
            return 2;
        }
        t_color[e] = {color[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        t_gen[e] = {gen[e].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        t_depth[e] = {depth[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        fp_color[e] = footprint(dev, color[e].Get(), up_size);
        fp_depth[e] = footprint(dev, depth[e].Get(), up_size);
    }
    ComPtr<ID3D12Resource> upload = make_buf(dev, up_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* up = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (!upload || FAILED(upload->Map(0, &no_read, (void**)&up))) {
        say("RESULT case=%s verdict=ERROR upload\n", name.c_str());
        return 2;
    }
    {
        ComPtr<ID3D12Resource> probe_d = make_tex(dev, W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        ComPtr<ID3D12Resource> probe_mv = make_tex(dev, W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        UINT64 s_gen = 0, s_d = 0, s_mv = 0;
        fp_rb_gen = footprint(dev, gen[0].Get(), s_gen);
        fp_rb_d = footprint(dev, probe_d.Get(), s_d);
        fp_rb_mv = footprint(dev, probe_mv.Get(), s_mv);
        for (int e = 0; e < 2; ++e) rb_gen[e] = make_buf(dev, s_gen, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        rb_rd = make_buf(dev, s_d, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        rb_mv = make_buf(dev, s_mv, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (!be.ensure(dev, (uint32_t)W, (uint32_t)H, DXGI_FORMAT_R8G8B8A8_UNORM, fg::ColorTransfer::SRGB)) {
        say("RESULT case=%s verdict=ERROR ensure_failed status=\"%s\"\n", name.c_str(), be.status().c_str());
        return 2;
    }
    struct NsfPass {
        const char* name;
        bool reproject; // the left eye's depth reprojected from the right eye's (else its true depth)
    };
    static const NsfPass kPasses[] = {{"true-left", false}, {"reproj-left", true}};
    say("  nsf case %s: eye %dx%d steps=%d per pass, passes=%d (both eyes rendered every step; right eye on its "
        "own depth, left eye on its true depth or on the right eye's reprojected)\n",
        name.c_str(), W, H, kSteps, (int)(sizeof(kPasses) / sizeof(kPasses[0])));

    CamPath path;
    fg::CameraRing& ring = fg::camera_ring();
    int fails = 0;
    double true_left_mae[2]{0.0, 0.0}, true_left_bad[2]{0.0, 0.0};
    uint32_t key_base = 400000;
    for (const NsfPass& ps : kPasses) {
        g_view_dep_amp = 0.0;
        ring.clear();
        res.reset_eye(-1);
        key_base += 1000;
        double mae_gen[2]{}, bad_gen[2]{}, mae_prev[2]{}, mae_cur[2]{};
        long scored = 0;
        double d_agree = 0, d_int = 0, d_hole = 0, hole_frac = 0, edge_nearer = 0, edge_farther = 0;
        long d_n = 0, mv_n = 0, mv_bad = 0;
        double mv_sum = 0;
        Image prev_in[2];
        for (int s = 0; s < kSteps; ++s) {
            const double t = (double)s;
            const uint32_t key = key_base + (uint32_t)s;
            Cam cams[2];
            Image truth[2];
            for (int e = 0; e < 2; ++e) {
                cams[e] = path.at(e, t, W, H);
                render(cams[e], -1, W, H, truth[e], true);
                const fg::Mat4 v = cams[e].view_to_world(), p = cams[e].projection();
                ring.push_view(key, e, v.m); // NSF: both views push their own records
                ring.push_projection(key, e, p.m, (float)cams[e].near_m);
            }
            // The left eye's disocclusions: pixels no right-eye texel lands on (the same
            // +-0.55 px row footprint the module's splat uses).
            std::vector<float> unused_rgb;
            std::vector<uint8_t> hole;
            cpu_warp(truth[1], cams[0], W, H, false, unused_rgb, hole);
            for (int e = 0; e < 2; ++e) {
                for (int y = 0; y < H; ++y) {
                    uint8_t* row = up + fp_color[e].Offset + (size_t)y * fp_color[e].Footprint.RowPitch;
                    float* drow = (float*)(up + fp_depth[e].Offset + (size_t)y * fp_depth[e].Footprint.RowPitch);
                    for (int x = 0; x < W; ++x) {
                        const float* c = &truth[e].rgb[((size_t)y * W + x) * 3];
                        row[x * 4 + 0] = q8(c[0]); row[x * 4 + 1] = q8(c[1]); row[x * 4 + 2] = q8(c[2]); row[x * 4 + 3] = 255;
                        drow[x] = truth[e].depth[(size_t)y * W + x];
                    }
                }
            }

            gpu.begin();
            for (int e = 0; e < 2; ++e) {
                transition(cl, t_color[e], D3D12_RESOURCE_STATE_COPY_DEST);
                copy_buf_to_tex(cl, upload.Get(), fp_color[e], color[e].Get());
                transition(cl, t_color[e], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                transition(cl, t_depth[e], D3D12_RESOURCE_STATE_COPY_DEST);
                copy_buf_to_tex(cl, upload.Get(), fp_depth[e], depth[e].Get());
                transition(cl, t_depth[e], kDepthRest);
            }
            fg::EyeInputs in[2]{};
            bool ok = true;
            const int order[2]{1, 0}; // the right eye first: the left one may be reprojected from it
            for (int k = 0; k < 2 && ok; ++k) {
                const int e = order[k];
                fg::DepthSource ds{};
                if (e == 0 && ps.reproject) {
                    ok = rep.reproject(cl, key, 1, 0, res.depth_texture(1), kNpsr, (uint32_t)W, (uint32_t)H);
                    ds.texture = rep.output();
                    ds.state = kNpsr;
                } else {
                    ds.texture = depth[e].Get();
                    ds.state = kDepthRest;
                }
                ds.reversed_z = true;
                ok = ok && res.resolve_eye(cl, e, key, ds, (uint32_t)W, (uint32_t)H, in[e]);
                ok = ok && be.dispatch_eye(cl, e, color[e].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, gen[e].Get(),
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, in[e], s == 0);
            }
            if (!ok) {
                say("RESULT case=%s verdict=ERROR pass=%s step=%d resolver=\"%s\" reprojector=\"%s\" backend=\"%s\"\n",
                    name.c_str(), ps.name, s, res.status(), rep.status(), be.status().c_str());
                return 2;
            }
            for (int e = 0; e < 2; ++e) {
                transition(cl, t_gen[e], D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_tex_to_buf(cl, gen[e].Get(), rb_gen[e].Get(), fp_rb_gen);
                transition(cl, t_gen[e], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            {
                // the left eye's depth input as the resolver normalised it, and its motion vectors
                Tracked td{res.depth_texture(0), kNpsr}, tm{res.motion_texture(0), kNpsr};
                transition(cl, td, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(cl, tm, D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_tex_to_buf(cl, td.r, rb_rd.Get(), fp_rb_d);
                copy_tex_to_buf(cl, tm.r, rb_mv.Get(), fp_rb_mv);
                transition(cl, td, kNpsr);
                transition(cl, tm, kNpsr);
            }
            char tag[64];
            snprintf(tag, sizeof(tag), "nsf %s step %d", ps.name, s);
            if (!gpu.submit_wait(tag)) {
                gpu.drain(tag);
                say("RESULT case=%s verdict=ERROR device_lost pass=%s step=%d\n", name.c_str(), ps.name, s);
                return 2;
            }
            gpu.drain(tag);
            fg::advance_present_serial();

            // ---- the left eye's depth + camera motion vectors against the truth
            {
                float* pd = nullptr;
                uint16_t* pm = nullptr;
                rb_rd->Map(0, nullptr, (void**)&pd);
                rb_mv->Map(0, nullptr, (void**)&pm);
                long n = 0, agree = 0, nh = 0, agree_h = 0, holes = 0, ni = 0, agree_i = 0, en = 0, ef = 0, mvn = 0, mvb = 0;
                double mvs = 0;
                const Cam prev_l = path.at(0, t - 1.0, W, H);
                const auto near_edge = [&](int x, int y) {
                    const uint8_t m = truth[0].mat[(size_t)y * W + x];
                    for (int k = -2; k <= 2; ++k) {
                        const int xx = std::clamp(x + k, 0, W - 1);
                        if (truth[0].mat[(size_t)y * W + xx] != m) return true;
                    }
                    return false;
                };
                for (int y = 0; y < H; ++y) {
                    const float* drow = (const float*)((const uint8_t*)pd + fp_rb_d.Offset + (size_t)y * fp_rb_d.Footprint.RowPitch);
                    const uint16_t* mrow = (const uint16_t*)((const uint8_t*)pm + fp_rb_mv.Offset + (size_t)y * fp_rb_mv.Footprint.RowPitch);
                    for (int x = 0; x < W; ++x) {
                        const size_t i = (size_t)y * W + x;
                        const double dt = truth[0].depth[i], dg = drow[x];
                        const bool both_sky = dt < 1e-9 && dg < 1e-9;
                        const bool good = both_sky || (dt > 1e-9 && dg > 1e-9 && fabs(1.0 / dg - 1.0 / dt) <= 0.01 / dt);
                        if (hole[i]) { ++holes; ++nh; agree_h += good ? 1 : 0; }
                        else {
                            ++n;
                            agree += good ? 1 : 0;
                            if (near_edge(x, y)) {
                                if (!good) ++(dg > dt ? en : ef);
                            } else {
                                ++ni;
                                agree_i += good ? 1 : 0;
                            }
                        }
                        if (s == 0 || !good || x == 0 || y == 0 || x == W - 1 || y == H - 1) continue;
                        const uint8_t m = truth[0].mat[i];
                        if (truth[0].mat[i - 1] != m || truth[0].mat[i + 1] != m || truth[0].mat[i - W] != m ||
                            truth[0].mat[i + W] != m)
                            continue;
                        double px, py;
                        if (!prev_l.project(truth[0].hit[i], m == 255, W, H, px, py)) continue;
                        const double ex = px - (x + 0.5), ey = py - (y + 0.5);
                        const double err = hypot(h2f(mrow[x * 2]) - ex, h2f(mrow[x * 2 + 1]) - ey);
                        mvs += err;
                        ++mvn;
                        if (err > 0.05 + 0.01 * hypot(ex, ey)) ++mvb;
                    }
                }
                D3D12_RANGE nw{0, 0};
                rb_rd->Unmap(0, &nw);
                rb_mv->Unmap(0, &nw);
                d_agree += n ? (double)agree / n : 0.0;
                d_int += ni ? (double)agree_i / ni : 1.0;
                d_hole += nh ? (double)agree_h / nh : 1.0;
                hole_frac += (double)holes / ((double)W * H);
                edge_nearer += (double)en / ((double)W * H);
                edge_farther += (double)ef / ((double)W * H);
                ++d_n;
                mv_sum += mvs;
                mv_n += mvn;
                mv_bad += mvb;
                say("  pass=%-12s step=%2d left_depth_agree=%.4f interior=%.5f edge_off_px: nearer=%ld farther=%ld "
                    "disoccluded_px=%.4f disoccluded_agree=%.3f lmv_mean=%.4f lmv_bad=%ld/%ld\n",
                    ps.name, s, n ? (double)agree / n : 0.0, ni ? (double)agree_i / ni : 1.0, en, ef,
                    (double)holes / ((double)W * H), nh ? (double)agree_h / nh : 1.0, mvn ? mvs / mvn : 0.0, mvb, mvn);
            }

            // ---- both eyes' generated frames against the ideal temporal midpoint (from the second step on)
            if (s > 0) {
                for (int e = 0; e < 2; ++e) {
                    uint8_t* pg = nullptr;
                    rb_gen[e]->Map(0, nullptr, (void**)&pg);
                    std::vector<float> g((size_t)W * H * 3);
                    for (int y = 0; y < H; ++y) {
                        const uint8_t* row = pg + fp_rb_gen.Offset + (size_t)y * fp_rb_gen.Footprint.RowPitch;
                        for (int x = 0; x < W; ++x)
                            for (int c = 0; c < 3; ++c) g[((size_t)y * W + x) * 3 + c] = row[x * 4 + c] / 255.f;
                    }
                    D3D12_RANGE nw{0, 0};
                    rb_gen[e]->Unmap(0, &nw);
                    Image ideal;
                    render(path.at(e, t - 0.5, W, H), -1, W, H, ideal, false);
                    const double mg = mae(g, ideal.rgb), bg = bad_frac(g, ideal.rgb);
                    mae_gen[e] += mg;
                    bad_gen[e] += bg;
                    mae_prev[e] += mae(prev_in[e].rgb, ideal.rgb);
                    mae_cur[e] += mae(truth[e].rgb, ideal.rgb);
                    say("  pass=%-12s step=%2d eye=%s mae_gen=%.5f bad_px_gen=%.4f reset=%d\n", ps.name, s,
                        e == 0 ? "L" : "R", mg, bg, be.last_dispatch_was_reset(e) ? 1 : 0);
                    if (s == 6 && e == 0) {
                        fs::path dir = fs::path(g_opt.out_dir) / L"images";
                        fs::create_directories(dir);
                        const auto base = (dir / a2w(name + "_" + ps.name + "_left_s6")).wstring();
                        const int hw = W / 2, hh = H / 2;
                        write_bmp(base + L"_grid.bmp", W, H, [&](int x, int y, float* c) {
                            const int qx = x / hw, qy = y / hh, sx2 = (x % hw) * 2, sy2 = (y % hh) * 2;
                            const std::vector<float>& src = (qx == 1 && qy == 0) ? g : (qx == 0 && qy == 0) ? prev_in[0].rgb
                                                          : (qx == 0) ? truth[0].rgb : ideal.rgb;
                            for (int k = 0; k < 3; ++k) c[k] = src[((size_t)sy2 * W + sx2) * 3 + k];
                            if ((x % hw) < 2 || (y % hh) < 2) c[0] = c[1] = c[2] = 1.f;
                        });
                    }
                }
                ++scored;
            }
            for (int e = 0; e < 2; ++e) prev_in[e].rgb = truth[e].rgb;
        }
        const double sc = scored ? (double)scored : 1.0;
        if (!ps.reproject) {
            for (int e = 0; e < 2; ++e) {
                true_left_mae[e] = mae_gen[e] / sc;
                true_left_bad[e] = bad_gen[e] / sc;
            }
        }
        const double dn = d_n ? (double)d_n : 1.0;
        const double lmv_bad = mv_n ? (double)mv_bad / mv_n : 0.0;
        say("RESULT case=%s pass=%s scored=%ld mae_gen_L=%.5f mae_gen_R=%.5f bad_px_gen_L=%.4f bad_px_gen_R=%.4f "
            "L_ratio_vs_true_left=%.3f L_bad_ratio_vs_true_left=%.3f R_ratio_vs_true_left=%.3f mae_prev_input_L=%.5f "
            "mae_cur_input_L=%.5f left_depth_agree=%.4f left_depth_agree_interior=%.5f silhouette_off_px_nearer=%.4f "
            "farther=%.4f disoccluded_px=%.4f disoccluded_agree=%.3f lmv_mean_err_px=%.4f lmv_bad=%.4f\n",
            name.c_str(), ps.name, scored, mae_gen[0] / sc, mae_gen[1] / sc, bad_gen[0] / sc, bad_gen[1] / sc,
            true_left_mae[0] > 0.0 ? (mae_gen[0] / sc) / true_left_mae[0] : 0.0,
            true_left_bad[0] > 0.0 ? (bad_gen[0] / sc) / true_left_bad[0] : 0.0,
            true_left_mae[1] > 0.0 ? (mae_gen[1] / sc) / true_left_mae[1] : 0.0, mae_prev[0] / sc, mae_cur[0] / sc,
            d_agree / dn, d_int / dn, edge_nearer / dn, edge_farther / dn, hole_frac / dn, d_hole / dn,
            mv_n ? mv_sum / mv_n : 0.0, lmv_bad);
        if (ps.reproject && (d_int / dn < 0.995 || lmv_bad > 0.005)) {
            say("  pass=%s FAIL: reprojected left depth agree off silhouettes %.5f (need >= 0.995) / left-eye motion "
                "vectors bad %.4f (need <= 0.005)\n",
                ps.name, d_int / dn, lmv_bad);
            ++fails;
        }
    }
    const bool healthy = be.available();
    const auto reprojections = rep.reprojections();
    be.shutdown();
    res.shutdown();
    rep.shutdown();
    upload->Unmap(0, nullptr);
    gpu.drain("nsf teardown");
    const bool pass = fails == 0 && healthy && reprojections == (uint64_t)kSteps && gpu.dbg_errors == 0 &&
                      gpu.dbg_warnings == 0;
    say("RESULT case=%s verdict=%s fails=%d reprojections=%llu d3d_debug_errors=%d d3d_debug_warnings=%d\n", name.c_str(),
        pass ? "PASS" : "FAIL", fails, (unsigned long long)reprojections, gpu.dbg_errors, gpu.dbg_warnings);
    fg::set_log_sink(nullptr);
    return pass ? 0 : 1;
}

} // namespace modc

// ---------------------------------------------------------------------------------------------
// case table
// ---------------------------------------------------------------------------------------------
static bool make_case(const std::string& n, CaseCfg& c) {
    c = CaseCfg{};
    c.name = n;
    if (n == "fg-1080p") { c.W = 1920; c.H = 1080; c.frames = 12; c.save_images = true; c.count_calls = true; c.timing = true; return true; }
    if (n == "fg-2160p") { c.W = 3840; c.H = 2160; c.frames = 12; c.timing = true; return true; }
    if (n == "fg-1080p-debug") { c.W = 1920; c.H = 1080; c.frames = 8; c.debug_check = true; c.count_calls = true; return true; }
    if (n == "fmt-rgba8") return true;
    if (n == "fmt-bgra8") { c.color_fmt = DXGI_FORMAT_B8G8R8A8_UNORM; return true; }
    if (n == "fmt-rgb10a2") { c.color_fmt = DXGI_FORMAT_R10G10B10A2_UNORM; return true; }
    if (n == "fmt-rgba16f") { c.color_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT; return true; }
    if (n == "fmt-rgba16f-hdr-scrgb") { c.color_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT; c.hdr = true; c.transfer = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB; return true; }
    if (n == "fmt-rgb10a2-hdr-pq") { c.color_fmt = DXGI_FORMAT_R10G10B10A2_UNORM; c.hdr = true; c.transfer = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ; return true; }
    if (n == "fmt-r11g11b10") { c.color_fmt = DXGI_FORMAT_R11G11B10_FLOAT; return true; }
    if (n == "fmt-rgba8-srgb") { c.color_fmt = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; c.out_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; c.expect = "info"; return true; }
    if (n == "fmt-bgra8-srgb") { c.color_fmt = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; c.out_fmt = DXGI_FORMAT_B8G8R8A8_UNORM; c.expect = "info"; return true; }
    if (n == "fmt-rgba8-typeless-desc-unorm") { c.color_fmt = DXGI_FORMAT_R8G8B8A8_TYPELESS; c.color_desc_fmt = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM; c.out_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; return true; }
    if (n == "fmt-rgba8-typeless") { c.color_fmt = DXGI_FORMAT_R8G8B8A8_TYPELESS; c.out_fmt = DXGI_FORMAT_R8G8B8A8_TYPELESS; c.expect = "info"; return true; }
    if (n == "fmt-bgra8-typeless-desc-unorm") { c.color_fmt = DXGI_FORMAT_B8G8R8A8_TYPELESS; c.color_desc_fmt = FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM; c.out_fmt = DXGI_FORMAT_B8G8R8A8_UNORM; c.expect = "info"; return true; }
    if (n == "alpha-half-rgba8") { c.alpha_in = 0.5f; c.expect = "info"; return true; }
    if (n == "alpha-half-rgba16f") { c.color_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT; c.alpha_in = 0.5f; c.expect = "info"; return true; }
    if (n == "out-r11g11b10") { c.out_fmt = DXGI_FORMAT_R11G11B10_FLOAT; c.expect = "info"; return true; }
    if (n == "out-rgba16f") { c.out_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT; c.expect = "info"; return true; }
    if (n == "out-bgra8") { c.out_fmt = DXGI_FORMAT_B8G8R8A8_UNORM; c.expect = "info"; return true; }
    if (n == "out-no-uav") { c.out_flags = D3D12_RESOURCE_FLAG_NONE; c.expect = "info"; return true; }
    if (n == "out-rt-uav") { c.out_flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; c.out_state = FFX_API_RESOURCE_STATE_RENDER_TARGET; return true; }
    if (n == "state-common") { c.color_state = c.out_state = c.depth_state = c.mv_state = FFX_API_RESOURCE_STATE_COMMON; return true; }
    if (n == "state-copysrc") { c.color_state = c.out_state = c.depth_state = c.mv_state = FFX_API_RESOURCE_STATE_COPY_SRC; return true; }
    if (n == "state-pixelcompute") { c.color_state = c.out_state = c.depth_state = c.mv_state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ; return true; }
    if (n == "state-color-rt") { c.color_flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; c.color_state = FFX_API_RESOURCE_STATE_RENDER_TARGET; return true; }
    if (n == "depth-r32-typeless") { c.depth_fmt = DXGI_FORMAT_R32_TYPELESS; return true; }
    if (n == "depth-r32-typeless-descfloat") { c.depth_fmt = DXGI_FORMAT_R32_TYPELESS; c.depth_desc_fmt = FFX_API_SURFACE_FORMAT_R32_FLOAT; return true; }
    if (n == "depth-r32-typeless-ds") { c.depth_fmt = DXGI_FORMAT_R32_TYPELESS; c.depth_flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; return true; }
    if (n == "depth-d32") { c.depth_fmt = DXGI_FORMAT_D32_FLOAT; c.depth_flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; c.expect = "info"; return true; }
    if (n == "mv-r32g32") { c.mv_fmt = DXGI_FORMAT_R32G32_FLOAT; return true; }
    if (n == "mv-pixels") { c.mv_mode = 1; return true; }
    if (n == "mv-flipped") { c.mv_mode = 2; c.expect = "info"; return true; }
    if (n == "mv-zero") { c.mv_mode = 3; c.expect = "info"; return true; }
    if (n == "depth-far0") { c.cam_far = 0.f; c.expect = "info"; return true; }
    if (n == "depth-near-far-swapped") { c.cam_near = 1.0e6f; c.cam_far = 10.f; c.expect = "info"; return true; }
    if (n == "api-noconfigure") { c.configure_every_frame = false; c.expect = "fail"; return true; }
    if (n == "api-reset") { c.reset_frame = 4; return true; }
    if (n == "api-gap") { c.gap_frame = 4; return true; }
    if (n == "api-multi") { c.num_generated = 2; return true; }
    if (n == "api-onecontext") { c.one_context = true; c.expect = "fail"; return true; }
    if (n == "api-noversion") { c.no_version_struct = true; c.expect = "info"; return true; }
    if (n == "api-skipprepare") { c.skip_prepare = true; c.expect = "info"; return true; }
    if (n == "api-configure-noflag") { c.probe_configure_noflag = true; return true; }
    return false;
}

// ---------------------------------------------------------------------------------------------
// loader / module resolution cases
// ---------------------------------------------------------------------------------------------
static HMODULE load_full(const std::wstring& p, const char* what) {
    HMODULE m = LoadLibraryW(p.c_str());
    say("  LoadLibraryW(%s: %s) -> %p err=%lu\n", what, w2a(p).c_str(), (void*)m, m ? 0ul : GetLastError());
    return m;
}

static int run_loader_case(const std::string& name, Gpu& gpu) {
    const std::wstring dd = g_opt.dll_dir;
    const std::wstring loader = dd + L"\\amd_fidelityfx_loader_dx12.dll";
    const std::wstring prov = dd + L"\\amd_fidelityfx_framegeneration_dx12.dll";
    const std::wstring decoy = g_opt.out_dir + L"\\decoy\\amd_fidelityfx_framegeneration_dx12.dll";
    const std::wstring lone = g_opt.out_dir + L"\\lone\\amd_fidelityfx_loader_dx12.dll";
    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    wchar_t cwd[MAX_PATH * 2];
    GetCurrentDirectoryW(MAX_PATH * 2, cwd);
    say("  exe=%s cwd=%s\n", w2a(exe).c_str(), w2a(cwd).c_str());
    list_ffx_modules("start");

    HMODULE use = nullptr;
    if (name == "loader-sibling") use = load_full(loader, "loader");
    else if (name == "direct") use = load_full(prov, "provider");
    else if (name == "loader-decoy-first") { load_full(decoy, "decoy provider"); use = load_full(loader, "loader"); }
    else if (name == "loader-decoy-then-ours") { load_full(decoy, "decoy provider"); load_full(prov, "our provider"); use = load_full(loader, "loader"); }
    else if (name == "loader-ours-then-decoy") { load_full(prov, "our provider"); load_full(decoy, "decoy provider"); use = load_full(loader, "loader"); }
    else if (name == "direct-decoy-first") { load_full(decoy, "decoy provider"); use = load_full(prov, "our provider"); }
    else if (name == "loader-exedir") use = load_full(loader, "loader");
    else if (name == "loader-lone" || name == "loader-lone-pathcwd") use = load_full(lone, "lone loader");
    else if (name == "decoy-direct") use = load_full(decoy, "decoy provider");
    else { say("  unknown loader case\n"); return 2; }

    HMODULE bare = GetModuleHandleW(L"amd_fidelityfx_framegeneration_dx12.dll");
    say("  GetModuleHandleW(bare provider name) -> %p %s\n", (void*)bare, module_path(bare).c_str());
    list_ffx_modules("after-load");
    Ffx fx;
    if (!fx.resolve(use)) {
        say("RESULT case=%s verdict=ERROR could_not_resolve_exports\n", name.c_str());
        return 2;
    }
    CaseCfg c;
    c.name = name;
    c.W = 640;
    c.H = 360;
    c.frames = 5;
    int r = run_fg_case(c, fx, gpu);
    list_ffx_modules("end");
    return r;
}

static bool is_loader_case(const std::string& n) {
    return n.rfind("loader-", 0) == 0 || n == "direct" || n == "direct-decoy-first" || n == "decoy-direct";
}

static int child_main(const std::string& name) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    say("=== child case %s (debug_layer=%d)\n", name.c_str(), g_opt.debug_layer ? 1 : 0);
    Gpu gpu;
    if (!gpu.init(g_opt.debug_layer)) {
        say("RESULT case=%s verdict=ERROR gpu_init_failed\n", name.c_str());
        return 2;
    }
    if (name == "fg-1080p") gpu.print_caps();
    if (name.rfind("module-mv-", 0) == 0) return modc::run_mv_case(name, gpu);
    if (name == "module-afw") return modc::run_afw_case(name, gpu);
    if (name == "module-nsf") return modc::run_nsf_case(name, gpu);
    if (name.rfind("module-", 0) == 0) return modc::run_module_case(name, gpu);
    if (is_loader_case(name)) return run_loader_case(name, gpu);
    CaseCfg c;
    if (!make_case(name, c)) {
        say("  unknown case %s\n", name.c_str());
        return 2;
    }
    const std::wstring prov = g_opt.dll_dir + L"\\amd_fidelityfx_framegeneration_dx12.dll";
    const std::wstring loader = g_opt.dll_dir + L"\\amd_fidelityfx_loader_dx12.dll";
    // Phase 0 functional cases went through the loader (the documented entry point). UU3D does
    // not ship it (it resolves the provider by bare name), so without it they load the provider
    // directly by full path, as the real module does.
    HMODULE m = fs::exists(loader) ? load_full(loader, "loader") : load_full(prov, "provider (no loader DLL)");
    Ffx fx;
    if (!fx.resolve(m)) {
        say("RESULT case=%s verdict=ERROR could_not_resolve_exports\n", name.c_str());
        return 2;
    }
    return run_fg_case(c, fx, gpu);
}

// ---------------------------------------------------------------------------------------------
// parent: run every case as a child process
// ---------------------------------------------------------------------------------------------
struct ChildSpec {
    std::string name;
    bool debug = false;
    std::string expect = "pass";
    std::wstring exe;
    std::wstring cwd;
    std::wstring path_prefix;
    bool needs_decoy = false;
    DWORD timeout_ms = 600000;
};

static std::vector<wchar_t> make_env(const std::wstring& path_prefix) {
    std::vector<wchar_t> env;
    wchar_t* block = GetEnvironmentStringsW();
    for (wchar_t* p = block; *p; p += wcslen(p) + 1) {
        std::wstring kv(p);
        if (!path_prefix.empty() && _wcsnicmp(kv.c_str(), L"PATH=", 5) == 0) kv = L"PATH=" + path_prefix + L";" + kv.substr(5);
        env.insert(env.end(), kv.begin(), kv.end());
        env.push_back(0);
    }
    env.push_back(0);
    FreeEnvironmentStringsW(block);
    return env;
}

static std::vector<std::string> g_summary;

static void run_child(const ChildSpec& s) {
    const std::wstring logdir = g_opt.out_dir + L"\\logs";
    fs::create_directories(logdir);
    const std::wstring logpath = logdir + L"\\" + a2w(s.name) + L".txt";
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE hlog = CreateFileW(logpath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const std::wstring exe = s.exe.empty() ? g_opt.self_exe : s.exe;
    std::wstring cmd = L"\"" + exe + L"\" --child " + a2w(s.name) + L" --dll-dir \"" + g_opt.dll_dir + L"\" --out \"" + g_opt.out_dir + L"\"";
    if (s.debug) cmd += L" --debug-layer";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hlog;
    si.hStdError = hlog;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> env = make_env(s.path_prefix);
    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(0);
    say("\n##### %s%s\n", s.name.c_str(), s.debug ? " [debug layer]" : "");
    double t0 = now_ms();
    BOOL ok = CreateProcessW(exe.c_str(), cmdbuf.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT, env.data(),
                             s.cwd.empty() ? nullptr : s.cwd.c_str(), &si, &pi);
    std::string verdict;
    DWORD code = 0;
    if (!ok) {
        verdict = "SPAWN_FAILED";
        CloseHandle(hlog);
    } else {
        DWORD w = WaitForSingleObject(pi.hProcess, s.timeout_ms);
        if (w != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 0xdead);
            WaitForSingleObject(pi.hProcess, 5000);
            verdict = "TIMEOUT";
        }
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        CloseHandle(hlog);
    }
    // echo child log
    std::vector<std::string> results;
    if (FILE* f = _wfopen(logpath.c_str(), L"rb")) {
        char line[8192];
        while (fgets(line, sizeof(line), f)) {
            say("%s", line);
            if (strncmp(line, "RESULT ", 7) == 0) {
                std::string l(line);
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                results.push_back(l);
            }
        }
        fclose(f);
    }
    if (verdict.empty()) {
        if (code == 0) verdict = "PASS";
        else if (code == 1) verdict = "FAIL";
        else if (code == 2) verdict = "ERROR";
        else {
            char b[48];
            snprintf(b, sizeof(b), "CRASH(0x%08lx)", code);
            verdict = b;
        }
    }
    const bool as_expected = (s.expect == "info") || (s.expect == "pass" && verdict == "PASS") || (s.expect == "fail" && verdict != "PASS");
    char line[512];
    snprintf(line, sizeof(line), "SUMMARY %-34s %-16s expect=%-4s %s (%.1f s)", s.name.c_str(), verdict.c_str(), s.expect.c_str(),
             as_expected ? "as-expected" : "UNEXPECTED", (now_ms() - t0) / 1000.0);
    say("%s\n", line);
    g_summary.push_back(line);
    for (auto& r : results) g_summary.push_back("    " + r);
}

static bool copy_into(const std::wstring& src, const std::wstring& dst_dir) {
    std::error_code ec;
    fs::create_directories(dst_dir, ec);
    fs::path dst = fs::path(dst_dir) / fs::path(src).filename();
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) say("  copy %s -> %s failed: %s\n", w2a(src).c_str(), w2a(dst.wstring()).c_str(), ec.message().c_str());
    return !ec;
}

static int parent_main() {
    fs::create_directories(g_opt.out_dir);
    const std::wstring logpath = g_opt.out_dir + L"\\harness_log.txt";
    g_master_log = _wfopen(logpath.c_str(), L"wb");
    SYSTEMTIME st;
    GetLocalTime(&st);
    say("ffx_fg_harness parent %04d-%02d-%02d %02d:%02d:%02d\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    say("  exe=%s\n  dll_dir=%s\n  out_dir=%s\n  decoy_dir=%s\n", w2a(g_opt.self_exe).c_str(), w2a(g_opt.dll_dir).c_str(),
         w2a(g_opt.out_dir).c_str(), g_opt.decoy_dir.empty() ? "(none)" : w2a(g_opt.decoy_dir).c_str());
    const std::wstring prov = g_opt.dll_dir + L"\\amd_fidelityfx_framegeneration_dx12.dll";
    const std::wstring loader = g_opt.dll_dir + L"\\amd_fidelityfx_loader_dx12.dll";
    // The loader DLL is optional (UU3D does not ship it); its cases are skipped without it.
    const bool have_loader = fs::exists(loader);
    say("  loader   %s FileVersion %s\n  provider %s FileVersion %s\n", w2a(loader).c_str(),
         have_loader ? file_version(loader).c_str() : "(absent)", w2a(prov).c_str(), file_version(prov).c_str());
    const fs::path exe_dir = fs::path(g_opt.self_exe).parent_path();
    for (const wchar_t* n : {L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_framegeneration_dx12.dll"})
        if (fs::exists(exe_dir / n)) say("  WARNING: %s exists next to the harness exe; the loader tests assume it does not\n", w2a(n).c_str());

    // staging folders for the module resolution tests
    const bool have_decoy = !g_opt.decoy_dir.empty() && fs::exists(fs::path(g_opt.decoy_dir) / L"amd_fidelityfx_framegeneration_dx12.dll");
    const std::wstring decoy_src = g_opt.decoy_dir + L"\\amd_fidelityfx_framegeneration_dx12.dll";
    if (have_decoy) {
        copy_into(decoy_src, g_opt.out_dir + L"\\decoy");
        copy_into(g_opt.self_exe, g_opt.out_dir + L"\\exedir");
        copy_into(decoy_src, g_opt.out_dir + L"\\exedir");
        say("  decoy provider FileVersion %s\n", file_version(decoy_src).c_str());
    }
    if (have_loader) copy_into(loader, g_opt.out_dir + L"\\lone");
    copy_into(prov, g_opt.out_dir + L"\\pathdir");

    std::vector<ChildSpec> specs;
    auto add = [&](const std::string& n, bool debug, const std::string& expect) {
        ChildSpec s;
        s.name = n;
        s.debug = debug;
        s.expect = expect;
        specs.push_back(s);
        return &specs.back();
    };
    // mode C: the real UU3D modules (debug layer on the functional ones)
    add("module-dw-r32", true, "pass");
    add("module-formats", true, "pass");
    add("module-formats2", true, "pass");
    add("module-recreate", true, "pass");
    add("module-1080p", false, "pass");
    add("module-2160p", false, "pass");
    // motion vector tiers (DLSS copy, UE velocity barrier harvest) with a moving object;
    // the camera-only run is the baseline for the moving object's midpoint error
    add("module-mv-dlss-afr", true, "pass");
    add("module-mv-uevel-afr", true, "pass");
    add("module-mv-dlss-synced", true, "pass");
    add("module-mv-uevel-synced", true, "pass");
    add("module-mv-camera-afr", true, "info");
    // Native Stereo (phase 4): both eyes dispatched on one command list per frame, one double-wide
    // depth cropped per eye, DLSS vectors keyed by view, UE velocity of both views cropped per half
    add("module-mv-dlss-native", true, "pass");
    add("module-mv-uevel-native", true, "pass");
    add("module-mv-camera-native", true, "info");
    // Native Stereo Fix: the right eye takes the left eye's object motion through depth
    add("module-mv-dlss-nsf", true, "pass");
    add("module-mv-uevel-nsf", true, "pass");
    // AFW + frame generation (phase 5, experimental): eye streams alternating a true render and a
    // disparity warp of the other eye, against the AFR-like baseline (true renders only); the
    // warped eye's reprojected depth and camera motion vectors are the pass criteria
    add("module-afw", true, "pass");
    // Native Stereo Fix: the left eye on its true depth vs on the right eye's depth reprojected into
    // its view (the fallback when no copy of the first scene pass exists); the reprojected depth and
    // the left eye's camera motion vectors are the pass criteria
    add("module-nsf", true, "pass");
    // module resolution (the loader-* cases need the optional loader DLL)
    add("direct", false, "pass");
    if (have_loader) {
        add("loader-sibling", false, "pass");
        add("loader-lone", false, "fail");
        ChildSpec* s = add("loader-lone-pathcwd", false, "info");
        s->cwd = g_opt.out_dir + L"\\pathdir";
        s->path_prefix = g_opt.out_dir + L"\\pathdir";
    }
    if (have_decoy) {
        if (have_loader) {
            add("loader-decoy-first", false, "info")->needs_decoy = true;
            add("loader-decoy-then-ours", false, "info")->needs_decoy = true;
            add("loader-ours-then-decoy", false, "info")->needs_decoy = true;
            ChildSpec* s = add("loader-exedir", false, "info");
            s->exe = g_opt.out_dir + L"\\exedir\\" + fs::path(g_opt.self_exe).filename().wstring();
        }
        add("direct-decoy-first", false, "pass")->needs_decoy = true;
        add("decoy-direct", false, "info")->needs_decoy = true;
        add("module-decoy", true, "pass")->needs_decoy = true;
    }
    // main functional + timing
    add("fg-1080p", false, "pass");
    add("fg-2160p", false, "pass");
    add("fg-1080p-debug", true, "pass");
    // formats, states, depth, mv, api behaviour (all under the debug layer)
    const char* debug_cases[] = {"fmt-rgba8", "fmt-bgra8", "fmt-rgb10a2", "fmt-rgba16f", "fmt-rgba16f-hdr-scrgb", "fmt-rgb10a2-hdr-pq",
                                 "fmt-r11g11b10", "fmt-rgba8-srgb", "fmt-bgra8-srgb", "fmt-rgba8-typeless-desc-unorm",
                                 "fmt-rgba8-typeless", "fmt-bgra8-typeless-desc-unorm", "out-r11g11b10", "out-rgba16f", "out-bgra8",
                                 "out-rt-uav", "state-common", "state-copysrc", "state-pixelcompute", "state-color-rt",
                                 "depth-r32-typeless", "depth-r32-typeless-descfloat", "depth-r32-typeless-ds", "depth-d32",
                                 "mv-r32g32", "mv-pixels", "mv-flipped", "mv-zero", "depth-far0", "depth-near-far-swapped",
                                 "api-noconfigure", "api-reset", "api-gap", "api-multi", "api-onecontext", "api-noversion",
                                 "api-skipprepare", "api-configure-noflag", "alpha-half-rgba8", "alpha-half-rgba16f",
                                 "out-no-uav"};
    for (const char* n : debug_cases) {
        CaseCfg c;
        make_case(n, c);
        add(n, true, c.expect);
    }
    for (auto& s : specs) {
        if (!g_opt.only.empty() && s.name.find(g_opt.only) == std::string::npos) continue;
        run_child(s);
    }
    if (!have_decoy) g_summary.push_back("NOTE decoy cases skipped: pass --decoy-dir <folder with an older amd_fidelityfx_framegeneration_dx12.dll>");
    if (!have_loader) g_summary.push_back("NOTE loader-* cases skipped: amd_fidelityfx_loader_dx12.dll is not in the DLL dir (UU3D does not use it)");
    say("\n==================== SUMMARY ====================\n");
    for (auto& l : g_summary) say("%s\n", l.c_str());
    say("log: %s\n", w2a(logpath).c_str());
    if (g_master_log) fclose(g_master_log);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 2);
    g_opt.self_exe = self;
    g_opt.dll_dir = norm_path(a2w(FFX_HARNESS_DEFAULT_DLL_DIR));
    g_opt.out_dir = norm_path(a2w(FFX_HARNESS_DEFAULT_OUT_DIR));
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return (i + 1 < argc) ? std::wstring(argv[++i]) : std::wstring(); };
        if (a == L"--dll-dir") g_opt.dll_dir = norm_path(next());
        else if (a == L"--out") g_opt.out_dir = norm_path(next());
        else if (a == L"--decoy-dir") g_opt.decoy_dir = norm_path(next());
        else if (a == L"--debug-layer") g_opt.debug_layer = true;
        else if (a == L"--child") g_opt.child = w2a(next());
        else if (a == L"--only") g_opt.only = w2a(next());
        else {
            fprintf(stderr, "usage: ffx_fg_harness [--dll-dir D] [--out O] [--decoy-dir D] [--only substr] | --child <case> [--debug-layer]\n");
            return 2;
        }
    }
    g_opt.dll_dir = fs::absolute(g_opt.dll_dir).wstring();
    g_opt.out_dir = fs::absolute(g_opt.out_dir).wstring();
    if (!g_opt.decoy_dir.empty()) g_opt.decoy_dir = fs::absolute(g_opt.decoy_dir).wstring();
    if (!g_opt.child.empty()) return child_main(g_opt.child);
    return parent_main();
}
