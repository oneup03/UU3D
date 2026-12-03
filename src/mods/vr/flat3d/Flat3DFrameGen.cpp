// Per-eye AMD FSR 3.1 frame generation backend (Flat3D). See Flat3DFrameGen.hpp
// for the contract. Compiled by both UEVRBackend and tools/ffx-fg-harness, so it
// includes nothing from UEVR: D3D12, Win32 and the vendored FFX headers only
// (dependencies/vendor/ffx-api must be on this file's include path).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_4.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "api/include/ffx_api.h"
#include "api/include/ffx_api_types.h"
#include "api/include/dx12/ffx_api_dx12.h"
#include "framegeneration/include/ffx_framegeneration.h"

#include "Flat3DFrameGen.hpp"
#include "Flat3DFrameGenScheduler.hpp" // provider_dir_for

#pragma comment(lib, "version") // GetFileVersionInfoW (provider DLL version line)

namespace vrmod::flat3d::framegen {

// --- logging shim ----------------------------------------------------------------
namespace {
std::atomic<LogSink> g_log_sink{nullptr};
} // namespace

void set_log_sink(LogSink sink) {
    g_log_sink.store(sink);
}

void log_message(LogLevel level, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    // Logs and UI stay ASCII (FFX messages are wide strings of unknown content).
    for (char* p = buf; *p != '\0'; ++p) {
        const auto c = (unsigned char)*p;
        if (c < 32 || c > 126) {
            *p = '?';
        }
    }

    if (const auto sink = g_log_sink.load(); sink != nullptr) {
        sink(level, buf);
        return;
    }

    char line[1100];
    snprintf(line, sizeof(line), "[framegen] %s%s\n",
             level == LogLevel::ERR ? "ERROR: " : (level == LogLevel::WARN ? "WARNING: " : ""), buf);
    OutputDebugStringA(line);
}

namespace {

constexpr const wchar_t* kProviderDll = L"amd_fidelityfx_framegeneration_dx12.dll";

std::string narrow(const wchar_t* w) {
    std::string s;
    if (w == nullptr) {
        return s;
    }
    for (; *w != L'\0'; ++w) {
        s.push_back((*w >= 32 && *w < 127) ? (char)*w : '?');
    }
    return s;
}

std::string file_version(const std::wstring& path) {
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (size == 0) {
        return "?";
    }
    std::vector<uint8_t> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) {
        return "?";
    }
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", (void**)&ffi, &len) || ffi == nullptr) {
        return "?";
    }
    char s[64];
    snprintf(s, sizeof(s), "%u.%u.%u.%u", HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
             HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
    return s;
}

double now_ms() {
    static const double freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (double)f.QuadPart;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / freq;
}

// The typed format FFX sees for an eye color / output texture. Typeless and sRGB
// collapse to UNORM / FLOAT (sRGB-typed input breaks generation). UNKNOWN =
// unsupported.
DXGI_FORMAT typed_color_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Exact D3D12 -> FFX state mapping (the FFX DX12 backend maps each FFX state to
// exactly one D3D12 state). false = not expressible, bridge with a barrier.
bool to_ffx_state(D3D12_RESOURCE_STATES s, uint32_t& out) {
    switch ((uint32_t)s) {
    case D3D12_RESOURCE_STATE_COMMON: out = FFX_API_RESOURCE_STATE_COMMON; return true;
    case D3D12_RESOURCE_STATE_UNORDERED_ACCESS: out = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS; return true;
    case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE: out = FFX_API_RESOURCE_STATE_COMPUTE_READ; return true;
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: out = FFX_API_RESOURCE_STATE_PIXEL_READ; return true;
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE:
        out = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        return true;
    case D3D12_RESOURCE_STATE_COPY_SOURCE: out = FFX_API_RESOURCE_STATE_COPY_SRC; return true;
    case D3D12_RESOURCE_STATE_COPY_DEST: out = FFX_API_RESOURCE_STATE_COPY_DEST; return true;
    case D3D12_RESOURCE_STATE_GENERIC_READ: out = FFX_API_RESOURCE_STATE_GENERIC_READ; return true;
    case D3D12_RESOURCE_STATE_RENDER_TARGET: out = FFX_API_RESOURCE_STATE_RENDER_TARGET; return true;
    default: return false;
    }
}

const char* transfer_name(ColorTransfer t) {
    switch (t) {
    case ColorTransfer::PQ: return "PQ";
    case ColorTransfer::SCRGB: return "scRGB";
    default: return "sRGB";
    }
}

uint32_t ffx_transfer(ColorTransfer t) {
    switch (t) {
    case ColorTransfer::PQ: return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ;
    case ColorTransfer::SCRGB: return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
    default: return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    }
}

// "3.1.6" -> 3001006; anything that is not "3.1.x" -> -1.
long analytical_version_rank(const char* name) {
    if (name == nullptr || strncmp(name, "3.1.", 4) != 0) {
        return -1;
    }
    const long patch = strtol(name + 4, nullptr, 10);
    return 3001000 + (patch >= 0 ? patch : 0);
}

// FFX message callback (no user context): rate-limited into the log sink.
std::atomic<uint32_t> g_ffx_messages{0};
void ffx_message(uint32_t type, const wchar_t* message) {
    const uint32_t n = g_ffx_messages.fetch_add(1, std::memory_order_relaxed);
    if (n < 32 || (n % 1000) == 0) {
        log_message(type == FFX_API_MESSAGE_TYPE_ERROR ? LogLevel::ERR : LogLevel::WARN, "[Flat3D][framegen] ffx: %s%s",
                    narrow(message).c_str(), n == 31 ? " (further messages rate-limited)" : "");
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

} // namespace

struct Backend::Impl {
    // DLL + exports
    bool load_attempted{false};
    HMODULE module{nullptr};
    std::wstring dll_path{};
    PfnFfxCreateContext create_context{nullptr};
    PfnFfxDestroyContext destroy_context{nullptr};
    PfnFfxConfigure configure{nullptr};
    PfnFfxQuery query{nullptr};
    PfnFfxDispatch dispatch{nullptr};

    // status
    bool latched{false};
    std::string status{"not loaded"};
    std::string provider{};
    uint64_t version_id{0}; // pinned analytical 3.1.x provider (0 = not chosen yet)

    // Per-eye context. FFX requires the create descs to stay alive until
    // ffxDestroyContext, so they live here, next to the handle.
    struct Context {
        ffxContext handle{nullptr};
        ffxCreateBackendDX12Desc backend{};
        ffxCreateContextDescFrameGenerationVersion version{};
        ffxOverrideVersion override_version{};
        ffxCreateContextDescFrameGeneration create{};
        uint64_t frame_id{0};
        uint64_t memory_bytes{0};
        bool reset_pending{true};
        bool last_was_reset{false};
    } ctx[2]{};

    // live configuration
    ID3D12Device* device{nullptr}; // not owned (the FFX backend holds its own reference)
    uint32_t eye_w{0};
    uint32_t eye_h{0};
    DXGI_FORMAT color_typed{DXGI_FORMAT_UNKNOWN};
    ColorTransfer transfer{ColorTransfer::SRGB};
    bool have_contexts{false};

    float min_nits{Backend::kDefaultMinNits};
    float max_nits{Backend::kDefaultMaxNits};
    bool debug_view{false};
    Stats stats{};

    // invalid-argument log throttle (per reason bit)
    uint32_t warned{0};

    // video memory at the last context creation
    uint64_t estimate_bytes{0};
    uint64_t headroom_bytes{0};

    // Expected memory of BOTH contexts. The provider's own estimate (GPU memory
    // usage V2 query: no context needed) when it answers - it follows the size,
    // format and flags but leaves out a fixed part: with FSR 3.1.6 a created
    // context reports 42 MB more at 960x540, 1920x1080 and 3840x2160 alike, so
    // that is added. Else a linear fit of the created sizes (72 / 148 / 434 MB
    // per context at those sizes, 8-bit SDR). Never latches: information only.
    uint64_t estimate_contexts(ID3D12Device* dev, uint32_t w, uint32_t h, uint32_t bb, uint32_t flags,
                               bool& from_provider) {
        from_provider = false;
        FfxApiEffectMemoryUsage mem{};
        ffxOverrideVersion ov{};
        ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        ov.versionId = version_id;
        ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2;
        q.header.pNext = &ov.header;
        q.device = dev;
        q.maxRenderSize = {w, h};
        q.displaySize = {w, h};
        q.createFlags = flags;
        q.dispatchFlags = 0;
        q.backBufferFormat = bb;
        q.hudlessBackBufferFormat = 0; // FFX_API_SURFACE_FORMAT_UNKNOWN: no HUD-less color
        q.gpuMemoryUsageFrameGeneration = &mem;
        if (query(nullptr, &q.header) == FFX_API_RETURN_OK && mem.totalUsageInBytes != 0) {
            from_provider = true;
            return (mem.totalUsageInBytes + (42ull << 20)) * 2;
        }
        const uint64_t per_context = (53ull << 20) + 46ull * w * h;
        return per_context * 2;
    }

    void latch(const char* what, ffxReturnCode_t rc) {
        if (latched) {
            return;
        }
        latched = true;
        char b[160];
        snprintf(b, sizeof(b), "FSR error latched: %s returned %u", what, (unsigned)rc);
        status = b;
        log_message(LogLevel::ERR, "[Flat3D][framegen] %s - frame generation disabled for this session", b);
    }

    void warn_once(uint32_t bit, const char* msg) {
        if ((warned & bit) != 0) {
            return;
        }
        warned |= bit;
        log_message(LogLevel::WARN, "[Flat3D][framegen] dispatch refused: %s", msg);
    }

    bool exports_ok() const {
        return module != nullptr && create_context != nullptr && destroy_context != nullptr && configure != nullptr &&
               query != nullptr && dispatch != nullptr;
    }

    void destroy_contexts() {
        for (int e = 0; e < 2; ++e) {
            auto& c = ctx[e];
            if (c.handle != nullptr && destroy_context != nullptr) {
                const ffxReturnCode_t rc = destroy_context(&c.handle, nullptr);
                if (rc != FFX_API_RETURN_OK) {
                    log_message(LogLevel::WARN, "[Flat3D][framegen] ffxDestroyContext(eye %d) returned %u", e, (unsigned)rc);
                }
            }
            c = Context{};
        }
        have_contexts = false;
    }

    // Picks the highest "3.1.x" entry of the provider's version list.
    bool pick_version(ID3D12Device* dev) {
        if (version_id != 0) {
            return true;
        }
        ffxQueryDescGetVersions q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        q.device = dev;
        uint64_t count = 0;
        q.outputCount = &count;
        ffxReturnCode_t rc = query(nullptr, &q.header);
        if (rc != FFX_API_RETURN_OK) {
            latch("ffxQuery(GetVersions count)", rc);
            return false;
        }
        if (count == 0 || count > 64) {
            latched = true;
            status = "FSR error latched: provider lists no frame generation versions";
            log_message(LogLevel::ERR, "[Flat3D][framegen] %s (count %llu)", status.c_str(), (unsigned long long)count);
            return false;
        }
        std::vector<uint64_t> ids((size_t)count, 0);
        std::vector<const char*> names((size_t)count, nullptr);
        q.versionIds = ids.data();
        q.versionNames = names.data();
        rc = query(nullptr, &q.header);
        if (rc != FFX_API_RETURN_OK) {
            latch("ffxQuery(GetVersions list)", rc);
            return false;
        }
        std::string listed{};
        long best_rank = -1;
        for (size_t i = 0; i < (size_t)count; ++i) {
            const char* n = names[i] != nullptr ? names[i] : "?";
            listed += (listed.empty() ? "" : ", ");
            listed += n;
            const long rank = analytical_version_rank(names[i]);
            if (rank > best_rank) {
                best_rank = rank;
                version_id = ids[i];
            }
        }
        if (best_rank < 0) {
            version_id = 0;
            latched = true;
            status = "FSR error latched: no FSR 3.1.x analytical provider in the DLL";
            log_message(LogLevel::ERR, "[Flat3D][framegen] %s (versions: %s)", status.c_str(), listed.c_str());
            return false;
        }
        log_message(LogLevel::INFO, "[Flat3D][framegen] provider versions: %s - pinning 3.1.x id 0x%016llx", listed.c_str(),
                    (unsigned long long)version_id);
        return true;
    }

    bool create_contexts(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT typed, ColorTransfer t) {
        if (!pick_version(dev)) {
            return false;
        }

        uint32_t flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
        if (t != ColorTransfer::SRGB) {
            flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
        }
        const uint32_t bb = ffxApiGetSurfaceFormatDX12(typed);

        // Video memory headroom before the two contexts exist. Information only
        // (see estimated_memory_bytes() in the header): a warning, never a refusal.
        {
            bool from_provider = false;
            estimate_bytes = estimate_contexts(dev, w, h, bb, flags, from_provider);
            headroom_bytes = 0;
            const VideoMemory vm = query_video_memory(dev);
            if (!vm.valid) {
                log_message(LogLevel::INFO,
                            "[Flat3D][framegen] video memory: no budget from DXGI; the two contexts need about %llu MB "
                            "(%s)",
                            (unsigned long long)(estimate_bytes >> 20), from_provider ? "provider estimate" : "measured fit");
            } else {
                headroom_bytes = vm.budget > vm.usage ? vm.budget - vm.usage : 0;
                const bool tight = headroom_bytes < estimate_bytes;
                log_message(tight ? LogLevel::WARN : LogLevel::INFO,
                            "[Flat3D][framegen] video memory: %llu of %llu MB budget in use, %llu MB free; the two "
                            "contexts need about %llu MB (%s)%s",
                            (unsigned long long)(vm.usage >> 20), (unsigned long long)(vm.budget >> 20),
                            (unsigned long long)(headroom_bytes >> 20), (unsigned long long)(estimate_bytes >> 20),
                            from_provider ? "provider estimate" : "measured fit",
                            tight ? " - less than they need: expect stutter while the game gives memory back, or "
                                    "lower the texture quality / resolution"
                                  : "");
            }
        }

        const double t0 = now_ms();
        for (int e = 0; e < 2; ++e) {
            auto& c = ctx[e];
            c = Context{};
            c.backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            c.backend.device = dev;
            c.version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
            c.version.version = FFX_FRAMEGENERATION_VERSION;
            c.override_version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
            c.override_version.versionId = version_id;
            c.create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
            c.create.flags = flags;
            c.create.displaySize = {w, h};
            c.create.maxRenderSize = {w, h};
            c.create.backBufferFormat = bb;
            // NO_SWAPCHAIN_CONTEXT_NOTIFY is a configure/prepare flag, not a create flag.
            c.create.header.pNext = &c.version.header;
            c.version.header.pNext = &c.backend.header;
            c.backend.header.pNext = &c.override_version.header;

            const double te = now_ms();
            const ffxReturnCode_t rc = create_context(&c.handle, &c.create.header, nullptr);
            const double create_ms = now_ms() - te;
            if (rc != FFX_API_RETURN_OK || c.handle == nullptr) {
                c.handle = nullptr;
                latch(e == 0 ? "ffxCreateContext(eye 0)" : "ffxCreateContext(eye 1)", rc);
                destroy_contexts(); // nothing was dispatched on these yet
                return false;
            }

            ffxConfigureDescGlobalDebug dbg{};
            dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
            dbg.effectId = FFX_API_EFFECT_ID_FRAMEGENERATION;
            dbg.fpMessage = &ffx_message;
            dbg.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
            configure(&c.handle, &dbg.header); // diagnostics only, the return code is not fatal

            FfxApiEffectMemoryUsage mem{};
            ffxQueryDescFrameGenerationGetGPUMemoryUsage mq{};
            mq.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
            mq.gpuMemoryUsageFrameGeneration = &mem;
            if (query(&c.handle, &mq.header) == FFX_API_RETURN_OK) {
                c.memory_bytes = mem.totalUsageInBytes;
            }

            if (e == 0) {
                ffxQueryGetProviderVersion pv{};
                pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
                if (query(&c.handle, &pv.header) == FFX_API_RETURN_OK && pv.versionName != nullptr) {
                    provider = pv.versionName;
                } else {
                    provider = "?";
                }
            }

            log_message(LogLevel::INFO,
                        "[Flat3D][framegen] context eye%d created: %ux%u format=%u transfer=%s provider=%s mem=%.1f MB "
                        "(aliasable %.1f MB) cpu=%.1f ms",
                        e, w, h, (unsigned)typed, transfer_name(t), provider.c_str(), mem.totalUsageInBytes / 1048576.0,
                        mem.aliasableUsageInBytes / 1048576.0, create_ms);
        }

        device = dev;
        eye_w = w;
        eye_h = h;
        color_typed = typed;
        transfer = t;
        have_contexts = true;
        stats.creates++;
        stats.last_create_ms = now_ms() - t0;
        status = "ready";
        return true;
    }
};

Backend::Backend() : m_impl{std::make_unique<Impl>()} {}

Backend::~Backend() {
    std::scoped_lock lock{m_mtx};
    if (m_impl != nullptr) {
        m_impl->destroy_contexts();
    }
}

bool Backend::load(const wchar_t* dll_dir) {
    std::scoped_lock lock{m_mtx};
    auto& d = *m_impl;
    if (d.load_attempted) {
        return d.exports_ok() && !d.latched;
    }
    d.load_attempted = true;

    if (dll_dir == nullptr || *dll_dir == L'\0') {
        d.status = "provider DLL not found: no directory given";
        log_message(LogLevel::WARN, "[Flat3D][framegen] %s", d.status.c_str());
        return false;
    }

    // One provider serves both backends: beside this backend, or (the modern
    // backend, in <root>/modern) at the package root. See provider_dir_for.
    d.dll_path = provider_dir_for(dll_dir, kProviderDll, [](const std::wstring& path) {
        return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    });
    d.dll_path += L'\\';
    d.dll_path += kProviderDll;

    if (GetFileAttributesW(d.dll_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        d.status = "provider DLL not found: " + narrow(d.dll_path.c_str());
        log_message(LogLevel::WARN, "[Flat3D][framegen] %s", d.status.c_str());
        return false;
    }

    // Full path: a separate module even when the game loaded its own (older) copy.
    d.module = LoadLibraryW(d.dll_path.c_str());
    if (d.module == nullptr) {
        char b[96];
        snprintf(b, sizeof(b), "provider DLL failed to load (error %lu)", GetLastError());
        d.status = b;
        log_message(LogLevel::ERR, "[Flat3D][framegen] %s: %s", b, narrow(d.dll_path.c_str()).c_str());
        return false;
    }

    d.create_context = (PfnFfxCreateContext)GetProcAddress(d.module, "ffxCreateContext");
    d.destroy_context = (PfnFfxDestroyContext)GetProcAddress(d.module, "ffxDestroyContext");
    d.configure = (PfnFfxConfigure)GetProcAddress(d.module, "ffxConfigure");
    d.query = (PfnFfxQuery)GetProcAddress(d.module, "ffxQuery");
    d.dispatch = (PfnFfxDispatch)GetProcAddress(d.module, "ffxDispatch");
    if (!d.exports_ok()) {
        d.status = "provider DLL is missing an ffx export";
        log_message(LogLevel::ERR, "[Flat3D][framegen] %s: %s", d.status.c_str(), narrow(d.dll_path.c_str()).c_str());
        return false;
    }

    d.status = "loaded, no contexts yet";
    log_message(LogLevel::INFO, "[Flat3D][framegen] loaded %s (FileVersion %s)", narrow(d.dll_path.c_str()).c_str(),
                file_version(d.dll_path).c_str());
    return true;
}

bool Backend::available() const {
    std::scoped_lock lock{m_mtx};
    return m_impl->exports_ok() && !m_impl->latched;
}

std::string Backend::status() const {
    std::scoped_lock lock{m_mtx};
    return m_impl->status;
}

std::string Backend::provider_version() const {
    std::scoped_lock lock{m_mtx};
    return m_impl->provider;
}

bool Backend::needs_recreate(ID3D12Device* device, uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT color_format,
                             ColorTransfer transfer) const {
    std::scoped_lock lock{m_mtx};
    const auto& d = *m_impl;
    return d.have_contexts && (device != d.device || eye_w != d.eye_w || eye_h != d.eye_h ||
                               typed_color_format(color_format) != d.color_typed || transfer != d.transfer);
}

bool Backend::has_contexts() const {
    std::scoped_lock lock{m_mtx};
    return m_impl->have_contexts;
}

bool Backend::ensure(ID3D12Device* device, uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT color_format,
                     ColorTransfer transfer) {
    std::scoped_lock lock{m_mtx};
    auto& d = *m_impl;
    if (!d.exports_ok() || d.latched) {
        return false;
    }

    const DXGI_FORMAT typed = typed_color_format(color_format);
    if (device == nullptr || eye_w == 0 || eye_h == 0 || typed == DXGI_FORMAT_UNKNOWN) {
        if ((d.warned & 0x8000u) == 0) {
            d.warned |= 0x8000u;
            log_message(LogLevel::WARN, "[Flat3D][framegen] ensure refused: device=%p size=%ux%u format=%u (unsupported)",
                        (void*)device, eye_w, eye_h, (unsigned)color_format);
        }
        return false;
    }

    if (d.have_contexts && device == d.device && eye_w == d.eye_w && eye_h == d.eye_h && typed == d.color_typed &&
        transfer == d.transfer) {
        return true;
    }

    if (d.have_contexts) {
        log_message(LogLevel::INFO, "[Flat3D][framegen] recreating contexts: %ux%u fmt %u %s -> %ux%u fmt %u %s", d.eye_w,
                    d.eye_h, (unsigned)d.color_typed, transfer_name(d.transfer), eye_w, eye_h, (unsigned)typed,
                    transfer_name(transfer));
        d.destroy_contexts(); // caller guaranteed GPU idle (needs_recreate)
    }

    return d.create_contexts(device, eye_w, eye_h, typed, transfer);
}

bool Backend::dispatch_eye(ID3D12GraphicsCommandList* cmd, int eye, ID3D12Resource* color,
                           D3D12_RESOURCE_STATES color_state, ID3D12Resource* output,
                           D3D12_RESOURCE_STATES output_state, const EyeInputs& in, bool reset) {
    std::scoped_lock lock{m_mtx};
    auto& d = *m_impl;
    if (!d.exports_ok() || d.latched || !d.have_contexts) {
        return false;
    }
    if (cmd == nullptr || eye < 0 || eye > 1 || color == nullptr || output == nullptr || in.depth == nullptr ||
        in.motion_vectors == nullptr) {
        d.warn_once(1u << 0, "missing command list, eye texture or input");
        return false;
    }

    const auto cdesc = color->GetDesc();
    const auto odesc = output->GetDesc();
    if (cdesc.Width != d.eye_w || cdesc.Height != d.eye_h || odesc.Width != d.eye_w || odesc.Height != d.eye_h) {
        d.warn_once(1u << 1, "color / output size differs from the ensure() eye size");
        return false;
    }
    if (typed_color_format(cdesc.Format) != d.color_typed) {
        d.warn_once(1u << 2, "color format family differs from the ensure() format");
        return false;
    }
    // A fully typed sRGB resource cannot be viewed as UNORM (no format casting on
    // typed resources), and read as sRGB it breaks generation: needs typeless/UNORM.
    if (cdesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || cdesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        d.warn_once(1u << 6, "color is an sRGB-typed resource (create the eye copy typeless or UNORM)");
        return false;
    }
    const DXGI_FORMAT out_typed = typed_color_format(odesc.Format);
    if ((odesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 || out_typed == DXGI_FORMAT_UNKNOWN ||
        odesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || odesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        d.warn_once(1u << 3, "output needs ALLOW_UNORDERED_ACCESS and a non-sRGB UAV format");
        return false;
    }
    if (in.render_width == 0 || in.render_height == 0 || in.render_width > d.eye_w || in.render_height > d.eye_h) {
        d.warn_once(1u << 4, "render size is 0 or larger than the eye size");
        return false;
    }
    if (!(in.camera_near > 0.0f) || !(in.camera_far > in.camera_near * 2.0f) || !(in.fov_vertical > 0.0f)) {
        d.warn_once(1u << 5, "camera near / far / fov invalid (far must be finite and well above near)");
        return false;
    }

    auto& c = d.ctx[eye];
    const bool eff_reset = reset || c.reset_pending || in.reset_hint;
    c.reset_pending = false;
    const uint64_t id = c.frame_id;

    // States FFX cannot express are bridged: inputs to compute-read, output to UAV.
    struct Bridged {
        ID3D12Resource* r;
        D3D12_RESOURCE_STATES real;
        D3D12_RESOURCE_STATES used;
        uint32_t ffx;
    };
    const auto bridge = [](ID3D12Resource* r, D3D12_RESOURCE_STATES real, D3D12_RESOURCE_STATES fallback,
                           uint32_t fallback_ffx) {
        Bridged b{r, real, real, 0};
        if (!to_ffx_state(real, b.ffx)) {
            b.used = fallback;
            b.ffx = fallback_ffx;
        }
        return b;
    };
    Bridged res[4]{
        bridge(color, color_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
        bridge(in.depth, in.depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
        bridge(in.motion_vectors, in.motion_vectors_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               FFX_API_RESOURCE_STATE_COMPUTE_READ),
        bridge(output, output_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    for (auto& b : res) {
        transition(cmd, b.r, b.real, b.used);
    }

    uint32_t flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    if (d.debug_view) {
        flags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;
    }
    const FfxApiRect2D rect{0, 0, (int32_t)d.eye_w, (int32_t)d.eye_h};

    bool ok = true;

    // 1. Configure (mandatory every frame: without it every frame is a reset).
    {
        ffxConfigureDescFrameGeneration cfg{};
        cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        cfg.swapChain = nullptr;
        cfg.frameGenerationEnabled = true;
        cfg.allowAsyncWorkloads = false;
        cfg.HUDLessColor = FfxApiResource{};
        cfg.flags = flags;
        cfg.onlyPresentGenerated = false;
        cfg.generationRect = rect;
        cfg.frameID = id;
        const ffxReturnCode_t rc = d.configure(&c.handle, &cfg.header);
        if (rc != FFX_API_RETURN_OK) {
            d.latch("ffxConfigure(frame generation)", rc);
            ok = false;
        }
    }

    // 2. PrepareV2 (depth + motion vectors + camera).
    if (ok) {
        ffxDispatchDescFrameGenerationPrepareV2 p{};
        p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        p.frameID = id;
        p.flags = flags;
        p.commandList = cmd;
        p.renderSize = {in.render_width, in.render_height};
        p.jitterOffset = {0.0f, 0.0f};
        p.motionVectorScale = {in.motion_vector_scale[0], in.motion_vector_scale[1]};
        p.frameTimeDelta = in.frame_time_delta_ms;
        p.reset = eff_reset;
        p.cameraNear = in.camera_near;
        p.cameraFar = in.camera_far;
        p.cameraFovAngleVertical = in.fov_vertical;
        p.viewSpaceToMetersFactor = in.view_space_to_meters;
        p.depth = ffxApiGetResourceDX12(in.depth, res[1].ffx);
        p.motionVectors = ffxApiGetResourceDX12(in.motion_vectors, res[2].ffx);
        for (int i = 0; i < 3; ++i) {
            p.cameraPosition[i] = in.camera_position[i];
            p.cameraUp[i] = in.camera_up[i];
            p.cameraRight[i] = in.camera_right[i];
            p.cameraForward[i] = in.camera_forward[i];
        }
        const ffxReturnCode_t rc = d.dispatch(&c.handle, &p.header);
        if (rc != FFX_API_RETURN_OK) {
            d.latch("ffxDispatch(PrepareV2)", rc);
            ok = false;
        }
    }

    // 3. Frame generation dispatch (one generated frame: the midpoint).
    if (ok) {
        ffxDispatchDescFrameGeneration g{};
        g.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        g.commandList = cmd;
        g.presentColor = ffxApiGetResourceDX12(color, res[0].ffx);
        g.presentColor.description.format = ffxApiGetSurfaceFormatDX12(d.color_typed); // == backBufferFormat
        g.outputs[0] = ffxApiGetResourceDX12(output, res[3].ffx);
        g.outputs[0].description.format = ffxApiGetSurfaceFormatDX12(out_typed);
        g.numGeneratedFrames = 1;
        g.reset = eff_reset;
        g.backbufferTransferFunction = ffx_transfer(d.transfer);
        g.minMaxLuminance[0] = d.min_nits;
        g.minMaxLuminance[1] = d.max_nits;
        g.generationRect = rect;
        g.frameID = id;
        const ffxReturnCode_t rc = d.dispatch(&c.handle, &g.header);
        if (rc != FFX_API_RETURN_OK) {
            d.latch("ffxDispatch(frame generation)", rc);
            ok = false;
        }
    }

    for (int i = 3; i >= 0; --i) {
        transition(cmd, res[i].r, res[i].used, res[i].real);
    }

    if (!ok) {
        return false;
    }

    c.frame_id = id + 1;
    c.last_was_reset = eff_reset;
    d.stats.dispatches[eye]++;
    if (eff_reset) {
        d.stats.resets[eye]++;
    }
    return true;
}

bool Backend::last_dispatch_was_reset(int eye) const {
    std::scoped_lock lock{m_mtx};
    return eye >= 0 && eye <= 1 && m_impl->ctx[eye].last_was_reset;
}

void Backend::request_reset(int eye) {
    std::scoped_lock lock{m_mtx};
    for (int e = 0; e < 2; ++e) {
        if (eye < 0 || eye == e) {
            m_impl->ctx[e].reset_pending = true;
        }
    }
}

void Backend::shutdown() {
    std::scoped_lock lock{m_mtx};
    auto& d = *m_impl;
    if (d.have_contexts) {
        log_message(LogLevel::INFO, "[Flat3D][framegen] destroying contexts (%ux%u)", d.eye_w, d.eye_h);
    }
    d.destroy_contexts();
    d.device = nullptr;
    if (!d.latched && d.exports_ok()) {
        d.status = "loaded, no contexts yet";
    }
}

void Backend::set_luminance_range(float min_nits, float max_nits) {
    std::scoped_lock lock{m_mtx};
    if (min_nits >= 0.0f && max_nits > min_nits) {
        m_impl->min_nits = min_nits;
        m_impl->max_nits = max_nits;
    }
}

void Backend::set_debug_view(bool on) {
    std::scoped_lock lock{m_mtx};
    m_impl->debug_view = on;
}

uint64_t Backend::context_memory_bytes(int eye) const {
    std::scoped_lock lock{m_mtx};
    return (eye >= 0 && eye <= 1) ? m_impl->ctx[eye].memory_bytes : 0;
}

uint64_t Backend::estimated_memory_bytes() const {
    std::scoped_lock lock{m_mtx};
    return m_impl->estimate_bytes;
}

uint64_t Backend::headroom_at_create_bytes() const {
    std::scoped_lock lock{m_mtx};
    return m_impl->headroom_bytes;
}

uint64_t Backend::next_frame_id(int eye) const {
    std::scoped_lock lock{m_mtx};
    return (eye >= 0 && eye <= 1) ? m_impl->ctx[eye].frame_id : 0;
}

Backend::Stats Backend::stats() const {
    std::scoped_lock lock{m_mtx};
    return m_impl->stats;
}

VideoMemory query_video_memory(ID3D12Device* device) {
    VideoMemory out{};
    if (device == nullptr) {
        return out;
    }
    // The adapter is looked up once per device LUID and kept for the process
    // lifetime (never released: this module is never unloaded safely either).
    static std::mutex s_mtx{};
    static IDXGIAdapter3* s_adapter = nullptr;
    static LUID s_luid{};
    static bool s_failed = false;
    std::scoped_lock lock{s_mtx};
    const LUID luid = device->GetAdapterLuid();
    if (s_adapter == nullptr || s_luid.LowPart != luid.LowPart || s_luid.HighPart != luid.HighPart) {
        if (s_failed && s_luid.LowPart == luid.LowPart && s_luid.HighPart == luid.HighPart) {
            return out;
        }
        if (s_adapter != nullptr) {
            s_adapter->Release();
            s_adapter = nullptr;
        }
        s_luid = luid;
        s_failed = true;
        IDXGIFactory4* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory != nullptr) {
            if (SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&s_adapter))) && s_adapter != nullptr) {
                s_failed = false;
            } else {
                s_adapter = nullptr;
            }
            factory->Release();
        }
        if (s_failed) {
            log_message(LogLevel::INFO, "[Flat3D][framegen] video memory: the device's DXGI adapter is not available");
            return out;
        }
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (SUCCEEDED(s_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) && info.Budget != 0) {
        out.valid = true;
        out.budget = info.Budget;
        out.usage = info.CurrentUsage;
    }
    return out;
}

} // namespace vrmod::flat3d::framegen
