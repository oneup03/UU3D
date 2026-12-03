#pragma once

// What Windows says about the display the game window is on: whether Windows
// HDR is on for it, its luminance range (IDXGIOutput6::GetDesc1 - the values a
// Windows HDR Calibration profile changes) and the "SDR content brightness"
// slider (DISPLAYCONFIG_SDR_WHITE_LEVEL). Read on a worker thread, cached, and
// logged once per change. Phase 0 of the HDR work only logs these and shows the
// peak in the status line; the paper white "Auto" level and the frame
// generation luminance range use them later.

#include <atomic>
#include <chrono>
#include <mutex>

#include <windows.h>

namespace vrmod::flat3d {

struct DisplayHdrInfo {
    bool valid{false};              // the game window's display was found among the DXGI outputs
    bool hdr_enabled{false};        // Windows HDR is on for it (its color space is ST 2084)
    float max_nits{0.0f};           // peak luminance
    float min_nits{0.0f};
    float max_full_frame_nits{0.0f};
    float sdr_white_nits{0.0f};     // Windows SDR content brightness; 0 = not readable
};

class Flat3DDisplayHdr {
public:
    static Flat3DDisplayHdr& get();

    // Cheap enough to call every present: starts a query of the window's
    // current display on a worker thread at most every 2 seconds. The query
    // (DXGI output enumeration, QueryDisplayConfig) takes long enough that it
    // must never run on the present thread.
    void refresh(HWND hwnd);

    // The last query's result (any thread).
    DisplayHdrInfo info() const;

private:
    Flat3DDisplayHdr() = default;

    void query(HMONITOR monitor);

    mutable std::mutex m_mtx{};
    DisplayHdrInfo m_info{};
    bool m_logged{false};

    // The present thread's own pacing state (refresh is called from there only).
    std::chrono::steady_clock::time_point m_last_query{};
    std::atomic<bool> m_in_flight{false};

    // Owned by the worker (one query at a time, m_in_flight): rebuilt when it is
    // no longer current - Windows invalidates a DXGI factory when a display's
    // advanced color state changes (HDR switched on or off) or outputs change.
    void* m_factory{nullptr}; // IDXGIFactory1*
};

} // namespace vrmod::flat3d
