// The game window's display, as Windows reports it for HDR (see the header).

#include "Flat3DDisplayHdr.hpp"

#include <cwchar>
#include <thread>
#include <vector>

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

namespace vrmod::flat3d {

namespace {
using Microsoft::WRL::ComPtr;

constexpr auto kQueryInterval = std::chrono::seconds(2);

// Windows' "SDR content brightness" for the display whose GDI source name is
// gdi_name (\\.\DISPLAYn). SDRWhiteLevel is in thousandths of 80 nits. 0 when
// it cannot be read (Windows before 10 1709, or the display left the topology).
float sdr_white_nits_of(const wchar_t* gdi_name) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths{};
    std::vector<DISPLAYCONFIG_MODE_INFO> modes{};
    LONG result = ERROR_INSUFFICIENT_BUFFER;

    // The topology can change between the size query and the query itself.
    for (int attempt = 0; attempt < 3 && result == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        UINT32 path_count = 0;
        UINT32 mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
            return 0.0f;
        }
        paths.resize(path_count);
        modes.resize(mode_count);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(),
                                    nullptr);
        paths.resize(path_count);
    }

    if (result != ERROR_SUCCESS) {
        return 0.0f;
    }

    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;

        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            std::wcscmp(source.viewGdiDeviceName, gdi_name) != 0) {
            continue;
        }

        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = path.targetInfo.adapterId;
        white.header.id = path.targetInfo.id;

        if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS) {
            return (float)white.SDRWhiteLevel / 1000.0f * 80.0f;
        }
        return 0.0f;
    }

    return 0.0f;
}

bool same(const DisplayHdrInfo& a, const DisplayHdrInfo& b) {
    return a.valid == b.valid && a.hdr_enabled == b.hdr_enabled && a.max_nits == b.max_nits &&
           a.min_nits == b.min_nits && a.max_full_frame_nits == b.max_full_frame_nits &&
           a.sdr_white_nits == b.sdr_white_nits;
}
} // namespace

Flat3DDisplayHdr& Flat3DDisplayHdr::get() {
    static Flat3DDisplayHdr instance{};
    return instance;
}

void Flat3DDisplayHdr::refresh(HWND hwnd) {
    if (hwnd == nullptr) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - m_last_query < kQueryInterval) {
        return;
    }
    if (m_in_flight.exchange(true, std::memory_order_acq_rel)) {
        return; // the previous query is still running
    }
    m_last_query = now;

    const auto monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);

    std::thread{[this, monitor] {
        query(monitor);
        m_in_flight.store(false, std::memory_order_release);
    }}.detach();
}

DisplayHdrInfo Flat3DDisplayHdr::info() const {
    std::scoped_lock lock{m_mtx};
    return m_info;
}

void Flat3DDisplayHdr::query(HMONITOR monitor) {
    DisplayHdrInfo info{};
    wchar_t gdi_name[32]{}; // DXGI_OUTPUT_DESC::DeviceName

    auto* factory = (IDXGIFactory1*)m_factory;
    if (factory != nullptr && !factory->IsCurrent()) {
        factory->Release();
        factory = nullptr;
    }
    if (factory == nullptr && FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        factory = nullptr;
    }
    m_factory = factory;

    if (factory != nullptr && monitor != nullptr) {
        bool found = false;

        for (UINT a = 0; !found; ++a) {
            ComPtr<IDXGIAdapter1> adapter{};
            if (FAILED(factory->EnumAdapters1(a, &adapter))) {
                break;
            }

            for (UINT o = 0; !found; ++o) {
                ComPtr<IDXGIOutput> output{};
                if (FAILED(adapter->EnumOutputs(o, &output))) {
                    break;
                }

                DXGI_OUTPUT_DESC desc{};
                if (FAILED(output->GetDesc(&desc)) || desc.Monitor != monitor) {
                    continue;
                }

                found = true;
                wcsncpy_s(gdi_name, desc.DeviceName, _TRUNCATE);

                ComPtr<IDXGIOutput6> output6{};
                DXGI_OUTPUT_DESC1 desc1{};
                if (SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&desc1))) {
                    info.valid = true;
                    info.hdr_enabled = desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                    info.max_nits = desc1.MaxLuminance;
                    info.min_nits = desc1.MinLuminance;
                    info.max_full_frame_nits = desc1.MaxFullFrameLuminance;
                }
            }
        }
    }

    if (info.valid) {
        info.sdr_white_nits = sdr_white_nits_of(gdi_name);
    }

    std::scoped_lock lock{m_mtx};

    if (m_logged && same(info, m_info)) {
        return;
    }

    m_info = info;
    m_logged = true;

    if (info.valid) {
        spdlog::info("[Flat3D][hdr] display: HDR {}, peak {:.0f} nits, min {:.4f}, full-frame {:.0f}, SDR white {:.0f} nits",
                     info.hdr_enabled ? "on" : "off", info.max_nits, info.min_nits, info.max_full_frame_nits,
                     info.sdr_white_nits);
    } else {
        spdlog::info("[Flat3D][hdr] display: no HDR information for the game window's display");
    }
}

} // namespace vrmod::flat3d
