// Flat 3D monitor mode ("FLAT3D" runtime) — initialization, per-frame
// parameter derivation, settings page, and keybinds. Kept in its own TU so
// the upstream VR.cpp diff stays minimal (rebase-friendliness).

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <optional>
#include <sstream>
#include <thread>

#include <intrin.h> // _ReturnAddress (window-hold diagnostics)

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h> // K32EnumProcessModules (frame generation: game-loaded FSR runtime)
#pragma comment(lib, "ws2_32")

#include <imgui.h>
#include <safetyhook.hpp>
#include <spdlog/spdlog.h>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include <utility/Module.hpp>
#include <utility/PointerHook.hpp>
#include <utility/Scan.hpp>
#include <utility/ScopeGuard.hpp>
#include <utility/String.hpp>

#include <sdk/CVar.hpp>
#include <sdk/ConsoleManager.hpp>
#include <sdk/FBoolProperty.hpp>
#include <sdk/UFunction.hpp>
#include <sdk/UEngine.hpp>
#include <sdk/UGameplayStatics.hpp>
#include <sdk/UObjectArray.hpp>
#include <sdk/threading/GameThreadWorker.hpp>
#include <sdk/APlayerController.hpp>
#include <sdk/APlayerCameraManager.hpp>
#include <sdk/UClass.hpp>

#include "Framework.hpp"
#include "PluginLoader.hpp"

#include "vr/GameDepthCapture.hpp"
#include "vr/flat3d/Flat3DAutoConvergence.hpp"
#include "vr/flat3d/Flat3DDisplayHdr.hpp"
#include "vr/flat3d/Flat3DDisplayTiming.hpp"
#include "vr/flat3d/Flat3DDxgiFormat.hpp"
#include "vr/flat3d/Flat3DFrameGenScheduler.hpp"

#include "VR.hpp"

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

// Set when the client-rect spoof installs — lets UEVR's OWN modules (e.g. the
// ImGui Win32 backend) read the REAL window size, bypassing the half-width lie
// we tell the game engine. Null until the spoof engages.
bool (*g_flat3d_real_client_rect_fn)(HWND, LPRECT) = nullptr;

namespace {
// --- DPI spoof (Native Output) ----------------------------------------------
// Main.cpp makes the PROCESS per-monitor-DPI-aware at inject time — pixel-exact
// 3D output (interlaced, LeiaSR) needs the window and swapchain in PHYSICAL
// pixels. On a scaled display that flips UE's high-DPI path ON: the engine
// multiplies requested resolutions / window sizes by the monitor scale while
// our hooks pin the swapchain and window at native — a periodic tug-of-war
// (window re-kicks + swapchain churn + framework re-inits every round, engine
// fatals on some titles; seen on SMT5V, 4K @ 150%). Rather than compensate
// request-by-request, lie to the game about the DPI VALUE: every effective-DPI
// query returns 96, so the engine's scale is 1.0 and logical == physical ==
// native. Installed only when flat3d native output engages; our own code reads
// the real DPI through the hook originals.
std::atomic<bool> g_flat3d_dpi_spoof_active{false};
SafetyHookInline g_dpi_hook_for_window{};
SafetyHookInline g_dpi_hook_for_system{};
SafetyHookInline g_dpi_hook_for_monitor{};

UINT WINAPI flat3d_spoofed_get_dpi_for_window(HWND wnd) {
    if (g_flat3d_dpi_spoof_active.load(std::memory_order_relaxed)) {
        return 96;
    }

    return g_dpi_hook_for_window.unsafe_call<UINT>(wnd);
}

UINT WINAPI flat3d_spoofed_get_dpi_for_system() {
    if (g_flat3d_dpi_spoof_active.load(std::memory_order_relaxed)) {
        return 96;
    }

    return g_dpi_hook_for_system.unsafe_call<UINT>();
}

HRESULT WINAPI flat3d_spoofed_get_dpi_for_monitor(HMONITOR monitor, int type, UINT* dpi_x, UINT* dpi_y) {
    // MDT_EFFECTIVE_DPI == 0. RAW/ANGULAR queries (physical panel properties,
    // e.g. for the SR weaver) stay truthful.
    if (type == 0 && g_flat3d_dpi_spoof_active.load(std::memory_order_relaxed)) {
        if (dpi_x != nullptr) {
            *dpi_x = 96;
        }
        if (dpi_y != nullptr) {
            *dpi_y = 96;
        }

        return S_OK;
    }

    return g_dpi_hook_for_monitor.unsafe_call<HRESULT>(monitor, type, dpi_x, dpi_y);
}

// The real (unspoofed) DPI for our own logic — echo detection must keep seeing
// the true monitor scale.
UINT flat3d_real_dpi_for_window(HWND wnd) {
    if (g_dpi_hook_for_window) {
        return g_dpi_hook_for_window.unsafe_call<UINT>(wnd);
    }

    if (auto* user32 = GetModuleHandleW(L"user32.dll")) {
        using Fn = UINT(WINAPI*)(HWND);
        if (auto fn = (Fn)GetProcAddress(user32, "GetDpiForWindow")) {
            return fn(wnd);
        }
    }

    return 96;
}

bool flat3d_install_dpi_spoof() {
    static bool attempted = false;
    static bool installed = false;

    if (attempted) {
        return installed;
    }
    attempted = true;

    auto* user32 = GetModuleHandleW(L"user32.dll");
    auto* shcore = GetModuleHandleW(L"shcore.dll");

    const auto for_window = user32 != nullptr ? GetProcAddress(user32, "GetDpiForWindow") : nullptr;
    const auto for_system = user32 != nullptr ? GetProcAddress(user32, "GetDpiForSystem") : nullptr;
    const auto for_monitor = shcore != nullptr ? GetProcAddress(shcore, "GetDpiForMonitor") : nullptr;

    if (for_window != nullptr) {
        g_dpi_hook_for_window = safetyhook::create_inline((void*)for_window, (void*)&flat3d_spoofed_get_dpi_for_window);
    }
    if (for_system != nullptr) {
        g_dpi_hook_for_system = safetyhook::create_inline((void*)for_system, (void*)&flat3d_spoofed_get_dpi_for_system);
    }
    if (for_monitor != nullptr) {
        g_dpi_hook_for_monitor = safetyhook::create_inline((void*)for_monitor, (void*)&flat3d_spoofed_get_dpi_for_monitor);
    }

    // UE's per-monitor high-DPI path reads GetDpiForMonitor; per-window caches
    // and game-side code use GetDpiForWindow. Either is enough to hold the
    // engine at scale 1.0.
    installed = (bool)g_dpi_hook_for_monitor || (bool)g_dpi_hook_for_window;

    spdlog::info("[Flat3D] DPI spoof hooks: GetDpiForMonitor={} GetDpiForWindow={} GetDpiForSystem={}",
                 (bool)g_dpi_hook_for_monitor, (bool)g_dpi_hook_for_window, (bool)g_dpi_hook_for_system);

    return installed;
}

// UE only refreshes its cached per-window DPI scale from WM_DPICHANGED — the
// spoofed queries alone never clear a scale cached at window creation. Sent
// from the game thread (the window's owner) so it processes synchronously.
void flat3d_flush_engine_dpi_cache(HWND wnd, int x, int y, LONG w, LONG h) {
    GameThreadWorker::get().enqueue([wnd, x, y, w, h]() {
        RECT suggested{x, y, x + w, y + h};
        SendMessageW(wnd, WM_DPICHANGED, MAKEWPARAM(96, 96), (LPARAM)&suggested);
    });
}

// --- Client-rect spoof ("Native Render + Upscale") --------------------------
// The engine sizes its scene render, and lays its UI out, from the game
// WINDOW's client rect. On a packed-native output (flat3d::NativePack: a
// full-SbS panel, an HDMI frame-packed timing) that rect has twice a normal
// aspect on one axis. To keep the game rendering one normal eye while the real
// window/swapchain covers the whole surface, we report ONE EYE'S SLICE of the
// client rect to the engine (GetClientRect/GetWindowRect): half the width for
// full SbS, 1080 of the 2205 rows for Frame Packed 1080p. The compositor then
// composes the eyes into the whole surface at full sharpness. Our OWN code
// reads the real rect through the hook original.
//
// The slice is a FRACTION on purpose: the rect it lands on may be
// DPI-VIRTUALIZED, so writing an absolute physical size here would hand the
// engine a client LARGER than the window really is.
std::atomic<bool> g_flat3d_clientspoof_active{false};
std::atomic<HWND> g_flat3d_clientspoof_hwnd{nullptr};
std::atomic<float> g_flat3d_clientspoof_w_frac{1.0f};
std::atomic<float> g_flat3d_clientspoof_h_frac{1.0f};
SafetyHookInline g_clientrect_hook{};
SafetyHookInline g_windowrect_hook{};

// Shrink a rect in place to the slice the engine is shown (keep the left/top
// origin). A fraction of exactly 1 leaves that axis untouched.
static void flat3d_slice_rect(LPRECT r) {
    if (r != nullptr) {
        const float wf = g_flat3d_clientspoof_w_frac.load(std::memory_order_relaxed);
        const float hf = g_flat3d_clientspoof_h_frac.load(std::memory_order_relaxed);
        r->right = r->left + std::lround((float)(r->right - r->left) * wf);
        r->bottom = r->top + std::lround((float)(r->bottom - r->top) * hf);
    }
}

static bool flat3d_should_spoof(HWND wnd) {
    return g_flat3d_clientspoof_active.load(std::memory_order_relaxed) &&
           wnd != nullptr && wnd == g_flat3d_clientspoof_hwnd.load(std::memory_order_relaxed);
}

BOOL WINAPI flat3d_spoofed_get_client_rect(HWND wnd, LPRECT rect) {
    const BOOL ok = g_clientrect_hook.unsafe_call<BOOL>(wnd, rect);
    if (ok && flat3d_should_spoof(wnd)) {
        flat3d_slice_rect(rect);
    }
    return ok;
}

BOOL WINAPI flat3d_spoofed_get_window_rect(HWND wnd, LPRECT rect) {
    const BOOL ok = g_windowrect_hook.unsafe_call<BOOL>(wnd, rect);
    if (ok && flat3d_should_spoof(wnd)) {
        flat3d_slice_rect(rect);
    }
    return ok;
}

// Real (unspoofed) client rect for our own window-management logic.
bool flat3d_real_client_rect(HWND wnd, LPRECT rect) {
    if (g_clientrect_hook) {
        return g_clientrect_hook.unsafe_call<BOOL>(wnd, rect) != FALSE;
    }
    return GetClientRect(wnd, rect) != FALSE;
}

bool flat3d_install_clientrect_spoof() {
    static bool attempted = false;
    static bool installed = false;
    if (attempted) {
        return installed;
    }
    attempted = true;

    if (auto* user32 = GetModuleHandleW(L"user32.dll")) {
        if (auto p = GetProcAddress(user32, "GetClientRect")) {
            g_clientrect_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_spoofed_get_client_rect);
        }
        if (auto p = GetProcAddress(user32, "GetWindowRect")) {
            g_windowrect_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_spoofed_get_window_rect);
        }
    }

    installed = (bool)g_clientrect_hook;
    if (installed) {
        g_flat3d_real_client_rect_fn = &flat3d_real_client_rect; // UEVR-side bypass
    }
    spdlog::info("[Flat3D] Client-rect spoof hooks: GetClientRect={} GetWindowRect={}",
                 (bool)g_clientrect_hook, (bool)g_windowrect_hook);
    return installed;
}

// --- Native output at rest ----------------------------------------------------
// When the native-output machinery below last acted on the engine (a
// borderless kick, a resolution nudge, a DPI re-flush or re-ask, the packed
// spoof engaging or releasing) or saw the engine's size change. The D3D11 HDR
// resize bounce (update_flat3d_params) only runs once this has been quiet for
// a while, so it never lands in the middle of a resize the native output
// started or is still watching. Present thread.
struct Flat3DNativeActivity {
    std::chrono::steady_clock::time_point last{};

    void touch() { last = std::chrono::steady_clock::now(); }

    bool quiet_for(std::chrono::steady_clock::duration d) const {
        return std::chrono::steady_clock::now() - last > d;
    }
};
Flat3DNativeActivity g_flat3d_native_activity{};

// The D3D11 HDR resize bounce has the game window two rows short right now
// (its restore not sent yet): the borderless kick must not answer that as a
// wrong window size. Present thread.
bool g_flat3d_hdr_bounce_stepped = false;

// --- Packed-native engine re-read -------------------------------------------
// The spoof only changes what the engine reads the NEXT time it asks. UE caches
// its window size from GetClientRect when a WM_SIZE arrives
// (FWindowsWindow::AdjustCachedSize), so a spoof that engages on a window that
// already has the output's size changes nothing until a resize that never
// comes: the engine keeps the whole-surface viewport it booted with (P3R
// started at 3840x1080: half an eye). A WM_SIZE carrying the size the window
// already has is a no-op to Windows and a re-read to the engine, and it touches
// no setting. Same on release, so the engine goes back to the real rect.
void flat3d_post_size_reread(HWND wnd) {
    RECT rc{};
    if (wnd != nullptr && flat3d_real_client_rect(wnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
        PostMessageW(wnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(rc.right - rc.left, rc.bottom - rc.top));
    }
}

// Game thread. The engine's own game-viewport size - what it lays its UI out
// in and derives its view from (APlayerController::GetViewportSize). False
// while there is no local player controller (boot, loading).
bool flat3d_engine_viewport_size(int32_t& w, int32_t& h) {
    const auto engine = sdk::UEngine::get();
    if (engine == nullptr) {
        return false;
    }

    sdk::UObject* controller = nullptr;
    if (const auto local_player = reinterpret_cast<sdk::UObject*>(engine->get_localplayer(0)); local_player != nullptr) {
        if (const auto data = local_player->get_property_data(L"PlayerController");
            data != nullptr && !IsBadReadPtr(data, sizeof(void*))) {
            controller = *(sdk::UObject**)data;
        }
    }

    const auto controller_class = controller != nullptr ? controller->get_class() : nullptr;
    const auto fn = controller_class != nullptr ? controller_class->find_function(L"GetViewportSize") : nullptr;
    if (fn == nullptr) {
        return false;
    }

    struct {
        int32_t size_x{0};
        int32_t size_y{0};
    } params{};
    controller->process_event(fn, &params);

    if (params.size_x < 64 || params.size_y < 64 || params.size_x > 32768 || params.size_y > 32768) {
        return false;
    }

    w = params.size_x;
    h = params.size_y;
    return true;
}

// Did the engine take the slice? Checked from its own viewport size a few
// seconds after the spoof engages, and again after the lever below:
//   check 1 fails -> r.SetRes <slice>w. The lever for a game the re-read cannot
//                    reach (exclusive fullscreen ignores WM_SIZE). Some titles
//                    undo it (P3R), which is why the re-read goes first and
//                    this only runs on evidence.
//   check 2 fails -> say so once, with what to set in the game.
// No answer (no player controller yet): keep waiting; a game that booted
// larger than the slice gets the r.SetRes after a few tries without one.
// Present thread, except the two atomics the game-thread check reports through.
struct Flat3DPackReread {
    bool active{false};
    HWND wnd{nullptr};
    uint32_t seen_w{0}; // the slice the engine should be laying out for
    uint32_t seen_h{0};
    bool booted_larger{false};
    int checks{0};
    int unanswered{0};
    std::chrono::steady_clock::time_point due{};
    std::atomic<bool> busy{false};
    std::atomic<int> result{0}; // 0 none, 1 match, 2 mismatch, 3 no answer
};
Flat3DPackReread g_pack_reread{};

void flat3d_pack_reread_arm(HWND wnd, uint32_t seen_w, uint32_t seen_h, bool booted_larger, bool window_at_output) {
    // Only when the window already has the output's size. One that is still to
    // be resized gets a real WM_SIZE from that resize; a re-read now would hand
    // the engine a slice of the OLD window and cost it an extra resize.
    if (window_at_output) {
        flat3d_post_size_reread(wnd);
    }

    auto& s = g_pack_reread;
    s.active = true;
    s.wnd = wnd;
    s.seen_w = seen_w;
    s.seen_h = seen_h;
    s.booted_larger = booted_larger;
    s.checks = 0;
    s.unanswered = 0;
    s.due = std::chrono::steady_clock::now() + std::chrono::seconds(5);
}

void flat3d_pack_reread_poll() {
    auto& s = g_pack_reread;

    if (!s.active || s.busy.load(std::memory_order_acquire)) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();

    switch (s.result.exchange(0, std::memory_order_acq_rel)) {
    case 1:
        s.active = false;
        return;
    case 2:
        ++s.checks;
        s.due = now + std::chrono::seconds(3);
        break;
    case 3:
        ++s.unanswered;
        s.due = now + std::chrono::seconds(3);
        break;
    default:
        break;
    }

    if (s.checks >= 2 || s.unanswered >= 10) {
        s.active = false;
        return;
    }

    if (now < s.due || !g_framework->is_game_data_intialized()) {
        return;
    }

    s.busy.store(true, std::memory_order_release);

    GameThreadWorker::get().enqueue([seen_w = s.seen_w, seen_h = s.seen_h, checks = s.checks,
                                     unanswered = s.unanswered, booted_larger = s.booted_larger]() {
        const auto set_res = [seen_w, seen_h]() {
            if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                const std::wstring cmd =
                    L"r.SetRes " + std::to_wstring(seen_w) + L"x" + std::to_wstring(seen_h) + L"w";
                engine->exec(cmd.c_str());
            }
        };

        int32_t view_w = 0;
        int32_t view_h = 0;
        int result = 3;

        if (!flat3d_engine_viewport_size(view_w, view_h)) {
            if (booted_larger && unanswered == 2) {
                spdlog::info("[Flat3D] Native Render + Upscale: no engine viewport size to check and the game "
                             "booted larger than one eye - applying {}x{} windowed", seen_w, seen_h);
                set_res();
            }
        } else {
            // Aspect, not size: the engine's viewport may be DPI-virtualized or
            // below native, but its SHAPE has to be one eye's.
            const float want = (float)seen_w / (float)seen_h;
            const float have = (float)view_w / (float)view_h;

            if (std::abs(have - want) <= 0.03f * want) {
                spdlog::info("[Flat3D] Native Render + Upscale: engine viewport {}x{} matches the {}x{} eye",
                             view_w, view_h, seen_w, seen_h);
                result = 1;
            } else if (checks == 0) {
                spdlog::info("[Flat3D] Native Render + Upscale: engine viewport is still {}x{}, not the {}x{} "
                             "eye - applying {}x{} windowed", view_w, view_h, seen_w, seen_h, seen_w, seen_h);
                set_res();
                result = 2;
            } else {
                spdlog::warn("[Flat3D] Native Render + Upscale: the engine keeps a {}x{} viewport instead of the "
                             "{}x{} eye; scene and UI will be squished or cut. Set the game to Windowed at "
                             "{}x{} in its own video settings.", view_w, view_h, seen_w, seen_h, seen_w, seen_h);
                result = 2;
            }
        }

        g_pack_reread.result.store(result, std::memory_order_release);
        g_pack_reread.busy.store(false, std::memory_order_release);
    });
}

// --- Packed-native cursor confinement ---------------------------------------
// The engine's window is one eye's slice of the real one, so its UI and its
// hit-testing live in that slice only (the left half of a full-SbS panel, the
// top eye's rows of a frame-packed frame). The rest of the real window is dead
// to the mouse: a pointer that wanders there clicks nothing and drops off the
// per-eye cursor, which maps the slice over the whole eye. So while the game
// is in the foreground the pointer is kept inside the slice.
//
// A poll rather than a ClipCursor hook: the game's own lock is computed from
// the spoofed window rect and already sits inside the slice, so it is kept as
// it is (the intersection); only a clip that reaches outside the slice - none
// at all, or one a title built from the real window - is cut down to it.
// Windows drops the clip itself when the foreground changes, so there is
// nothing to hand back on alt-tab. Present thread.
void flat3d_confine_cursor(HWND wnd, bool confine) {
    static bool ours = false;

    const bool foreground = wnd != nullptr && GetForegroundWindow() == wnd && !IsIconic(wnd);

    if (!confine || !foreground) {
        // Still in front but no longer packed-native: let the pointer out. The
        // engine re-applies its own lock, if it has one, on the re-read.
        if (ours && foreground) {
            ClipCursor(nullptr);
        }
        ours = false;
        return;
    }

    RECT slice{};
    POINT origin{0, 0};
    RECT current{};

    // Plain GetClientRect: the spoofed rect IS the slice.
    if (!GetClientRect(wnd, &slice) || !ClientToScreen(wnd, &origin) || !GetClipCursor(&current) ||
        slice.right <= 0 || slice.bottom <= 0) {
        return;
    }

    OffsetRect(&slice, origin.x, origin.y);

    RECT wanted{};
    if (!IntersectRect(&wanted, &current, &slice)) {
        wanted = slice;
    }

    if (!EqualRect(&wanted, &current)) {
        ClipCursor(&wanted);
        ours = true;
    }
}

// Stop showing the engine a slice and let it read the real rect again.
void flat3d_clientspoof_release() {
    if (g_flat3d_clientspoof_active.exchange(false, std::memory_order_acq_rel)) {
        g_flat3d_native_activity.touch();
        g_pack_reread.active = false;
        flat3d_confine_cursor(g_flat3d_clientspoof_hwnd.load(std::memory_order_acquire), false);
        flat3d_post_size_reread(g_flat3d_clientspoof_hwnd.load(std::memory_order_acquire));
        spdlog::info("[Flat3D] Native Render + Upscale: client-rect spoof released");
    }
}

// --- Window hold (Native Output) --------------------------------------------
// The borderless re-assert below is a POLL: it notices a shrunken window and
// pushes it back every 3s. That is enough for a game that only sizes its window
// once, but some titles re-apply their own resolution to the window every time
// it changes (Hellblade 2 reshapes back to the in-game 1920x1080 about 40ms
// after each of our kicks), which turns the poll into a permanent tug-of-war -
// window churn, swapchain churn and a compositor rebuild every round, forever.
//
// Out-shouting the engine cannot win that; taking the lever away can. While
// native output holds the window, every SetWindowPos / MoveWindow the GAME
// makes against THAT window is rewritten to our rect instead of being obeyed.
// Our own kicks run under a thread-local bypass so they still pass through,
// and nothing else is touched: z-order, activation, show/hide and every other
// window all behave normally.
std::atomic<bool> g_flat3d_window_hold_active{false};
std::atomic<HWND> g_flat3d_window_hold_hwnd{nullptr};
std::atomic<int32_t> g_flat3d_window_hold_x{0};
std::atomic<int32_t> g_flat3d_window_hold_y{0};
std::atomic<int32_t> g_flat3d_window_hold_w{0};
std::atomic<int32_t> g_flat3d_window_hold_h{0};
thread_local bool g_flat3d_window_hold_bypass = false;
SafetyHookInline g_setwindowpos_hook{};
SafetyHookInline g_movewindow_hook{};
SafetyHookInline g_setwindowlongptrw_hook{};
SafetyHookInline g_setwindowlongptra_hook{};
SafetyHookInline g_setwindowlongw_hook{};
SafetyHookInline g_setwindowlonga_hook{};
SafetyHookInline g_showwindow_hook{};

// Scoped pass-through for our OWN window calls.
struct Flat3DWindowHoldBypass {
    Flat3DWindowHoldBypass() { g_flat3d_window_hold_bypass = true; }
    ~Flat3DWindowHoldBypass() { g_flat3d_window_hold_bypass = false; }
};

bool flat3d_window_hold_applies(HWND wnd) {
    return !g_flat3d_window_hold_bypass &&
           g_flat3d_window_hold_active.load(std::memory_order_relaxed) &&
           wnd != nullptr && wnd == g_flat3d_window_hold_hwnd.load(std::memory_order_relaxed) &&
           g_flat3d_window_hold_w.load(std::memory_order_relaxed) > 0 &&
           g_flat3d_window_hold_h.load(std::memory_order_relaxed) > 0;
}

// Throttled: a fighting engine can hit this every frame.
void flat3d_log_window_hold(const char* api, int w, int h, UINT flags, void* caller) {
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();

    if (now - last < std::chrono::seconds(5)) {
        return;
    }
    last = now;

    spdlog::info("[Flat3D] Native output: window hold dropped a game {} to {}x{} (held at {}x{}, flags {:x}, "
                 "caller {:x})",
                 api, w, h, g_flat3d_window_hold_w.load(), g_flat3d_window_hold_h.load(), (uint32_t)flags,
                 (uintptr_t)caller);
}

// SUBTRACT ONLY. The hold's job is to stop the game MOVING the window, not to
// initiate window work of its own: dropping the offending move/size leaves
// every other effect of the call (z-order, activation, frame change, the
// WM_WINDOWPOS* traffic it was always going to generate) exactly as the caller
// intended. An earlier version rewrote the rect instead and cleared
// SWP_NOMOVE/SWP_NOSIZE, which turned even a z-order-only call into a real
// geometry change - a cross-thread WM_SIZE, an engine viewport resize and a
// ResizeBuffers (which takes the hook monitor mutex) on a thread that never
// asked for one. Correcting a wrong rect is the 3s poll's job, under our own
// bypass, from the window's own thread.
BOOL WINAPI flat3d_held_set_window_pos(HWND wnd, HWND insert_after, int x, int y, int cx, int cy, UINT flags) {
    if (flat3d_window_hold_applies(wnd)) {
        const int hx = g_flat3d_window_hold_x.load(std::memory_order_relaxed);
        const int hy = g_flat3d_window_hold_y.load(std::memory_order_relaxed);
        const int hw = g_flat3d_window_hold_w.load(std::memory_order_relaxed);
        const int hh = g_flat3d_window_hold_h.load(std::memory_order_relaxed);

        if ((flags & SWP_NOSIZE) == 0 && (cx != hw || cy != hh)) {
            flat3d_log_window_hold("SetWindowPos", cx, cy, flags, _ReturnAddress());
            flags |= SWP_NOSIZE;
        }

        if ((flags & SWP_NOMOVE) == 0 && (x != hx || y != hy)) {
            flags |= SWP_NOMOVE;
        }
    }

    return g_setwindowpos_hook.unsafe_call<BOOL>(wnd, insert_after, x, y, cx, cy, flags);
}

// MoveWindow is a geometry call by construction - there is no flag to drop - so
// the held rect is substituted instead. That is still subtractive: the caller
// was already going to send this traffic, and identical values make it a no-op.
BOOL WINAPI flat3d_held_move_window(HWND wnd, int x, int y, int w, int h, BOOL repaint) {
    if (flat3d_window_hold_applies(wnd)) {
        const int hw = g_flat3d_window_hold_w.load(std::memory_order_relaxed);
        const int hh = g_flat3d_window_hold_h.load(std::memory_order_relaxed);

        if (w != hw || h != hh) {
            flat3d_log_window_hold("MoveWindow", w, h, 0, _ReturnAddress());
        }

        x = g_flat3d_window_hold_x.load(std::memory_order_relaxed);
        y = g_flat3d_window_hold_y.load(std::memory_order_relaxed);
        w = hw;
        h = hh;
    }

    return g_movewindow_hook.unsafe_call<BOOL>(wnd, x, y, w, h, repaint);
}

// The frame styles are part of the hold. UE's SetWindowMode(Windowed) puts
// WS_CAPTION|WS_THICKFRAME back through SetWindowLongPtr, and on a window whose
// OUTER rect is held that shrinks the CLIENT by the frame (3840x2160 ->
// 3818x2104) - a WM_SIZE the engine follows and that some games treat as
// "re-apply my stored resolution" (Hellblade 2), cascading into a windowed
// 1080p re-apply right after the user asked for something else. Subtractive
// again: only the frame bits are masked (and WS_POPUP kept), everything else
// the game sets in the style word passes through. Our own kick strips the
// same bits under the bypass.
LONG_PTR flat3d_held_style_value(int index, LONG_PTR value) {
    if (index == GWL_STYLE) {
        constexpr LONG_PTR kStrip = WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU;
        return (value & ~kStrip) | WS_POPUP;
    }

    if (index == GWL_EXSTYLE) {
        constexpr LONG_PTR kStrip = WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;
        return value & ~kStrip;
    }

    return value;
}

void flat3d_log_style_hold(const char* api, int index, LONG_PTR wanted, LONG_PTR held) {
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();

    if (now - last < std::chrono::seconds(5)) {
        return;
    }
    last = now;

    spdlog::info("[Flat3D] Native output: window hold kept the frame off ({} {} {:x} -> {:x}, caller {:x})",
                 api, index == GWL_STYLE ? "GWL_STYLE" : "GWL_EXSTYLE", (uint64_t)wanted, (uint64_t)held,
                 (uintptr_t)_ReturnAddress());
}

LONG_PTR WINAPI flat3d_held_set_window_long_ptr_w(HWND wnd, int index, LONG_PTR value) {
    if ((index == GWL_STYLE || index == GWL_EXSTYLE) && flat3d_window_hold_applies(wnd)) {
        if (const auto held = flat3d_held_style_value(index, value); held != value) {
            flat3d_log_style_hold("SetWindowLongPtrW", index, value, held);
            value = held;
        }
    }

    return g_setwindowlongptrw_hook.unsafe_call<LONG_PTR>(wnd, index, value);
}

LONG_PTR WINAPI flat3d_held_set_window_long_ptr_a(HWND wnd, int index, LONG_PTR value) {
    if ((index == GWL_STYLE || index == GWL_EXSTYLE) && flat3d_window_hold_applies(wnd)) {
        if (const auto held = flat3d_held_style_value(index, value); held != value) {
            flat3d_log_style_hold("SetWindowLongPtrA", index, value, held);
            value = held;
        }
    }

    return g_setwindowlongptra_hook.unsafe_call<LONG_PTR>(wnd, index, value);
}

LONG WINAPI flat3d_held_set_window_long_w(HWND wnd, int index, LONG value) {
    if ((index == GWL_STYLE || index == GWL_EXSTYLE) && flat3d_window_hold_applies(wnd)) {
        if (const auto held = (LONG)flat3d_held_style_value(index, (LONG_PTR)(ULONG)value); held != value) {
            flat3d_log_style_hold("SetWindowLongW", index, value, held);
            value = held;
        }
    }

    return g_setwindowlongw_hook.unsafe_call<LONG>(wnd, index, value);
}

LONG WINAPI flat3d_held_set_window_long_a(HWND wnd, int index, LONG value) {
    if ((index == GWL_STYLE || index == GWL_EXSTYLE) && flat3d_window_hold_applies(wnd)) {
        if (const auto held = (LONG)flat3d_held_style_value(index, (LONG_PTR)(ULONG)value); held != value) {
            flat3d_log_style_hold("SetWindowLongA", index, value, held);
            value = held;
        }
    }

    return g_setwindowlonga_hook.unsafe_call<LONG>(wnd, index, value);
}

// A maximized popup covers the WORK area, not the monitor - the taskbar
// strip comes off the client, which is the same WM_SIZE cascade as the frame.
// Show, minimize and restore pass through untouched.
BOOL WINAPI flat3d_held_show_window(HWND wnd, int cmd) {
    if ((cmd == SW_MAXIMIZE || cmd == SW_SHOWMAXIMIZED) && flat3d_window_hold_applies(wnd)) {
        static std::chrono::steady_clock::time_point last{};
        const auto now = std::chrono::steady_clock::now();

        if (now - last >= std::chrono::seconds(5)) {
            last = now;
            spdlog::info("[Flat3D] Native output: window hold turned a game ShowWindow({}) into SW_SHOW (caller {:x})",
                         cmd, (uintptr_t)_ReturnAddress());
        }

        cmd = SW_SHOW;
    }

    return g_showwindow_hook.unsafe_call<BOOL>(wnd, cmd);
}

bool flat3d_install_window_hold() {
    static bool attempted = false;
    static bool installed = false;

    if (attempted) {
        return installed;
    }
    attempted = true;

    if (auto* user32 = GetModuleHandleW(L"user32.dll")) {
        if (auto p = GetProcAddress(user32, "SetWindowPos")) {
            g_setwindowpos_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_held_set_window_pos);
        }
        // MoveWindow is its own export (it does not route through the hooked
        // SetWindowPos), so it needs its own hook.
        if (auto p = GetProcAddress(user32, "MoveWindow")) {
            g_movewindow_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_held_move_window);
        }
        // Frame styles and maximize are part of the geometry (see the style
        // hold above). All four SetWindowLong exports exist on x64.
        if (auto p = GetProcAddress(user32, "SetWindowLongPtrW")) {
            g_setwindowlongptrw_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_held_set_window_long_ptr_w);
        }
        if (auto p = GetProcAddress(user32, "SetWindowLongPtrA")) {
            g_setwindowlongptra_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_held_set_window_long_ptr_a);
        }
        if (auto p = GetProcAddress(user32, "SetWindowLongW")) {
            g_setwindowlongw_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_held_set_window_long_w);
        }
        if (auto p = GetProcAddress(user32, "SetWindowLongA")) {
            g_setwindowlonga_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_held_set_window_long_a);
        }
        if (auto p = GetProcAddress(user32, "ShowWindow")) {
            g_showwindow_hook = safetyhook::create_inline((void*)p, (void*)&flat3d_held_show_window);
        }
    }

    installed = (bool)g_setwindowpos_hook;
    spdlog::info("[Flat3D] Window hold hooks: SetWindowPos={} MoveWindow={} SetWindowLongPtrW={} SetWindowLongPtrA={} "
                 "SetWindowLongW={} SetWindowLongA={} ShowWindow={}",
                 (bool)g_setwindowpos_hook, (bool)g_movewindow_hook, (bool)g_setwindowlongptrw_hook,
                 (bool)g_setwindowlongptra_hook, (bool)g_setwindowlongw_hook, (bool)g_setwindowlonga_hook,
                 (bool)g_showwindow_hook);
    return installed;
}

// Arm/refresh the hold at the rect native output wants. Installs the hooks on
// first use; a disabled hold leaves them inert (the gate is the atomic).
void flat3d_window_hold_arm(HWND wnd, int x, int y, int w, int h, bool enabled) {
    if (!enabled) {
        g_flat3d_window_hold_active.store(false, std::memory_order_release);
        return;
    }

    if (wnd == nullptr || w <= 0 || h <= 0) {
        return;
    }

    if (!flat3d_install_window_hold()) {
        return;
    }

    g_flat3d_window_hold_x.store(x, std::memory_order_relaxed);
    g_flat3d_window_hold_y.store(y, std::memory_order_relaxed);
    g_flat3d_window_hold_w.store(w, std::memory_order_relaxed);
    g_flat3d_window_hold_h.store(h, std::memory_order_relaxed);
    g_flat3d_window_hold_hwnd.store(wnd, std::memory_order_relaxed);

    if (!g_flat3d_window_hold_active.exchange(true, std::memory_order_acq_rel)) {
        spdlog::info("[Flat3D] Native output: window hold engaged ({}x{} at ({},{}) - game resizes of this "
                     "window are rewritten to it)", w, h, x, y);
    }
}

void flat3d_window_hold_release() {
    if (g_flat3d_window_hold_active.exchange(false, std::memory_order_acq_rel)) {
        spdlog::info("[Flat3D] Native output: window hold released");
    }
}

// Current + native resolution of the monitor hosting hwnd. Native is the
// display's CURRENT mode in physical pixels (see query_display_info).
struct Flat3DDisplayInfo {
    int native_w{0};
    int native_h{0};
    int cur_w{0};
    int cur_h{0};
    int origin_x{0}; // monitor rect origin (for window placement)
    int origin_y{0};
    int refresh_hz{0}; // current display mode refresh rate
};

std::optional<Flat3DDisplayInfo> query_display_info(HWND hwnd) {
    // 3D users keep the 3D panel as primary; targeting the primary monitor
    // rather than the window's current monitor makes the native-output hold
    // deterministic and nullifies the origin/resolution a wrong-monitor launch
    // would otherwise inherit (P3R: a 2160-monitor launch latched a 3840-wide
    // per-eye render that never re-derived after the move to the SbS display).
    HMONITOR mon = VR::get()->flat3d_output_on_primary()
                       ? MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)
                       : MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXA mi{};
    mi.cbSize = sizeof(mi);

    if (mon == nullptr || !GetMonitorInfoA(mon, &mi)) {
        return std::nullopt;
    }

    Flat3DDisplayInfo info{};
    info.cur_w = mi.rcMonitor.right - mi.rcMonitor.left;
    info.cur_h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    info.origin_x = mi.rcMonitor.left;
    info.origin_y = mi.rcMonitor.top;

    // Native = the mode the display is being driven at right now, which
    // ENUM_CURRENT_SETTINGS reports in physical pixels whatever the process's
    // DPI awareness. Not the largest mode it lists: a 4K TV commonly offers DCI
    // 4096x2160 next to the 3840x2160 desktop it actually runs, and holding the
    // swapchain at a mode the desktop isn't in scales every present (so it is
    // no longer pixel-exact) and keeps asking the engine for a resize it can't
    // honor (Stupid Never Dies, Zero Company on a 4096-capable TV at 3840).
    {
        DEVMODEA dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
            info.native_w = (int)dm.dmPelsWidth;
            info.native_h = (int)dm.dmPelsHeight;
            info.refresh_hz = (int)dm.dmDisplayFrequency;
        }
    }

    // Fallback if the current mode can't be read: the largest listed mode,
    // cached per display device (EnumDisplaySettings walk).
    if (info.native_w == 0 || info.native_h == 0) {
        static std::string cached_device{};
        static int cached_native_w = 0;
        static int cached_native_h = 0;

        if (cached_device != mi.szDevice) {
            cached_device = mi.szDevice;
            cached_native_w = 0;
            cached_native_h = 0;

            DEVMODEA dm{};
            dm.dmSize = sizeof(dm);
            for (DWORD i = 0; EnumDisplaySettingsA(mi.szDevice, i, &dm); ++i) {
                if ((int)(dm.dmPelsWidth * dm.dmPelsHeight) > cached_native_w * cached_native_h) {
                    cached_native_w = (int)dm.dmPelsWidth;
                    cached_native_h = (int)dm.dmPelsHeight;
                }
            }
        }

        info.native_w = cached_native_w;
        info.native_h = cached_native_h;
    }

    if (info.native_w == 0) {
        return std::nullopt;
    }

    return info;
}

// query_display_info() walks EnumDisplaySettings; the per-present callers
// (t.MaxFPS ownership, frame params) only need the refresh rate, so serve them
// from a 1s cache. Present thread only.
std::optional<Flat3DDisplayInfo> query_display_info_cached(HWND hwnd) {
    static std::optional<Flat3DDisplayInfo> cached{};
    static std::chrono::steady_clock::time_point cached_at{};
    const auto now = std::chrono::steady_clock::now();

    if (!cached.has_value() || now - cached_at >= std::chrono::seconds(1)) {
        cached = query_display_info(hwnd);
        cached_at = now;
    }

    return cached;
}

// Drives UGameUserSettings the way the in-game options menu does — games
// with custom resolution pipelines (e.g. Gotham Knights) ignore r.SetRes,
// but their UGameUserSettings subclass override of the Apply path is exactly
// what their settings menu calls, and ProcessEvent dispatches to it.
// full_apply runs ApplySettings (scalability + save) instead of the narrower
// ApplyResolutionSettings, for subclasses that only hook the former.
// Game thread only.
// --- Saved-video-settings guard (Native Output) ------------------------------
// Native output asks the engine for its native size + WindowedFullscreen through
// GameUserSettings (the lever that sticks on games that undo r.SetRes). The
// stored RESOLUTION is put back right after the apply, but a game that re-syncs
// its settings object from the live window state (Hellblade 2 does, then saves
// at exit) writes OUR native borderless to disk anyway - and boots there next
// time, rendering the scene at native. So the save itself is intercepted:
// UGameUserSettings::SaveSettings is virtual, and the live object's vtable slot
// (found from the UFunction's exec thunk) catches Blueprint and C++ callers
// alike. While the object holds exactly what we imposed, the save writes the
// user's own resolution + mode instead, then the live values go back. Anything
// ELSE the game holds at save time (windowed, another resolution, exclusive
// fullscreen) is an unambiguous in-game choice: it passes through and becomes
// the remembered preference. The one ambiguous choice - borderless at native,
// identical to what we impose - is treated as ours; the Keep Game's Saved
// Video Settings toggle exists for users who want that saved.
// Set by the sentinel below when our DLL's static destruction begins: the
// game's LAST settings save (Hellblade 2: ~65s into its own shutdown) lands
// after that point, when spdlog is gone, so the guard must keep working without
// logging. Plain bool on purpose - it has to outlive every destructor.
bool g_flat3d_tearing_down = false;

struct Flat3DTeardownSentinel {
    ~Flat3DTeardownSentinel() { g_flat3d_tearing_down = true; }
};
Flat3DTeardownSentinel g_flat3d_teardown_sentinel{};

// TRIVIALLY DESTRUCTIBLE by design (atomics, raw pointers, no unique_ptr): the
// process tears our DLL's statics down at exit long before the game performs
// its final save, and a destructor here would restore the vtable slot and hand
// that save back to the game with our imposed values still in it. The
// PointerHook is leaked on purpose - the patch must stay until the process
// dies, and UEVR never unloads mid-game anyway.
struct Flat3DSettingsGuard {
    std::atomic<bool> enabled{true};        // mirrors the toggle
    std::atomic<bool> armed{false};         // a user resolution/mode is known
    // When we last imposed (steady_clock ms) and whether that impose changed
    // the game's mode. A GameUserSettings impose does (Windowed -> ours), so
    // the mode alone marks a save as ours for as long as it takes (the exit
    // re-sync included). A plain r.SetRes changes only the resolution, and a
    // later user pick of native under the same mode is indistinguishable by
    // value - so that ownership expires 30s after the impose.
    std::atomic<int64_t> last_impose_ms{0};
    std::atomic<bool> imposed_changes_mode{false};
    std::atomic<int32_t> user_w{0};
    std::atomic<int32_t> user_h{0};
    std::atomic<uint8_t> user_mode{2};
    std::atomic<int32_t> imposed_w{0};
    std::atomic<int32_t> imposed_h{0};
    std::atomic<uint8_t> imposed_mode{1};

    // Game thread only from here on (installed from it, called on it).
    sdk::UObject* object{nullptr};
    PointerHook* hook{nullptr};                       // leaked, see above
    void (*original)(sdk::UObject*){nullptr};        // cached: the hook body never touches PointerHook
    bool install_attempted{false};
    sdk::UFunction* get_res{nullptr};
    sdk::UFunction* set_res{nullptr};
    sdk::UFunction* get_mode{nullptr};
    sdk::UFunction* set_mode{nullptr};
    sdk::UFunction* confirm{nullptr};
    sdk::UFunction* get_confirmed_res{nullptr};
    sdk::UFunction* get_confirmed_mode{nullptr};
};

static_assert(std::is_trivially_destructible_v<Flat3DSettingsGuard>,
              "the settings guard must survive static destruction (see the note above)");

Flat3DSettingsGuard g_settings_guard{};
thread_local bool g_settings_guard_inside = false;

struct Flat3DIntPoint {
    int32_t x{0};
    int32_t y{0};
};

Flat3DIntPoint flat3d_gus_get_res(sdk::UObject* o, sdk::UFunction* fn) {
    Flat3DIntPoint p{};
    if (fn != nullptr) {
        o->process_event(fn, &p);
    }
    return p;
}

uint8_t flat3d_gus_get_mode(sdk::UObject* o, sdk::UFunction* fn) {
    struct { uint8_t v{0}; } p{};
    if (fn != nullptr) {
        o->process_event(fn, &p);
    }
    return p.v;
}

void flat3d_gus_set_res(sdk::UObject* o, sdk::UFunction* fn, Flat3DIntPoint p) {
    if (fn != nullptr) {
        o->process_event(fn, &p);
    }
}

void flat3d_gus_set_mode(sdk::UObject* o, sdk::UFunction* fn, uint8_t m) {
    struct { uint8_t v; } p{m};
    if (fn != nullptr) {
        o->process_event(fn, &p);
    }
}

void flat3d_gus_call(sdk::UObject* o, sdk::UFunction* fn) {
    uint8_t dummy[16]{};
    if (fn != nullptr) {
        o->process_event(fn, dummy);
    }
}

const char* flat3d_window_mode_name(uint8_t m) {
    return m == 0 ? "Fullscreen" : m == 1 ? "WindowedFullscreen" : m == 2 ? "Windowed" : "?";
}

// A UHT exec thunk for a BlueprintCallable virtual is P_FINISH followed by
// P_THIS->Fn(): load the vtable from `this` (rcx, possibly copied to another
// register first), then call/jump through [vtable + slot*8]. Walking the thunk
// for that dispatch yields the slot without knowing the class layout.
std::optional<uint32_t> flat3d_vtable_slot_from_exec_thunk(sdk::UFunction* fn) {
    if (fn == nullptr) {
        return std::nullopt;
    }

    auto ip = (uint8_t*)fn->get_native_function();

    if (ip == nullptr) {
        return std::nullopt;
    }

    bool this_regs[ND_MAX_GPR_REGS]{};
    this_regs[NDR_RCX] = true;
    int vtable_reg = -1;

    const auto forget = [&](int reg) {
        if (reg >= 0 && reg < ND_MAX_GPR_REGS) {
            this_regs[reg] = false;
            if (vtable_reg == reg) {
                vtable_reg = -1;
            }
        }
    };

    for (int i = 0; i < 96; ++i) {
        const auto ix = utility::decode_one(ip, 32);

        if (!ix) {
            return std::nullopt;
        }

        if (ix->Instruction == ND_INS_RETN || ix->Instruction == ND_INS_INT3) {
            break;
        }

        const auto& op0 = ix->Operands[0];
        const auto& op1 = ix->Operands[1];

        if (ix->Instruction == ND_INS_MOV && ix->OperandsCount >= 2 && op0.Type == ND_OP_REG &&
            op0.Info.Register.Type == ND_REG_GPR)
        {
            const int dst = (int)op0.Info.Register.Reg;

            if (op1.Type == ND_OP_REG && op1.Info.Register.Type == ND_REG_GPR) {
                const int src = (int)op1.Info.Register.Reg;
                if (this_regs[src]) {
                    this_regs[dst] = true;
                } else if (vtable_reg == src) {
                    vtable_reg = dst;
                } else {
                    forget(dst);
                }
            } else if (op1.Type == ND_OP_MEM && op1.Info.Memory.HasBase && !op1.Info.Memory.HasIndex &&
                       this_regs[op1.Info.Memory.Base] && (!op1.Info.Memory.HasDisp || op1.Info.Memory.Disp == 0))
            {
                forget(dst);
                vtable_reg = dst; // mov reg, [this]
            } else if (vtable_reg >= 0 && op1.Type == ND_OP_MEM && op1.Info.Memory.HasBase &&
                       (int)op1.Info.Memory.Base == vtable_reg && op1.Info.Memory.HasDisp)
            {
                // mov reg, [vtable + slot*8] (tail-call form)
                const auto disp = (int64_t)op1.Info.Memory.Disp;
                return (disp >= 0 && disp % 8 == 0) ? std::optional<uint32_t>((uint32_t)(disp / 8)) : std::nullopt;
            } else {
                forget(dst);
            }
        } else if ((ix->Instruction == ND_INS_CALLNI || ix->Instruction == ND_INS_JMPNI) && vtable_reg >= 0 &&
                   op0.Type == ND_OP_MEM && op0.Info.Memory.HasBase && (int)op0.Info.Memory.Base == vtable_reg)
        {
            const auto disp = op0.Info.Memory.HasDisp ? (int64_t)op0.Info.Memory.Disp : 0;
            return (disp >= 0 && disp % 8 == 0) ? std::optional<uint32_t>((uint32_t)(disp / 8)) : std::nullopt;
        } else if (ix->Instruction == ND_INS_CALLNR || ix->Instruction == ND_INS_CALLNI) {
            // An unrelated call clobbers the volatile registers.
            for (int r : {NDR_RAX, NDR_RCX, NDR_RDX, NDR_R8, NDR_R9, NDR_R10, NDR_R11}) {
                forget(r);
            }
        }

        ip += ix->Length;
    }

    return std::nullopt;
}

void flat3d_guarded_save_settings(sdk::UObject* self) {
    auto& g = g_settings_guard;
    const auto original = g.original;

    if (original == nullptr) {
        return;
    }

    if (g_settings_guard_inside || self != g.object || !g.enabled.load(std::memory_order_relaxed) ||
        !g.armed.load(std::memory_order_relaxed))
    {
        original(self);
        return;
    }

    struct Leave {
        ~Leave() { g_settings_guard_inside = false; }
    } leave{};
    g_settings_guard_inside = true;

    const bool can_log = !g_flat3d_tearing_down;

    const auto cur = flat3d_gus_get_res(self, g.get_res);
    const auto cur_mode = flat3d_gus_get_mode(self, g.get_mode);
    const auto imposed_w = g.imposed_w.load();
    const auto imposed_h = g.imposed_h.load();

    // The MODE is the tell. We always put the stored resolution back after an
    // apply (so the object usually holds the user's resolution under OUR mode),
    // and a game that re-syncs from the live window holds our native under our
    // mode. Any other mode is an in-game choice: it passes through and becomes
    // the remembered preference.
    if (cur_mode != g.imposed_mode.load()) {
        if (cur.x > 0 && cur.y > 0) {
            g.user_w = cur.x;
            g.user_h = cur.y;
            g.user_mode = cur_mode;
        }

        if (can_log) {
            spdlog::info("[Flat3D] Settings guard: save passes through ({}x{} {} is the game's own choice)",
                         cur.x, cur.y, flat3d_window_mode_name(cur_mode));
        }

        original(self);
        return;
    }

    // A resolution-only impose (r.SetRes: mode untouched) cannot be told apart
    // from the user later picking native under that same mode, except by time.
    if (!g.imposed_changes_mode.load(std::memory_order_relaxed)) {
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();

        if (now_ms - g.last_impose_ms.load(std::memory_order_relaxed) > 30000) {
            if (cur.x > 0 && cur.y > 0) {
                g.user_w = cur.x;
                g.user_h = cur.y;
                g.user_mode = cur_mode;
            }

            if (can_log) {
                spdlog::info("[Flat3D] Settings guard: save passes through ({}x{} {}; our last resolution-only impose "
                             "was long enough ago that this is the user's)",
                             cur.x, cur.y, flat3d_window_mode_name(cur_mode));
            }

            original(self);
            return;
        }
    }

    // Under our mode, a resolution that is not our native is the user's (put
    // back by us, or picked in-game since): keep it and remember it. Our
    // native itself is replaced by the remembered one.
    const bool res_is_ours = cur.x == imposed_w && cur.y == imposed_h;

    if (!res_is_ours && cur.x > 0 && cur.y > 0) {
        g.user_w = cur.x;
        g.user_h = cur.y;
    }

    const Flat3DIntPoint write{g.user_w.load(), g.user_h.load()};
    const auto write_mode = g.user_mode.load();
    const bool changes = write.x != cur.x || write.y != cur.y || write_mode != cur_mode;

    if (!changes || write.x <= 0 || write.y <= 0) {
        original(self);
        return;
    }

    const auto conf = flat3d_gus_get_res(self, g.get_confirmed_res);
    const auto conf_mode = flat3d_gus_get_mode(self, g.get_confirmed_mode);

    if (can_log) {
        spdlog::info("[Flat3D] Settings guard: the game is saving OUR {}x{} {} - writing the user's {}x{} {} instead",
                     cur.x, cur.y, flat3d_window_mode_name(cur_mode), write.x, write.y,
                     flat3d_window_mode_name(write_mode));
    }

    flat3d_gus_set_res(self, g.set_res, write);
    flat3d_gus_set_mode(self, g.set_mode, write_mode);
    flat3d_gus_call(self, g.confirm); // LastConfirmed* too, so a load-time revert lands on the same values

    original(self);

    // Put the running game's view back exactly: the confirmed pair first
    // (only reachable through confirm), then the current pair.
    if (g.get_confirmed_res != nullptr && conf.x > 0 && conf.y > 0) {
        flat3d_gus_set_res(self, g.set_res, conf);
        flat3d_gus_set_mode(self, g.set_mode, conf_mode);
        flat3d_gus_call(self, g.confirm);
    }

    flat3d_gus_set_res(self, g.set_res, cur);
    flat3d_gus_set_mode(self, g.set_mode, cur_mode);
}

// Records what the game's settings object holds right before we impose
// (w x h at `mode`): that is the user's own choice, the values a later save of
// our imposed state is rewritten to. Rules: the first capture takes whatever is
// there; after that a different mode is a fresh in-game choice (take both), the
// same mode only refreshes the resolution when it is not our native.
void flat3d_settings_guard_arm(sdk::UObject* settings, sdk::UClass* settings_class, uint32_t w, uint32_t h,
                               uint8_t imposed_mode);

void flat3d_settings_guard_install(sdk::UObject* settings, sdk::UClass* settings_class) {
    auto& g = g_settings_guard;

    if (g.install_attempted) {
        return;
    }
    g.install_attempted = true;

    const auto save_fn = settings_class->find_function(L"SaveSettings");
    const auto slot = flat3d_vtable_slot_from_exec_thunk(save_fn);

    if (!slot || *slot >= 2048) {
        spdlog::warn("[Flat3D] Settings guard: could not locate UGameUserSettings::SaveSettings in the vtable "
                     "(function {:x}, slot {}) - the game's saves are left alone",
                     (uintptr_t)save_fn, slot ? (int)*slot : -1);
        return;
    }

    auto** vtable = *(void***)settings;
    const auto target = vtable[*slot];
    const auto module = target != nullptr ? utility::get_module_within((uintptr_t)target) : std::nullopt;

    if (!module) {
        spdlog::warn("[Flat3D] Settings guard: vtable slot {} does not point into a module ({:x}) - saves left alone",
                     *slot, (uintptr_t)target);
        return;
    }

    g.get_res = settings_class->find_function(L"GetScreenResolution");
    g.set_res = settings_class->find_function(L"SetScreenResolution");
    g.get_mode = settings_class->find_function(L"GetFullscreenMode");
    g.set_mode = settings_class->find_function(L"SetFullscreenMode");
    g.confirm = settings_class->find_function(L"ConfirmVideoMode");
    g.get_confirmed_res = settings_class->find_function(L"GetLastConfirmedScreenResolution");
    g.get_confirmed_mode = settings_class->find_function(L"GetLastConfirmedFullscreenMode");

    if (g.get_res == nullptr || g.set_res == nullptr || g.get_mode == nullptr || g.set_mode == nullptr) {
        spdlog::warn("[Flat3D] Settings guard: GameUserSettings lacks the resolution/mode accessors - saves left alone");
        return;
    }

    g.object = settings;
    g.hook = new PointerHook(&vtable[*slot], (void*)&flat3d_guarded_save_settings); // leaked on purpose
    g.original = g.hook->get_original<void (*)(sdk::UObject*)>();

    spdlog::info("[Flat3D] Settings guard: hooked UGameUserSettings::SaveSettings (vtable slot {}, {:x} = module + {:x}); "
                 "saves of our imposed native borderless will carry the user's own values",
                 *slot, (uintptr_t)target, (uintptr_t)target - (uintptr_t)*module);
}

void flat3d_settings_guard_arm(sdk::UObject* settings, sdk::UClass* settings_class, uint32_t w, uint32_t h,
                               uint8_t imposed_mode) {
    auto& g = g_settings_guard;

    const auto cur = flat3d_gus_get_res(settings, settings_class->find_function(L"GetScreenResolution"));
    const auto cur_mode = flat3d_gus_get_mode(settings, settings_class->find_function(L"GetFullscreenMode"));

    g.imposed_w = (int32_t)w;
    g.imposed_h = (int32_t)h;
    g.imposed_mode = imposed_mode;
    g.imposed_changes_mode = cur_mode != imposed_mode;
    g.last_impose_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count();

    if (cur.x > 0 && cur.y > 0) {
        const bool res_is_native = cur.x == (int32_t)w && cur.y == (int32_t)h;
        bool changed = false;

        if (!g.armed.load()) {
            g.user_w = cur.x;
            g.user_h = cur.y;
            g.user_mode = cur_mode;
            g.armed = true;
            changed = true;
        } else if (cur_mode != imposed_mode) {
            changed = g.user_w.load() != cur.x || g.user_h.load() != cur.y || g.user_mode.load() != cur_mode;
            g.user_w = cur.x;
            g.user_h = cur.y;
            g.user_mode = cur_mode;
        } else if (!res_is_native) {
            changed = g.user_w.load() != cur.x || g.user_h.load() != cur.y;
            g.user_w = cur.x;
            g.user_h = cur.y;
        }

        if (changed) {
            spdlog::info("[Flat3D] Settings guard: remembering the user's {}x{} {} (imposing {}x{} {})",
                         g.user_w.load(), g.user_h.load(), flat3d_window_mode_name(g.user_mode.load()),
                         w, h, flat3d_window_mode_name(imposed_mode));
        }
    }

    flat3d_settings_guard_install(settings, settings_class);
}

// Resolves the live GameUserSettings object (the game's own subclass) and its
// class; false when the engine is not far enough along yet.
bool flat3d_find_gameusersettings(sdk::UObject*& settings_out, sdk::UClass*& class_out) {
    const auto c = sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.GameUserSettings");
    if (c == nullptr) {
        return false;
    }

    const auto dfo = c->get_class_default_object();
    if (dfo == nullptr) {
        return false;
    }

    const auto get_fn = c->find_function(L"GetGameUserSettings");
    if (get_fn == nullptr) {
        return false;
    }

    struct {
        sdk::UObject* return_value{nullptr};
    } get_params{};

    dfo->process_event(get_fn, &get_params);

    if (get_params.return_value == nullptr || get_params.return_value->get_class() == nullptr) {
        return false;
    }

    settings_out = get_params.return_value;
    class_out = get_params.return_value->get_class();
    return true;
}

bool apply_gameusersettings_resolution(uint32_t w, uint32_t h, bool full_apply, uint8_t window_mode = 1,
                                       bool guard_saves = true) {
    const auto c = sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.GameUserSettings");
    if (c == nullptr) {
        return false;
    }

    const auto dfo = c->get_class_default_object();
    if (dfo == nullptr) {
        return false;
    }

    const auto get_fn = c->find_function(L"GetGameUserSettings");
    if (get_fn == nullptr) {
        return false;
    }

    struct {
        sdk::UObject* return_value{nullptr};
    } get_params{};

    dfo->process_event(get_fn, &get_params);

    auto* settings = get_params.return_value;
    if (settings == nullptr) {
        return false;
    }

    // The live object is the game's own subclass — resolve the functions
    // from its class so ProcessEvent picks up any overrides.
    const auto settings_class = settings->get_class();
    if (settings_class == nullptr) {
        return false;
    }

    const auto set_res_fn = settings_class->find_function(L"SetScreenResolution");
    const auto get_res_fn = settings_class->find_function(L"GetScreenResolution");
    const auto set_mode_fn = settings_class->find_function(L"SetFullscreenMode");
    const auto apply_fn = settings_class->find_function(full_apply ? L"ApplySettings" : L"ApplyResolutionSettings");

    if (set_res_fn == nullptr || apply_fn == nullptr) {
        spdlog::warn("[Flat3D] GameUserSettings: {} lacks SetScreenResolution/{} - cannot apply through it",
                     utility::narrow(settings_class->get_full_name()), full_apply ? "ApplySettings" : "ApplyResolutionSettings");
        return false;
    }

    // Capture the user's current resolution first. We only want the SWAPCHAIN/
    // window at native — the game must keep rendering at its own (sub-native)
    // resolution so the compositor upscales. Applying native here is just the
    // lever that makes the engine call ResizeBuffers (which our hook rewrites to
    // native while suppress_render_res_capture keeps the 3D render resolution
    // sub-native); we restore the stored setting immediately after so native is
    // never left as the game's actual resolution.
    struct { int32_t x; int32_t y; } orig{0, 0};
    if (get_res_fn != nullptr) {
        settings->process_event(get_res_fn, &orig);
    }

    const auto orig_mode = flat3d_gus_get_mode(settings, settings_class->find_function(L"GetFullscreenMode"));

    spdlog::info("[Flat3D] GameUserSettings: applying {}x{} {} via {} (game holds {}x{} {})",
                 w, h, flat3d_window_mode_name(window_mode), full_apply ? "ApplySettings" : "ApplyResolutionSettings",
                 orig.x, orig.y, flat3d_window_mode_name(orig_mode));

    // Saved-settings guard: what the object holds NOW is the user's own choice,
    // the values a later save of our imposed state is rewritten to. (Katanga
    // passes guard_saves=false: it wants the game genuinely windowed.)
    if (guard_saves) {
        flat3d_settings_guard_arm(settings, settings_class, w, h, window_mode);
    }

    struct {
        int32_t x;
        int32_t y;
    } res_params{(int32_t)w, (int32_t)h};
    settings->process_event(set_res_fn, &res_params);

    if (set_mode_fn != nullptr) {
        struct {
            uint8_t mode;
        } mode_params{window_mode}; // EWindowMode: 0=Fullscreen, 1=WindowedFullscreen (borderless), 2=Windowed
        settings->process_event(set_mode_fn, &mode_params);
    }

    struct {
        bool check_cli;
    } apply_params{false};
    settings->process_event(apply_fn, &apply_params);

    // Put the stored resolution AND mode back to the user's values WITHOUT
    // re-applying: the engine already took the request (RequestResolutionChange
    // is deferred to its tick and reads GSystemResolution, not this object), so
    // this only decides what the game believes about itself from here on. That
    // matters: a game keeps windowed semantics only while it believes it is
    // windowed - Hellblade 2 applies its resolution picker through the engine
    // in Windowed, and in borderless neither applies it nor writes it to this
    // object (desktop resolution, picker inert). With the user's mode back, a
    // menu resolution change reaches us as a ResizeBuffers and the nudge
    // re-imposes in one round; the window itself never moves (size, styles and
    // maximize are all held), so the game's windowed re-apply reflex has
    // nothing to react to. Katanga keeps the game genuinely windowed and skips
    // the mode restore.
    if (get_res_fn != nullptr && orig.x > 0 && orig.y > 0) {
        settings->process_event(set_res_fn, &orig);
    }

    if (guard_saves && set_mode_fn != nullptr && orig_mode != window_mode) {
        flat3d_gus_set_mode(settings, set_mode_fn, orig_mode);
    }

    spdlog::info("[Flat3D] GameUserSettings: applied; the game's stored setting is back to {}x{} {}",
                 orig.x, orig.y, flat3d_window_mode_name(guard_saves ? orig_mode : window_mode));

    return true;
}

// --- World-marker HUD anchors (HUD depth mode 2) ----------------------------
// Post-hooks on the engine's world->screen projection utilities: every HUD
// widget that tracks a world object calls one of these per frame, giving us
// (screen position, world location) pairs = true depth anchors.
struct MarkerHookTarget {
    sdk::UFunction* func{nullptr};
    int32_t off_world{-1};
    int32_t off_screen{-1};
    sdk::FBoolProperty* ret_prop{nullptr};
};

std::vector<MarkerHookTarget> g_marker_targets{};

bool marker_hook_post(UEVR_UFunctionHandle func_h, UEVR_UObjectHandle, void* params, void*) {
    VR::get()->flat3d_marker_hook_post((void*)func_h, params);
    return true;
}
} // namespace

namespace {
// The two stages the render-resolution setting can drive.
//
// PRIMARY (r.ScreenPercentage) is the temporal upscaler's INPUT resolution — it
// is the very knob DLSS/TSR/FSR use, and a DLSS quality preset is implemented by
// setting it (Quality ~66.7, Balanced ~58, Performance 50, Ultra Performance
// ~33). So with a fixed DLSS preset our write and the plugin's write fight, and
// the two do NOT stack: whoever wrote last wins.
//
// SECONDARY (r.SecondaryScreenPercentage.GameViewport) is a separate spatial
// pass applied AFTER the temporal upscale, so it is independent of DLSS and the
// two MULTIPLY: secondary 50 with DLSS Performance renders at 25% internally.
// That is the mode for stacking on an upscaler — at the cost of two upscales in
// series, which is visible.
const wchar_t* screen_percentage_cvar_name(int32_t mode) {
    return mode == 1 ? L"r.SecondaryScreenPercentage.GameViewport" : L"r.ScreenPercentage";
}

void set_screen_percentage_cvar(int32_t mode, int32_t value) {
    // find_cvar resolves by NAME through the console manager first, so the module
    // hint only matters for locating the pointer in module data (and a shipping
    // build is monolithic anyway).
    const std::wstring name = screen_percentage_cvar_name(mode);
    const std::wstring module = mode == 1 ? L"Engine" : L"Core";

    GameThreadWorker::get().enqueue([name, module, value]() {
        try {
            auto** cvar = sdk::find_cvar_cached(module, name);

            if (cvar == nullptr || *cvar == nullptr) {
                spdlog::warn("[Flat3D] {} not found — 3D Render Resolution has no effect", utility::narrow(name));
                return;
            }

            // [legacy-afw] IConsoleVariable::Set returns void on the AFW base SDK
            // (it only started reporting success on the joeyhodge fork), so there
            // is no result to test here.
            (*cvar)->Set(std::to_wstring(value).c_str());

            spdlog::info("[Flat3D] 3D Render Resolution -> {} {}", utility::narrow(name), value);
        } catch (...) {
            spdlog::error("[Flat3D] Failed to set {}", utility::narrow(name));
        }
    });
}
} // namespace

// 3D Render Resolution -> screen percentage (primary or secondary stage).
//
// The scene's cost is set by the SCREEN PERCENTAGE, not by the size of the
// stereo target we advertise. Shrinking that target only changes where the
// finished frame lands: the engine still sizes its scene work from its viewport
// (which follows the real window, held at native by the output block), so a
// smaller target receives a 1:1 corner of a full-size render — the top-left crop
// that made every sub-native setting look broken. Screen percentage is the
// engine's own mechanism for exactly this: it renders the scene at a fraction
// and upscales into a full-size viewport, so nothing mismatches.
//
// Written only when the value changes, on the game thread. Auto restores 100
// once (and only if we ever set it), so a title that manages its own screen
// percentage is left alone until the user explicitly picks a percentage.
void VR::flat3d_apply_screen_percentage() {
    const int32_t mode = flat3d_render_scale_stage();

    // Stage switched while a reduction was live: hand the OLD stage back to 100
    // first, or it keeps a cut the UI no longer shows (and the two would
    // silently multiply). applied is only ever non-zero for the cvar stages, so
    // the legacy stage can never be the one restored here.
    if (mode != m_flat3d_screen_percentage_mode) {
        if (m_flat3d_screen_percentage_applied > 0) {
            set_screen_percentage_cvar(m_flat3d_screen_percentage_mode, 100);
            m_flat3d_screen_percentage_applied = 0;
        }

        m_flat3d_screen_percentage_mode = mode;
    }

    // Legacy stage sizes the stereo target instead (Flat3D::update_render_target_size);
    // there is no cvar to drive.
    if (mode == 2) {
        return;
    }

    const auto scale = flat3d_render_scale();
    const int32_t desired = scale > 0.0f
        ? std::clamp((int32_t)std::lround(scale * 100.0f), 10, 150)
        : (m_flat3d_screen_percentage_applied > 0 ? 100 : 0);

    if (desired == 0 || desired == m_flat3d_screen_percentage_applied) {
        return;
    }

    set_screen_percentage_cvar(mode, desired);

    // 100 means we handed it back: stop managing it, so Auto does not keep
    // rewriting a value the game may want to own.
    m_flat3d_screen_percentage_applied = (scale > 0.0f) ? desired : 0;
}

void VR::flat3d_marker_hook_post(void* ufunction, void* params) {
    if (params == nullptr) {
        return;
    }

    if (m_flat3d_hud_depth_mode->value() != 2 || !is_using_flat3d()) {
        return;
    }

    auto* flat3d = get_flat3d_runtime();
    if (flat3d == nullptr) {
        return;
    }

    // Blueprint-internal calls pass an FFrame& (first member is a vtable
    // pointer into a module) — the arguments aren't materialized as a flat
    // struct there and can't be read generically. ProcessEvent-dispatched
    // calls pass the flat parameter struct; only those are parseable.
    if (utility::get_module_within(*(void**)params).value_or(nullptr) != nullptr) {
        return;
    }

    const MarkerHookTarget* target = nullptr;
    for (const auto& t : g_marker_targets) {
        if ((sdk::UFunction*)ufunction == t.func) {
            target = &t;
            break;
        }
    }

    if (target == nullptr) {
        return;
    }

    // Projection failed (behind camera) — no anchor.
    if (target->ret_prop != nullptr &&
        !target->ret_prop->get_value_from_propbase((void*)((uintptr_t)params + target->ret_prop->get_offset()))) {
        return;
    }

    const bool dp = m_fake_stereo_hook != nullptr && m_fake_stereo_hook->has_double_precision();

    double wx, wy, wz, sx, sy;
    if (dp) { // UE5: FVector/FVector2D are double
        const auto* w = (const double*)((uintptr_t)params + target->off_world);
        const auto* s = (const double*)((uintptr_t)params + target->off_screen);
        wx = w[0]; wy = w[1]; wz = w[2];
        sx = s[0]; sy = s[1];
    } else {
        const auto* w = (const float*)((uintptr_t)params + target->off_world);
        const auto* s = (const float*)((uintptr_t)params + target->off_screen);
        wx = w[0]; wy = w[1]; wz = w[2];
        sx = s[0]; sy = s[1];
    }

    // View depth from the per-frame camera cache.
    const double vx = wx - flat3d->cam_x.load();
    const double vy = wy - flat3d->cam_y.load();
    const double vz = wz - flat3d->cam_z.load();
    const double z = vx * flat3d->cam_fwd_x.load() + vy * flat3d->cam_fwd_y.load() + vz * flat3d->cam_fwd_z.load();

    if (!std::isfinite(z) || z < 10.0) { // ignore closer than ~10 cm
        return;
    }

    // Screen position is in engine-viewport pixels — normalize by the size
    // the engine believes it has (matches the UI texture space).
    uint32_t bw = 0, bh = 0;
    if (g_framework->is_dx11()) {
        if (auto& h = g_framework->get_d3d11_hook(); h != nullptr) {
            bw = h->get_engine_believed_width();
            bh = h->get_engine_believed_height();
        }
    } else {
        if (auto& h = g_framework->get_d3d12_hook(); h != nullptr) {
            bw = h->get_engine_believed_width();
            bh = h->get_engine_believed_height();
        }
    }

    if (bw == 0 || bh == 0) {
        const auto rt = g_framework->get_rt_size();
        bw = (uint32_t)rt.x;
        bh = (uint32_t)rt.y;
    }

    if (bw == 0 || bh == 0) {
        return;
    }

    const float u = (float)(sx / (double)bw);
    const float v = (float)(sy / (double)bh);

    if (u < -0.1f || u > 1.1f || v < -0.1f || v > 1.1f) {
        return;
    }

    std::scoped_lock _{flat3d->anchors_mtx};
    if (flat3d->anchors_collecting.size() < 64) {
        flat3d->anchors_collecting.push_back({std::clamp(u, 0.0f, 1.0f), std::clamp(v, 0.0f, 1.0f), (float)(1.0 / z)});
    }
}

namespace {
// Auto-convergence state (flat3d is a per-process singleton mode).
vrmod::flat3d::Flat3DAutoConvergence g_autoconv{};

// Frame-pack custom display timing (NVIDIA/AMD/CRU). Applied on switch into a
// FramePacked mode, reverted on switch away / process exit.
vrmod::flat3d::Flat3DDisplayTiming g_display_timing{};
int g_applied_fp_mode = -1;

// OpenTrack UDP receiver. Packet is 6 little-endian doubles: X, Y, Z (cm),
// Yaw, Pitch, Roll (degrees) — the standard OpenTrack "UDP over network"
// output. One receiver thread per flat3d session.
struct OpenTrackReceiver {
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> running{false};
    std::atomic<int> port{4242};
    std::atomic<bool> want_center{false};

    // Smoothed, centered pose (radians / meters, game-camera mapped).
    std::atomic<float> yaw{0.0f}, pitch{0.0f}, roll{0.0f};
    std::atomic<float> x{0.0f}, y{0.0f}, z{0.0f};

    void start(int p) {
        if (running.load()) {
            port.store(p);
            return;
        }
        port.store(p);
        stop.store(false);
        running.store(true);
        thread = std::thread([this] { run(); });
    }

    void stop_and_join() {
        stop.store(true);
        if (thread.joinable()) {
            thread.join();
        }
        running.store(false);
    }

    void run() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            spdlog::error("[Flat3D][OpenTrack] WSAStartup failed");
            running.store(false);
            return;
        }

        SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) {
            spdlog::error("[Flat3D][OpenTrack] socket() failed: {}", WSAGetLastError());
            WSACleanup();
            running.store(false);
            return;
        }

        u_long nonblock = 1;
        ioctlsocket(sock, FIONBIO, &nonblock);

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = htons((u_short)port.load());
        local.sin_addr.s_addr = INADDR_ANY;

        if (bind(sock, (sockaddr*)&local, sizeof(local)) == SOCKET_ERROR) {
            spdlog::error("[Flat3D][OpenTrack] bind({}) failed: {}", port.load(), WSAGetLastError());
            closesocket(sock);
            WSACleanup();
            running.store(false);
            return;
        }

        spdlog::info("[Flat3D][OpenTrack] listening on UDP {}", port.load());

        // Neutral pose captured on center request.
        double c_yaw = 0, c_pitch = 0, c_roll = 0, c_x = 0, c_y = 0, c_z = 0;
        bool have_center = false;

        // Smoothing state (radians / meters).
        float s_yaw = 0, s_pitch = 0, s_roll = 0, s_x = 0, s_y = 0, s_z = 0;
        constexpr float kAlpha = 0.35f;

        double pkt[6]{};

        while (!stop.load()) {
            const int n = recvfrom(sock, (char*)pkt, sizeof(pkt), 0, nullptr, nullptr);

            if (n < (int)sizeof(pkt)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }

            if (want_center.exchange(false) || !have_center) {
                c_x = pkt[0]; c_y = pkt[1]; c_z = pkt[2];
                c_yaw = pkt[3]; c_pitch = pkt[4]; c_roll = pkt[5];
                have_center = true;
            }

            // Centered deltas -> game-camera mapping (radians / meters).
            const float t_yaw   = glm::radians((float)(pkt[3] - c_yaw));
            const float t_pitch = glm::radians((float)(pkt[4] - c_pitch));
            const float t_roll  = glm::radians((float)(pkt[5] - c_roll));
            const float t_x     = (float)((pkt[0] - c_x) / 100.0); // cm -> m, camera right
            const float t_y     = (float)((pkt[1] - c_y) / 100.0); // up
            const float t_z     = (float)((pkt[2] - c_z) / 100.0); // forward

            s_yaw   += (t_yaw   - s_yaw)   * kAlpha;
            s_pitch += (t_pitch - s_pitch) * kAlpha;
            s_roll  += (t_roll  - s_roll)  * kAlpha;
            s_x     += (t_x     - s_x)     * kAlpha;
            s_y     += (t_y     - s_y)     * kAlpha;
            s_z     += (t_z     - s_z)     * kAlpha;

            yaw.store(s_yaw);   pitch.store(s_pitch); roll.store(s_roll);
            x.store(s_x);       y.store(s_y);         z.store(s_z);
        }

        closesocket(sock);
        WSACleanup();
        spdlog::info("[Flat3D][OpenTrack] receiver stopped");
    }
};

OpenTrackReceiver g_opentrack{};
} // namespace

std::optional<std::string> VR::initialize_flat3d() {
    spdlog::info("[Flat3D] Initializing flat 3D monitor mode");

    // No VR API involved: mark both real runtimes as intentionally unused so
    // the Runtime page reports something sensible.
    m_openvr->error = "Flat3D mode active";
    m_openvr->dll_missing = true;
    m_openxr->error = "Flat3D mode active";
    m_openxr->dll_missing = true;

    if (g_framework->is_dx12()) {
        m_d3d12.on_reset(this);
    } else {
        m_d3d11.on_reset(this);
    }

    // Install the API-level scene-depth hooks NOW, before the game builds its
    // scene depth-stencil views. GameDepthCapture recovers the depth resource
    // from a DSV descriptor handle via CreateDepthStencilView, so any DSV made
    // before the hook is invisible. Installing lazily (only when a depth feature
    // is toggled on) misses a persistent depth buffer created once at load
    // (e.g. SMT5V) outright, so depth is never published and the whole mode-1
    // HUD path stays gated off. Idempotent; the per-frame compositor call still
    // covers late device availability.
    if (g_framework->is_dx12()) {
        if (auto& h = g_framework->get_d3d12_hook(); h != nullptr) {
            if (auto* dev = h->get_device()) {
                GameDepthCapture::get().ensure_installed_d3d12(dev);
            }
        }
    } else {
        if (auto& h = g_framework->get_d3d11_hook(); h != nullptr) {
            if (auto* dev = h->get_device()) {
                GameDepthCapture::get().ensure_installed_d3d11(dev);
            }
        }
    }

    m_flat3d->loaded = true;
    m_flat3d->error = std::nullopt;
    m_flat3d->update_render_target_size();

    // Seed the live params from config before the first frame. eye_baseline_m
    // is derived in update_flat3d_params(); seed it consistently here using the
    // default tangent so eyes[] is never built from a stale value.
    m_flat3d->separation.store(m_flat3d_separation->value());
    m_flat3d->convergence_m.store(m_flat3d_convergence->value());
    m_flat3d->eye_baseline_m.store(2.0f * m_flat3d_separation->value()
                                   * m_flat3d->game_tan_half_h.load()
                                   * m_flat3d_convergence->value());

    m_runtime = m_flat3d;

    spdlog::info("[Flat3D] Ready ({}x{} per eye)", m_flat3d->get_width(), m_flat3d->get_height());

    return std::nullopt;
}

// Reads the game camera's live FoV via APlayerCameraManager::GetFOVAngle
// (reflects the blended CameraCache POV: ADS zoom, cine cameras, etc.).
// ProcessEvent — must run on the game thread (called from the projection
// hook, same context process_snapturn uses).
float VR::sample_flat3d_game_fov(float fallback_deg) {
    const auto engine = sdk::UEngine::get();
    if (engine == nullptr) {
        return fallback_deg;
    }

    const auto world = engine->get_world();
    if (world == nullptr) {
        return fallback_deg;
    }

    const auto statics = sdk::UGameplayStatics::get();
    if (statics == nullptr) {
        return fallback_deg;
    }

    const auto controller = statics->get_player_controller(world, 0);
    if (controller == nullptr) {
        return fallback_deg;
    }

    const auto camera_manager = controller->get_player_camera_manager();
    if (camera_manager == nullptr) {
        return fallback_deg;
    }

    static sdk::UFunction* func = nullptr;
    if (func == nullptr) {
        if (const auto c = sdk::APlayerCameraManager::static_class(); c != nullptr) {
            func = c->find_function(L"GetFOVAngle");
        }
        if (func == nullptr) {
            return fallback_deg;
        }
    }

    struct {
        float return_value{};
    } params{};

    camera_manager->process_event(func, &params);

    if (!std::isfinite(params.return_value) || params.return_value < 5.0f || params.return_value > 175.0f) {
        return fallback_deg;
    }

    return params.return_value;
}

// Reads APlayerController::bShowMouseCursor — the game's intent to show a
// mouse cursor (menus, inventory). Game thread only (called from the
// projection hook's once-per-frame block, same as the FoV sample).
bool VR::sample_flat3d_show_cursor(bool fallback) {
    const auto engine = sdk::UEngine::get();
    if (engine == nullptr) {
        return fallback;
    }

    const auto world = engine->get_world();
    if (world == nullptr) {
        return fallback;
    }

    const auto statics = sdk::UGameplayStatics::get();
    if (statics == nullptr) {
        return fallback;
    }

    const auto controller = statics->get_player_controller(world, 0);
    if (controller == nullptr) {
        return fallback;
    }

    // Cached per controller class (games subclass APlayerController).
    static sdk::UClass* cached_class = nullptr;
    static sdk::FBoolProperty* prop = nullptr;

    const auto c = controller->get_class();
    if (c == nullptr) {
        return fallback;
    }

    if (c != cached_class) {
        cached_class = c;
        prop = (sdk::FBoolProperty*)c->find_property(L"bShowMouseCursor");
    }

    if (prop == nullptr) {
        return fallback;
    }

    return prop->get_value_from_object(controller);
}

// Reads one reflected byte under SEH. Its own function because the caller has
// std::string temporaries in its logging, and MSVC refuses __try in any frame
// that needs object unwinding (C2712). Returns 0xFF on a fault, which the axis
// resolver already treats as "not a usable constraint".
static uint8_t read_reflected_byte(sdk::FProperty* prop, void* object) {
    __try {
        return *prop->get_data<uint8_t>(object);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0xFF;
    }
}

// Which axis does the camera's FoV angle refer to?
//
// GetFOVAngle returns POV.FOV either way — the same number, a different meaning.
// Treating a vertical FoV as horizontal renders a much narrower frustum (at 16:9
// a 70 deg vertical FoV is a 102 deg horizontal one, so the scene comes out
// heavily zoomed in — Jedi Survivor); treating a horizontal one as vertical does
// the opposite and the scene comes out far too wide.
//
// UE decides it in FMinimalViewInfo::CalculateProjectionMatrixGivenViewRectangle,
// and there are THREE branches, not one:
//
//   1. ViewInfo.bConstrainAspectRatio -> HORIZONTAL, unconditionally. UE builds
//      FReversedZPerspectiveMatrix(FOV/2, ViewInfo.AspectRatio, 1, NearZ) and
//      never looks at EAspectRatioAxisConstraint. Cine cameras default to this.
//   2. else (SizeX > SizeY && MajorAxisFOV) || MaintainXFOV -> HORIZONTAL
//        XAxisMultiplier = 1, YAxisMultiplier = W/H
//   3. else (MaintainYFOV, or MajorAxisFOV on a portrait viewport) -> VERTICAL
//        XAxisMultiplier = H/W, YAxisMultiplier = 1
//
// Game thread only, sampled once per frame with the FoV itself.
// Takes no `fallback`: it used to take the PREVIOUS frame's answer and return it
// from every give-up path, so one bad read or one cutscene camera latched
// VERTICAL for the rest of the session — every later frame just re-returned it.
bool VR::sample_flat3d_fov_is_vertical() {
    // Manual override first — the property can be absent, and a game may
    // override the constraint per camera component.
    switch (m_flat3d_fov_axis->value()) {
    case 1: return false; // force horizontal
    case 2: return true;  // force vertical
    default: break;       // auto
    }

    // Every give-up path below returns HORIZONTAL. BaseEngine.ini ships
    // [/Script/Engine.LocalPlayer] AspectRatioAxisConstraint=AspectRatio_MaintainXFOV,
    // so horizontal is the engine's own default and the right guess when a probe
    // comes up empty.
    constexpr bool kHorizontal = false;

    // The live FoV and the per-eye aspect, needed both by the diagnostic below
    // and by the plausibility gate inside resolve().
    const auto* flat3d_rt = get_flat3d_runtime();
    const float sampled_fov = flat3d_rt != nullptr ? flat3d_rt->game_fov_deg.load() : 0.0f;
    const float rt_w = flat3d_rt != nullptr ? (float)flat3d_rt->get_width() : 0.0f;
    const float rt_h = flat3d_rt != nullptr ? (float)flat3d_rt->get_height() : 0.0f;
    const float aspect = (rt_w > 0.0f && rt_h > 0.0f) ? (rt_w / rt_h) : (16.0f / 9.0f);
    const float hfov_if_vertical =
        glm::degrees(2.0f * std::atan(std::tan(glm::radians(sampled_fov) * 0.5f) * aspect));

    // Resolved axis plus everything it was derived from, so a single log line
    // settles "why is this game vertical?" without another instrumented build.
    struct Resolution {
        bool is_vertical{false};
        const char* source{"default"};
        uint8_t constraint{0xFF};
    };

    const auto log_once = [](const Resolution& r) {
        static int32_t last_axis = -1;
        static const char* last_source = nullptr;

        if (last_axis == (int32_t)r.is_vertical && last_source == r.source) {
            return;
        }

        last_axis = (int32_t)r.is_vertical;
        last_source = r.source;

        spdlog::info("[Flat3D] Camera FoV axis: {} (source={} constraint={})",
                     r.is_vertical ? "VERTICAL" : "horizontal", r.source,
                     r.constraint == 0xFF ? std::string{"n/a"} : std::to_string(r.constraint));
    };

    // A VERTICAL verdict from EAspectRatioAxisConstraint is only ever as good as
    // that byte, and the byte is ambiguous: MaintainYFOV is 0, which is ALSO the
    // zero-initialised value a ULocalPlayer carries when BaseEngine.ini's
    // MaintainXFOV never reached it. Nothing in the reflection data separates
    // "this game chose vertical" from "nobody set this".
    //
    // The rendered result does separate them. Widening the sampled angle by the
    // output aspect has to leave a sane horizontal FoV, and vertical FoVs in
    // shipped games sit around 50-75 deg (78-107 deg horizontal at 16:9). Above
    // the ceiling below the vertical reading is not a camera anyone authored:
    //
    //   Jedi Survivor   70 deg vertical -> 102 deg horizontal   accepted
    //   Denshattack     90 deg vertical -> 121 deg horizontal   rejected
    //
    // 90 deg is the giveaway: it is UCameraComponent::FieldOfView's own default,
    // so a camera reporting exactly it, with AspectRatio still at 1.3333, was
    // never configured at all - and neither was the axis constraint sitting next
    // to it. Auto only; a forced Vertical is the user's call and returns above.
    constexpr float kMaxPlausibleHFov = 110.0f;

    const auto resolve = [&](Resolution r) {
        if (r.is_vertical && sampled_fov > 0.0f && hfov_if_vertical > kMaxPlausibleHFov) {
            static bool warned = false;

            if (!warned) {
                warned = true;
                spdlog::warn("[Flat3D] {} says VERTICAL, but a {:.1f} deg vertical FoV means {:.1f} deg "
                             "horizontal at aspect {:.3f}, which no game ships. Treating the constraint as "
                             "uninitialised and using a horizontal FoV. Force Vertical in the 3D settings if "
                             "this game really is that wide.",
                             r.source, sampled_fov, hfov_if_vertical, aspect);
            }

            r.is_vertical = kHorizontal;
            r.source = "vertical implausible";
        }

        log_once(r);
        return r.is_vertical;
    };

    const auto probe = probe_camera_fov_axis();

    // UE branch 1. The camera manager's POV is the exact FMinimalViewInfo that
    // reaches the projection builder, so bConstrainAspectRatio here outranks
    // EAspectRatioAxisConstraint completely: the constraint is never consulted.
    // Logged once with the values it was decided from, because this branch
    // silently contradicts the engine's own axis setting.
    if (probe.pov_found) {
        // Logged on any change to the FoV itself, not just the flag: this is the
        // line that says what each interpretation would actually render, which is
        // what tells us whether a VERTICAL verdict is the right one. The sampled
        // angle comes from GetFOVAngle and POV.FOV from the struct UE uses; if
        // they disagree the game is not driving the view through the camera
        // manager's cached POV and neither axis rule applies to it.
        static int32_t last_key = -1;

        const auto key = (int32_t)std::lround(sampled_fov * 10.0f) ^ ((int32_t)probe.pov_constrains_aspect << 20);

        if (last_key != key) {
            last_key = key;
            spdlog::info("[Flat3D] Camera POV: FOV={:.2f} (GetFOVAngle={:.2f}) bConstrainAspectRatio={} "
                         "AspectRatio={:.4f} ProjectionMode={} | rt={}x{} aspect={:.4f} -> hFoV {:.2f} if horizontal, "
                         "{:.2f} if vertical",
                         probe.pov_fov, sampled_fov, probe.pov_constrains_aspect ? 1 : 0, probe.pov_aspect_ratio,
                         probe.pov_projection_mode == 0xFF ? std::string{"n/a"}
                                                           : std::to_string(probe.pov_projection_mode),
                         (uint32_t)rt_w, (uint32_t)rt_h, aspect, sampled_fov, hfov_if_vertical);
        }

        if (probe.pov_constrains_aspect) {
            return resolve({kHorizontal, "POV.bConstrainAspectRatio"});
        }
    }

    // A cutscene camera can carry its own axis without ever touching the local
    // player's value. Re-checked every frame, which is what makes the switch
    // automatic — and now unlatches again when the cutscene ends.
    if (probe.has_axis_override && probe.override_constraint <= 2) {
        return resolve({probe.override_constraint == 0, "CameraComponent override", probe.override_constraint});
    }

    const auto engine = sdk::UEngine::get();
    if (engine == nullptr) {
        return resolve({kHorizontal, "no engine"});
    }

    const auto local_player = (sdk::UObject*)engine->get_localplayer(0);
    if (local_player == nullptr) {
        return resolve({kHorizontal, "no local player"});
    }

    static sdk::UClass* cached_class = nullptr;
    static sdk::FProperty* prop = nullptr;

    const auto c = local_player->get_class();
    if (c == nullptr) {
        return resolve({kHorizontal, "no local player class"});
    }

    if (c != cached_class) {
        cached_class = c;
        prop = c->find_property(L"AspectRatioAxisConstraint");

        // The property is a TEnumAsByte, so it reflects as a ByteProperty (or an
        // EnumProperty on the games that declare it as a typed enum). Anything
        // else means find_property matched something we must not read as a byte.
        if (prop != nullptr && prop->get_class() != nullptr) {
            const auto type = prop->get_class()->get_name().to_string();

            if (type != L"ByteProperty" && type != L"EnumProperty") {
                spdlog::warn("[Flat3D] ULocalPlayer::AspectRatioAxisConstraint is a {}, not readable as an "
                             "axis constraint. Assuming a horizontal camera FoV.",
                             utility::narrow(type));
                prop = nullptr;
            }
        }

        spdlog::info("[Flat3D] Camera FoV axis probe: local player class '{}', AspectRatioAxisConstraint {}",
                     utility::narrow(c->get_fname().to_string()),
                     prop != nullptr ? "found" : "NOT FOUND");
    }

    if (prop == nullptr) {
        return resolve({kHorizontal, "constraint property missing"});
    }

    // TEnumAsByte<EAspectRatioAxisConstraint>: 0 MaintainYFOV, 1 MaintainXFOV
    // (the engine default), 2 MajorAxisFOV. Anything else is a bad read — the
    // offset landed on a neighbouring field — and must not be trusted, least of
    // all when the bogus byte happens to be 0 and would mean VERTICAL.
    const uint8_t constraint = read_reflected_byte(prop, local_player);

    if (constraint > 2) {
        static bool warned = false;

        if (!warned) {
            warned = true;
            spdlog::warn("[Flat3D] ULocalPlayer::AspectRatioAxisConstraint read back {} (only 0-2 are valid). "
                         "Ignoring it and assuming a horizontal camera FoV.", constraint);
        }

        return resolve({kHorizontal, "constraint out of range"});
    }

    // MajorAxisFOV follows the viewport's orientation, so it is only horizontal
    // while the per-eye render target is landscape. Flat3D's is, in every output
    // mode, but the runtime knows for sure and the check is free.
    bool landscape = true;

    if (const auto* flat3d = get_flat3d_runtime(); flat3d != nullptr && flat3d->get_height() != 0) {
        landscape = flat3d->get_width() >= flat3d->get_height();
    }

    const bool is_vertical = constraint == 0 || (constraint == 2 && !landscape);

    return resolve({is_vertical, "ULocalPlayer", constraint});
}

// Reads UGameplayStatics::IsGamePaused — a full-screen-menu signal that does not
// need a visible mouse cursor (controller-driven pause menus don't arm one).
// Game thread only (called from the projection hook's once-per-frame block,
// same as the FoV / cursor samples).
bool VR::sample_flat3d_game_paused(bool fallback) {
    const auto engine = sdk::UEngine::get();
    if (engine == nullptr) {
        return fallback;
    }

    const auto world = engine->get_world();
    if (world == nullptr) {
        return fallback;
    }

    const auto statics = sdk::UGameplayStatics::get();
    if (statics == nullptr) {
        return fallback;
    }

    static sdk::UFunction* func = nullptr;
    if (func == nullptr) {
        if (const auto c = sdk::UGameplayStatics::static_class(); c != nullptr) {
            func = c->find_function(L"IsGamePaused");
        }
        if (func == nullptr) {
            return fallback;
        }
    }

    struct {
        sdk::UObject* world_context{nullptr};
        bool return_value{false};
    } params{(sdk::UObject*)world, false};

    statics->process_event(func, &params);

    return params.return_value;
}

// Installs the world->screen projection hooks feeding HUD depth mode 2.
// Game thread only; idempotent (retries until game data is initialized).
void VR::setup_flat3d_marker_hooks() {
    static bool attempted = false;

    if (attempted || !g_framework->is_game_data_intialized()) {
        return;
    }

    attempted = true;

    struct Spec {
        const wchar_t* class_path;
        const wchar_t* func_name;
        const wchar_t* world_prop;
        const wchar_t* screen_prop;
    };

    const Spec specs[] = {
        {L"Class /Script/Engine.PlayerController", L"ProjectWorldLocationToScreen", L"WorldLocation", L"ScreenLocation"},
        {L"Class /Script/Engine.GameplayStatics", L"ProjectWorldToScreen", L"WorldPosition", L"ScreenPosition"},
    };

    for (const auto& spec : specs) {
        const auto c = sdk::find_uobject<sdk::UClass>(spec.class_path);
        if (c == nullptr) {
            continue;
        }

        const auto f = c->find_function(spec.func_name);
        if (f == nullptr) {
            spdlog::warn("[Flat3D][markers] {} not found", utility::narrow(spec.func_name));
            continue;
        }

        const auto world_prop = f->find_property(spec.world_prop);
        const auto screen_prop = f->find_property(spec.screen_prop);

        if (world_prop == nullptr || screen_prop == nullptr) {
            spdlog::warn("[Flat3D][markers] {} params not found", utility::narrow(spec.func_name));
            continue;
        }

        MarkerHookTarget target{};
        target.func = f;
        target.off_world = world_prop->get_offset();
        target.off_screen = screen_prop->get_offset();
        target.ret_prop = (sdk::FBoolProperty*)f->find_property(L"ReturnValue");

        g_marker_targets.push_back(target);

        if (PluginLoader::get()->hook_ufunction_ptr((UEVR_UFunctionHandle)f, nullptr, &marker_hook_post)) {
            spdlog::info("[Flat3D][markers] hooked {}", utility::narrow(spec.func_name));
        } else {
            spdlog::warn("[Flat3D][markers] failed to hook {}", utility::narrow(spec.func_name));
            g_marker_targets.pop_back();
        }
    }
}

// Per-frame (game thread): cache the camera position/forward for anchor
// depth computation and publish this frame's collected anchors.
void VR::sample_flat3d_camera_and_publish_anchors() {
    auto flat3d = get_flat3d_runtime();
    if (flat3d == nullptr) {
        return;
    }

    {
        std::scoped_lock _{flat3d->anchors_mtx};
        flat3d->anchors_published = std::move(flat3d->anchors_collecting);
        flat3d->anchors_collecting.clear();
    }

    const auto hud_mode = m_flat3d_hud_depth_mode->value();

    if (hud_mode == 0) {
        return; // camera sampling only feeds the HUD depth modes
    }

    if (hud_mode == 2) {
        setup_flat3d_marker_hooks();
    }

    // The per-draw camera sample, unless the engine-tick sampler has it
    // (Synchronized Sequential, see sample_flat3d_camera_per_tick).
    if (std::chrono::steady_clock::now() - m_flat3d_cam_tick_sampled < std::chrono::milliseconds(250)) {
        return;
    }

    sample_flat3d_camera_motion();
}

// Synchronized Sequential: the camera has to be sampled once per ENGINE TICK,
// not once per drawn frame.
//
// The classifier asks whether the HUD moved between two presents the way the
// camera rotation between them predicts (hud_flow_du / dv). A world marker
// that tracks the prediction is latched as world and takes scene depth; one
// that does not is left at the flat HUD depth. The per-draw sample below is
// keyed by the engine frame number, which the pair's forced second draw keeps
// (Hogwarts), so under Synchronized Sequential it spans a whole PAIR - while
// with the Skip Draw method the world ticks, and Slate repaints the HUD, on
// BOTH presents of the pair. The prediction was then twice the HUD's real step
// on every present: a small marker never matched it during a camera pan, fell
// back to the flat HUD depth, and was re-latched whenever a step happened to
// line up - the marker jumping between two depths that only this method showed.
// (Titles whose forced draw advances the frame number sampled on both draws
// instead: zero motion after the forced one, a pair's worth after the other.)
//
// Sampled from the pre-tick callback, so each sample is exactly one executed
// world tick: Skip Draw gives one per present, Skip Tick one per pair (its
// skipped tick never reaches the callback, and its HUD does not move then).
void VR::sample_flat3d_camera_per_tick() {
    if (!is_using_flat3d() || !is_using_synchronized_afr() || m_flat3d_hud_depth_mode->value() == 0) {
        return;
    }

    if (auto* runtime = get_runtime(); runtime == nullptr || !runtime->loaded || !is_hmd_active()) {
        return;
    }

    m_flat3d_cam_tick_sampled = std::chrono::steady_clock::now();
    sample_flat3d_camera_motion();
}

void VR::sample_flat3d_camera_motion() {
    auto flat3d = get_flat3d_runtime();
    if (flat3d == nullptr) {
        return;
    }

    const auto engine = sdk::UEngine::get();
    if (engine == nullptr) {
        return;
    }

    const auto world = engine->get_world();
    const auto statics = sdk::UGameplayStatics::get();
    if (world == nullptr || statics == nullptr) {
        return;
    }

    const auto controller = statics->get_player_controller(world, 0);
    if (controller == nullptr) {
        return;
    }

    const auto camera_manager = controller->get_player_camera_manager();
    if (camera_manager == nullptr) {
        return;
    }

    static sdk::UFunction* loc_fn = nullptr;
    static sdk::UFunction* rot_fn = nullptr;

    if (loc_fn == nullptr || rot_fn == nullptr) {
        if (const auto c = sdk::APlayerCameraManager::static_class(); c != nullptr) {
            loc_fn = c->find_function(L"GetCameraLocation");
            rot_fn = c->find_function(L"GetCameraRotation");
        }
        if (loc_fn == nullptr || rot_fn == nullptr) {
            return;
        }
    }

    const bool dp = m_fake_stereo_hook != nullptr && m_fake_stereo_hook->has_double_precision();

    double cx, cy, cz, pitch, yaw;

    if (dp) {
        struct { double x, y, z; } loc{};
        struct { double p, y, r; } rot{};
        camera_manager->process_event(loc_fn, &loc);
        camera_manager->process_event(rot_fn, &rot);
        cx = loc.x; cy = loc.y; cz = loc.z;
        pitch = rot.p; yaw = rot.y;
    } else {
        struct { float x, y, z; } loc{};
        struct { float p, y, r; } rot{};
        camera_manager->process_event(loc_fn, &loc);
        camera_manager->process_event(rot_fn, &rot);
        cx = loc.x; cy = loc.y; cz = loc.z;
        pitch = rot.p; yaw = rot.y;
    }

    if (!std::isfinite(cx) || !std::isfinite(pitch) || !std::isfinite(yaw)) {
        return;
    }

    const double pr = pitch * 3.14159265358979323846 / 180.0;
    const double yr = yaw * 3.14159265358979323846 / 180.0;

    const double fx = std::cos(pr) * std::cos(yr);
    const double fy = std::cos(pr) * std::sin(yr);
    const double fz = std::sin(pr);

    flat3d->cam_x.store((float)cx);
    flat3d->cam_y.store((float)cy);
    flat3d->cam_z.store((float)cz);
    flat3d->cam_fwd_x.store((float)fx);
    flat3d->cam_fwd_y.store((float)fy);
    flat3d->cam_fwd_z.store((float)fz);

    // Rotation deltas for the world/static UI classification (wrap-safe).
    static double prev_yaw = 0.0, prev_pitch = 0.0;
    static double prev_cx = 0.0, prev_cy = 0.0, prev_cz = 0.0;
    static bool have_prev = false;

    const auto wrap_deg = [](double d) {
        while (d > 180.0) d -= 360.0;
        while (d < -180.0) d += 360.0;
        return d;
    };

    if (have_prev) {
        flat3d->cam_dyaw.store((float)(wrap_deg(yaw - prev_yaw) * 3.14159265358979323846 / 180.0));
        flat3d->cam_dpitch.store((float)(wrap_deg(pitch - prev_pitch) * 3.14159265358979323846 / 180.0));

        // Lateral translation (the part perpendicular to the view forward) is
        // what parallax-slides world markers across the screen while walking;
        // forward motion barely moves centered markers, so project it out.
        const double dxp = cx - prev_cx, dyp = cy - prev_cy, dzp = cz - prev_cz;
        const double along = dxp * fx + dyp * fy + dzp * fz;
        const double lx = dxp - along * fx, ly = dyp - along * fy, lz = dzp - along * fz;
        flat3d->cam_dtrans_lat.store((float)std::sqrt(lx * lx + ly * ly + lz * lz));
    }

    prev_yaw = yaw;
    prev_pitch = pitch;
    prev_cx = cx;
    prev_cy = cy;
    prev_cz = cz;
    have_prev = true;
}

// Katanga output runs the game in a NORMAL desktop window instead of the
// borderless-fullscreen hold every other Flat3D mode forces (see
// update_flat3d_params). Releases the native-output resize hold, then — throttled
// — nudges the engine into EWindowMode::Windowed, falling back to a Win32 frame
// restore for games that ignore the engine path. The style changes run on the
// game thread (a cross-thread SetWindowLongPtr can deadlock against the render
// thread we're called from).
void VR::update_flat3d_ensure_windowed() {
    // Let the game own its swapchain/window size again — the Katanga shared
    // texture is sized from the render resolution, not the window.
    flat3d_window_hold_release();
    if (auto& h12 = g_framework->get_d3d12_hook(); h12 != nullptr) {
        h12->set_forced_resize(0, 0);
    }
    if (auto& h11 = g_framework->get_d3d11_hook(); h11 != nullptr) {
        h11->set_forced_resize(0, 0);
    }

    const auto wnd = g_framework->get_window();
    if (wnd == nullptr) {
        return;
    }

    // A normal framed window has a caption + sizing border + system menu and no
    // WS_POPUP. If it already looks like that we're done.
    constexpr LONG_PTR kFrameStyles = WS_CAPTION | WS_THICKFRAME | WS_SYSMENU;
    const auto style = GetWindowLongPtrW(wnd, GWL_STYLE);
    const bool is_popup = (style & WS_POPUP) != 0;
    const bool framed = (style & kFrameStyles) == kFrameStyles;

    static int attempts = 0;
    if (!is_popup && framed) {
        attempts = 0; // settled
        return;
    }

    static std::chrono::steady_clock::time_point last_kick{};
    const auto now = std::chrono::steady_clock::now();
    if (now - last_kick < std::chrono::seconds(3)) {
        return;
    }
    last_kick = now;
    ++attempts;

    const auto rt = g_framework->get_rt_size();
    const auto w = (uint32_t)rt.x;
    const auto h = (uint32_t)rt.y;
    // Try the clean engine path first; only force the Win32 frame after it has
    // clearly been ignored a few times.
    const bool win32_fallback = attempts > 3;

    spdlog::info("[Flat3D] Katanga: forcing windowed (popup={} framed={} attempt={})",
                 is_popup, framed, attempts);

    GameThreadWorker::get().enqueue([wnd, w, h, win32_fallback]() {
        // Engine lever: EWindowMode::Windowed (=2). Keeps the game's own
        // resolution (apply_gameusersettings_resolution restores the stored
        // value after applying).
        if (w != 0 && h != 0) {
            apply_gameusersettings_resolution(w, h, /*full_apply=*/false, /*window_mode=*/2, /*guard_saves=*/false);
        }

        if (!win32_fallback) {
            return;
        }

        // Win32 fallback: the engine ignored the windowed request — restore a
        // normal window frame ourselves (idempotent; only fires if still wrong).
        const auto st = GetWindowLongPtrW(wnd, GWL_STYLE);
        const auto want = (st & ~static_cast<LONG_PTR>(WS_POPUP)) | WS_OVERLAPPEDWINDOW;
        if (want != st) {
            Flat3DWindowHoldBypass bypass{}; // ours, never held
            SetWindowLongPtrW(wnd, GWL_STYLE, want);
            SetWindowPos(wnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    });
}

// Called once per PRESENTED frame (VR::on_frame, which Framework runs from the
// Present hook - the render thread, not the game thread; anything that touches
// engine objects from here goes through GameThreadWorker) while flat3d is the
// active runtime. Derives the EFFECTIVE separation/convergence from the
// calibrated triple (depth, convergence, reference FoV) + live game FoV.
void VR::flat3d_release_window_hold() {
    flat3d_window_hold_release();
}

void VR::flat3d_note_engine_viewport_size(uint32_t w, uint32_t h) {
    if (w < 64 || h < 64) {
        return;
    }

    // The step of the D3D11 HDR resize bounce (D3D11Hook::ignore_resize_request_for):
    // a viewport the engine holds for a frame and gives back, not its own.
    if (const auto& h11 = g_framework->get_d3d11_hook(); h11 != nullptr && h11->is_ignored_resize_request(w, h)) {
        return;
    }

    const auto refresh = [&](auto& hook) {
        // Only while the native hold pins the swapchain: outside it, the
        // belief stays what ResizeBuffers captured (zero in the VR runtimes).
        if (hook == nullptr || hook->get_forced_resize_width() == 0) {
            return;
        }

        if (hook->get_engine_believed_width() == w && hook->get_engine_believed_height() == h) {
            return;
        }

        spdlog::info("[Flat3D] Native output: engine viewport is now {}x{} (was believed {}x{}) - refreshed from "
                     "the render-target-size request, no ResizeBuffers followed",
                     w, h, hook->get_engine_believed_width(), hook->get_engine_believed_height());
        hook->set_engine_believed(w, h);

        // The game's OWN viewport changes also set the render resolution here,
        // under the same rule as the ResizeBuffers capture (our nudges and kicks
        // suppress it, the game's changes don't). A change that lands ON the
        // pinned native - the user picking borderless / desktop resolution -
        // never reaches ResizeBuffers, so without this the per-eye size would
        // stay at the previous sub-native request no matter what they chose.
        // Never larger than native: a viewport bigger than the display is an
        // engine DPI echo, not a render request.
        const bool game_change = !hook->is_render_res_capture_suppressed() &&
                                 w <= hook->get_forced_resize_width() && h <= hook->get_forced_resize_height();

        if (game_change && (hook->get_game_requested_width() != w || hook->get_game_requested_height() != h)) {
            spdlog::info("[Flat3D] Native output: the game requested {}x{} on its own (viewport change outside our "
                         "nudges) - the 3D render resolution follows",
                         w, h);
            hook->set_game_requested(w, h);
        }
    };

    refresh(g_framework->get_d3d12_hook());
    refresh(g_framework->get_d3d11_hook());
}

void VR::update_flat3d_params() {
    auto flat3d = get_flat3d_runtime();

    if (flat3d == nullptr || !flat3d->loaded) {
        // Nothing re-arms the hold while flat3d is not driving the frame, so
        // never leave the game's window pinned behind us.
        flat3d_window_hold_release();
        return;
    }

    flat3d_apply_screen_percentage();

    // Separation is a clip-space quantity (background disparity as a fraction of
    // screen width), so it is FoV-independent by construction — there is no
    // reference FoV to calibrate against and nothing to rescale or smooth when
    // the game zooms. The old form stored metres and multiplied by
    // tan_half_game/tan_half_ref here only for the projection hook to divide it
    // straight back out via P00; that round trip, and the EMA it needed to hide
    // its own settling, are both gone.
    const auto tan_half_game = flat3d->game_tan_half_h.load();

    const float separation = m_flat3d_separation->value();

    // --- Convergence: manual value is the ceiling; auto-convergence pulls
    // it in toward the nearest object's depth budget when enabled. ----------
    const auto w2m = m_world_to_meters != 0.0f ? m_world_to_meters : 100.0f;
    const auto nearz_m = flat3d->game_nearz.load() / w2m;
    // Comfort clamp only. (This used to also be a numerical guard: with the old
    // metres parameterization the shear was sep/2/conv and exploded as
    // convergence approached zero. It is now just `separation`, so there is no
    // blow-up left to protect against — but a screen plane inside the near
    // plane is still not something to hand the user.)
    const float conv_floor_m = std::max(nearz_m * 1.5f, 0.001f);

    const float manual_conv = std::max(m_flat3d_convergence->value(), conv_floor_m);

    vrmod::flat3d::Flat3DAutoConvergence::Settings acs{};
    acs.enabled = m_flat3d_autoconv_enabled->value();
    acs.target_disparity = m_flat3d_autoconv_target_disparity->value();
    acs.smoothing = m_flat3d_autoconv_smoothing->value();
    acs.min_convergence_m = m_flat3d_autoconv_min_conv->value();
    acs.logging = m_flat3d_autoconv_logging->value();

    const auto ac = g_autoconv.update(flat3d->nearest_depth_uu.load(), separation,
                                      manual_conv, conv_floor_m, w2m, acs);

    const float convergence = std::max(ac.convergence_m, conv_floor_m);

    flat3d->separation.store(separation);
    flat3d->convergence_m.store(convergence);
    // Derived: the physical baseline the view path needs so zero parallax lands
    // at `convergence` given `separation`. Must be stored BEFORE
    // update_matrices() below, which reads it to build eyes[].
    flat3d->eye_baseline_m.store(2.0f * separation * tan_half_game * convergence);

    // Keep eyes[] in sync with the (possibly rescaled) separation.
    flat3d->update_matrices(m_nearz, m_farz);

    // Diagnostic: mirror the D3D12 debug-layer capture toggle to the hook (only
    // ever pushed from the flat3d path, so it stays inert in VR modes).
    if (auto& h12 = g_framework->get_d3d12_hook(); h12 != nullptr) {
        h12->set_debug_layer_wanted(m_flat3d_d3d12_debug_layer->value());
    }

    const auto mode = (vrmod::flat3d::Flat3DOutputMode)flat3d_output_mode_value();

    // The native output's window size and packing this present, for the D3D11
    // HDR resize bounce (the HDR block below). 0 = no native output.
    uint32_t native_win_w = 0;
    uint32_t native_win_h = 0;
    bool native_packed = false;

    // Katanga, "Keep Game Windowed" on (the old behaviour): the game runs in a
    // NORMAL WINDOW instead of the borderless-fullscreen hold, the native-output
    // hold is released, and the shared texture has the window's size. Off (the
    // default), Katanga takes the native output below like every other mode:
    // the shared texture is then sized from the display and the in-game
    // resolution / 3D Render Resolution exactly as elsewhere, independent of a
    // window the desktop may have clamped, and the pointer lines up with the
    // viewer's full-screen picture. The game window (covered by a
    // frame-sequential viewer's topmost window, or left on the desktop next to
    // a VR viewer) shows the left-eye preview. The hold never changes the
    // window's z-order or activates it.
    if (mode == vrmod::flat3d::Flat3DOutputMode::KATANGA && m_flat3d_katanga_windowed->value()) {
        // A packed-native output left behind (SbS on a 32:9 panel, then Katanga).
        m_flat3d_native_pack.store(false, std::memory_order_release);
        flat3d_clientspoof_release();
        update_flat3d_ensure_windowed();
    } else

    // --- Native output (all other modes: borderless-fullscreen at native) ----
    // The output window/swapchain is held at the display's native size (the
    // virtual-desktop span for dual-display modes); the game's REQUESTED
    // resolution is preserved by the hooks and becomes the 3D render
    // resolution (Flat3D::update_render_target_size). Pixel-exact modes and
    // full-SbS displays require an unscaled output chain.
    {
        // Two DISTINCT coordinate spaces are in play here and must never be
        // mixed:
        //   * swap_w/swap_h — the swapchain backbuffer target, in PHYSICAL
        //     device pixels. DXGI ResizeBuffers is DPI-agnostic and pixel-exact
        //     3D modes need the panel's true native pixels.
        //   * win_w/win_h — the game WINDOW target, in the window's OWN
        //     coordinate space. For a game that isn't per-monitor-DPI-aware
        //     that space is DPI-VIRTUALIZED: GetClientRect / SetWindowPos /
        //     GetMonitorInfo all report and consume virtualized coordinates.
        // On a scaled display the two differ by the DPI factor. The old code
        // fed the physical native size straight into SetWindowPos, so a
        // non-per-monitor-aware game (a handful of them) had its window
        // oversized by the scale factor — and the client<native compare then
        // re-kicked forever. EnumDisplaySettings (native_*) is always physical;
        // GetMonitorInfo (cur_*/origin_*) is in the window's coordinate space,
        // so pairing native with the swapchain and cur with the window keeps
        // each API in the space it expects.
        uint32_t swap_w = 0;
        uint32_t swap_h = 0;
        uint32_t win_w = 0;
        uint32_t win_h = 0;
        int target_x = 0;
        int target_y = 0;

        if (mode == vrmod::flat3d::Flat3DOutputMode::DUAL_DISPLAY ||
            mode == vrmod::flat3d::Flat3DOutputMode::DUAL_DISPLAY_FLIP) {
            // The virtual-desktop span is reported in the window's coordinate
            // space; use it for both (a spanning swapchain has no single
            // physical display mode to force to anyway).
            swap_w = win_w = (uint32_t)GetSystemMetrics(SM_CXVIRTUALSCREEN);
            swap_h = win_h = (uint32_t)GetSystemMetrics(SM_CYVIRTUALSCREEN);
            target_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
            target_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        } else if (const auto di = query_display_info(g_framework->get_window())) {
            swap_w = (uint32_t)di->native_w; // physical (EnumDisplaySettings)
            swap_h = (uint32_t)di->native_h;
            win_w = (uint32_t)di->cur_w;     // window-space (GetMonitorInfo)
            win_h = (uint32_t)di->cur_h;
            target_x = di->origin_x;
            target_y = di->origin_y;
        }

        // Auto-detect a PACKED-NATIVE output: a surface with twice a normal
        // aspect on one axis, where each eye is a native 16:9 slice with NO
        // display un-squish. A genuine full-SbS panel, Dual Display (a
        // two-monitor side-by-side span - geometrically the same double-wide
        // SbS), and the tall ones: an HDMI frame-packed timing (1920x2205) or a
        // full top-and-bottom surface. Only there do we run Native Render +
        // Upscale - show the engine ONE slice as its client rect, so it renders
        // one normal eye and lays its UI out for it, and compose into the whole
        // output. Nothing squishes, games that collapse to half an eye at 32:9
        // (P3R) render full, and a 1920x2205 window no longer scales and cuts
        // the UI (Scorn under Frame Packed). On a normal, half-SbS or half-TaB
        // output (16:9) the game already renders 16:9, so this stays off.
        const auto pack = vrmod::flat3d::native_pack_for(mode, swap_w, swap_h);
        m_flat3d_native_pack.store(pack.engaged, std::memory_order_release);
        const bool packed_native = pack.engaged;
        native_win_w = win_w;
        native_win_h = win_h;
        native_packed = packed_native;

        // The swapchain/window stay at FULL native even when packed_native - the
        // display must be fully driven for real packed output. What packed_native
        // changes is that the ENGINE reads a one-slice client rect (spoof,
        // below), so it renders each eye at native size while the output is full.
        if (auto& h12 = g_framework->get_d3d12_hook(); h12 != nullptr) {
            h12->set_forced_resize(swap_w, swap_h);
        }
        if (auto& h11 = g_framework->get_d3d11_hook(); h11 != nullptr) {
            h11->set_forced_resize(swap_w, swap_h);
        }

        // Engage the client-rect spoof: report one eye's slice of the output to
        // the engine so it keeps rendering at its native per-eye resolution.
        if (packed_native) {
            if (const auto wnd = g_framework->get_window(); wnd != nullptr) {
                const bool reshaped =
                    !g_flat3d_clientspoof_active.load(std::memory_order_acquire) ||
                    g_flat3d_clientspoof_hwnd.load(std::memory_order_acquire) != wnd ||
                    g_flat3d_clientspoof_w_frac.load(std::memory_order_relaxed) != pack.w_frac ||
                    g_flat3d_clientspoof_h_frac.load(std::memory_order_relaxed) != pack.h_frac;

                if (reshaped) {
                    g_flat3d_native_activity.touch();
                    flat3d_install_clientrect_spoof();
                    g_flat3d_clientspoof_w_frac.store(pack.w_frac, std::memory_order_relaxed);
                    g_flat3d_clientspoof_h_frac.store(pack.h_frac, std::memory_order_relaxed);
                    g_flat3d_clientspoof_hwnd.store(wnd, std::memory_order_release);
                    g_flat3d_clientspoof_active.store(true, std::memory_order_release);

                    const auto seen_w = (uint32_t)std::lround((float)swap_w * pack.w_frac);
                    const auto seen_h = (uint32_t)std::lround((float)swap_h * pack.h_frac);
                    const auto rt = g_framework->get_rt_size();

                    spdlog::info("[Flat3D] Native Render + Upscale: client-rect spoof engaged - the engine sees "
                                 "a {}x{} eye of the {}x{} output (backbuffer {}x{})",
                                 seen_w, seen_h, swap_w, swap_h, (uint32_t)rt.x, (uint32_t)rt.y);

                    // The engine has to READ the slice, and a window that
                    // already has the output's size sends no resize to make it:
                    // post one, then check the engine's own viewport and only
                    // re-apply its resolution if that shows it did not take
                    // (flat3d_pack_reread_poll). A game that is already at one
                    // eye's size is never touched - some titles (P3R) fight
                    // r.SetRes, so it runs on evidence, not on suspicion.
                    RECT real{};
                    const bool window_at_output = win_w != 0 && flat3d_real_client_rect(wnd, &real) &&
                                                  (uint32_t)(real.right - real.left) == win_w &&
                                                  (uint32_t)(real.bottom - real.top) == win_h;
                    flat3d_pack_reread_arm(wnd, seen_w, seen_h, (uint32_t)rt.x > seen_w || (uint32_t)rt.y > seen_h,
                                           window_at_output);
                }
            }

            flat3d_pack_reread_poll();
            flat3d_confine_cursor(g_framework->get_window(),
                                  g_flat3d_clientspoof_active.load(std::memory_order_acquire));
        } else {
            flat3d_clientspoof_release();
        }

        // Engage the DPI lie before any resolution nudging: with every
        // effective-DPI query answering 96, r.SetRes and the engine's own
        // window sizing apply our native numbers literally instead of
        // multiplying by the monitor scale. One WM_DPICHANGED flush clears
        // the scale UE cached when it created its window (before the hooks
        // existed).
        if (swap_w != 0 && swap_h != 0 && win_w != 0 && win_h != 0) {
            const auto wnd = g_framework->get_window();

            if (wnd != nullptr && !g_flat3d_dpi_spoof_active.load(std::memory_order_acquire) &&
                flat3d_install_dpi_spoof())
            {
                const auto real_dpi = flat3d_real_dpi_for_window(wnd);
                g_flat3d_dpi_spoof_active.store(true, std::memory_order_release);
                g_flat3d_native_activity.touch();

                spdlog::info("[Flat3D] Native output: DPI spoof engaged (real {} dpi, reporting 96)", real_dpi);

                if (real_dpi != 96) {
                    flat3d_flush_engine_dpi_cache(wnd, target_x, target_y, (LONG)win_w, (LONG)win_h);
                }
            }
        }

        // A swapchain that predates the forced-resize arming (i.e. the one
        // the game booted with) stays sub-native until the game itself calls
        // ResizeBuffers — and nothing does that on startup. Ask the engine to
        // re-apply its resolution AT the native size (r.SetRes): the current
        // believed resolution is seeded as the 3D render resolution first and
        // the hooks skip capturing our own request, so the in-game setting
        // keeps controlling render cost.
        if (swap_w != 0 && swap_h != 0) {
            const auto rt = g_framework->get_rt_size();
            const auto bb_w = (uint32_t)rt.x;
            const auto bb_h = (uint32_t)rt.y;

            // The BACKBUFFER cannot answer "has the engine accepted native?" —
            // the resize rewrite pins it at native the first time the game
            // touches it, so a swapchain-only compare goes quiet immediately
            // and we stop asking while the ENGINE still believes its own
            // sub-native resolution. It keeps re-applying that belief to its
            // window (Hellblade 2, every kick) and draws its UI at that size
            // into our native backbuffer. So nudge on the engine's belief when
            // we have one, and fall back to the backbuffer before the first
            // resize has told us what the engine thinks.
            uint32_t eng_w = 0;
            uint32_t eng_h = 0;

            if (auto& h12 = g_framework->get_d3d12_hook(); h12 != nullptr && h12->get_engine_believed_width() != 0) {
                eng_w = h12->get_engine_believed_width();
                eng_h = h12->get_engine_believed_height();
            } else if (auto& h11 = g_framework->get_d3d11_hook(); h11 != nullptr) {
                eng_w = h11->get_engine_believed_width();
                eng_h = h11->get_engine_believed_height();
            }

            const auto cur_w = eng_w != 0 ? eng_w : bb_w;
            const auto cur_h = eng_w != 0 ? eng_h : bb_h;

            static std::chrono::steady_clock::time_point last_nudge{};
            static int nudge_attempts = 0;

            // Debounce: never impose while the engine is still mid-change. A
            // game applying a menu pick can resize two or three times within
            // ~100ms (Hellblade 2: its pick, its windowed re-apply, UE's
            // windowed clamp), each a swapchain reset with UI textures, scene
            // capture, DLSS features and our compositor all rebuilt; stacking
            // our own reset onto that storm is where the GPU-crash reports
            // cluster. Wait for the engine's size to hold still first - the
            // pick then settles, and ONE impose follows.
            static uint32_t last_engine_w = 0;
            static uint32_t last_engine_h = 0;
            static std::chrono::steady_clock::time_point last_engine_size_change{};

            if (cur_w != last_engine_w || cur_h != last_engine_h) {
                last_engine_w = cur_w;
                last_engine_h = cur_h;
                last_engine_size_change = std::chrono::steady_clock::now();
                g_flat3d_native_activity.touch();
            }

            if (!packed_native && cur_w != 0 && (cur_w != swap_w || cur_h != swap_h)) {
                const auto now = std::chrono::steady_clock::now();
                const bool engine_settled = now - last_engine_size_change > std::chrono::seconds(3);

                // r.SetRes resizes within a frame or two on the games we target,
                // so retry fast; nudge_attempts resets the moment native is
                // reached, so this never spams once it takes.
                if (engine_settled && now - last_nudge > std::chrono::seconds(4)) {
                    last_nudge = now;

                    if (nudge_attempts < 6) {
                        ++nudge_attempts;
                        g_flat3d_native_activity.touch();

                        const auto seed = [&](auto& hook) {
                            if (hook != nullptr) {
                                if (hook->get_game_requested_width() == 0) {
                                    // The engine's own belief IS the in-game
                                    // resolution, so it is what the 3D render
                                    // resolution should be (the backbuffer is
                                    // already ours).
                                    hook->set_game_requested(cur_w, cur_h);
                                }
                                // Window, not one-shot: some games (Gotham
                                // Knights) re-apply OUR resolution multiple
                                // times, seconds apart.
                                hook->suppress_render_res_capture_for(15000);
                            }
                        };
                        seed(g_framework->get_d3d12_hook());
                        seed(g_framework->get_d3d11_hook());

                        spdlog::info("[Flat3D] Native output: engine is at {}x{} (backbuffer {}x{}), native is "
                                     "{}x{} — asking the engine to resize (attempt {})",
                                     cur_w, cur_h, bb_w, bb_h, swap_w, swap_h, nudge_attempts);

                        // Two levers, neither of which persists anything: r.SetRes
                        // (mode untouched; keeps an exclusive-fullscreen game
                        // exclusive) and GameUserSettings.ApplyResolutionSettings
                        // at WindowedFullscreen (the stored setting is put back
                        // right after). Which goes first is decided on the game
                        // thread from the game's own window mode: a WINDOWED game
                        // gets the settings path first, because such games
                        // re-apply their stored windowed resolution on every
                        // change and undo a plain r.SetRes within a frame
                        // (Hellblade 2: four in a row, each a full swapchain and
                        // compositor rebuild), while the settings path took on
                        // the first try. Anything else gets r.SetRes first. Each
                        // falls back to the other after enough attempts. We
                        // deliberately never call ApplySettings: its
                        // SaveSettings() would persist native.
                        // UE4's Windowed-Fullscreen sizing on a scaled display: the
                        // engine takes desktop / DPI scale as its resolution and
                        // SUBSTITUTES it for any larger request (RAIN CODE, UE 4.27
                        // on a 4K panel at 150%: believes 2560x1440 and ignores every
                        // nudge, r.SetRes and the WindowedFullscreen apply alike).
                        // The DPI spoof is meant to make that division a no-op, but
                        // it only takes if the engine re-reads the scale before it
                        // first sizes its viewport - a startup race that is lost on
                        // some launches and won on others with identical settings.
                        // When it is lost the signature is exact: the believed size
                        // equals native / scale while the spoof is active.
                        const bool dpi_divided = [&]() {
                            const auto wnd = g_framework->get_window();
                            if (wnd == nullptr || !g_flat3d_dpi_spoof_active.load(std::memory_order_acquire)) {
                                return false;
                            }
                            const float scale = (float)flat3d_real_dpi_for_window(wnd) / 96.0f;
                            if (scale <= 1.01f) {
                                return false;
                            }
                            const auto near_eq = [](uint32_t a, uint32_t b) { return (a > b ? a - b : b - a) <= 2; };
                            return near_eq(cur_w, (uint32_t)std::lround(swap_w / scale)) &&
                                   near_eq(cur_h, (uint32_t)std::lround(swap_h / scale));
                        }();
                        GameThreadWorker::get().enqueue([swap_w, swap_h, attempt = nudge_attempts, dpi_divided]() {
                            sdk::UObject* settings = nullptr;
                            sdk::UClass* settings_class = nullptr;
                            const bool have_settings = flat3d_find_gameusersettings(settings, settings_class);
                            const uint8_t mode = have_settings
                                ? flat3d_gus_get_mode(settings, settings_class->find_function(L"GetFullscreenMode"))
                                : (uint8_t)0xff;
                            const bool windowed = mode == 2;
                            // Windowed Fullscreen holding desktop / scale: nothing
                            // asked for under that mode gets past the substitution,
                            // so after the ordinary levers have had their two tries
                            // switch the engine to WINDOWED at native, which UE applies
                            // literally. apply_gameusersettings_resolution puts the
                            // stored resolution and mode straight back, so the game's
                            // own saved settings are untouched; only the live window
                            // changes, and native output keeps it borderless at
                            // native, so the result looks the same as before.
                            if (dpi_divided && mode == 1 && attempt >= 3) {
                                spdlog::info("[Flat3D] Native output: engine holds desktop / DPI scale under "
                                             "WindowedFullscreen - applying {}x{} as Windowed (attempt {})",
                                             swap_w, swap_h, attempt);
                                if (apply_gameusersettings_resolution(swap_w, swap_h, /*full_apply=*/false,
                                                                      /*window_mode=*/2)) {
                                    return;
                                }
                            }
                            const bool settings_first = windowed ? attempt <= 3 : attempt > 4;

                            spdlog::info("[Flat3D] Native output: game window mode is {} - trying {} first",
                                         have_settings ? flat3d_window_mode_name(mode) : "unknown",
                                         settings_first ? "GameUserSettings.ApplyResolutionSettings" : "r.SetRes");

                            if (settings_first && apply_gameusersettings_resolution(swap_w, swap_h, /*full_apply=*/false)) {
                                return;
                            }

                            if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                                // r.SetRes leaves the window mode alone, but a game that
                                // re-syncs its settings from the live window still saves
                                // our native at exit - arm the guard with the mode it has.
                                if (have_settings) {
                                    flat3d_settings_guard_arm(settings, settings_class, swap_w, swap_h, mode);
                                }

                                const std::wstring cmd =
                                    L"r.SetRes " + std::to_wstring(swap_w) + L"x" + std::to_wstring(swap_h);
                                engine->exec(cmd.c_str());
                            }
                        });
                    } else if (nudge_attempts == 6) {
                        ++nudge_attempts;
                        spdlog::warn("[Flat3D] Native output: engine ignored the resize requests and stays at "
                                     "{}x{}; the window hold keeps the output at native ({}x{}) but the engine's "
                                     "own UI may size itself from its belief", cur_w, cur_h, swap_w, swap_h);
                    }
                }
            } else if (nudge_attempts != 0) {
                // Native reached — re-arm for any later sub-native episode
                // (the capture-suppress window expires on its own).
                nudge_attempts = 0;
            }

            // DPI-echo compensation: UE's high-DPI viewport path multiplies a
            // requested resolution by the monitor scale (SMT5V echoes r.SetRes
            // 3840x2160 back as 5760x3240 on a 150% display). The hooks pin the
            // actual swapchain at native, but the engine keeps believing the
            // scaled size and keeps re-sizing its window to it — a periodic
            // tug-of-war with the borderless re-assert below, with swapchain
            // churn each round. Detect the echo (believed == native x window
            // scale while the actual output sits at native) and re-ask at
            // native / scale, so the engine's own multiply lands exactly on
            // native and window, swapchain, and believed size all agree.
            {
                const auto wnd = g_framework->get_window();
                uint32_t believed_w = 0;
                uint32_t believed_h = 0;

                if (auto& h12 = g_framework->get_d3d12_hook(); h12 != nullptr && h12->get_engine_believed_width() != 0) {
                    believed_w = h12->get_engine_believed_width();
                    believed_h = h12->get_engine_believed_height();
                } else if (auto& h11 = g_framework->get_d3d11_hook(); h11 != nullptr) {
                    believed_w = h11->get_engine_believed_width();
                    believed_h = h11->get_engine_believed_height();
                }

                // Real DPI through the hook original — the spoof must not
                // blind our own echo detection.
                const auto dpi = wnd != nullptr ? flat3d_real_dpi_for_window(wnd) : 96u;
                const float scale = (float)dpi / 96.0f;

                static int compensate_attempts = 0;
                static std::chrono::steady_clock::time_point last_compensate{};

                const auto near_eq = [](uint32_t a, uint32_t b) { return (a > b ? a - b : b - a) <= 2; };

                if (!packed_native && scale > 1.01f && compensate_attempts < 2 &&
                    bb_w == swap_w && bb_h == swap_h && believed_w != 0 &&
                    near_eq(believed_w, (uint32_t)std::lround(swap_w * scale)) &&
                    near_eq(believed_h, (uint32_t)std::lround(swap_h * scale)))
                {
                    const auto now = std::chrono::steady_clock::now();

                    if (now - last_compensate > std::chrono::seconds(4)) {
                        last_compensate = now;
                        ++compensate_attempts;
                        g_flat3d_native_activity.touch();

                        if (g_flat3d_dpi_spoof_active.load(std::memory_order_acquire)) {
                            // The engine re-derived a scaled size while the
                            // spoof is live — a per-window scale it cached
                            // before the flush landed. Re-flush instead of
                            // asking for a scaled resolution.
                            spdlog::info("[Flat3D] Native output: engine believes {}x{} (DPI echo x{:.2f}) with spoof "
                                         "active — re-flushing WM_DPICHANGED",
                                         believed_w, believed_h, scale);
                            flat3d_flush_engine_dpi_cache(wnd, target_x, target_y, (LONG)win_w, (LONG)win_h);
                        } else {
                            const auto logical_w = (uint32_t)std::lround(swap_w / scale);
                            const auto logical_h = (uint32_t)std::lround(swap_h / scale);

                            const auto seed = [&](auto& hook) {
                                if (hook != nullptr) {
                                    hook->suppress_render_res_capture_for(15000);
                                }
                            };
                            seed(g_framework->get_d3d12_hook());
                            seed(g_framework->get_d3d11_hook());

                            spdlog::info("[Flat3D] Native output: engine believes {}x{} (DPI echo x{:.2f} of native {}x{}) — "
                                         "re-asking at {}x{} so the engine's own scale lands on native",
                                         believed_w, believed_h, scale, swap_w, swap_h, logical_w, logical_h);

                            GameThreadWorker::get().enqueue([logical_w, logical_h]() {
                                if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                                    const std::wstring cmd =
                                        L"r.SetRes " + std::to_wstring(logical_w) + L"x" + std::to_wstring(logical_h);
                                    engine->exec(cmd.c_str());
                                }
                            });
                        }
                    }
                } else if (believed_w == swap_w && believed_h == swap_h) {
                    // Engine agreed on native — re-arm for a later episode
                    // (e.g. the game re-applying its own scaled resolution).
                    compensate_attempts = 0;
                }
            }
        }

        // Keep the game WINDOW borderless at the native rect. This matters
        // beyond the swapchain (which the hook rewrites already hold at
        // native): the engine sizes its viewport — and draws its UI — from
        // the window, so a sub-native window means UI cropped into a corner
        // of the native UI target; and a framed (windowed-mode) window can
        // never cover the monitor, so its caption/borders are stripped too.
        // The engine's own WM_SIZE handling follows our resize. Re-checks at
        // most every 3s so a stubborn game gets pushed back.
        if (win_w != 0 && win_h != 0) {
            const auto wnd = g_framework->get_window();
            RECT client{};

            // Arm (and keep current) the window hold, so a game that re-applies
            // its own window rect between our 3s polls cannot shrink it back.
            flat3d_window_hold_arm(wnd, target_x, target_y, (int)win_w, (int)win_h,
                                   m_flat3d_window_hold->value());
            g_settings_guard.enabled.store(m_flat3d_keep_saved_video_settings->value(), std::memory_order_relaxed);

            // Use the REAL client rect (bypass the one-slice spoof) so our own
            // window management still sees the true whole-output size.
            if (wnd != nullptr && flat3d_real_client_rect(wnd, &client)) {
                const auto client_w = (uint32_t)(client.right - client.left);
                const auto client_h = (uint32_t)(client.bottom - client.top);

                constexpr LONG_PTR kFrameStyles = WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU;
                const bool framed = (GetWindowLongPtrW(wnd, GWL_STYLE) & kFrameStyles) != 0;

                // client_w/h and win_w/h are both in the window's coordinate
                // space, so this compare is DPI-consistent (no false re-kicks).
                // Both directions: UE's high-DPI path resizes its window to the
                // DPI-multiplied believed resolution (e.g. 5760x3240 on a 150%
                // display) — an OVERSIZED window stretches the native swapchain
                // (only the top-left crop visible) just as a small one crops UI.
                if ((client_w != win_w || client_h != win_h || framed) && !g_flat3d_hdr_bounce_stepped) {
                    static std::chrono::steady_clock::time_point last_kick{};
                    const auto now = std::chrono::steady_clock::now();

                    if (now - last_kick > std::chrono::seconds(3)) {
                        last_kick = now;
                        g_flat3d_native_activity.touch();

                        // Preserve the believed resolution as the 3D render
                        // resolution if a resize rewrite hasn't captured one,
                        // and keep the engine's reactive ResizeBuffers (to
                        // the new native window size) from overwriting it.
                        const auto seed = [&](auto& hook) {
                            if (hook != nullptr) {
                                if (hook->get_game_requested_width() == 0) {
                                    hook->set_game_requested(client_w, client_h);
                                }
                                hook->suppress_render_res_capture_for(8000);
                            }
                        };
                        seed(g_framework->get_d3d12_hook());
                        seed(g_framework->get_d3d11_hook());

                        spdlog::info("[Flat3D] Native output: game window {}x{} (framed={}) -> borderless {}x{} at ({},{})",
                                     client_w, client_h, framed, win_w, win_h, target_x, target_y);

                        // Style changes must run on the window's own (game)
                        // thread: a cross-thread SetWindowLongPtr SENDS
                        // WM_STYLECHANGING to the owner and can deadlock
                        // against the render thread we're called from.
                        GameThreadWorker::get().enqueue([wnd, target_x, target_y, win_w, win_h]() {
                            Flat3DWindowHoldBypass bypass{}; // ours, never held
                            constexpr LONG_PTR kStripStyles =
                                WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU;
                            const auto style = GetWindowLongPtrW(wnd, GWL_STYLE);
                            const auto new_style = (style & ~kStripStyles) | WS_POPUP;

                            if (new_style != style) {
                                SetWindowLongPtrW(wnd, GWL_STYLE, new_style);
                            }

                            constexpr LONG_PTR kFrameExStyles =
                                WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;
                            const auto exstyle = GetWindowLongPtrW(wnd, GWL_EXSTYLE);
                            const auto new_exstyle = exstyle & ~kFrameExStyles;

                            if (new_exstyle != exstyle) {
                                SetWindowLongPtrW(wnd, GWL_EXSTYLE, new_exstyle);
                            }

                            SetWindowPos(wnd, nullptr, target_x, target_y, (int)win_w, (int)win_h,
                                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
                        });
                    }
                }
            }
        }
    }

    // --- HDR Output: the decision, then Force SDR ----------------------------
    // Decided here, on the present thread, every present: the output mode and
    // the swapchain are read here, the Force SDR action below needs this very
    // frame's decision, and every input is an option value or an atomic. The
    // engine's own state comes from the game-thread poll: console variables
    // belong to the game thread, and engine calls made from Present can
    // deadlock during bootstrap. The render target hooks and the compositors
    // read the published copy (flat3d_hdr_decision).
    {
        namespace hdr = vrmod::flat3d::hdr;

        // A failed HDR stereo target (sticky: the decision stays SDR) gets
        // another attempt when the user changes HDR Output, the output mode or
        // the rendering method, or the game switches its HDR on - one attempt
        // per change, so an unchanged setup cannot loop (the engine side gives
        // each attempt three allocations). The game's own off -> on is the one
        // cause a game can repeat by itself (re-applying its HDR setting after
        // the failure's Force SDR switched it off): at most one such attempt
        // every hdr::kEngineRetryMinIntervalS.
        {
            const hdr::RetryKey key{flat3d_hdr_policy(), (int32_t)mode, (int32_t)m_rendering_method->value(),
                                    is_native_stereo_fix_enabled(),
                                    hdr::encoding_of(flat3d_engine_hdr()) != hdr::Encoding::SDR};
            static std::optional<hdr::RetryKey> s_retry_key{};
            static std::chrono::steady_clock::time_point s_engine_retry_at{};
            const auto cause = s_retry_key.has_value() ? hdr::retry_cause(*s_retry_key, key) : hdr::RetryCause::None;
            s_retry_key = key;

            if (cause != hdr::RetryCause::None && flat3d_hdr_eye_format_failed()) {
                const auto now = std::chrono::steady_clock::now();
                const bool throttled = cause == hdr::RetryCause::EngineHdrOn &&
                                       s_engine_retry_at != std::chrono::steady_clock::time_point{} &&
                                       now - s_engine_retry_at < std::chrono::seconds(hdr::kEngineRetryMinIntervalS);

                if (throttled) {
                    spdlog::info("[Flat3D][hdr] {}: no new HDR attempt yet (one every {} s)", hdr::retry_text(cause),
                                 hdr::kEngineRetryMinIntervalS);
                } else {
                    if (cause == hdr::RetryCause::EngineHdrOn) {
                        s_engine_retry_at = now;
                    }
                    set_flat3d_hdr_eye_format_failed(false);
                    spdlog::info("[Flat3D][hdr] {}: the HDR stereo target gets another attempt",
                                 hdr::retry_text(cause));
                }
            }
        }

        vrmod::flat3d::Flat3DDisplayHdr::get().refresh(g_framework->get_window());
        const auto display = vrmod::flat3d::Flat3DDisplayHdr::get().info();
        const bool display_hdr_on = display.valid && display.hdr_enabled;

        // Force HDR On (present thread only): the attempts (hdr::ForceAttempts)
        // and what UU3D changed to switch the engine's HDR on (hdr::ForcedState).
        // A refusal is re-armed by a change of the policy, the output mode or
        // the rendering method, or Windows HDR going from off to on.
        static hdr::ForceAttempts s_force{};
        static hdr::ForcedState s_forced{};
        // Force HDR On, UE4 on D3D11 (hdr::D3D11Route; present thread only), and
        // its re-arm count for the present path (hdr::pack_chain_request).
        static hdr::D3D11Route s_route{};
        static uint32_t s_route_rearms{0};
        // Its resize bounce (hdr::D3D11ResizeBounce), re-armed with it.
        static hdr::D3D11ResizeBounce s_bounce{};
        {
            const hdr::ForceKey key{flat3d_hdr_policy(), (int32_t)mode, (int32_t)m_rendering_method->value(),
                                    is_native_stereo_fix_enabled(), display_hdr_on};
            static std::optional<hdr::ForceKey> s_force_key{};
            const auto cause = s_force_key.has_value() ? hdr::force_rearm_cause(*s_force_key, key) : hdr::RetryCause::None;
            s_force_key = key;

            if (cause != hdr::RetryCause::None) {
                if ((s_force.refused() || s_route.refused()) && key.policy == hdr::Policy::ForceOn) {
                    spdlog::info("[Flat3D][hdr] {}: Force HDR On tries again", hdr::retry_text(cause));
                }
                s_force.rearm();
                s_route.rearm();
                s_bounce.rearm();
                ++s_route_rearms;
            }
        }

        DXGI_FORMAT bb_fmt = DXGI_FORMAT_UNKNOWN;
        bool bb_pq = false;
        // D3D11: the swap chain's model (the D3D11 route needs a flip-model one).
        bool bb_blt_model = false;

        if (g_framework->is_dx11()) {
            if (auto& h11 = g_framework->get_d3d11_hook(); h11 != nullptr && h11->get_swap_chain() != nullptr) {
                DXGI_SWAP_CHAIN_DESC desc{};
                if (SUCCEEDED(h11->get_swap_chain()->GetDesc(&desc))) {
                    bb_fmt = desc.BufferDesc.Format;
                    bb_blt_model = !hdr::is_flip_model_swap_effect((uint32_t)desc.SwapEffect);
                }
            }
        } else {
            if (auto& h12 = g_framework->get_d3d12_hook(); h12 != nullptr && h12->get_swap_chain() != nullptr) {
                DXGI_SWAP_CHAIN_DESC desc{};
                if (SUCCEEDED(h12->get_swap_chain()->GetDesc(&desc))) {
                    bb_fmt = desc.BufferDesc.Format;
                }
                bb_pq = h12->is_swapchain_pq();
            }
        }

        hdr::Inputs in{};
        in.policy = flat3d_hdr_policy();
        in.engine = flat3d_engine_hdr();
        in.d3d12 = g_framework->is_dx12();
        in.ue5 = m_fake_stereo_hook != nullptr && m_fake_stereo_hook->has_double_precision();
        in.output = hdr::output_kind_of(mode);
        in.extreme_compat = m_extreme_compat_mode->value();
        in.capture_must_stay_8bit = flat3d_hdr_capture_must_stay_8bit();
        in.eye_format_failed = flat3d_hdr_eye_format_failed();
        in.leia_hdr_failed = flat3d_leia_hdr_failed();
        in.display_hdr_known = display.valid;
        in.display_hdr_on = display_hdr_on;

        // UE4 on D3D11 (as hdr::decide tells it apart): Force HDR On takes the
        // D3D11 route there, route A (ForceAttempts) everywhere else.
        const bool d3d11_route = !in.d3d12 && !in.ue5;
        const auto chain_report = m_flat3d_hdr_d3d11_report.load(std::memory_order_acquire);
        in.force_refused = d3d11_route ? s_route.refused() : s_force.refused();
        // The gate on a blt-model chain (off while hdr::kTryHdr10OnBltModelChain).
        const bool bb_blt_gate = bb_blt_model && !hdr::kTryHdr10OnBltModelChain;
        in.d3d11_blt_model = bb_blt_gate;
        in.d3d11_pq_unsupported = hdr::chain_report_unsupported(chain_report);
        in.d3d11_route_established =
            hdr::d3d11_route_established(hdr::chain_report_pq(chain_report), s_route.holds(), in.engine);

        const auto decision = hdr::decide(in);
        m_flat3d_hdr_decision.store(decision, std::memory_order_release);

        // FP16 is unambiguously HDR (scRGB); 10-bit only counts as HDR when the
        // game set a PQ color space on it - SDR titles commonly run R10G10B10A2
        // swapchains with plain G22 gamma (hdr::output_encoding, without the
        // engine here). The color space is tracked only on D3D12 and only when
        // set after injection, so the engine's own report counts too: it is
        // what catches D3D11 HDR10 and a color space the game set before UU3D
        // was injected.
        const bool swapchain_hdr =
            hdr::output_encoding(vrmod::flat3d::backbuffer_kind_of(bb_fmt), bb_pq, hdr::EngineHdr{}) !=
            hdr::Encoding::SDR;
        const bool engine_hdr = in.engine.known && in.engine.enabled;

        // Force SDR: an HDR picture on a path that cannot carry it washes out
        // (the compositor bypasses the game's own HDR composite). Ask the engine
        // to switch HDR output off (10 s throttle; the game recreates the
        // swapchain as 8-bit sRGB in response). Katanga's shared texture is
        // 8-bit and its shader does not tone-map, so it forces SDR under every
        // policy (hdr::decide).
        //   s_hdr_switched_off: the engine's HDR state UU3D switched off, kept so
        //   it can be restored when SDR is no longer asked for (present thread only).
        struct HdrSwitchedOff {
            bool pending{false};
            int32_t device{0};
            int32_t gamut{0};
            uint32_t attempts{0};
            uint32_t settle{0};
            std::chrono::steady_clock::time_point at{};
        };
        static HdrSwitchedOff s_hdr_switched_off{};

        const int64_t now_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();

        // Force HDR On gives back what it switched on when the policy leaves it,
        // when the decision now wants the engine in SDR (an output or a stereo
        // target that cannot carry HDR - Force SDR below switches it off too),
        // and when the game refused (below). The HDR switch goes back off only
        // where UU3D switched it on; the output device and gamut go back to what
        // the game had (UE4 picks the tonemapper output from the device alone).
        const auto release_forced = [&](const char* why) {
            const auto r = s_forced.release(now_ms);
            m_flat3d_hdr_forced_on.store(false, std::memory_order_release);
            spdlog::info("[Flat3D][hdr] Force HDR On: giving the game's HDR state back ({}) - {}output device {} "
                         "gamut {}",
                         why, r.switch_off ? "HDR output off, " : "", r.output_device, r.color_gamut);

            GameThreadWorker::get().enqueue([r]() {
                if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                    if (r.switch_off) {
                        engine->exec(L"r.HDR.EnableHDROutput 0");
                    }
                    engine->exec(L"r.HDR.Display.OutputDevice " + std::to_wstring(r.output_device));
                    engine->exec(L"r.HDR.Display.ColorGamut " + std::to_wstring(r.color_gamut));
                }
            });
        };

        if (s_forced.active()) {
            if (in.policy != hdr::Policy::ForceOn) {
                release_forced("HDR Output changed");
            } else if (decision.force_engine_sdr) {
                release_forced(hdr::tag(decision.reason));
            }
        }

        // While UU3D holds the engine's HDR on (and until the engine reports it
        // off after a release), it is not the game's own: Force SDR below must
        // not remember it for the restore.
        const bool hdr_owned_by_uu3d = s_forced.owns(in.engine, now_ms);

        // The swap chain turns HDR up to a second before the engine poll
        // reports it. A switch-off in that gap never learned that the HDR was
        // the game's own, so nothing was remembered and Follow the Game had
        // nothing to bring back (Hellblade 2, HDR switched on in the game's
        // menu under Force SDR). Ask for the poll now and give it a moment.
        static std::chrono::steady_clock::time_point s_sdr_awaits_engine{};
        bool hold_switch_off = false;

        if (decision.force_engine_sdr && swapchain_hdr && !engine_hdr && !hdr_owned_by_uu3d) {
            const auto now = std::chrono::steady_clock::now();

            if (s_sdr_awaits_engine.time_since_epoch().count() == 0) {
                s_sdr_awaits_engine = now;
            }

            hold_switch_off = now - s_sdr_awaits_engine < std::chrono::seconds(2);

            if (hold_switch_off) {
                m_flat3d_hdr_poll_now.store(true, std::memory_order_release);
            }
        } else {
            s_sdr_awaits_engine = {};
        }

        if (decision.force_engine_sdr && (swapchain_hdr || engine_hdr) && !hold_switch_off) {
            static std::chrono::steady_clock::time_point last_sdr_nudge{};
            const auto now = std::chrono::steady_clock::now();

            if (now - last_sdr_nudge > std::chrono::seconds(10)) {
                last_sdr_nudge = now;
                spdlog::info("[Flat3D] Force SDR: HDR output (swapchain format {}{}) - disabling engine HDR output "
                             "({})",
                             (uint32_t)bb_fmt, engine_hdr ? ", the engine reports HDR" : "", hdr::tag(decision.reason));

                GameThreadWorker::get().enqueue([]() {
                    if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                        engine->exec(L"r.HDR.EnableHDROutput 0");
                    }
                });

                // Remember what was switched off, to put it back (below) -
                // never a state UU3D itself switched on.
                if (hdr::remember_as_games_own(engine_hdr, hdr_owned_by_uu3d)) {
                    s_hdr_switched_off.pending = true;
                    s_hdr_switched_off.device = in.engine.output_device;
                    s_hdr_switched_off.gamut = in.engine.color_gamut;
                    s_hdr_switched_off.attempts = 0;
                    s_hdr_switched_off.settle = 0;
                }
            }
        }

        // Put the game's HDR back when nothing asks for SDR any more. Force SDR
        // (the option, or an output that cannot carry HDR) switches the engine's
        // HDR off by console variable; the game's own setting still says "on",
        // so without this the user had to restart the game after choosing
        // Follow the Game or leaving Anaglyph. This only restores what UU3D
        // itself switched off in this session - it never turns HDR on in a game
        // that had it off, and never a state Force HDR On switched on
        // (hdr::remember_as_games_own). Under Force HDR On the game's own HDR
        // comes back this way too, before any force (ForceObservation::switching).
        //   The engine's own reaction to the switch may pick a stock output
        //   device; a game's own device (Hogwarts Legacy: 10) and its gamut are
        //   written back once the engine reports HDR on again.
        if (s_hdr_switched_off.pending && !decision.force_engine_sdr && in.engine.known) {
            const auto now = std::chrono::steady_clock::now();
            // Only when the HDR picture that comes back is one UU3D can carry:
            // with the remembered state on again the decision must not force
            // SDR once more (a title whose capture must stay 8-bit, a failed HDR
            // target, UE4 on D3D11 - those decisions only show once the engine
            // reports HDR), or the two would switch it on and off in turn.
            auto with_hdr_back = in;
            with_hdr_back.engine.enabled = true;
            with_hdr_back.engine.output_device = s_hdr_switched_off.device;
            with_hdr_back.engine.color_gamut = s_hdr_switched_off.gamut;
            const bool nothing_in_the_way =
                (decision.reason == hdr::Reason::EngineSDR || decision.reason == hdr::Reason::ForceOnSwitching) &&
                !hdr::decide(with_hdr_back).force_engine_sdr;

            if (!in.engine.enabled) {
                if (nothing_in_the_way && now - s_hdr_switched_off.at > std::chrono::seconds(5)) {
                    if (s_hdr_switched_off.attempts >= 3) {
                        s_hdr_switched_off.pending = false;
                        spdlog::warn("[Flat3D][hdr] the game's HDR did not come back on - switch it on in the game's "
                                     "settings");
                    } else {
                        ++s_hdr_switched_off.attempts;
                        s_hdr_switched_off.at = now;
                        spdlog::info("[Flat3D][hdr] nothing asks for SDR any more - switching the game's HDR output "
                                     "back on (attempt {})",
                                     s_hdr_switched_off.attempts);

                        GameThreadWorker::get().enqueue([]() {
                            if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                                engine->exec(L"r.HDR.EnableHDROutput 1");
                            }
                        });
                    }
                }
            } else if (in.engine.output_device == s_hdr_switched_off.device &&
                       in.engine.color_gamut == s_hdr_switched_off.gamut) {
                s_hdr_switched_off.pending = false; // back as it was
            } else if (++s_hdr_switched_off.settle > 240 && now - s_hdr_switched_off.at > std::chrono::seconds(2)) {
                // On again, but the engine settled on another output device than
                // the game had (a few seconds of presents to let its own
                // settings code run first): write the game's back, once.
                s_hdr_switched_off.pending = false;
                const int32_t device = s_hdr_switched_off.device;
                const int32_t gamut = s_hdr_switched_off.gamut;
                spdlog::info("[Flat3D][hdr] HDR is back on with output device {} gamut {}; the game had {} / {} - "
                             "restoring",
                             in.engine.output_device, in.engine.color_gamut, device, gamut);

                GameThreadWorker::get().enqueue([device, gamut]() {
                    if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                        engine->exec(L"r.HDR.Display.OutputDevice " + std::to_wstring(device));
                        engine->exec(L"r.HDR.Display.ColorGamut " + std::to_wstring(gamut));
                    }
                });
            }
        }

        // Force HDR On: switch the engine's HDR output on (hdr::ForceAttempts;
        // the decision says ForceOnSwitching only when nothing else is in the
        // way and Windows HDR is on for the display). Not while the restore
        // above is still putting the game's own HDR back. UE4 on D3D11 takes
        // the D3D11 route below instead.
        if (in.policy == hdr::Policy::ForceOn && !d3d11_route) {
            hdr::ForceObservation o{};
            o.switching = decision.reason == hdr::Reason::ForceOnSwitching && !s_hdr_switched_off.pending;
            o.engine = in.engine;
            o.hdr_reached = decision.hdr();
            o.swapchain_hdr = vrmod::flat3d::backbuffer_kind_of(bb_fmt) != hdr::BackBufferKind::Other;
            o.now_ms = now_ms;

            switch (s_force.step(o)) {
            case hdr::ForceAction::SwitchOn:
                s_forced.take(in.engine);
                m_flat3d_hdr_forced_on.store(true, std::memory_order_release);
                spdlog::info("[Flat3D][hdr] Force HDR On: switching the game's HDR output on (attempt {} of {})",
                             s_force.attempts(), hdr::kForceMaxAttempts);

                GameThreadWorker::get().enqueue([]() {
                    if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                        engine->exec(L"r.HDR.EnableHDROutput 1");
                    }
                });
                break;

            case hdr::ForceAction::SetDevice: {
                s_forced.take(in.engine);
                m_flat3d_hdr_forced_on.store(true, std::memory_order_release);
                const int32_t device = hdr::forced_output_device(m_flat3d_hdr_use_windows_calibration->value(),
                                                                 display.valid, display.max_nits);
                spdlog::info("[Flat3D][hdr] Force HDR On: HDR output is on with SDR output device {} - setting device "
                             "{}, gamut Rec2020 (attempt {} of {})",
                             in.engine.output_device, device, s_force.attempts(), hdr::kForceMaxAttempts);

                GameThreadWorker::get().enqueue([device]() {
                    if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                        engine->exec(L"r.HDR.Display.OutputDevice " + std::to_wstring(device));
                        engine->exec(L"r.HDR.Display.ColorGamut " +
                                     std::to_wstring((int32_t)hdr::ColorGamut::Rec2020));
                    }
                });
                break;
            }

            case hdr::ForceAction::GiveUp:
                if (decision.hdr()) {
                    spdlog::warn("[Flat3D][hdr] Force HDR On: the game did not switch its HDR output on (the engine "
                                 "reports HDR, its swapchain stayed SDR after {} attempts)",
                                 s_force.attempts());
                } else {
                    spdlog::warn("[Flat3D][hdr] Force HDR On: the game did not switch its HDR output on (still SDR "
                                 "after {} attempts)",
                                 s_force.attempts());
                }
                if (s_forced.active()) {
                    release_forced("the game refused HDR");
                }
                break;

            default:
                break;
            }
        }

        // Force HDR On, UE4 on D3D11 (hdr::D3D11Route): r.HDR.EnableHDROutput
        // stays 0. The decision requests the 10-bit stereo target and
        // r.DefaultBackBufferPixelFormat 4 (ForceOnD3D11Switching); once the
        // game's swap chain is 10-bit the present path sets the HDR10 color
        // space (hdr::ChainColorSpace, asked for through
        // m_flat3d_hdr_d3d11_request); once that is set, the tonemapper's device
        // and gamut are written here (game thread). Anything else gives the
        // tonemapper back, and the present path puts the SDR color space back.
        // Stepped on every D3D11 present, so a tonemapper UU3D holds is given
        // back whatever the policy or the engine version became.
        if (!in.d3d12) {
            hdr::D3D11RouteObservation o{};
            o.engaged = d3d11_route && in.policy == hdr::Policy::ForceOn && decision.hdr();
            o.backbuffer_10bit = vrmod::flat3d::backbuffer_kind_of(bb_fmt) == hdr::BackBufferKind::TenBit;
            o.chain_pq = hdr::chain_report_pq(chain_report);
            o.engine = in.engine;
            o.device = hdr::forced_output_device(m_flat3d_hdr_use_windows_calibration->value(), display.valid,
                                                 display.max_nits);
            o.now_ms = now_ms;

            const auto give_back = [&](const char* why) {
                const auto r = s_route.restore();
                spdlog::info("[Flat3D][hdr] Force HDR On (DX11): giving the tonemapper back ({}) - output device {} "
                             "gamut {}",
                             why, r.output_device, r.color_gamut);

                GameThreadWorker::get().enqueue([this, r]() {
                    if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                        engine->exec(L"r.HDR.Display.OutputDevice " + std::to_wstring(r.output_device));
                        engine->exec(L"r.HDR.Display.ColorGamut " + std::to_wstring(r.color_gamut));
                    }
                    m_flat3d_hdr_poll_now.store(true, std::memory_order_release);
                });
            };

            switch (s_route.step(o)) {
            case hdr::D3D11RouteAction::SetTonemapper: {
                const int32_t device = s_route.device();
                spdlog::info("[Flat3D][hdr] Force HDR On (DX11): HDR10 color space is set - tonemapper to output "
                             "device {}, gamut Rec2020 (was {} / {}; attempt {} of {})",
                             device, in.engine.output_device, in.engine.color_gamut, s_route.writes(),
                             hdr::kForceMaxAttempts);

                GameThreadWorker::get().enqueue([this, device]() {
                    if (auto* engine = sdk::UEngine::get(); engine != nullptr) {
                        engine->exec(L"r.HDR.Display.OutputDevice " + std::to_wstring(device));
                        engine->exec(L"r.HDR.Display.ColorGamut " +
                                     std::to_wstring((int32_t)hdr::ColorGamut::Rec2020));
                    }
                    m_flat3d_hdr_poll_now.store(true, std::memory_order_release);
                });
                break;
            }

            case hdr::D3D11RouteAction::Release:
                give_back(s_route.refused()                  ? "the game refused HDR"
                          : in.policy != hdr::Policy::ForceOn ? "HDR Output changed"
                                                              : hdr::tag(decision.reason));
                break;

            case hdr::D3D11RouteAction::GiveUp:
                if (s_route.give_up_cause() == hdr::D3D11GiveUp::Backbuffer) {
                    spdlog::warn("[Flat3D][hdr] Force HDR On (DX11): the game's swap chain stayed DXGI {} for {} s "
                                 "after asking for a 10-bit backbuffer (r.DefaultBackBufferPixelFormat 4) - staying "
                                 "SDR",
                                 (uint32_t)bb_fmt, hdr::D3D11Route::kBackbufferWaitMs / 1000);
                } else {
                    spdlog::warn("[Flat3D][hdr] Force HDR On (DX11): the game kept resetting the tonemapper (output "
                                 "device {} gamut {} after {} writes) - staying SDR",
                                 in.engine.output_device, in.engine.color_gamut, s_route.writes());
                }
                break;

            default:
                break;
            }

            // Step 1 needs a viewport resize, and borderless under the native
            // output hold none comes (hdr::D3D11ResizeBounce): once the 10-bit
            // request is written, the chain still 8-bit and the native output
            // at rest, the game WINDOW is made kStepRows shorter and then its
            // real size again, on the game thread under the window hold's
            // bypass, like the borderless kick. A real window resize is the
            // one thing this is known to follow: The Pathless went from DXGI
            // 24 to 87 on the kick at injection. (The resize has to reach the
            // engine with the menu open: Framework::on_message lets window
            // geometry messages through for that.) The forced resize keeps the
            // swap chain at native throughout, and the hooks keep the step out
            // of the engine's belief and the game's resolution
            // (D3D11Hook::ignore_resize_request_for); the restore is registered
            // like the nudges (suppress_render_res_capture_for). Not under the
            // packed-native spoof: the engine reads a slice of the window
            // there, so the step's size is not the one the hooks are told.
            {
                static HWND s_bounce_wnd{nullptr};
                static uint32_t s_bounce_w{0}; // the window's size before the step
                static uint32_t s_bounce_h{0};
                static uint32_t s_bounce_seen{0}; // the hook's ignored-request count at the shrink

                auto& h11 = g_framework->get_d3d11_hook();
                const auto wnd = g_framework->get_window();
                uint32_t client_w = 0;
                uint32_t client_h = 0;

                // Waiting for the 10-bit chain: engaged, not refused, 8-bit, flip-model.
                const bool route_waits = o.engaged && !s_route.refused() && !o.backbuffer_10bit && !bb_blt_gate;

                // The 10-bit request is written: the stereo target is 10-bit
                // (committed together with r.DefaultBackBufferPixelFormat, right
                // before its allocation) and the engine has that variable.
                const auto request_written = [&]() {
                    if (m_fake_stereo_hook == nullptr || !m_fake_stereo_hook->has_pixel_format_cvar()) {
                        return false;
                    }
                    const auto target = m_fake_stereo_hook->get_render_target_manager()->get_render_target();
                    auto* texture = target != nullptr ? (ID3D11Texture2D*)target->get_native_resource() : nullptr;
                    if (texture == nullptr) {
                        return false;
                    }
                    D3D11_TEXTURE2D_DESC desc{};
                    texture->GetDesc(&desc);
                    return vrmod::flat3d::backbuffer_kind_of(desc.Format) == hdr::BackBufferKind::TenBit;
                };

                // The native output at rest: the swap chain pinned, nothing of
                // its own done and the engine's size unchanged for 3 s, no
                // packed re-read pending, the window at the held size, and the
                // engine's viewport the window's (packed: the spoof showing it
                // its slice) - so the restore's real size is where it is now.
                const auto at_rest = [&]() {
                    if (h11 == nullptr || h11->get_forced_resize_width() == 0 || wnd == nullptr || IsIconic(wnd) ||
                        native_win_w == 0 || g_pack_reread.active ||
                        !g_flat3d_native_activity.quiet_for(std::chrono::seconds(3))) {
                        return false;
                    }
                    // The game thread is ticking: both resizes are done there, so a
                    // stalled one would only queue the shrink and its restore together.
                    const auto last_tick = m_last_engine_tick;
                    if (last_tick.time_since_epoch().count() == 0 ||
                        std::chrono::steady_clock::now() - last_tick > std::chrono::milliseconds(250)) {
                        return false;
                    }
                    RECT rc{};
                    if (!flat3d_real_client_rect(wnd, &rc)) {
                        return false;
                    }
                    client_w = (uint32_t)(rc.right - rc.left);
                    client_h = (uint32_t)(rc.bottom - rc.top);
                    if (client_w != native_win_w || client_h != native_win_h ||
                        client_h <= 64 + hdr::D3D11ResizeBounce::kStepRows) {
                        return false;
                    }
                    const auto rt = g_framework->get_rt_size();
                    const bool believed = h11->get_engine_believed_width() != 0;
                    const uint32_t engine_w = believed ? h11->get_engine_believed_width() : (uint32_t)rt.x;
                    const uint32_t engine_h = believed ? h11->get_engine_believed_height() : (uint32_t)rt.y;
                    if (engine_w == client_w && engine_h == client_h) {
                        return !native_packed || (g_flat3d_clientspoof_active.load(std::memory_order_acquire) &&
                                                  g_flat3d_clientspoof_hwnd.load(std::memory_order_acquire) == wnd);
                    }
                    if (!native_packed || !g_flat3d_clientspoof_active.load(std::memory_order_acquire) ||
                        g_flat3d_clientspoof_hwnd.load(std::memory_order_acquire) != wnd) {
                        return false;
                    }
                    // Packed: the belief may be the slice the engine lays out (refreshed from its viewport).
                    RECT slice{0, 0, (LONG)client_w, (LONG)client_h};
                    flat3d_slice_rect(&slice);
                    return engine_w == (uint32_t)slice.right && engine_h == (uint32_t)slice.bottom;
                };

                hdr::D3D11BounceObservation bo{};
                bo.wanted = route_waits && !native_packed && request_written() && at_rest();
                bo.step_taken = o.backbuffer_10bit ||
                                (h11 != nullptr && h11->get_ignored_resize_requests() != s_bounce_seen);
                bo.now_ms = now_ms;

                switch (s_bounce.step(bo)) {
                case hdr::D3D11BounceAction::Shrink: {
                    const uint32_t step_h = client_h - hdr::D3D11ResizeBounce::kStepRows;

                    // The hooks first: the engine may take the step within the same tick.
                    h11->suppress_render_res_capture_for(15000); // as long as a nudge's: never shortens one
                    h11->ignore_resize_request_for(client_w, step_h, hdr::D3D11ResizeBounce::kStepWindowMs);
                    s_bounce_seen = h11->get_ignored_resize_requests();
                    s_bounce_wnd = wnd;
                    s_bounce_w = client_w;
                    s_bounce_h = client_h;
                    g_flat3d_hdr_bounce_stepped = true;

                    spdlog::info("[Flat3D][hdr] Force HDR On (DX11): the swap chain is still DXGI {} - resizing the "
                                 "game window to {}x{} and back to {}x{} so the engine recreates its buffers in 10 "
                                 "bits (bounce {} of {})",
                                 (uint32_t)bb_fmt, client_w, step_h, client_w, client_h, s_bounce.bounces(),
                                 hdr::D3D11ResizeBounce::kMaxBounces);

                    // The window's own (game) thread, ours and never held - as the borderless kick.
                    GameThreadWorker::get().enqueue([wnd, w = client_w, h = step_h]() {
                        Flat3DWindowHoldBypass bypass{};
                        SetWindowPos(wnd, nullptr, 0, 0, (int)w, (int)h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                    });
                    break;
                }

                case hdr::D3D11BounceAction::Restore:
                    GameThreadWorker::get().enqueue([wnd = s_bounce_wnd, w = s_bounce_w, h = s_bounce_h]() {
                        Flat3DWindowHoldBypass bypass{};
                        SetWindowPos(wnd, nullptr, 0, 0, (int)w, (int)h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                    });
                    s_bounce_wnd = nullptr;
                    g_flat3d_hdr_bounce_stepped = false;
                    break;

                default:
                    break;
                }
            }

            m_flat3d_hdr_d3d11_request.store(hdr::pack_chain_request(s_route.color_space_wanted(), s_route_rearms),
                                             std::memory_order_release);
            m_flat3d_hdr_d3d11_tonemapper.store(s_route.tonemapper_ours(in.engine, now_ms), std::memory_order_release);

            // One line per change of the route's state (at most one a second).
            if (d3d11_route && (in.policy == hdr::Policy::ForceOn || s_route.holds() || s_route.color_space_wanted() ||
                                chain_report != 0)) {
                struct RouteLogKey {
                    bool engaged;
                    DXGI_FORMAT bb_fmt;
                    bool blt;
                    uint8_t chain;
                    bool want_pq;
                    bool holds;
                    bool refused;
                    uint32_t writes;
                    bool operator==(const RouteLogKey&) const = default;
                };
                static std::optional<RouteLogKey> s_route_logged{};
                static std::chrono::steady_clock::time_point s_route_logged_at{};
                const RouteLogKey rkey{o.engaged,          bb_fmt,           bb_blt_model,       chain_report,
                                       s_route.color_space_wanted(), s_route.holds(), s_route.refused(),
                                       s_route.writes()};
                const auto rnow = std::chrono::steady_clock::now();

                if ((!s_route_logged.has_value() || !(*s_route_logged == rkey)) &&
                    rnow - s_route_logged_at >= std::chrono::seconds(1)) {
                    s_route_logged = rkey;
                    s_route_logged_at = rnow;
                    spdlog::info("[Flat3D][hdr] Force HDR On (DX11): engaged={} | swap chain DXGI {} {} | HDR10 color "
                                 "space wanted={} set={} unsupported={} | tonemapper held={} writes={} | refused={} "
                                 "({})",
                                 o.engaged ? 1 : 0, (uint32_t)bb_fmt, bb_blt_model ? "blt-model" : "flip-model",
                                 s_route.color_space_wanted() ? 1 : 0, hdr::chain_report_pq(chain_report) ? 1 : 0,
                                 hdr::chain_report_unsupported(chain_report) ? 1 : 0, s_route.holds() ? 1 : 0,
                                 s_route.writes(), s_route.refused() ? 1 : 0, hdr::tag(s_route.give_up_cause()));
                }
            }
        }

        // One line per change of any input or of the decision (at most one a
        // second, so a flapping input cannot flood the log; the settled state
        // is still logged once the second has passed).
        //   force: none / forced (UU3D holds the engine's HDR on - UE4 on D3D11:
        //   the tonemapper) / refused, and the attempts of the current Force
        //   HDR On round.
        const uint8_t force_state = d3d11_route ? (s_route.refused() ? 2 : s_route.holds() ? 1 : 0)
                                    : s_force.refused() ? 2
                                    : s_forced.active() ? 1
                                                        : 0;
        struct HdrLogKey {
            hdr::Policy policy;
            uint64_t engine;
            DXGI_FORMAT bb_fmt;
            bool bb_pq;
            hdr::Decision decision;
            uint8_t force_state;
            uint32_t force_attempts;
            bool operator==(const HdrLogKey&) const = default;
        };
        static std::optional<HdrLogKey> s_logged{};
        static std::chrono::steady_clock::time_point s_logged_at{};
        const uint32_t force_attempts = d3d11_route ? s_route.writes() : s_force.attempts();
        const HdrLogKey key{in.policy, hdr::pack(in.engine), bb_fmt, bb_pq, decision, force_state, force_attempts};
        const auto now = std::chrono::steady_clock::now();

        if ((!s_logged.has_value() || !(*s_logged == key)) && now - s_logged_at >= std::chrono::seconds(1)) {
            s_logged = key;
            s_logged_at = now;

            std::string engine_text = "unknown";
            if (in.engine.known) {
                engine_text = std::string(in.engine.enabled ? "on" : "off") +
                              " device=" + std::to_string(in.engine.output_device) +
                              " gamut=" + std::to_string(in.engine.color_gamut);
                if (in.engine.max_nits > 0) {
                    engine_text += " max_nits=" + std::to_string(in.engine.max_nits);
                }
            }

            static constexpr const char* kForceStateText[]{"none", "forced", "refused"};
            spdlog::info("[Flat3D][hdr] policy={} engine={} -> {} | swapchain fmt={} pq_tracked={} | decision: "
                         "target={} eye_pf={} force_sdr={} reason={} | force={} attempts={}",
                         hdr::tag(in.policy), engine_text, hdr::name(hdr::encoding_of(in.engine)), (uint32_t)bb_fmt,
                         bb_pq ? 1 : 0, hdr::name(decision.target), hdr::pixel_format_name(decision.eye_pixel_format),
                         decision.force_engine_sdr ? 1 : 0, hdr::tag(decision.reason), kForceStateText[force_state],
                         force_attempts);
        }
    }

    // --- VSync override: t.MaxFPS ownership -----------------------------------
    // No-Tear Fast (2): interval 0 + a 2x/1x cap. Each present is one eye under
    // AFR, so running the game at twice the display refresh gives each eye a
    // full-refresh update; the flip queue paces a visible window.
    // Force 1/2 (3): the present interval paces the game (DXGI while the window
    // is visible, the hook's vblank guard once a Katanga consumer covers it)
    // and t.MaxFPS stays UNCAPPED. A second limiter at the same nominal rate is
    // a second clock, and two nominally equal clocks beat - that beat is the
    // "stutter every few minutes" this mode exists to remove. Only when the
    // guard has no output to wait on does a timer cap at the paced rate take
    // over as a runaway stop.
    // Owns t.MaxFPS while active (update_hmd_state skips the UncapFramerate
    // write); restores uncapped on exit.
    {
        static bool owned_was_active = false;
        const bool owns = flat3d_owns_max_fps();

        if (owns) {
            int hz = 0;

            if (const auto di = query_display_info_cached(g_framework->get_window())) {
                hz = di->refresh_hz;
            }

            if (hz <= 0) {
                hz = 60;
            }

            // AFR-family without frame generation: one eye per present. Native
            // stereo, or any method with frame generation armed: a complete
            // pair per present (flat3d_presents_full_pairs).
            const int mult = flat3d_presents_full_pairs() ? 1 : 2;
            const bool half_rate = m_flat3d_vsync->value() == 3;

            if (half_rate) {
                DXGIVBlankGuard* guard = nullptr;

                if (g_framework->is_dx11()) {
                    if (auto& h = g_framework->get_d3d11_hook(); h != nullptr) {
                        guard = &h->vblank_guard();
                    }
                } else if (auto& h = g_framework->get_d3d12_hook(); h != nullptr) {
                    guard = &h->vblank_guard();
                }

                const bool guard_unavailable = guard != nullptr && guard->unavailable();
                // Pair rate = hz/2: interval 2 under native (hz/2 presents/s),
                // interval 1 under the AFR family (hz presents/s).
                const int interval = mult == 2 ? 1 : 2;
                const int paced = std::max(1, (mult * hz) / 2);

                static int s_last_logged_half = 0;
                // Negative = the interval in effect (it changes with frame
                // generation arming), positive = the timer cap.
                const int key = guard_unavailable ? paced : -interval;

                if (key != s_last_logged_half) {
                    s_last_logged_half = key;

                    if (guard_unavailable) {
                        spdlog::warn("[Flat3D] Force 1/2: no vblank output to pace on - t.MaxFPS={} timer cap "
                                     "(display {} Hz, interval {})", paced, hz, interval);
                    } else {
                        spdlog::info("[Flat3D] Force 1/2: interval {} (display {} Hz, pair rate {}/s), t.MaxFPS uncapped",
                                     interval, hz, hz / 2);
                    }
                }

                sdk::set_cvar_data_float(L"Engine", L"t.MaxFPS", guard_unavailable ? (float)paced : 0.0f);

                // 5s pacing diagnostic: presents the guard had to hold on
                // vblank (window covered, guard is the pacer) vs let through
                // (DXGI blocked, or the frame was late).
                static auto s_last_pace_diag = std::chrono::steady_clock::now();
                const auto now = std::chrono::steady_clock::now();

                if (guard != nullptr && now - s_last_pace_diag >= std::chrono::seconds(5)) {
                    s_last_pace_diag = now;
                    const auto stats = guard->consume_stats();
                    spdlog::info("[Flat3D][pace] Force 1/2: presents={} guard_waits={} measured_period={:.2f}ms{}",
                                 stats.presents, stats.waits, guard->measured_period_ms(),
                                 stats.unavailable ? " (guard unavailable)" : "");
                }
            } else {
                // No-Tear Fast: AFR-family -> 2x refresh gives each eye a
                // full-refresh update. Native stereo -> 2x would render twice
                // what the display can show; cap at 1x. Native frame generation
                // (the skip runs): interval 1 paces the presents on the display
                // (D3D12Component_Flat3D), so t.MaxFPS is uncapped - a timer at
                // the same nominal rate would be a second clock beating against it.
                const bool native_fg = flat3d_framegen_native_pacing();
                const int cap = native_fg ? 0 : mult * hz;

                static int s_last_logged_cap = -1;
                if (cap != s_last_logged_cap) {
                    s_last_logged_cap = cap;
                    if (native_fg) {
                        spdlog::info("[Flat3D] No-Tear Fast with Native frame generation: interval 1, t.MaxFPS "
                                     "uncapped (display {} Hz)", hz);
                    } else {
                        spdlog::info("[Flat3D] No-Tear Fast cap: t.MaxFPS={} (display {} Hz x {})", cap, hz, mult);
                    }
                }

                sdk::set_cvar_data_float(L"Engine", L"t.MaxFPS", (float)cap);
            }
        } else if (owned_was_active) {
            sdk::set_cvar_data_float(L"Engine", L"t.MaxFPS", 0.0f);
        }

        owned_was_active = owns;
    }

    // --- 3D render resolution follows the in-game setting --------------------
    // The hooks capture the game's requested size on every resize, but the
    // runtime only read it once at init — re-read every frame and reallocate
    // the stereo targets when it changes.
    {
        const auto prev_w = flat3d->get_width();
        const auto prev_h = flat3d->get_height();

        flat3d->update_render_target_size();

        if ((flat3d->get_width() != prev_w || flat3d->get_height() != prev_h) && m_fake_stereo_hook != nullptr) {
            spdlog::info("[Flat3D] Render resolution changed {}x{} -> {}x{} — recreating stereo targets",
                         prev_w, prev_h, flat3d->get_width(), flat3d->get_height());
            m_fake_stereo_hook->set_should_recreate_textures(true);
        }
    }

    // --- Frame-pack custom display timing (apply on switch in, revert out) --
    {
        const auto mode = (vrmod::flat3d::Flat3DOutputMode)flat3d_output_mode_value();
        const bool is_fp = vrmod::flat3d::IsFramePackedMode(mode);

        if (is_fp && flat3d_output_mode_value() != g_applied_fp_mode) {
            if (const auto* spec = vrmod::flat3d::GetFramePackTimingSpec(mode)) {
                g_display_timing.Apply(*spec, 0 /* primary/auto */);
                g_applied_fp_mode = flat3d_output_mode_value();
            }
        } else if (!is_fp && g_applied_fp_mode >= 0) {
            g_display_timing.Revert();
            g_applied_fp_mode = -1;
        }
    }

    // --- OpenTrack head tracking lifecycle + pose push ----------------------
    if (m_flat3d_opentrack_enabled->value()) {
        g_opentrack.start(m_flat3d_opentrack_port->value());

        flat3d->head_yaw.store(g_opentrack.yaw.load());
        flat3d->head_pitch.store(g_opentrack.pitch.load());
        flat3d->head_roll.store(g_opentrack.roll.load());
        flat3d->head_x.store(g_opentrack.x.load());
        flat3d->head_y.store(g_opentrack.y.load());
        flat3d->head_z.store(g_opentrack.z.load());
        flat3d->opentrack_active.store(g_opentrack.running.load());
    } else if (g_opentrack.running.load()) {
        g_opentrack.stop_and_join();
        flat3d->opentrack_active.store(false);
        flat3d->head_yaw.store(0.0f); flat3d->head_pitch.store(0.0f); flat3d->head_roll.store(0.0f);
        flat3d->head_x.store(0.0f);   flat3d->head_y.store(0.0f);     flat3d->head_z.store(0.0f);
    }
}

// Builds the per-frame compositor parameter block. Called by the D3D
// components each frame with the current eye dimensions; the component
// fills in the colorspace fields afterward (it knows the swapchain).
vrmod::flat3d::Flat3DFrameParams VR::build_flat3d_frame_params(uint32_t eye_w, uint32_t eye_h) {
    vrmod::flat3d::Flat3DFrameParams p{};

    auto flat3d = get_flat3d_runtime();

    p.mode = flat3d_output_mode_value();
    p.vsync_override = m_flat3d_vsync->value();

    // Force 1/2: the hook's vblank guard needs the refresh period to count
    // vblanks (it refines it from measured vblank spacing).
    if (p.vsync_override == 3) {
        if (const auto di = query_display_info_cached(g_framework->get_window()); di && di->refresh_hz > 0) {
            p.refresh_period_ms = 1000.0 / (double)di->refresh_hz;
        }
    }

    p.eye_swap = m_flat3d_eye_swap->value();
    // AFW: the engine renders one eye/frame (rides is_using_afr()); the other eye
    // is reprojected. warp_frame drives the compositor to take both eyes fresh (the
    // rendered half + the warped discrete texture) instead of reusing the stale eye.
    p.warp_frame = is_using_afw();
    p.afr_frame = is_using_afr() && !p.warp_frame;
    // Native Render + Upscale (packed-native output): UI is drawn at the
    // perceived one-eye size, top-left, so the compositor samples that region.
    p.ui_topleft_crop = m_flat3d_native_pack.load(std::memory_order_acquire);
    // afr_left_eye stays meaningful under warp_frame: which eye the engine rendered.
    p.afr_left_eye = (is_using_afr() || p.warp_frame) && (m_render_frame_count % 2 == m_left_eye_interval);
    // Synced Sequential renders matched same-game-state eye pairs; the pair
    // lock keeps the compositor from displaying the half-updated in-between.
    // Engage it whenever the ENGINE is forcing synced draws — that's
    // is_using_synchronized_afr(), which also covers AFW's warmup /
    // resolution-change windows and extreme-compat Native, not just the
    // explicit Synced Sequential method.
    p.afr_synced_pair = p.afr_frame && is_using_synchronized_afr();
    // Frame generation evidence (Flat3DFrameParams): the engine-frame clock this
    // present sits on, read before on_post_present syncs the counters - the same
    // reads the pair lock below makes.
    p.new_engine_frame = m_frame_count != m_render_frame_count;
    p.presenting_frame = (uint32_t)m_render_frame_count;

    // Pair-second detection: camera identity ONLY. The view-offset hook pushes
    // one record per eye draw — true when that draw's raw game camera was
    // bit-identical to the previous draw's, which is exactly the forced
    // same-state second draw. Consumed FIFO, one per present, so alignment
    // cannot drift the way a parity guess can (and it self-corrects at motion
    // onset: a static camera matches every draw, which degrades to publish-
    // per-present — invisible without motion). When no record is available,
    // default to TRUE = publish naively (no pair hold): naive shows a matched
    // pair every other present, while a wrongly-guessed hold shows cross-state
    // pairs on EVERY present. Never lock without evidence — this is why the
    // old engine-frame-repeat fallback is gone (it fired on the wrong half in
    // some titles and pinned the lock misaligned).
    bool pair_second = true;
    if (flat3d != nullptr) {
        // Engine frame advanced this present? (Read BEFORE on_post_present
        // syncs the counters.) Two title classes exist:
        //   P3R-class: EVERY draw advances the frame number — a same-frame
        //   present is a draw-less re-present and must not eat a record.
        //   Hogwarts-class: the forced draw KEEPS the frame number — the
        //   same-frame present IS the pair-second and owns a (match=true)
        //   record.
        // Disambiguate by peeking: pop on a same-frame present only when the
        // front record is a camera match. First-half records are never
        // consumed by re-presents, and Hogwarts' pair-seconds consume theirs.
        const bool new_engine_frame = m_frame_count != m_render_frame_count;

        std::scoped_lock _{flat3d->pair_mtx};
        if (p.afr_synced_pair) {
            bool popped = false;

            static int s_prev_pop_eye = -1;
            static uint32_t s_same_eye_pairs = 0;
            static uint32_t s_slot_mismatch = 0;
            static uint32_t s_rec_dropped = 0;
            static uint32_t s_rec_drop_serial = 0; // never reset (frame generation drop serial)
            // Ground truth vs the camera-identity match (diagnostic only): popped
            // records whose forced-second-draw bit agreed with their match bit.
            static uint32_t s_forced_agree = 0;
            static uint32_t s_forced_total = 0;

            // Discard records for engine frames that will never present
            // (dropped frames, menu transitions) — matching by frame number
            // makes the alignment exact instead of order-inferred.
            // KEY BY m_render_frame_count, NOT m_frame_count: the fresh latch
            // (m_frame_count) is captured when the render thread BEGINS a
            // frame — one ahead of what this present displays. With eyes
            // alternating per frame, keying on it inverted every slot. The
            // one-present-lagged m_render_frame_count is the engine frame the
            // present actually shows — the same clock plain AFR's slot parity
            // has always used correctly.
            const uint32_t presenting_frame = (uint32_t)m_render_frame_count;
            while (!flat3d->pair_second_fifo.empty() &&
                   (int32_t)(flat3d->pair_second_fifo.front().frame - presenting_frame) < 0) {
                flat3d->pair_second_fifo.pop_front();
                ++s_rec_dropped;
                ++s_rec_drop_serial;
            }

            if (!flat3d->pair_second_fifo.empty() &&
                flat3d->pair_second_fifo.front().frame == presenting_frame) {
                const uint8_t record = flat3d->pair_second_fifo.front().flags;
                pair_second = (record & 1u) != 0;
                const int rec_eye = (record >> 1) & 1;

                // bit2 = pushed during the forced second FViewport::Draw. Data only:
                // it never feeds the pair lock or the frame generation evidence.
                ++s_forced_total;
                if (((record & 4u) != 0) == pair_second) {
                    ++s_forced_agree;
                }

                // Skip Draw: the forced draw runs at the start of the next engine
                // tick and the world ticks after it, so the UI painted for this
                // present is one tick ahead of the scene depth it sits over. Skip
                // Tick skips that tick: UI and depth stay the same state. This is
                // a statement about the draw itself, so it takes the forced-draw
                // bit, not the camera match (which also fires on a still camera).
                p.hud_ui_ahead_of_depth = (record & 4u) != 0 &&
                                          get_synced_sequential_method() == SyncedSequentialMethod::SKIP_DRAW;

                // A published pair whose two draws rendered the SAME eye is the
                // depth-squish failure mode — count it directly.
                if (pair_second && s_prev_pop_eye >= 0 && rec_eye == s_prev_pop_eye) {
                    ++s_same_eye_pairs;
                }
                s_prev_pop_eye = rec_eye;

                // Present-side alignment: the compositor copies this present's
                // image into the slot picked by frame parity (afr_left_eye).
                // If that slot differs from the eye the draw actually rendered,
                // every image lands in the OPPOSITE eye — inverted stereo,
                // which reads as squished/broken depth.
                const int fresh_slot = p.afr_left_eye ? 0 : 1;
                if (rec_eye != fresh_slot) {
                    ++s_slot_mismatch;
                }

                // Slot by the MEASURED eye, not the parity model. The frame-
                // counter regime differs per title and can even change within
                // one (Hogwarts: stalled on forced draws in one session,
                // advanced in another once the NSF hook was live — flipping
                // the parity phase and inverting every eye slot = depth
                // squish). The record carries the eye the draw actually
                // rendered; FIFO order keeps it aligned with this present.
                // slot_mismatch above now just tracks the parity model's
                // drift as a diagnostic.
                p.afr_left_eye = (rec_eye == 0);

                flat3d->pair_second_fifo.pop_front();
                flat3d->pair_pop_count++;
                popped = true;

                // NOTE: no eye flip here. m_render_frame_count lags one
                // present, so its parity across a Hogwarts pair runs
                // A,B,B,A,A,B... — it already flips exactly once per pair and
                // mirrors the per-draw eye alternation (L,R,R,L,L,R...) on the
                // game thread, whose g_frame_count is one frame stale for the
                // same reason. An extra flip on the pair-second present slots
                // both halves into the SAME eye again (depth squish).
            } else {
                if (new_engine_frame) {
                    flat3d->pair_empty_count++;
                }

                // No record for this present (menus / non-stereo scenes push
                // nothing): keep ALTERNATING from the last measured eye
                // rather than falling back to frame parity — the parity phase
                // is arbitrary and differs between counter regimes, which
                // surfaced as the eyes swapping between the main menu and
                // gameplay (user had to toggle Eye Swap per context).
                if (s_prev_pop_eye >= 0) {
                    const int guessed = s_prev_pop_eye ^ 1;
                    s_prev_pop_eye = guessed;
                    p.afr_left_eye = (guessed == 0);
                }
            }

            // Frame generation evidence: pair_second is proven only when it came
            // from a popped record; any record ever lost (dropped above, or
            // cleared on a push-side overflow) moves the serial.
            p.afr_pair_record_valid = popped;
            p.afr_pair_drop_serial = s_rec_drop_serial + flat3d->pair_overflow_count;

            // Visible world-update pacing: the screen only changes on presents
            // that publish (pair_second true with a fresh engine frame). Their
            // rate is the effective world framerate the user perceives —
            // HALF the draw rate under synced sequential — and their max gap
            // exposes pacing hitches the averages hide.
            static uint32_t s_publish_count = 0;
            static double s_max_gap_ms = 0.0;
            static auto s_last_publish = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();

            if (pair_second && (popped || new_engine_frame)) {
                if (s_last_publish.time_since_epoch().count() != 0) {
                    const auto gap_ms = std::chrono::duration<double, std::milli>(now - s_last_publish).count();
                    s_max_gap_ms = std::max(s_max_gap_ms, gap_ms);
                }
                s_last_publish = now;
                s_publish_count++;
            }

            // Compact 5s diagnostic so a log tells us what the detector sees:
            // pushes (eye draws), match rate (should be ~50% while the camera
            // moves, ~100% static), pops vs empty (draw->present correspondence),
            // world-updates/s + worst visible gap (perceived smoothness).
            static auto s_last_diag = std::chrono::steady_clock::now();
            if (now - s_last_diag >= std::chrono::seconds(5)) {
                const auto window_s = std::chrono::duration<double>(now - s_last_diag).count();
                s_last_diag = now;
                spdlog::info("[Flat3D][sync-pair] pushes={} matches={} pops={} empty={} fifo={} world_ups={:.1f}/s max_gap={:.0f}ms same_eye_pairs={} stalls={} slot_mismatch={} drops={} forced_agree={}/{}",
                    flat3d->pair_push_count, flat3d->pair_match_count,
                    flat3d->pair_pop_count, flat3d->pair_empty_count,
                    flat3d->pair_second_fifo.size(),
                    window_s > 0.0 ? (double)s_publish_count / window_s : 0.0,
                    s_max_gap_ms,
                    s_same_eye_pairs,
                    flat3d->pair_stall_count.exchange(0, std::memory_order_relaxed),
                    s_slot_mismatch,
                    s_rec_dropped,
                    s_forced_agree, s_forced_total);
                s_same_eye_pairs = 0;
                s_slot_mismatch = 0;
                s_rec_dropped = 0;
                s_forced_agree = 0;
                s_forced_total = 0;
                flat3d->pair_push_count = 0;
                flat3d->pair_match_count = 0;
                flat3d->pair_pop_count = 0;
                flat3d->pair_empty_count = 0;
                s_publish_count = 0;
                s_max_gap_ms = 0.0;
            }
        } else if (p.afr_frame && flat3d_framegen_wants_afr_eye_records()) {
            // Plain AFR with frame generation requested: the view-offset hook
            // pushes one record per eye draw (same FIFO, same frame key as the
            // Synced pair lock). The eye of this present comes from the record,
            // never from frame parity ("never lock without evidence"); a frame
            // with no record, or with records of BOTH eyes (an eye drawn twice
            // in one frame), is no evidence and frame generation shows the real
            // pair. Without a record the slot stays the parity guess, exactly
            // as without frame generation.
            //   new_engine_frame is redefined for this cadence: a present is a
            //   draw-less re-present only when it shows the SAME presenting
            //   frame as the previous present (a frame with a record is always
            //   fresh). The render-thread latch alone cannot tell a re-present
            //   from the first present of a frame begun before the last one.
            static uint32_t s_afr_last_presenting = 0;
            static bool s_afr_have_presenting = false;
            static uint32_t s_afr_rec_frame = 0;
            static int s_afr_rec_eye = -1;
            static uint32_t s_afr_pops = 0;
            static uint32_t s_afr_missing = 0;
            static uint32_t s_afr_ambiguous = 0;
            static uint32_t s_afr_dups = 0;
            static uint32_t s_afr_dropped = 0;
            static uint32_t s_afr_slot_mismatch = 0;
            static auto s_afr_last_diag = std::chrono::steady_clock::now();

            const uint32_t presenting_frame = (uint32_t)m_render_frame_count;
            const bool same_presenting = s_afr_have_presenting && presenting_frame == s_afr_last_presenting;
            s_afr_last_presenting = presenting_frame;
            s_afr_have_presenting = true;
            while (!flat3d->pair_second_fifo.empty() &&
                   (int32_t)(flat3d->pair_second_fifo.front().frame - presenting_frame) < 0) {
                flat3d->pair_second_fifo.pop_front();
                ++s_afr_dropped;
            }

            int rec_eye = -1;
            bool ambiguous = false;
            while (!flat3d->pair_second_fifo.empty() && flat3d->pair_second_fifo.front().frame == presenting_frame) {
                const int eye = (flat3d->pair_second_fifo.front().flags >> 1) & 1;
                if (rec_eye < 0) {
                    rec_eye = eye;
                } else if (eye != rec_eye) {
                    ambiguous = true;
                } else {
                    ++s_afr_dups;
                }
                flat3d->pair_second_fifo.pop_front();
            }

            if (rec_eye >= 0 && !ambiguous) {
                ++s_afr_pops;
                if (rec_eye != (p.afr_left_eye ? 0 : 1)) {
                    ++s_afr_slot_mismatch; // parity model drift (diagnostic)
                }
                p.afr_left_eye = rec_eye == 0;
                p.afr_pair_record_valid = true;
                p.new_engine_frame = true;
                s_afr_rec_frame = presenting_frame;
                s_afr_rec_eye = rec_eye;
            } else if (rec_eye < 0 && s_afr_rec_eye >= 0 && s_afr_rec_frame == presenting_frame) {
                // Draw-less re-present of the frame the last record described:
                // the same slot (the scheduler repeats the shown pair).
                p.afr_left_eye = s_afr_rec_eye == 0;
                p.afr_pair_record_valid = true;
                p.new_engine_frame = false;
            } else {
                p.new_engine_frame = !same_presenting;
                if (ambiguous) {
                    ++s_afr_ambiguous;
                } else if (!same_presenting) {
                    ++s_afr_missing;
                }
                s_afr_rec_eye = -1;
            }

            const auto now = std::chrono::steady_clock::now();
            if (now - s_afr_last_diag >= std::chrono::seconds(5)) {
                s_afr_last_diag = now;
                spdlog::info("[Flat3D][afr-eye] pushes={} pops={} missing={} ambiguous={} dups={} drops={} "
                             "slot_mismatch={} fifo={}",
                             flat3d->pair_push_count, s_afr_pops, s_afr_missing, s_afr_ambiguous, s_afr_dups,
                             s_afr_dropped, s_afr_slot_mismatch, flat3d->pair_second_fifo.size());
                flat3d->pair_push_count = 0;
                flat3d->pair_match_count = 0;
                s_afr_pops = s_afr_missing = s_afr_ambiguous = s_afr_dups = s_afr_dropped = s_afr_slot_mismatch = 0;
            }
        } else if (!p.afr_frame && flat3d_framegen_wants_native_eye_records()) {
            // Native Stereo with frame generation requested: the view-offset hook
            // pushes one draw record per eye per frame (deduplicated), keyed by
            // the same clock as the pair lock. A present is scene-fresh only on
            // an engine-frame change, and it is proven only by the records of
            // BOTH eyes for its presenting frame; records are consumed only on
            // such a change, so a present-only present (the engine skipped this
            // tick / draw) can never eat the next frame's records. Records older
            // than the presenting frame are dropped and move the drop serial.
            static uint32_t s_native_drop_serial = 0; // never reset
            static uint32_t s_native_fresh = 0;
            static uint32_t s_native_po = 0;
            static uint32_t s_native_proven = 0;
            static uint32_t s_native_one_eye = 0;
            static uint32_t s_native_missing = 0;
            static uint32_t s_native_early = 0;
            static uint32_t s_native_dropped = 0;
            static uint32_t s_native_late = 0;
            static uint32_t s_native_consumed = 0;
            static bool s_native_have_consumed = false;
            static auto s_native_last_diag = std::chrono::steady_clock::now();

            const uint32_t presenting_frame = (uint32_t)m_render_frame_count;
            uint8_t eyes = 0;
            if (new_engine_frame) {
                while (!flat3d->pair_second_fifo.empty() &&
                       (int32_t)(flat3d->pair_second_fifo.front().frame - presenting_frame) < 0) {
                    // A late repeat of a frame already consumed (a view offset
                    // computed again after its present) loses nothing.
                    if (s_native_have_consumed && flat3d->pair_second_fifo.front().frame == s_native_consumed) {
                        ++s_native_late;
                    } else {
                        ++s_native_dropped;
                        ++s_native_drop_serial;
                    }
                    flat3d->pair_second_fifo.pop_front();
                }
                while (!flat3d->pair_second_fifo.empty() && flat3d->pair_second_fifo.front().frame == presenting_frame) {
                    eyes |= (uint8_t)(1u << ((flat3d->pair_second_fifo.front().flags >> 1) & 1u));
                    flat3d->pair_second_fifo.pop_front();
                }
                if (eyes != 0) {
                    s_native_consumed = presenting_frame;
                    s_native_have_consumed = true;
                }
                ++s_native_fresh;
                if (eyes == 0b11u) {
                    ++s_native_proven;
                } else if (eyes != 0) {
                    ++s_native_one_eye;
                } else {
                    ++s_native_missing;
                }
            } else {
                ++s_native_po;
                // Diagnostic only: records of this presenting frame already waiting
                // on a present-only present (the game thread is one draw ahead).
                if (!flat3d->pair_second_fifo.empty() && flat3d->pair_second_fifo.front().frame == presenting_frame) {
                    ++s_native_early;
                }
            }
            p.afr_pair_record_valid = eyes == 0b11u;
            p.afr_pair_drop_serial = s_native_drop_serial + flat3d->pair_overflow_count;

            const auto now = std::chrono::steady_clock::now();
            if (now - s_native_last_diag >= std::chrono::seconds(5)) {
                s_native_last_diag = now;
                spdlog::info("[Flat3D][native-eye] pushes={} fresh={} proven={} one_eye={} missing={} present_only={} "
                             "early={} drops={} late={} fifo={}",
                             flat3d->pair_push_count, s_native_fresh, s_native_proven, s_native_one_eye,
                             s_native_missing, s_native_po, s_native_early, s_native_dropped, s_native_late,
                             flat3d->pair_second_fifo.size());
                flat3d->pair_push_count = 0;
                flat3d->pair_match_count = 0;
                s_native_fresh = s_native_po = s_native_proven = s_native_one_eye = s_native_missing = 0;
                s_native_early = s_native_dropped = s_native_late = 0;
            }
        } else if (!flat3d->pair_second_fifo.empty()) {
            flat3d->pair_second_fifo.clear(); // mode switched: drop stale records
        }
    }
    p.afr_pair_second = pair_second;
    p.native_stereo_layout = is_native_stereo_fix_enabled();
    // SDR white inside an HDR space: the Windows SDR content brightness (Auto),
    // else the slider. Only the HDR conversions read it; SDR into SDR never does.
    p.paper_white_nits = vrmod::flat3d::hdr::paper_white_nits(
        m_flat3d_hdr_paper_white_auto->value(), vrmod::flat3d::Flat3DDisplayHdr::get().info().sdr_white_nits,
        m_flat3d_hdr_paper_white->value());

    // Frame generation cadence probe (debug toggle, Flat3D + Native Stereo): the
    // game thread skips every other engine tick or viewport draw with no forced
    // redraw (FFakeStereoRenderingHook); this side counts what reaches Present.
    // presents ~= draws + skipped means a skipped tick/draw still presents (the
    // present-only frame frame generation needs); fresh = presents carrying a
    // new engine frame.
    if (flat3d != nullptr) {
        static bool s_probe_was_active = false;
        static uint32_t s_probe_presents = 0;
        static uint32_t s_probe_fresh = 0;
        static auto s_probe_last_diag = std::chrono::steady_clock::now();
        const bool probe = is_flat3d_framegen_probe_active();
        const char* probe_method =
            get_synced_sequential_method() == SyncedSequentialMethod::SKIP_DRAW ? "skip-draw" : "skip-tick";

        if (probe != s_probe_was_active) {
            s_probe_was_active = probe;
            s_probe_presents = 0;
            s_probe_fresh = 0;
            s_probe_last_diag = std::chrono::steady_clock::now();
            flat3d->fg_probe_draws.store(0, std::memory_order_relaxed);
            flat3d->fg_probe_skips.store(0, std::memory_order_relaxed);

            if (probe) {
                spdlog::info("[Flat3D][framegen-probe] on ({})", probe_method);
            } else {
                spdlog::info("[Flat3D][framegen-probe] off");
            }
        }

        if (probe) {
            ++s_probe_presents;
            if (p.new_engine_frame) {
                ++s_probe_fresh;
            }

            const auto now = std::chrono::steady_clock::now();
            if (now - s_probe_last_diag >= std::chrono::seconds(5)) {
                s_probe_last_diag = now;
                spdlog::info("[Flat3D][framegen-probe] presents={} fresh={} skipped={} draws={} method={}",
                             s_probe_presents, s_probe_fresh,
                             flat3d->fg_probe_skips.exchange(0, std::memory_order_relaxed),
                             flat3d->fg_probe_draws.exchange(0, std::memory_order_relaxed), probe_method);
                s_probe_presents = 0;
                s_probe_fresh = 0;
            }
        }
    }

    // Native frame generation: does a skipped tick / draw still present? The
    // game thread counts the normal draws and the skips it executed while the
    // skip ran (FFakeStereoRenderingHook); this side counts the presents. Judged
    // per 2 s window that the skip ran throughout (SkipPresentMonitor): a game
    // whose skips do not present is latched off for the session (no present-only
    // frame, so frame generation could only halve the frame rate), with the
    // status "This game does not present on skipped frames - use Synced
    // Sequential or AFR". No other pacing takes over.
    if (flat3d != nullptr && flat3d_framegen_wants_native_eye_records()) {
        static vrmod::flat3d::framegen::SkipPresentMonitor s_monitor{};
        static bool s_skipping = false;
        static uint32_t s_presents = 0;
        static auto s_window_start = std::chrono::steady_clock::now();
        static auto s_last_verdict = vrmod::flat3d::framegen::SkipVerdict::MEASURING;
        const bool skipping = flat3d_framegen_native_skip_wanted();
        const auto now = std::chrono::steady_clock::now();

        if (skipping != s_skipping) {
            s_skipping = skipping;
            s_presents = 0;
            s_window_start = now;
            flat3d->fg_native_draws.store(0, std::memory_order_relaxed);
            flat3d->fg_native_skips.store(0, std::memory_order_relaxed);
            if (!skipping) {
                s_monitor.interrupt();
            }
        }

        if (skipping) {
            ++s_presents;
            if (now - s_window_start >= std::chrono::seconds(2)) {
                const auto draws = flat3d->fg_native_draws.exchange(0, std::memory_order_relaxed);
                const auto skips = flat3d->fg_native_skips.exchange(0, std::memory_order_relaxed);
                const auto verdict = s_monitor.on_window(s_presents, draws, skips);
                spdlog::info("[Flat3D][native-skip] presents={} draws={} skipped={} method={} verdict={}", s_presents,
                             draws, skips,
                             get_synced_sequential_method() == SyncedSequentialMethod::SKIP_DRAW ? "skip-draw"
                                                                                                 : "skip-tick",
                             verdict == vrmod::flat3d::framegen::SkipVerdict::NO_PRESENT ? "no-present"
                             : verdict == vrmod::flat3d::framegen::SkipVerdict::PRESENTS ? "presents"
                                                                                         : "measuring");
                if (verdict != s_last_verdict) {
                    s_last_verdict = verdict;
                    if (verdict == vrmod::flat3d::framegen::SkipVerdict::NO_PRESENT) {
                        m_fg_native_no_present.store(true, std::memory_order_release);
                        spdlog::warn("[Flat3D][framegen] Native frame generation off for this session: skipped "
                                     "frames do not present in this game (presents={} draws={} skipped={}) - use "
                                     "Synced Sequential or AFR",
                                     s_presents, draws, skips);
                    } else if (verdict == vrmod::flat3d::framegen::SkipVerdict::PRESENTS) {
                        spdlog::info("[Flat3D][framegen] native: skipped frames present in this game (presents={} "
                                     "draws={} skipped={})",
                                     s_presents, draws, skips);
                    }
                }
                s_presents = 0;
                s_window_start = now;
            }
        }
    }

    if (flat3d == nullptr || eye_w == 0) {
        return p;
    }

    const float w2m = m_world_to_meters != 0.0f ? m_world_to_meters : 100.0f;
    // The same clip-space separation the projection hook shears by.
    const float separation = flat3d->separation.load();
    const float conv_uu = std::max(flat3d->convergence_m.load() * w2m, 1e-3f);

    // Per-eye pixel displacement of world content at view depth z (matches
    // the shear+translation pair the world rendering uses, so a UI/crosshair
    // layer shifted by this lands at exactly depth z):
    //   px(z) = dir * separation * (conv/z - 1) * eye_w/2
    // with dir = +1 for the LEFT eye (negative for z > conv: the left image
    // moves left -> uncrossed disparity behind the screen). At z -> infinity
    // this is -separation * eye_w/2, i.e. half the background disparity per
    // eye, which is what `separation` means by definition.
    const auto shift_px_at = [&](float z_uu) {
        const float ratio = z_uu > 0.0f ? (conv_uu / z_uu) : 0.0f; // invalid -> infinity
        return separation * (ratio - 1.0f) * ((float)eye_w * 0.5f);
    };

    // Symmetric-projection compat (the Compatibility page's Horizontal
    // Projection = Symmetrical — same setting the HMD paths honor): the
    // projection has NO shear, so the whole scene renders converged at
    // infinity; the compositor shifts each eye's image by the
    // shear-equivalent constant (px(inf)) to restore the screen plane at
    // `convergence`, with a mild zoom to cover the shifted edge. Overlays are
    // drawn into the eyes BEFORE that shift, so their own shift must be
    // relative (px(z) - px(inf)).
    const bool symmetric =
        get_horizontal_projection_override() == HORIZONTAL_PROJECTION_OVERRIDE::HORIZONTAL_SYMMETRIC;
    float overlay_shift_bias = 0.0f;

    if (symmetric) {
        p.scene_shift_px = shift_px_at(0.0f); // z -> infinity term only
        p.scene_scale = ((float)eye_w + 2.0f * std::fabs(p.scene_shift_px)) / (float)eye_w;
        overlay_shift_bias = p.scene_shift_px;
    }

    // GUI layer at the single depth slider's distance. Overlays are drawn
    // into the eyes BEFORE the symmetric-mode crop map, which scales offsets
    // by scene_scale and adds scene_shift — invert both for the final shift.
    const auto overlay_shift_at = [&](float z_uu) {
        return (shift_px_at(z_uu) - overlay_shift_bias) / p.scene_scale;
    };

    p.ui_enabled = m_enable_gui->value();
    // [legacy-afw] UI_InvertAlpha is a bool toggle on the AFW base, not the 0..1
    // float slider the joeyhodge fork uses; map it onto the same range.
    p.ui_invert_alpha = get_overlay_component().should_invert_ui_alpha() ? 1.0f : 0.0f;

    // The UI's FINAL on-screen shift (after the crop map) is px(z_ui); the
    // drawn shift/scale are pre-divided by scene_scale so the crop map's
    // zoom lands them exactly. GUI/menu depth is a MULTIPLE of the
    // (effective) convergence: at 1.0 the overlay sits exactly on the screen
    // plane (zero shift at any convergence, manual or auto).
    //
    // Auto-scale FITS rather than covers: the overlay is scaled DOWN
    // HORIZONTALLY by (1 - 2|shift|) so the shifted image stays entirely on
    // screen in BOTH eyes — no content is ever pushed off screen (a
    // cover-zoom loses 2|shift| of the UI on one side per eye). Horizontal
    // only: the depth shift is horizontal, and a vertical shrink would just
    // letterbox fullscreen UIs (the compositors keep vertical identity).
    // The vacated edge strips show the scene in one eye only, which reads
    // as a thin border at the overlay's depth; the slight anamorphic
    // squeeze is imperceptible at sane depth offsets.
    const auto overlay_fit_scale = [&](float final_shift_px) {
        const float fit = ((float)eye_w - 2.0f * std::fabs(final_shift_px)) / (float)eye_w;
        return std::max(fit, 0.25f) / p.scene_scale;
    };

    const float ui_final_shift_px = shift_px_at(m_flat3d_gui_depth->value() * conv_uu);
    p.ui_shift_px = (ui_final_shift_px - overlay_shift_bias) / p.scene_scale;
    p.ui_scale = overlay_fit_scale(ui_final_shift_px);

    // UEVR's own menu layer — same depth-shift + auto-scale treatment.
    const float menu_final_shift_px = shift_px_at(m_flat3d_menu_depth->value() * conv_uu);
    p.menu_shift_px = (menu_final_shift_px - overlay_shift_bias) / p.scene_scale;
    p.menu_scale = overlay_fit_scale(menu_final_shift_px);

    // Depth-aware GUI elements (HUD depth, crosshair, geometry cursor) fall back
    // to flat while a full-screen UI is up — depth-warping or region-shifting a
    // fullscreen GUI reads as corruption. Detect that cursor-independently: the
    // game being paused (controller-driven pause menus), OR the redirected UI
    // covering most of the screen (cursorless map/inventory/menu). Coverage is
    // hysteretic so it doesn't chatter around the threshold. A mouse cursor alone
    // no longer flattens anything — the stereo cursor handles it, so HUD depth
    // stays live during cursor-driven gameplay.
    const float cov_enter = m_flat3d_fullscreen_coverage->value() / 100.0f;
    static bool s_cov_fullscreen = false;
    if (cov_enter <= 0.0f) {
        s_cov_fullscreen = false;
    } else {
        const float coverage = flat3d->ui_coverage.load();
        if (coverage >= cov_enter) {
            s_cov_fullscreen = true;
        } else if (coverage < cov_enter - 0.08f) {
            s_cov_fullscreen = false;
        }
    }

    const bool in_menus = flat3d->game_paused.load() || s_cov_fullscreen;

    // Stereo cursor (None / GUI Depth / Geometry): whenever the game wants a
    // mouse cursor, draw a per-eye arrow at the OS cursor position (the hardware
    // cursor is suppressed in on_message). Geometry mode lands it on the scene
    // surface under the tip, but flattens to GUI depth while a full-screen UI is
    // up (same rule as the other depth elements).
    // On a packed-native output "None" acts as GUI Depth: the system cursor
    // would show in one eye's slice only (flat3d_effective_cursor_mode).
    const int32_t cursor_mode = flat3d_effective_cursor_mode(); // 0 None, 1 GUI, 2 Geometry
    p.cursor_size_px = (float)m_flat3d_cursor_size->value();

    if (cursor_mode != 0 && flat3d->game_wants_cursor.load()) {
        POINT pt{};
        RECT client{};
        const auto wnd = g_framework->get_window();

        // Divide by the SPOOFED (perceived) client size so the cursor maps over
        // the same logical space the game lays its UI / hit-testing in. Under
        // Native Render + Upscale the engine perceives a one-eye client, so its
        // clickable UI lives in the physical left half (full SbS) or the top
        // eye's rows (frame packed); mapping the pointer over that perceived
        // size makes the drawn cursor span the full eye and line up with where
        // clicks register (a real 3840 divisor only reached the left half of
        // the eye). Plain GetClientRect == real size when the spoof is off
        // (16:9), so this is a no-op there.
        if (wnd != nullptr && GetCursorPos(&pt) && ScreenToClient(wnd, &pt) &&
            GetClientRect(wnd, &client) && client.right > 0 && client.bottom > 0) {
            const float cu = (float)pt.x / (float)client.right;
            const float cv = (float)pt.y / (float)client.bottom;

            if (cu >= 0.0f && cu <= 1.0f && cv >= 0.0f && cv <= 1.0f) {
                p.cursor_enabled = true;
                p.cursor_uv[0] = cu;
                p.cursor_uv[1] = cv;
                p.cursor_depth_mode = (cursor_mode == 2 && !in_menus) ? 1 : 0;
            }
        }
    }

    p.hud_depth_mode = in_menus ? 0 : m_flat3d_hud_depth_mode->value();
    p.hud_k_px = separation * conv_uu * 0.5f * (float)eye_w; // px per (1/z - 1/conv)
    p.hud_inv_conv_uu = 1.0f / conv_uu;
    p.hud_nearz_uu = flat3d->game_nearz.load();
    p.hud_marker_radius = m_flat3d_hud_marker_radius->value();
    p.ui_color_gate = m_flat3d_ui_color_gate->value();

    // Predicted screen flow of world-anchored UI from the camera rotation:
    // yaw moves it horizontally, pitch vertically (markers track both).
    if (p.hud_depth_mode == 1) {
        const float tan_half_v = std::max(flat3d->game_tan_half_v.load(), 1e-3f);
        const float safe_tan_h = std::max(flat3d->game_tan_half_h.load(), 1e-3f);

        p.hud_flow_du = -flat3d->cam_dyaw.load() / (2.0f * safe_tan_h);
        p.hud_flow_dv = flat3d->cam_dpitch.load() / (2.0f * tan_half_v);

        const float mag = std::sqrt(p.hud_flow_du * p.hud_flow_du + p.hud_flow_dv * p.hud_flow_dv);
        // Too small = below tile-noise floor, too big = aliased match.
        p.hud_flow_valid = mag > 0.0015f && mag < 0.06f;

        // Coarse locomotion signal: lateral camera translation slides world
        // markers across the screen via parallax even with no look-rotation.
        // The shader treats "moved while translating" as world-evidence rather
        // than modelling the (depth-dependent) parallax vector per pixel.
        //
        // Normalised at a fixed ONE METRE reference depth, NOT at the
        // convergence distance. Convergence is a stereo comfort setting and has
        // nothing to do with how far away the scene is, but dividing by it made
        // a further screen plane silently raise the bar for translation
        // evidence in proportion - at 10m convergence you needed ~1.8 m/s of
        // lateral movement instead of ~0.18 m/s, so world-anchored icons
        // stopped being classified as world during ordinary movement and fell
        // back to flat HUD depth. That was invisible while convergence topped
        // out at 5m and became obvious once it could reach 25m.
        //
        // 1m reproduces the previous behaviour exactly at the default 1m
        // convergence, so existing HUDTransFloor tuning carries over unchanged.
        const float ref_z_uu = std::max(w2m, 1.0f);
        const float trans_mag = flat3d->cam_dtrans_lat.load()
                                / ref_z_uu / (2.0f * safe_tan_h);
        p.hud_translating = trans_mag > m_flat3d_hud_trans_floor->value() && trans_mag < 0.5f;
        p.hud_debug = m_flat3d_hud_debug->value();
        p.hud_icon_radius = m_flat3d_hud_icon_radius->value();
        p.hud_stem_reach = m_flat3d_hud_stem_reach->value();

        // Mode-1 false-positive rejection tuning (see the classify shader).
        p.hud_trans_gate = m_flat3d_hud_trans_gate->value();
        p.hud_rot_gate = m_flat3d_hud_rot_gate->value();

        const bool occ_on = m_flat3d_hud_occlude_panels->value();
        p.hud_occ_gate = occ_on ? m_flat3d_hud_occ_gate->value() : 2.0f; // >1 disables permanent-panel suppression
        p.hud_halo_tiles = occ_on ? m_flat3d_hud_panel_halo->value() : 0;
        p.hud_occ_safe_hw = m_flat3d_hud_occ_safe_hw->value();
        p.hud_occ_safe_hh = m_flat3d_hud_occ_safe_hh->value();

        p.hud_fill_radius = (float)m_flat3d_hud_fill_radius->value();
        p.hud_fill_gate = m_flat3d_hud_reject_fills->value()
                              ? m_flat3d_hud_fill_gate->value()
                              : 2.0f; // >1 disables the areal-fill reject

        int ec = 0;
        for (int e = 0; e < 4; ++e) {
            const float hw = m_flat3d_hud_excl_hw[e]->value();
            const float hh = m_flat3d_hud_excl_hh[e]->value();
            if (hw > 0.0f && hh > 0.0f) {
                p.hud_excl[ec][0] = m_flat3d_hud_excl_cx[e]->value();
                p.hud_excl[ec][1] = m_flat3d_hud_excl_cy[e]->value();
                p.hud_excl[ec][2] = hw;
                p.hud_excl[ec][3] = hh;
                ++ec;
            }
        }
        p.hud_excl_count = ec;
    }

    if (p.hud_depth_mode == 2) {
        std::scoped_lock anchors_lock{flat3d->anchors_mtx};
        p.anchor_count = (uint32_t)std::min<size_t>(flat3d->anchors_published.size(),
                                                    vrmod::flat3d::Flat3DFrameParams::kMaxHudAnchors);
        for (uint32_t i = 0; i < p.anchor_count; ++i) {
            p.anchors[i][0] = flat3d->anchors_published[i][0];
            p.anchors[i][1] = flat3d->anchors_published[i][1];
            p.anchors[i][2] = flat3d->anchors_published[i][2];
        }
    }

    // Crosshair is activated by default unless key/mouse-activated is enabled.
    // The default is applied locally, never written into the latched state:
    // latching true here meant switching Off -> Hold/Toggle mid-game started
    // with the crosshair already on (Hold stayed on until the first release,
    // Toggle's first press turned it off).
    const bool crosshair_gated = m_flat3d_crosshair_key_activated->value() != 0 ||
                                 m_flat3d_crosshair_mouse_activated->value() != 0;
    if (crosshair_gated && !g_framework->is_drawing_ui()) { // Skip when ui menu is opened.
        // Check crosshair key.
        switch (m_flat3d_crosshair_key_activated->value()) {
        case 1:
            // Change crosshair depth state when the key is hold down or release.
            if (m_flat3d_crosshair_key_down != m_flat3d_crosshair_key->is_key_down()) {
                m_flat3d_crosshair_key_down = m_flat3d_crosshair_key->is_key_down();
                m_flat3d_crosshair_activated = m_flat3d_crosshair_key_down;
            }
            break;
        case 2:
            // Toggle crosshair depth state when the key is pressed.
            if (m_flat3d_crosshair_key->is_key_down_once()) {
                m_flat3d_crosshair_activated = !m_flat3d_crosshair_activated;
            }
            break;
        }

        // Check crosshair mouse button.
        if (m_flat3d_crosshair_mouse_activated->value()) {
            SHORT state = 0;
            switch (m_flat3d_crosshair_mouse_button->value()) {
            case 0:
                state = GetAsyncKeyState(VK_RBUTTON);
                break;
            case 1:
                state = GetAsyncKeyState(VK_MBUTTON);
                break;
            case 2:
                state = GetAsyncKeyState(VK_LBUTTON);
                break;
            }
            const bool mouse_button_down = (state < 0);
            switch (m_flat3d_crosshair_mouse_activated->value()) {
            case 1:
                // Change crosshair depth state when the mouse button is hold down or release.
                if (m_flat3d_crosshair_mouse_button_down != mouse_button_down) {
                    m_flat3d_crosshair_mouse_button_down = mouse_button_down;
                    m_flat3d_crosshair_activated = mouse_button_down;
                }
                break;
            case 2:
                // Toggle crosshair depth state when the mouse button is pressed.
                if (m_flat3d_crosshair_mouse_button_down != mouse_button_down) {
                    m_flat3d_crosshair_mouse_button_down = mouse_button_down;
                    if (mouse_button_down) {
                        m_flat3d_crosshair_activated = !m_flat3d_crosshair_activated;
                    }
                }
                break;
            }
        }
    }

    // Crosshair at the aimed depth (adaptive) or the static depth. Suppressed
    // while the game shows a mouse cursor — the region extraction/laser sits
    // in the middle of menu GUIs otherwise.
    const bool crosshair_activated = !crosshair_gated || m_flat3d_crosshair_activated;
    p.crosshair_mode = (!crosshair_activated || in_menus) ? 0 : (uint32_t)m_flat3d_crosshair_mode->value();

    if (p.crosshair_mode != 0) {
        float z_uu = -1.0f;

        if (m_flat3d_crosshair_adaptive->value()) {
            z_uu = flat3d->center_depth_uu.load();
        }

        if (z_uu <= 0.0f) {
            z_uu = m_flat3d_crosshair_static_depth->value() * w2m;
        }

        p.crosshair_shift_px = overlay_shift_at(z_uu);
        p.crosshair_region_radius = m_flat3d_crosshair_region_radius->value();
        p.crosshair_region_center_y = m_flat3d_crosshair_region_center_y->value();
        p.crosshair_size_px = (float)m_flat3d_crosshair_size->value();
        p.crosshair_color_argb = (uint32_t)m_flat3d_crosshair_color->value();
    }

    // Depth readback wanted while either consumer is active.
    p.want_depth = (m_flat3d_crosshair_mode->value() != 0 && !in_menus && m_flat3d_crosshair_adaptive->value())
                 || m_flat3d_autoconv_enabled->value()
                 || cursor_mode == 2; // geometry cursor needs SceneDepthZ

    // Ghost reduction (SDR only; the shader gates on colorspace).
    p.ghost_contrast = m_flat3d_ghost_contrast->value();
    p.ghost_lift = m_flat3d_ghost_lift->value();
    // Clamped here because a hand-edited config bypasses the slider ranges.
    p.leia_act_mode = std::clamp(m_flat3d_leia_act_mode->value(), 0, 3) - 1;
    p.leia_act_strength = std::clamp(m_flat3d_leia_act_strength->value(), 0.0f, 3.0f);
    p.leia_act_contrast = std::clamp(m_flat3d_leia_act_contrast->value(), 0.5f, 1.0f);
    // LeiaSR HDR weave (experimental): the level 1.0 stands for in the weave.
    // The compositors use it only with HDR eyes and an HDR backbuffer.
    if (p.mode == (int32_t)vrmod::flat3d::Flat3DOutputMode::LEIA_SR) {
        const auto display = vrmod::flat3d::Flat3DDisplayHdr::get().info();
        p.leia_hdr_peak_nits = vrmod::flat3d::hdr::leia_weave_peak_nits(display.valid, display.max_nits);
    }

    return p;
}

// Held-repeat hotkeys, polled while flat3d is active. Rates are per SECOND,
// not per frame, so a 144Hz title does not sweep five times faster than a 30fps
// one - the steps used to be per-frame and did exactly that.
//
//   Ctrl+F3 / Ctrl+F4  = separation -/+ 0.03 per second (linear)
//   Ctrl+F5 / Ctrl+F6  = convergence x/ e^0.6 per second (proportional)
//
// Separation stays linear: its range is narrow (0..0.15) and a constant rate
// crosses it in 5s. Convergence spans three orders of magnitude (0.001..25m),
// where no single linear step works - fine enough to tune around 1m means well
// over a minute to reach 25m, and fast enough to cross the range means blowing
// straight through the useful 0.5-3m band. A constant RELATIVE rate fixes both:
// ~13s end to end, while still moving only ~0.01m per frame at 1m.
//
// These were originally chosen to match VRto3D's, but both have since diverged:
// separation changed units with the clip-space parameterization, and convergence
// went proportional when its ceiling moved to 25m.
void VR::handle_flat3d_keybinds() {
    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;

    // Frame delta without a timer thread: this runs exactly once per frame, so
    // the wall time since the previous call IS the frame time. Clamped so the
    // first call, an alt-tab, or a load-hitch cannot jump the value in one step.
    static auto s_last_tick = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - s_last_tick).count(), 0.0f, 0.05f);
    s_last_tick = now;

    constexpr float kSeparationPerSec = 0.03f; // full 0..0.15 sweep in 5s
    constexpr float kConvergenceRate = 0.6f;   // e^0.6/s: 0.001..25m in ~17s

    const auto adjust_depth = [&](float dir) {
        auto& v = m_flat3d_separation->value();
        v = std::clamp(v + dir * kSeparationPerSec * dt, 0.0f, 0.15f);
    };
    // Multiplicative, so up and down are exact inverses (e^+k and e^-k) and
    // holding one then the other returns to where you started.
    const auto adjust_conv = [&](float dir) {
        auto& v = m_flat3d_convergence->value();
        v = std::clamp(v * std::exp(dir * kConvergenceRate * dt), 0.001f, 25.0f);
    };

    if (ctrl && (GetAsyncKeyState(VK_F3) & 0x8000)) {
        adjust_depth(-1.0f);
    }
    if (ctrl && (GetAsyncKeyState(VK_F4) & 0x8000)) {
        adjust_depth(1.0f);
    }
    if (ctrl && (GetAsyncKeyState(VK_F5) & 0x8000)) {
        adjust_conv(-1.0f);
    }
    if (ctrl && (GetAsyncKeyState(VK_F6) & 0x8000)) {
        adjust_conv(1.0f);
    }

    // 3D screenshot: fixed hotkey Ctrl+F12 (also a button in the menu header).
    {
        static bool s_ss_was_down = false;
        const bool ss_down = ctrl && (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
        if (ss_down && !s_ss_was_down) {
            request_flat3d_screenshot();
        }
        s_ss_was_down = ss_down;
    }

    // Convergence presets: one step per press (rising edge; ModKey debounces).
    if (m_flat3d_conv_cycle_key->is_key_down_once()) {
        cycle_flat3d_convergence();
    }
}

// Queues a 3D screenshot of the next composited stereo frame (Ctrl+F12 / the
// menu-header button).
void VR::request_flat3d_screenshot() {
    if (auto* f = get_flat3d_runtime()) {
        f->screenshot_requested.store(true);
    }
}

// Steps Convergence through the user's comma-separated list. Parsed on every
// press (it is a dozen floats at most) so edits in the text box take effect
// immediately. Starts from the entry equal to the current value, so the cycle
// is stable against the slider; from any other value it starts at the first
// entry. Each value is clamped to the slider's own range. Bad tokens are
// skipped: std::stof throws on garbage, and an uncaught throw here would take
// the game down (the ModValue::set std::stod crash was exactly that).
void VR::cycle_flat3d_convergence() {
    std::vector<float> values{};
    std::istringstream in{m_flat3d_conv_cycle_values->value()};
    std::string tok{};
    while (std::getline(in, tok, ',')) {
        try {
            size_t used = 0;
            const float v = std::stof(tok, &used);
            if (used > 0 && std::isfinite(v)) {
                values.push_back(std::clamp(v, 0.001f, 25.0f));
            }
        } catch (const std::exception&) {
            // not a number - skip it
        }
    }

    if (values.empty()) {
        return;
    }

    auto& conv = m_flat3d_convergence->value();
    size_t next = 0;
    for (size_t i = 0; i < values.size(); ++i) {
        if (std::fabs(values[i] - conv) <= std::max(1e-4f, conv * 1e-3f)) {
            next = (i + 1) % values.size();
            break;
        }
    }

    conv = values[next];
    spdlog::info("[Flat3D] Convergence cycle: {:.3f}m (entry {} of {})", conv, next + 1, values.size());
}

namespace {
// TextDisabled doesn't wrap — long hints get cut off at narrow menu widths.
void text_disabled_wrapped(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}
} // namespace

// The arming predicate. Reads option values, the render method and atomics the
// D3D12 side and the game-thread neutraliser publish, nothing that needs the
// engine: safe from the game thread and the present thread.
// The launcher's global overrides: Key=Value lines in frontend_overrides.txt in
// the folder above the game's profile folder. One key so far,
// Flat3D_OutputMode=<index>: the output mode for every profile while a PC is on
// another display than its profiles were set up for. Absent file or key, or a
// value out of range: no override. Never written to the profile.
void VR::load_flat3d_frontend_overrides() {
    int32_t over = -1;

    try {
        const auto path = Framework::get_persistent_dir().parent_path() / "frontend_overrides.txt";
        std::ifstream file{path};
        std::string line{};

        while (file.is_open() && std::getline(file, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) {
                continue;
            }

            const auto trim = [](std::string v) {
                const auto first = v.find_first_not_of(" \t\r\n");
                const auto last = v.find_last_not_of(" \t\r\n");
                return first == std::string::npos ? std::string{} : v.substr(first, last - first + 1);
            };

            if (trim(line.substr(0, eq)) != "Flat3D_OutputMode") {
                continue;
            }

            const auto value = trim(line.substr(eq + 1));
            int32_t parsed = -1;
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);

            if (ec == std::errc{} && end == value.data() + value.size() && parsed >= 0 &&
                parsed < (int32_t)s_flat3d_output_mode_names.size()) {
                over = parsed;
            }
        }
    } catch (...) {
        over = -1;
    }

    if (m_flat3d_output_mode_override.exchange(over, std::memory_order_relaxed) != over) {
        if (over >= 0) {
            spdlog::info("[Flat3D] Output mode overridden by the launcher: {} (the profile's own: {})",
                         s_flat3d_output_mode_names[over],
                         s_flat3d_output_mode_names[std::clamp<int32_t>(m_flat3d_output_mode->value(), 0,
                                                                        (int32_t)s_flat3d_output_mode_names.size() - 1)]);
        } else {
            spdlog::info("[Flat3D] Output mode override removed - back to the profile's own");
        }
    }
}

VR::Flat3DFrameGenBlock VR::flat3d_framegen_block() const {
    if (const auto block = flat3d_framegen_block_before_game(); block != FG_ARMED) {
        return block;
    }

    // The game's own frame generation, as the neutraliser left it: blocked only
    // while it is actually active (a Streamline swapchain alone is not a reason:
    // the present hook already presents on the inner swapchain).
    if (flat3d_game_framegen_cause() != GameFrameGenCause::NONE) {
        return FG_GAME_FRAMEGEN;
    }

    if (m_flat3d_framegen_screenshot.load(std::memory_order_relaxed)) {
        return FG_SCREENSHOT;
    }

    // Native cadence, measured at runtime: a game whose skipped ticks / draws do
    // not present has no present-only frame (session latch), and under the
    // Native Stereo Fix the eyes' depth must be obtainable (it is whenever the
    // right eye's depth, the source's depth at Present, is there).
    if (is_flat3d_framegen_native_cadence()) {
        if (m_fg_native_no_present.load(std::memory_order_acquire)) {
            return FG_NO_PRESENT_ON_SKIP;
        }
        if (is_native_stereo_fix_enabled()) {
            const auto nsf = (Flat3DNsfLeftDepth)m_fg_nsf_left_depth.load(std::memory_order_acquire);
            if (nsf != Flat3DNsfLeftDepth::CHECKING && nsf != Flat3DNsfLeftDepth::OK) {
                return FG_NSF_LEFT_DEPTH;
            }
        }
    }

    return FG_ARMED;
}

bool VR::flat3d_framegen_native_skip_wanted() const {
    return is_flat3d_framegen_native_cadence() && flat3d_framegen_block() == FG_ARMED &&
           m_d3d12.get_flat3d_framegen_native_ready();
}

VR::Flat3DFrameGenBlock VR::flat3d_framegen_block_before_game() const {
    if (!m_flat3d_framegen->value()) {
        return FG_OPTION_OFF;
    }

    if (!is_using_flat3d()) {
        return FG_NOT_FLAT3D;
    }

    if (!m_is_d3d12) {
        return FG_NOT_DX12;
    }

    switch (m_d3d12.get_flat3d_framegen_backend()) {
    case vrmod::flat3d::Flat3DCompositorD3D12::FrameGenBackend::UNTRIED:
        return FG_BACKEND_PENDING;
    case vrmod::flat3d::Flat3DCompositorD3D12::FrameGenBackend::FAILED:
        return FG_BACKEND_FAILED;
    default:
        break;
    }

    // Synced Sequential, plain Alternating/AFR, or Native Stereo (incl. the
    // Native Stereo Fix layout). AFW, including its warmup windows, stays off
    // (is_using_synchronized_afr() covers those windows too; they are not this
    // cadence).
    // Extreme Compatibility Mode (experimental there): every method renders one
    // eye per present straight into the real backbuffer, which the compositor
    // already reads as the eye source. Alternating keeps the AFR cadence;
    // Synced Sequential and Native (forced synced draws there) take the Synced
    // one. The HUD is part of that backbuffer, so it is interpolated with the
    // picture - there is no separate UI layer to bake onto a generated pair.
    switch (m_rendering_method->value()) {
    case RenderingMethod::SYNCHRONIZED:
    case RenderingMethod::ALTERNATING:
    case RenderingMethod::NATIVE_STEREO:
        break;
    case RenderingMethod::ALTERNATE_FRAMEWARP:
        return FG_METHOD_AFW;
    default:
        return FG_METHOD_NATIVE;
    }

    // The Native Stereo Fix arms with any depth source: every source holds the
    // right eye's depth at Present, and the left eye's is a copy of the first
    // scene pass where the source has one (DSV Observer split, DLSS Depth pair)
    // or else reprojected from the right eye's (flat3d_framegen_block measures
    // whether the right eye's depth is there: FG_NSF_LEFT_DEPTH).
    return FG_ARMED;
}

// The FSR frame generation runtime: one file for both backends, at the package root.
static constexpr const wchar_t* kFlat3DFrameGenProviderDll = L"amd_fidelityfx_framegeneration_dx12.dll";
static constexpr const char* kFlat3DFrameGenMissing =
    "Unavailable - amd_fidelityfx_framegeneration_dx12.dll is missing from the UU3D folder.";

// The folder our FSR frame generation runtime is loaded from: the backend's
// own, or the package root for a backend that sits in 'modern' without a copy
// (framegen::provider_dir_for - the runtime ships once for both backends).
static const std::wstring& flat3d_framegen_provider_dir() {
    static const std::wstring s_dir = [] {
        const auto dir = utility::get_module_directoryw(GetModuleHandleW(L"UEVRBackend.dll"));
        if (!dir.has_value()) {
            return std::wstring{};
        }
        return vrmod::flat3d::framegen::provider_dir_for(*dir, kFlat3DFrameGenProviderDll, [](const std::wstring& path) {
            return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
        });
    }();
    return s_dir;
}

std::string VR::flat3d_framegen_status_reason() const {
    // One short line each: this is the menu's status text (and the log's
    // "not armed" line; the details of a blocked case are in the log lines of
    // the code that measured it).
    switch (flat3d_framegen_block()) {
    case FG_ARMED:
        return {};
    case FG_OPTION_OFF:
        return g_framework->is_dx11() ? "Requires DX12." : "Off.";
    case FG_NOT_FLAT3D:
        return "3D Display mode is not active.";
    case FG_NOT_DX12:
        return "Requires DX12.";
    case FG_BACKEND_PENDING:
        return "Loading FSR...";
    case FG_BACKEND_FAILED: {
        auto backend = m_d3d12.get_flat3d_framegen_status().backend;
        if (backend.rfind("provider DLL not found", 0) == 0) {
            return kFlat3DFrameGenMissing;
        }
        return "Unavailable this session - " + backend;
    }
    case FG_METHOD_NATIVE:
        return "Not supported with this rendering method.";
    case FG_METHOD_AFW:
        return "Not available with AFW - use Alternating/AFR or Synchronized Sequential.";
    case FG_NO_PRESENT_ON_SKIP:
        return "Not possible with Native Stereo in this game - use Synchronized Sequential or AFR.";
    case FG_NSF_DEPTH_SOURCE: // no longer returned (any depth source arms)
        return "Off - Native Stereo Fix: no usable depth source.";
    case FG_NSF_LEFT_DEPTH: {
        const std::string count = std::to_string(m_fg_nsf_windows.load(std::memory_order_relaxed));
        switch ((Flat3DNsfLeftDepth)m_fg_nsf_left_depth.load(std::memory_order_relaxed)) {
        case Flat3DNsfLeftDepth::DSV_NO_CAPTURE:
            return "Off - DSV Observer found no scene depth. Try Depth Source = DLSS Depth or Engine Pool.";
        case Flat3DNsfLeftDepth::DSV_PREVIOUS_FRAME:
            return "Off - DSV Observer only has the previous frame's depth here. Try Depth Source = DLSS Depth or "
                   "Engine Pool.";
        case Flat3DNsfLeftDepth::DSV_WINDOWS:
            return "Off - DSV Observer cannot tell the two eyes' depth apart here (" + count +
                   " depth passes per frame). Try Depth Source = DLSS Depth or Engine Pool.";
        case Flat3DNsfLeftDepth::DSV_STALE:
            return "Off - DSV Observer stopped capturing depth. Try Depth Source = DLSS Depth or Engine Pool if this "
                   "stays.";
        case Flat3DNsfLeftDepth::DLSS_NO_INPUT:
            return "Off - Depth Source = DLSS Depth needs DLSS on in the game. Or use Engine Pool.";
        case Flat3DNsfLeftDepth::DLSS_STALE:
            return "Waiting for DLSS to run (menu or loading screen?).";
        case Flat3DNsfLeftDepth::DLSS_ONE_PASS:
            return "Off - DLSS runs for one eye only in this game (" + count +
                   " per frame). Use Depth Source = Engine Pool.";
        case Flat3DNsfLeftDepth::POOL_MISSING:
            return "Off - Engine Pool found no scene depth. Try Depth Source = DLSS Depth or DSV Observer.";
        case Flat3DNsfLeftDepth::PER_DRAW_MISSING:
            return "Off - Per-Draw Capture has no scene depth. Use Depth Source = Engine Pool or DLSS Depth.";
        default:
            return "Off - no scene depth for either eye.";
        }
    }
    case FG_EXTREME_COMPAT: // unused since Extreme Compatibility Mode arms (kept for the enum's order)
        return "Not supported with Extreme Compatibility Mode.";
    case FG_GAME_FRAMEGEN:
        switch (flat3d_game_framegen_cause()) {
        case GameFrameGenCause::CHECKING:
            return "Checking the game's own frame generation...";
        case GameFrameGenCause::DLSSG_ON:
        case GameFrameGenCause::DLSSG_UNREADABLE:
            return "Off - turn DLSS Frame Generation off in the game's settings.";
        case GameFrameGenCause::FSRFI_ON:
        case GameFrameGenCause::FSRFI_UNREADABLE:
            return "Off - turn FSR Frame Generation off in the game's settings.";
        default:
            return "Off - turn the game's own frame generation off.";
        }
    case FG_SCREENSHOT:
        return "Paused for a 3D screenshot.";
    }

    return {};
}

const char* VR::flat3d_framegen_method_tag() const {
    if (m_extreme_compat_mode->value()) {
        // The cadence it runs on (flat3d_framegen_block): AFR for Alternating,
        // Synced for the rest.
        return m_rendering_method->value() == RenderingMethod::ALTERNATING ? "extreme-afr" : "extreme-synced";
    }

    switch (m_rendering_method->value()) {
    case RenderingMethod::SYNCHRONIZED:
        return "synced";
    case RenderingMethod::ALTERNATING:
        return "afr";
    case RenderingMethod::ALTERNATE_FRAMEWARP:
        return "afw";
    default:
        return is_native_stereo_fix_enabled() ? "native-fix" : "native";
    }
}

void VR::flat3d_framegen_log_transition() {
    // Starts as "option off" so a session that never enables the option logs
    // nothing at all.
    static Flat3DFrameGenBlock s_last = FG_OPTION_OFF;
    const auto block = flat3d_framegen_block();

    if (block == s_last) {
        return;
    }

    s_last = block;

    if (block == FG_ARMED) {
        spdlog::info("[Flat3D][framegen] armed ({})", flat3d_framegen_method_tag());
    } else {
        spdlog::info("[Flat3D][framegen] not armed: {}", flat3d_framegen_status_reason());
    }
}

// A module with this base name loaded from anywhere but the folder our own
// FSR runtime is loaded from (a same-named file: the package root, which is
// NOT the backend's folder for the modern backend). Game thread, once a
// second at most.
static bool flat3d_game_loaded_module(const wchar_t* base_name) {
    HMODULE mods[1024]{};
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        return GetModuleHandleW(base_name) != nullptr;
    }
    const std::wstring& s_own_dir = flat3d_framegen_provider_dir();
    const size_t n = std::min<size_t>(needed / sizeof(HMODULE), std::size(mods));
    for (size_t i = 0; i < n; ++i) {
        wchar_t path[MAX_PATH * 2]{};
        const DWORD len = GetModuleFileNameW(mods[i], path, (DWORD)std::size(path));
        if (len == 0) {
            continue;
        }
        const std::wstring full{path, len};
        const auto slash = full.find_last_of(L"\\/");
        const std::wstring name = slash == std::wstring::npos ? full : full.substr(slash + 1);
        if (_wcsicmp(name.c_str(), base_name) != 0) {
            continue;
        }
        const std::wstring dir = slash == std::wstring::npos ? std::wstring{} : full.substr(0, slash);
        if (s_own_dir.empty() || _wcsicmp(dir.c_str(), s_own_dir.c_str()) != 0) {
            return true;
        }
    }
    return false;
}

// The game's own frame generation runs on the swapchain, behind our per-eye
// compose: keep it off while ours is about to arm (every other arming check
// passed), and publish whether it is still active (m_fg_game_cause), which the
// arming predicate blocks on. Game thread (console variables); written only
// when the cvar exists and is not 0 already, nothing is restored implicitly.
// Same access pattern as CVarManager's Aphelion frame-generation pass.
//   Blocked only while the game's generation is actually active: a cvar that
//   is still non-zero after our write, or a frame generation module the game
//   loaded while its cvar cannot be read. A Streamline interposer swapchain with
//   DLSS-G off is fine (the present hook presents on the inner swapchain).
void VR::flat3d_framegen_neutralise_game_framegen() {
    if (flat3d_framegen_block_before_game() != FG_ARMED) {
        return;
    }

    static auto s_last_check = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();

    if (now - s_last_check < std::chrono::seconds(1)) {
        return;
    }

    s_last_check = now;

    // ABSENT = not registered (yet), OFF = 0, ON = still non-zero after our write
    // (or back to non-zero a second after it: the game keeps re-enabling it),
    // UNREADABLE = the read or the write threw.
    enum class CVarState : uint8_t { ABSENT, OFF, ON, UNREADABLE };
    struct GameFrameGenCVar {
        const wchar_t* name;
        sdk::IConsoleVariable* var;
        uint32_t lookups;
        CVarState state;
        int32_t value;
        bool wrote; // the previous check wrote 0
    };
    static GameFrameGenCVar s_cvars[]{
        {L"r.Streamline.DLSSG.Enable", nullptr, 0, CVarState::ABSENT, 0, false},
        {L"r.FidelityFX.FI.Enabled", nullptr, 0, CVarState::ABSENT, 0, false},
    };

    const auto console_manager = sdk::FConsoleManager::get();

    for (auto& c : s_cvars) {
        if (console_manager == nullptr) {
            c.state = CVarState::UNREADABLE;
            continue;
        }

        if (c.var == nullptr) {
            // The console object list is scanned linearly: look a missing name
            // up for the first minute only (plugins register their cvars at load).
            if (c.lookups < 60) {
                ++c.lookups;
                c.var = (sdk::IConsoleVariable*)console_manager->find(c.name);
            }
            if (c.var == nullptr) {
                if (c.state != CVarState::UNREADABLE) {
                    c.state = CVarState::ABSENT;
                }
                continue;
            }
        }

        try {
            const int before = c.var->GetInt();
            if (before == 0) {
                c.state = CVarState::OFF;
                c.value = 0;
                c.wrote = false;
                continue;
            }
            const auto prev_state = c.state;
            const bool fought = c.wrote; // we wrote 0 a second ago and it is back
            // [legacy-afw] IConsoleVariable::Set returns void on the AFW base SDK:
            // the read-back is the only result.
            c.var->Set(L"0");
            const int after = c.var->GetInt();
            const bool ok = after == 0;
            c.value = fought ? before : after;
            c.state = (fought || after != 0) ? CVarState::ON : CVarState::OFF;
            c.wrote = true;
            if (c.state != prev_state || !fought) {
                spdlog::info("[Flat3D][framegen] game frame generation off: {} {} -> {} ({}{})", utility::narrow(c.name),
                             before, after, ok ? "set" : "set failed",
                             fought ? ", the game switched it back on - treated as active" : "");
            }
        } catch (...) {
            spdlog::warn("[Flat3D][framegen] could not read or write {}", utility::narrow(c.name));
            c.var = nullptr;
            c.lookups = 60;
            c.state = CVarState::UNREADABLE;
        }
    }

    const auto& dlssg = s_cvars[0];
    const auto& fsrfi = s_cvars[1];
    const bool dlssg_module = GetModuleHandleW(L"nvngx_dlssg.dll") != nullptr;
    const bool fsrfi_module = flat3d_game_loaded_module(kFlat3DFrameGenProviderDll);
    const auto unknown = [](CVarState st) { return st == CVarState::ABSENT || st == CVarState::UNREADABLE; };

    GameFrameGenCause cause = GameFrameGenCause::NONE;
    if (dlssg.state == CVarState::ON) {
        cause = GameFrameGenCause::DLSSG_ON;
    } else if (unknown(dlssg.state) && dlssg_module) {
        cause = GameFrameGenCause::DLSSG_UNREADABLE;
    } else if (fsrfi.state == CVarState::ON) {
        cause = GameFrameGenCause::FSRFI_ON;
    } else if (unknown(fsrfi.state) && fsrfi_module) {
        cause = GameFrameGenCause::FSRFI_UNREADABLE;
    }

    const auto previous = (GameFrameGenCause)m_fg_game_cause.exchange((uint8_t)cause, std::memory_order_acq_rel);

    if (previous != cause) {
        const auto state_text = [](const GameFrameGenCVar& c) -> std::string {
            switch (c.state) {
            case CVarState::OFF:
                return "off";
            case CVarState::ON:
                return "on (" + std::to_string(c.value) + ")";
            case CVarState::UNREADABLE:
                return "unreadable";
            default:
                return "absent";
            }
        };
        const auto& hook = g_framework->get_d3d12_hook();
        spdlog::info("[Flat3D][framegen] game frame generation check: dlssg={} nvngx_dlssg.dll={} fsr_fi={} "
                     "game_fsr_fg_dll={} streamline_swapchain={} -> {}",
                     state_text(dlssg), dlssg_module ? "loaded" : "no", state_text(fsrfi), fsrfi_module ? "loaded" : "no",
                     hook != nullptr && hook->is_framegen_swapchain() ? "yes" : "no",
                     cause == GameFrameGenCause::NONE ? "not active" : "ACTIVE, ours stays off");
    }
}

// The HDR Output combo replaced the Flat3D_ForceSDR toggle. Same rule as the
// separation migration: only a config WITHOUT the new entry is migrated, so the
// old toggle decides exactly once - for a config written before the combo
// existed - and never overrides a choice made in the combo (the next save
// writes Flat3D_HDROutput, and from then on only the combo is read). The
// precedent of Flat3D_UseEngineDepth reads the old toggle through at runtime
// instead, which makes its combo show a value that is not in effect; migrating
// the value at load keeps the combo showing what is in effect.
void VR::migrate_flat3d_hdr_output(const utility::Config& cfg, bool set_defaults) {
    namespace hdr = vrmod::flat3d::hdr;

    if (set_defaults) {
        return;
    }

    if (cfg.get(m_flat3d_hdr_output->get_config_name()).has_value()) {
        return; // the combo already holds the user's choice
    }

    const auto policy = hdr::migrate_policy(std::nullopt, m_flat3d_force_sdr->value());
    m_flat3d_hdr_output->value() = (int32_t)policy;

    if (policy != hdr::Policy::ForceSDR) {
        spdlog::info("[Flat3D][hdr] Config from before HDR Output: Flat3D_ForceSDR=false -> HDR Output = {}",
                     hdr::tag(policy));
    }
}

bool VR::flat3d_hdr_capture_must_stay_8bit() const {
    // The capture holds the right eye under Native Stereo Fix only.
    if (!is_native_stereo_fix_enabled()) {
        return false;
    }

    // The title paths whose capture factory or capture validator is BGRA8-only
    // (FFakeStereoRenderingHook::refresh_native_fix_capture_8bit_only; none on
    // this branch). Identified on the game thread (flat3d_hdr_poll_engine);
    // true until it has looked.
    return m_fake_stereo_hook == nullptr || m_fake_stereo_hook->native_fix_capture_is_8bit_only();
}

void VR::flat3d_hdr_poll_engine() {
    if (!is_using_flat3d()) {
        return;
    }

    if (auto* runtime = get_runtime(); runtime == nullptr || !runtime->loaded) {
        return;
    }

    static auto s_last_poll = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();

    // Force HDR On's D3D11 route wrote the tonemapper's console variables: read
    // them at once, so the eye encoding follows the tonemapper within a tick.
    const bool poll_now = m_flat3d_hdr_poll_now.exchange(false, std::memory_order_acq_rel);

    if (!poll_now && now - s_last_poll < std::chrono::seconds(1)) {
        return;
    }

    s_last_poll = now;

    // Before the engine state: the decision needs to know whether this title's
    // Native Stereo Fix capture can be HDR at all by the time the state is known.
    if (m_fake_stereo_hook != nullptr) {
        m_fake_stereo_hook->refresh_native_fix_capture_8bit_only();
    }

    struct EngineHdrCVar {
        const wchar_t* name;
        sdk::IConsoleVariable* var;
        uint32_t lookups;
    };
    // The renderer registers these at startup. r.HDR.Display.MaxLuminance and
    // MinLuminanceLog10 exist from UE5.1 only: on older engines they stay
    // missing after their lookups (MinLuminanceLog10, a float, is only looked
    // up and read where MaxLuminance exists; Force HDR On's calibration).
    static EngineHdrCVar s_cvars[]{
        {L"r.HDR.EnableHDROutput", nullptr, 0},
        {L"r.HDR.Display.OutputDevice", nullptr, 0},
        {L"r.HDR.Display.ColorGamut", nullptr, 0},
        {L"r.HDR.Display.MaxLuminance", nullptr, 0},
        {L"r.HDR.Display.MinLuminanceLog10", nullptr, 0},
    };
    constexpr size_t kMaxLuminance = 3;
    constexpr size_t kMinLuminanceLog10 = 4;
    constexpr size_t kCount = sizeof(s_cvars) / sizeof(s_cvars[0]);
    std::optional<int32_t> values[kCount]{};
    std::optional<float> min_luminance_log10{};

    const auto console_manager = sdk::FConsoleManager::get();

    for (size_t i = 0; i < kCount && console_manager != nullptr; ++i) {
        auto& c = s_cvars[i];

        if (i == kMinLuminanceLog10 && s_cvars[kMaxLuminance].var == nullptr) {
            continue;
        }

        if (c.var == nullptr) {
            // The console object list is scanned linearly: look a missing name
            // up for the first minute only.
            if (c.lookups < 60) {
                ++c.lookups;
                c.var = (sdk::IConsoleVariable*)console_manager->find(c.name);
            }
            if (c.var == nullptr) {
                continue;
            }
        }

        try {
            if (i == kMinLuminanceLog10) {
                min_luminance_log10 = c.var->GetFloat();
            } else {
                values[i] = c.var->GetInt();
            }
        } catch (...) {
            spdlog::warn("[Flat3D][hdr] could not read {}", utility::narrow(c.name));
            c.var = nullptr;
            c.lookups = 60;
        }
    }

    vrmod::flat3d::hdr::EngineHdr engine{};
    engine.known = values[0].has_value();
    engine.enabled = values[0].value_or(0) != 0;
    engine.output_device = values[1].value_or(0);
    engine.color_gamut = values[2].value_or(0);
    engine.max_nits = std::max(values[kMaxLuminance].value_or(0), 0);

    m_flat3d_engine_hdr.store(vrmod::flat3d::hdr::pack(engine), std::memory_order_release);

    flat3d_hdr_apply_windows_calibration(engine, values[kMaxLuminance], min_luminance_log10);
}

// Force HDR On + "Use Windows HDR Calibration" (game thread, from the poll):
// while UU3D holds the engine's HDR on, hand the display's range - the values a
// Windows HDR Calibration profile changes - to the engine's tone curve.
//   UE5.1+ (r.HDR.Display.MaxLuminance exists): MaxLuminance / MinLuminanceLog10
//   from the display's peak / black (clamped, hdr::engine_max_luminance).
//   UE4: only the two fixed curves; the stock PQ device (3 / 4) nearer the peak
//   (hdr::forced_output_device; the 1000 nit curve with the toggle off).
// Written only where the engine's value differs, and evaluated once each time
// this starts to apply and once per change of the display read-out (or of the
// toggle), so a game writing its own value back is not fought every second. A
// game's own HDR (Follow the Game, or Force HDR On with the game's HDR on)
// keeps its own values: nothing is written unless UU3D switched the HDR on.
// UE5: the engine's values before the first write are put back when the
// toggle goes off or the force ends.
void VR::flat3d_hdr_apply_windows_calibration(const vrmod::flat3d::hdr::EngineHdr& engine,
                                              std::optional<int32_t> max_luminance,
                                              std::optional<float> min_luminance_log10) {
    namespace hdr = vrmod::flat3d::hdr;

    struct Calibration {
        bool evaluated{false}; // the current key was compared (and written where it differed)
        int32_t key_max{0};
        int32_t key_min_micro{0};
        int32_t key_device{0};
        bool have_previous{false}; // UE5: the engine's values before the first write
        int32_t previous_max{0};
        float previous_min_log10{0.0f};
    };
    static Calibration s_cal{};

    auto* const ue = sdk::UEngine::get();

    if (ue == nullptr) {
        return;
    }

    const auto display = vrmod::flat3d::Flat3DDisplayHdr::get().info();
    const bool forced = flat3d_hdr_policy() == hdr::Policy::ForceOn &&
                        m_flat3d_hdr_forced_on.load(std::memory_order_acquire);
    const bool use = forced && m_flat3d_hdr_use_windows_calibration->value();
    const bool engine_hdr = hdr::encoding_of(engine) != hdr::Encoding::SDR;

    if (max_luminance.has_value()) {
        // UE5.1+.
        if (s_cal.have_previous && !use) {
            const int32_t max = s_cal.previous_max;
            const float min_log10 = s_cal.previous_min_log10;
            s_cal = Calibration{};

            spdlog::info("[Flat3D][hdr] Windows calibration released: engine peak {} nits, min log10 {:.3f} restored",
                         max, min_log10);
            ue->exec(L"r.HDR.Display.MaxLuminance " + std::to_wstring(max));
            ue->exec(std::format(L"r.HDR.Display.MinLuminanceLog10 {:.3f}", min_log10));
            return;
        }

        if (!use || !engine_hdr || !display.valid || display.max_nits <= 0.0f || !min_luminance_log10.has_value()) {
            s_cal.evaluated = false;
            return;
        }

        const int32_t want_max = hdr::engine_max_luminance(display.max_nits);
        const float want_min_nits = hdr::engine_min_luminance_nits(display.min_nits);
        const float want_min_log10 = hdr::engine_min_luminance_log10(display.min_nits);
        const int32_t key_min_micro = (int32_t)(want_min_nits * 1000000.0f + 0.5f);

        if (s_cal.evaluated && s_cal.key_max == want_max && s_cal.key_min_micro == key_min_micro) {
            return;
        }

        s_cal.evaluated = true;
        s_cal.key_max = want_max;
        s_cal.key_min_micro = key_min_micro;

        const bool differs =
            *max_luminance != want_max || std::abs(*min_luminance_log10 - want_min_log10) > 0.005f;

        if (!differs) {
            return;
        }

        if (!s_cal.have_previous) {
            s_cal.have_previous = true;
            s_cal.previous_max = *max_luminance;
            s_cal.previous_min_log10 = *min_luminance_log10;
        }

        spdlog::info("[Flat3D][hdr] Windows calibration -> engine: peak {} nits, min {:.4f} nits (was {} / log10 "
                     "{:.3f})",
                     want_max, want_min_nits, *max_luminance, *min_luminance_log10);
        ue->exec(L"r.HDR.Display.MaxLuminance " + std::to_wstring(want_max));
        ue->exec(std::format(L"r.HDR.Display.MinLuminanceLog10 {:.3f}", want_min_log10));
        return;
    }

    // UE4: the device UU3D picks for its forced HDR (hdr::forced_output_device:
    // nearer the display's peak with the toggle on, the 1000 nit curve with it
    // off), also over a curve the engine's own sink chose. Only a stock PQ
    // device is switched between the two curves; a game's own device (Hogwarts
    // Legacy: 10) or an scRGB one never. After the force ends the device goes
    // back with the rest of the forced state (hdr::ForcedState).
    const bool stock_pq = engine.output_device == (int32_t)hdr::OutputDevice::HDR_ACES_1000nit_ST2084 ||
                          engine.output_device == (int32_t)hdr::OutputDevice::HDR_ACES_2000nit_ST2084;
    const bool display_readout = display.valid && display.max_nits > 0.0f;

    if (!forced || !engine.known || !engine.enabled || !stock_pq || (use && !display_readout)) {
        s_cal.evaluated = false;
        return;
    }

    const int32_t want_device = hdr::forced_output_device(use, display.valid, display.max_nits);

    if (s_cal.evaluated && s_cal.key_device == want_device) {
        return;
    }

    s_cal.evaluated = true;
    s_cal.key_device = want_device;

    if (engine.output_device == want_device) {
        return;
    }

    if (use) {
        spdlog::info("[Flat3D][hdr] Windows calibration -> engine: output device {} (display peak {:.0f} nits)",
                     want_device, display.max_nits);
    } else {
        spdlog::info("[Flat3D][hdr] Force HDR On: output device {} (Use Windows HDR Calibration is off)", want_device);
    }
    ue->exec(L"r.HDR.Display.OutputDevice " + std::to_wstring(want_device));
}

void VR::on_draw_sidebar_flat3d() {
    auto flat3d = get_flat3d_runtime();
    const bool active = is_using_flat3d();

    if (!active) {
        ImGui::TextWrapped("3D Display mode is not the active runtime.\n"
                           "Select \"3D Display\" in the injector frontend (or set\n"
                           "Frontend_RequestedRuntime=flat3d in config.txt) and restart.");
        return;
    }

    // Scrollable body: the page is taller than the menu window. NavFlattened so
    // gamepad/keyboard nav crosses into it directly — without it the scroll child
    // is a separate focus scope and the page needs a second "click" to enter.
    if (!ImGui::BeginChild("flat3d_page", ImVec2(0, 0), false, ImGuiWindowFlags_::ImGuiWindowFlags_NavFlattened)) {
        ImGui::EndChild();
        return;
    }
    utility::ScopeGuard scroll_guard{[]() { ImGui::EndChild(); }};

    m_flat3d_output_mode->draw("Output Mode");

    if (const auto over = flat3d_output_mode_override();
        over >= 0 && over < (int32_t)s_flat3d_output_mode_names.size()) {
        const auto note = "Overridden by the launcher: " + s_flat3d_output_mode_names[over] +
                          ". The setting above is this profile's own.";
        text_disabled_wrapped(note.c_str());
    }

    {
        using vrmod::flat3d::Flat3DOutputMode;
        const auto mode = (Flat3DOutputMode)flat3d_output_mode_value();

        if (mode == Flat3DOutputMode::LEIA_SR) {
            text_disabled_wrapped("LeiaSR needs a build with the SR SDK and a running SRService "
                                  "(D3D11 or D3D12). Falls back to Side-by-Side otherwise.");
        } else if (mode == Flat3DOutputMode::KATANGA) {
            text_disabled_wrapped("Katanga - shares a side-by-side stereo texture with Katanga.exe / "
                                  "VRScreenCap (launch either, any order). The game window shows a "
                                  "left-eye preview; the shared image has the per-eye resolution shown "
                                  "below.");
            m_flat3d_katanga_windowed->draw("Keep Game Windowed");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Off: the game is held borderless at the display's resolution, like the\n"
                                  "other output modes, so 3D Render Resolution works the same here.\n"
                                  "On: the game stays in a normal window and the shared image has the\n"
                                  "window's size (how Katanga output worked before). Try it if a viewer's\n"
                                  "3D window stops showing over the game.");
            }
        } else if (mode >= Flat3DOutputMode::FRAMEPACKED_720P60 && mode <= Flat3DOutputMode::FRAMEPACKED_1080P60) {
            text_disabled_wrapped("Frame-packed HDMI 1.4 - auto-applies a custom display timing via "
                                  "NVIDIA/AMD (or a CRU-preconfigured mode); reverts on mode change/exit. "
                                  "The game keeps a normal 16:9 window size of its own while the output "
                                  "carries both eyes; no custom desktop resolution is needed.");
        } else if (mode == Flat3DOutputMode::DUAL_DISPLAY || mode == Flat3DOutputMode::DUAL_DISPLAY_FLIP) {
            text_disabled_wrapped("Dual Display - set the game to span both monitors side by side.");
        }

        // Pixel-exact modes need a display-native output chain: the pattern /
        // lenticular weave is destroyed by any scaling AFTER our composite
        // (display mode scaling, DWM window upscale). Our internal upscaling
        // only covers the game's RENDER resolution/scale.
        if (mode == Flat3DOutputMode::LEIA_SR || mode == Flat3DOutputMode::ROW_INTERLACED ||
            mode == Flat3DOutputMode::COL_INTERLACED || mode == Flat3DOutputMode::CHECKERBOARD) {
            const auto rt = g_framework->get_rt_size();

            if (const auto di = query_display_info(g_framework->get_window())) {
                const bool display_scaled = di->cur_w != di->native_w || di->cur_h != di->native_h;
                const bool window_scaled = (int)rt.x != di->cur_w || (int)rt.y != di->cur_h;

                if (display_scaled || window_scaled) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.65f, 0.2f, 1.0f));
                    if (display_scaled) {
                        ImGui::TextWrapped("WARNING: display is running %dx%d but its native mode is %dx%d - "
                                           "this mode needs the native display mode (no 3D otherwise).",
                                           di->cur_w, di->cur_h, di->native_w, di->native_h);
                    }
                    if (window_scaled) {
                        ImGui::TextWrapped("WARNING: game output is %dx%d but the display area is %dx%d - "
                                           "set the in-game resolution to match (use render/resolution SCALE "
                                           "to lower GPU cost instead; that path is upscaled correctly).",
                                           (int)rt.x, (int)rt.y, di->cur_w, di->cur_h);
                    }
                    ImGui::PopStyleColor();
                }
            }
        }
    }

    m_flat3d_eye_swap->draw("Swap Eyes");
    ImGui::SameLine();
    ImGui::TextDisabled("(also flips interlace phase)");

    m_flat3d_vsync->draw("VSync Override");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Force On = tear-free at the display rate (classic vsync pacing).\n"
                          "No-Tear Fast (default) = overrides the game's own VSync: presents run\n"
                          "uncapped at sync interval 0 with the DXGI tearing flag stripped. A\n"
                          "flip-model swapchain (all DX12 games) still flips on vblank only -\n"
                          "tear-free AND both AFR eye frames land each refresh. t.MaxFPS\n"
                          "auto-caps at 2x refresh under AFR/Synced/AFW, 1x under Native Stereo.\n"
                          "(DX11 exclusive-fullscreen can still tear at interval 0 - use Force On\n"
                          "there, or run borderless windowed.)\n"
                          "Force 1/2 = stereo pair rate at HALF the display refresh, locked to the\n"
                          "display: for frame-sequential outputs (3D Vision via Katanga, NV3D-Glass,\n"
                          "WibbleWobble). Native Stereo presents every 2nd refresh; AFR/Synced/AFW\n"
                          "present every refresh (one eye each). Paced on the display's vblank even\n"
                          "while the 3D app covers the game window, with t.MaxFPS uncapped - use\n"
                          "this if you see a stutter every few minutes with those outputs.\n"
                          "Native Stereo + Frame Generation: No-Tear Fast and Use In-Game Setting\n"
                          "present at interval 1 while it generates.");
    }

    // Frame Generation: usable under DX12 when the FSR runtime is in the package
    // and has not failed this session (an option that is already on can always
    // be turned off). One status line; the details are in its tooltip.
    {
        static const bool s_provider_present = [] {
            const auto& dir = flat3d_framegen_provider_dir();
            return !dir.empty() && GetFileAttributesW((dir + L"\\" + kFlat3DFrameGenProviderDll).c_str()) !=
                                       INVALID_FILE_ATTRIBUTES;
        }();
        const auto backend = m_d3d12.get_flat3d_framegen_backend();
        const bool usable = !g_framework->is_dx11() && s_provider_present &&
                            backend != vrmod::flat3d::Flat3DCompositorD3D12::FrameGenBackend::FAILED;

        ImGui::BeginDisabled(!usable && !m_flat3d_framegen->value());
        m_flat3d_framegen->draw("Frame Generation");
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Generates every other frame for each eye (AMD FSR 3.1), so the game\n"
                              "renders half of the frames shown. Adds about one frame of latency.\n"
                              "DX12 only. Works with Alternating/AFR, Synchronized Sequential, Native\n"
                              "Stereo and Native Stereo Fix - not with AFW.\n"
                              "The game's own frame generation is switched off while this is on.");
        }

        if (m_flat3d_framegen->value()) {
            m_flat3d_framegen_even_pacing->draw("Even Frame Pacing");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Evens out the time between generated and real frames (fixes brightness\n"
                                  "flicker on G-Sync / VRR displays, and judder). Real frames are presented\n"
                                  "from a timer between the game's frames, about half a frame later.\n"
                                  "Katanga: the pair is shared with the viewer at that time too. LeiaSR\n"
                                  "weaves before the delay.\n"
                                  "Native Stereo / Native Stereo Fix only for now.");
            }
        }

        if (const auto reason = flat3d_framegen_status_reason(); !reason.empty()) {
            if (!usable || m_flat3d_framegen->value()) {
                text_disabled_wrapped(!s_provider_present && !g_framework->is_dx11() ? kFlat3DFrameGenMissing
                                                                                     : reason.c_str());
            }
        } else {
            const auto st = m_d3d12.get_flat3d_framegen_status();
            // New images per eye and second over the last 5 s window. The game
            // renders on half of the presents in every method; a present counted
            // as generated shows both eyes generated, except under Alternating,
            // where it shows one eye generated beside the other eye's real frame
            // (so "N generated, 0 real" presents is the healthy case there and
            // says nothing: hence frames per eye).
            const bool afr = m_rendering_method->value() == RenderingMethod::ALTERNATING;
            const float rendered_fps = (float)(st.generated + st.real) * 0.5f / 5.0f;
            const float generated_fps = (float)st.generated * (afr ? 0.5f : 1.0f) / 5.0f;
            ImGui::TextDisabled("%s: %.0f fps per eye (%.0f rendered + %.0f generated)",
                                st.label.empty() ? "Starting" : st.label.c_str(), rendered_fps + generated_fps,
                                rendered_fps, generated_fps);
            if (ImGui::IsItemHovered()) {
                std::string details = "FSR " + (st.provider.empty() ? std::string{"?"} : st.provider) + ", " +
                                      std::to_string(st.memory_per_eye / (1024 * 1024)) + " MB per eye\n" +
                                      "Depth: " + (st.depth.empty() ? std::string{"?"} : st.depth) + "\n" +
                                      "Motion vectors: " + (st.mv.empty() ? std::string{"?"} : st.mv);
                if (!st.mv_note.empty()) {
                    details += "\n" + st.mv_note;
                }
                if (!st.vram.empty()) {
                    details += "\n" + st.vram;
                }
                if (!st.pace.empty()) {
                    details += "\n" + st.pace;
                }
                if (is_flat3d_framegen_native_cadence() && flat3d_framegen_native_pacing() &&
                    (m_flat3d_vsync->value() == 2 || m_flat3d_vsync->value() == 0)) {
                    details += "\nVSync Override presents at interval 1 while this generates.";
                }
                ImGui::SetTooltip("%s", details.c_str());
            }
            if (st.vram_warn && !st.vram.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.65f, 0.2f, 1.0f));
                ImGui::TextWrapped("%s", st.vram.c_str());
                ImGui::PopStyleColor();
            }
        }
    }

    {
        namespace hdr = vrmod::flat3d::hdr;

        const auto before = m_flat3d_hdr_output->value();
        m_flat3d_hdr_output->draw("HDR Output");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Force SDR: switches the game's HDR output off.\n"
                              "Follow the Game: the game's own HDR reaches the 3D output\n"
                              "(not with Anaglyph or Katanga; experimental with LeiaSR).\n"
                              "Force HDR On: switches the game's HDR on too (Windows HDR on).\n"
                              "DX12 or UE5; UE4 on DX11 through an experimental route of UU3D's own.");
        }
        // Mirror the combo into the old toggle (also after the context menu's
        // "Reset to default", which draw() does not report), so an older build
        // reading this config keeps the same choice.
        if (m_flat3d_hdr_output->value() != before) {
            m_flat3d_force_sdr->value() = flat3d_hdr_policy() == hdr::Policy::ForceSDR;
        }

        const auto decision = flat3d_hdr_decision();
        const auto display = vrmod::flat3d::Flat3DDisplayHdr::get().info();
        const char* forced = decision.passes_hdr() && (m_flat3d_hdr_forced_on.load(std::memory_order_acquire) ||
                                                       flat3d_hdr_d3d11_tonemapper())
                                 ? " (forced)"
                                 : "";
        if (decision.passes_hdr() && display.valid && display.max_nits > 0.0f) {
            ImGui::TextDisabled("%s%s, display peak %.0f nits", hdr::status_text(decision), forced, display.max_nits);
        } else {
            ImGui::TextDisabled("%s%s", hdr::status_text(decision), forced);
        }

        if (flat3d_hdr_policy() == hdr::Policy::ForceOn) {
            m_flat3d_hdr_use_windows_calibration->draw("Use Windows HDR Calibration");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Gives the engine the display's calibrated peak and black level\n"
                                  "(UE4: picks its 1000 or 2000 nit curve).\n"
                                  "Only while UU3D holds the game's HDR on.");
            }
        }

        if (flat3d_hdr_policy() != hdr::Policy::ForceSDR) {
            m_flat3d_hdr_paper_white_auto->draw("HUD Brightness: Auto (Windows SDR brightness)");
            if (ImGui::IsItemHovered()) {
                if (display.valid && display.sdr_white_nits > 0.0f) {
                    ImGui::SetTooltip("Brightness of the game's HUD, this menu and the cursor on an HDR picture:\n"
                                      "Windows' SDR content brightness (now %.0f nits).",
                                      display.sdr_white_nits);
                } else {
                    ImGui::SetTooltip("Brightness of the game's HUD, this menu and the cursor on an HDR picture:\n"
                                      "Windows' SDR content brightness (not readable now: the slider value is used).");
                }
            }
            if (!m_flat3d_hdr_paper_white_auto->value()) {
                m_flat3d_hdr_paper_white->draw("HDR Paper White (nits)");
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Brightness of the game's HUD, this menu and the cursor\n"
                                      "on an HDR picture.");
                }
            }
        }
    }

    m_flat3d_window_hold->draw("Hold Window Size");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Keeps the game window pinned borderless at the display's native rect:\n"
                          "the game's own window resize/move calls are rewritten to it instead\n"
                          "of obeyed. Fixes games that fight the forced fullscreen by re-applying\n"
                          "their in-game resolution to the window every few frames (Hellblade 2).\n"
                          "Turn off if a game needs to own its window (windowed play, odd alt-tab).");
    }

    m_flat3d_keep_saved_video_settings->draw("Keep Game's Saved Video Settings");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Native output switches the game to borderless at native through its own\n"
                          "settings. Some games then save THAT (Hellblade 2 saves on exit) and boot\n"
                          "borderless at native next time - full-resolution rendering cost. With this on,\n"
                          "a save of our imposed state writes your own resolution and window mode instead.\n"
                          "Any other choice you make in-game is saved as-is. Turn off to let the game save\n"
                          "whatever it holds (a deliberate borderless-at-native choice looks like ours).");
    }

    text_disabled_wrapped("Output is held at the display's native resolution; the in-game "
                          "resolution setting controls the 3D render resolution (upscaled).");

    m_flat3d_render_scale->draw("3D Render Resolution");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Scene render resolution, applied via r.ScreenPercentage.\n"
                          "Auto leaves the game's own value alone.");
    }
    if (m_flat3d_render_scale->value() != 0) {
        m_flat3d_render_scale_stage->draw("Applied To");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Primary is the upscaler's own input resolution - DLSS/TSR set it themselves,\n"
                              "so a preset overrides this instead of stacking.\n"
                              "Secondary runs after the upscale and multiplies with it.\n"
                              "Legacy shrinks our render target for games that ignore both cvars;\n"
                              "it can crop the frame to a corner, so try it last.");
        }
    }
    m_flat3d_fov_axis->draw("Camera FoV Axis");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Which axis the game's FoV angle means. Horizontal is correct for most titles.\n"
                          "Switch to Vertical if the view is zoomed in, Horizontal if it is too wide.\n"
                          "Auto reads the engine's own constraint, but that value alone does not always\n"
                          "match what the game renders - use it only if the fixed choices both look wrong.");
    }
    m_flat3d_fov_multiplier->draw("3D FoV Multiplier");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Scales the game's FoV. 1.0 = as-is.\n"
                          "Applied on top of the live camera FoV, so the game keeps driving\n"
                          "ADS zoom and cine cameras - this only widens or narrows the result.\n"
                          "Above 1.0 widens the frustum, which zooms the scene OUT.");
    }

    if (flat3d != nullptr) {
        const auto tan_half = flat3d->game_tan_half_h.load();
        if (tan_half > 0.0f) {
            ImGui::Text("Live game hFoV: %.1f deg", glm::degrees(2.0f * std::atan(tan_half)));
        }
    }

    if (flat3d != nullptr && flat3d->get_width() != 0) {
        ImGui::Text("Rendering %ux%u per eye", flat3d->get_width(), flat3d->get_height());
    }

    ImGui::SetNextItemOpen(true, ImGuiCond_::ImGuiCond_Once);
    if (ImGui::TreeNode("3D Calibration")) {
        text_disabled_wrapped("Separation is the background 3D strength and holds through "
                              "zoom/ADS on its own - no reference FoV to calibrate. "
                              "Hotkeys: Ctrl+F3/F4 separation, Ctrl+F5/F6 convergence.");
        m_flat3d_separation->draw("Separation");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Background separation as a fraction of screen width.\n"
                              "Values above roughly your IPD divided by your screen width\n"
                              "(about 0.10 on a 27in 16:9 monitor) will diverge and cannot\n"
                              "be fused. Lower it if an autostereo panel shows ghosting.");
        }
        m_flat3d_convergence->draw("Convergence");

        // Convergence presets: the key steps the slider through the list.
        m_flat3d_conv_cycle_key->draw("Cycle Key");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11.0f);
        m_flat3d_conv_cycle_values->draw("Cycle Values");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Comma-separated convergence values in metres, e.g. 0.5, 1, 2, 4.\n"
                              "Pressing the Cycle Key (keyboard or gamepad button; click it to\n"
                              "rebind) steps Convergence to the next entry, wrapping at the end,\n"
                              "starting from the entry that matches the current value.");
        }

        if (flat3d != nullptr) {
            // Only convergence is worth reporting: auto-convergence moves it out
            // from under the slider, so the live value is not knowable from the UI.
            // Separation is always exactly what the slider says.
            ImGui::Text("Effective convergence: %.3f m", flat3d->convergence_m.load());
        }

        if (ImGui::Button("Reset to Defaults##flat3d_calib")) {
            m_flat3d_separation->value() = 0.05f;
            m_flat3d_convergence->value() = 1.0f;
        }

        ImGui::TreePop();
    }

    if (m_flat3d_depth_source->draw("Depth Source")) {
        // Mirror the legacy toggle so pre-combo configs/builds stay coherent
        // and the read-through promotion never fights an explicit choice.
        m_flat3d_use_engine_depth->value() =
            (m_flat3d_depth_source->value() == FLAT3D_DEPTH_ENGINE_POOL);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Scene-depth source for Adaptive Crosshair and HUD Depth.\n"
                          "Per-Draw Capture (default): safe API-level capture of the game's\n"
                          "   rendering. Works on most titles; blind to depth allocated\n"
                          "   before the overlay hooks (features stay flat).\n"
                          "Engine Pool: read the engine's SceneDepthZ from its render-target\n"
                          "   pool. Fixes titles that allocate depth once at load (e.g.\n"
                          "   SMT5V), but installs an engine hook that crashes a few games\n"
                          "   (e.g. Jedi: Survivor).\n"
                          "DSV Observer (D3D12 only): watch depth-stencil views and resource\n"
                          "   barriers at the API level and snapshot the live scene depth.\n"
                          "   No engine hook (safe where Engine Pool crashes) and sees depth\n"
                          "   allocated at any time (works where Per-Draw stays flat).\n"
                          "   Also follows render-resolution depth in games that upscale\n"
                          "   (DLSS, TSR, FSR, screen percentage).\n"
                          "DLSS Depth (D3D12 only): copy the depth buffer the game hands to\n"
                          "   DLSS each frame. No plugin and no AFW needed; exact and cheap,\n"
                          "   but only has data while the game's DLSS is enabled and active\n"
                          "   (render-resolution copy). Best pick for DLSS titles.");
    }

    if (flat3d_depth_source() == FLAT3D_DEPTH_DSV_OBSERVER) {
        if (!m_is_d3d12) {
            ImGui::TextDisabled("DSV Observer requires D3D12 - falling back to Per-Draw Capture.");
        } else {
            ImGui::TextDisabled("DSV: %s", m_d3d12.get_flat3d_depth_trace_summary().c_str());
        }
    }
    if (flat3d_depth_source() == FLAT3D_DEPTH_DLSS) {
        if (!m_is_d3d12) {
            ImGui::TextDisabled("DLSS Depth requires D3D12 - falling back to Per-Draw Capture.");
        } else if (last_dlss_frame_count == 0) {
            ImGui::TextDisabled("DLSS Depth: waiting for the game's DLSS (enable DLSS in-game).");
        } else {
            ImGui::TextDisabled("DLSS Depth: active.");
        }
    }

    if (ImGui::TreeNode("Auto-Convergence")) {
        m_flat3d_autoconv_enabled->draw("Enable");
        m_flat3d_autoconv_target_disparity->draw("Target Disparity");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Pop-out budget: the max screen disparity the nearest object is\n"
                              "allowed (fraction of eye width). Lower = flatter/safer (pulls the\n"
                              "screen plane in sooner to cap pop-out); higher = lets near objects\n"
                              "pop further before convergence reacts.");
        }
        m_flat3d_autoconv_smoothing->draw("Smoothing");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("How fast convergence chases its target (per-frame lerp). Higher =\n"
                              "snappier, lower = gentler/slower. Smoothed in 1/convergence space\n"
                              "so the pull-in stays even instead of lunging as the plane gets\n"
                              "close.");
        }
        m_flat3d_autoconv_min_conv->draw("Min Convergence");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Auto-convergence never pulls the screen plane closer than this.\n"
                              "Raise it if close objects drag the whole scene too deep.");
        }
        m_flat3d_autoconv_logging->draw("Log Samples");
        text_disabled_wrapped("Only the screen plane moves. Background depth is set by Separation "
                              "alone and does not change with convergence, so the pull-in costs you "
                              "nothing at the back of the scene. Your manual Convergence is the "
                              "ceiling - auto only ever pulls closer.");

        if (flat3d != nullptr) {
            const auto nearest = flat3d->nearest_depth_uu.load();
            const auto center = flat3d->center_depth_uu.load();
            const float w2m = m_world_to_meters != 0.0f ? m_world_to_meters : 100.0f;
            if (nearest > 0.0f) {
                ImGui::Text("Nearest scene depth: %.2f m", nearest / w2m);
            } else {
                ImGui::TextDisabled("Nearest scene depth: (no signal)");
            }
            if (center > 0.0f) {
                ImGui::Text("Aim depth: %.2f m", center / w2m);
            } else {
                ImGui::TextDisabled("Aim depth: (no signal)");
            }
        }

        if (ImGui::Button("Reset to Defaults##flat3d_autoconv")) {
            m_flat3d_autoconv_enabled->value() = false;
            m_flat3d_autoconv_target_disparity->value() = 0.005f;
            m_flat3d_autoconv_smoothing->value() = 0.08f;
            m_flat3d_autoconv_min_conv->value() = 0.5f;
            m_flat3d_autoconv_logging->value() = false;
        }

        ImGui::TreePop();
    }

    if (ImGui::TreeNode("Crosshair")) {
        m_flat3d_crosshair_mode->draw("Mode");

        const auto ch_mode = m_flat3d_crosshair_mode->value();

        if (ch_mode != 0) {
            m_flat3d_crosshair_adaptive->draw("Adaptive Depth");
        }
        if (ch_mode == 1) {
            m_flat3d_crosshair_region_radius->draw("Region Radius");
            m_flat3d_crosshair_region_center_y->draw("Region Center Y");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Vertical position of the extracted crosshair region.\n"
                                  "0 = top of the screen, 1 = bottom.");
            }
        }
        if (ch_mode == 2) {
            m_flat3d_crosshair_size->draw("Dot Size (px)");
            m_flat3d_crosshair_color->draw("Dot Color (ARGB)");
        }
        if (ch_mode != 0) {
            m_flat3d_crosshair_static_depth->draw("Static Depth");

            m_flat3d_crosshair_key_activated->draw("Key Activated");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Hold down or press the Crosshair Key (keyboard or gamepad button;\n"
                                  "click it to rebind) to activate Game Crosshair depth or Laser Sight.");
            }
            if (m_flat3d_crosshair_key_activated->value()) {
                m_flat3d_crosshair_key->draw("Crosshair Key");
            }
            m_flat3d_crosshair_mouse_activated->draw("Mouse Activated");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Hold down or press the Mouse Button to activate Game Crosshair depth\n"
                                  "or Laser Sight.");
            }
            if (m_flat3d_crosshair_mouse_activated->value()) {
                m_flat3d_crosshair_mouse_button->draw("Mouse Button");
            }
        }

        if (ImGui::Button("Reset to Defaults##flat3d_crosshair")) {
            m_flat3d_crosshair_mode->value() = 1; // Game Crosshair
            m_flat3d_crosshair_adaptive->value() = true;
            m_flat3d_crosshair_region_radius->value() = 0.04f;
            m_flat3d_crosshair_region_center_y->value() = 0.5f;
            m_flat3d_crosshair_size->value() = 8;
            m_flat3d_crosshair_color->value() = (int32_t)0xFFFFFFFF;
            m_flat3d_crosshair_static_depth->value() = 2.0f;
            m_flat3d_crosshair_key_activated->value() = 0;
            m_flat3d_crosshair_key->value() = ModKey::GAMEPAD_LEFT_TRIGGER;
            m_flat3d_crosshair_mouse_activated->value() = 0;
            m_flat3d_crosshair_mouse_button->value() = 0;
        }

        ImGui::TreePop();
    }

    if (ImGui::TreeNode("GUI")) {
        m_flat3d_hud_depth_mode->draw("HUD Depth Mode");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Flat: whole UI on one plane at GUI Depth.\n"
                              "Depth-Adaptive: UI regions that MOVE with the camera (waypoints,\n"
                              "nameplates) sit at the scene depth below them; static HUD stays\n"
                              "flat. Classification learns as you look around (yaw AND pitch).\n"
                              "World Markers: hooks the engine's world->screen projection calls\n"
                              "and puts the UI around each marker at that object's true depth\n"
                              "(coverage depends on how the game drives its HUD).\n"
                              "Non-flat modes fall back to Flat while a mouse cursor is shown.");
        }

        m_flat3d_fullscreen_coverage->draw("Full-Screen UI Coverage %");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Flatten the HUD/crosshair depth once the game's UI covers at least\n"
                              "this %% of the screen - catches full-screen menus that DON'T show a\n"
                              "mouse cursor (map/inventory/controller menus). Raise it if a busy\n"
                              "gameplay HUD trips it; lower it if a full-screen menu isn't caught.\n"
                              "0 disables coverage (mouse-cursor + game-paused detection still apply).");
        }


        if (m_flat3d_hud_depth_mode->value() == 1) {
            m_flat3d_hud_icon_radius->draw("Icon Region Radius");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("How far around a detected world-tracking element the depth\n"
                                  "shift extends. Raise it if icons get cut off or flicker at\n"
                                  "their edges; lower it if nearby static HUD gets dragged along.");
            }
            m_flat3d_hud_stem_reach->draw("Stem Reach");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Some markers have a thin leader-line stem hanging off the icon\n"
                                  "(usually straight down). Thin lines classify unstably on their\n"
                                  "own, so extend the icon region vertically to pull the stem to the\n"
                                  "icon's depth. Positive = stem hangs DOWN, negative = hangs UP,\n"
                                  "0 = off. Unlike Icon Region Radius this only reaches one way, so\n"
                                  "it doesn't drag sideways HUD along. Raise the magnitude until the\n"
                                  "whole stem picks up depth; back off if HUD past the stem drifts.");
            }
            m_flat3d_hud_debug->draw("Show Classification (debug)");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Tints the HUD by its classification. Look around to train it.\n"
                                  "  red     = world-anchored (gets scene depth)\n"
                                  "  green   = plain static HUD (stays flat)\n"
                                  "  blue    = suppressed: permanent panel (occupancy/halo)\n"
                                  "  yellow  = suppressed: large-UI-fill reject\n"
                                  "  magenta = inside an exclusion zone\n"
                                  "Use the blue/yellow/magenta tints to see WHICH rejection rule\n"
                                  "flattened a tile while tuning the options below.");
            }

            if (ImGui::TreeNode("False-Positive Rejection")) {
                ImGui::TextWrapped("Stops animated-but-fixed HUD (minimap radar, gauges) and "
                                   "permanent panels from being read as world-tracking UI. Turn on "
                                   "the debug view and watch the red while tuning.");

                m_flat3d_hud_occlude_panels->draw("Suppress Permanent Panels");
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Tiles covered every frame (minimap disc, gauge cluster) are\n"
                                      "permanent HUD; force them and a halo around them flat.");
                }
                if (m_flat3d_hud_occlude_panels->value()) {
                    ImGui::Indent();
                    m_flat3d_hud_occ_gate->draw("Panel Occupancy");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("How consistently a tile must be covered to be called a\n"
                                          "permanent panel and forced flat. Occupancy rises slowly and\n"
                                          "decays fast, so only tiles covered nearly every frame reach\n"
                                          "it. Lower = flatten panels sooner/more eagerly (risks\n"
                                          "grabbing a lingering marker); higher = only rock-solid\n"
                                          "fixtures flatten. Shown blue in the debug view.");
                    }
                    m_flat3d_hud_panel_halo->draw("Panel Halo (tiles)");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Grows the flat region a few tiles past a panel edge so\n"
                                          "icons protruding past the minimap rim are absorbed too.");
                    }
                    m_flat3d_hud_occ_safe_hw->draw("Marker Safe Zone W");
                    m_flat3d_hud_occ_safe_hh->draw("Marker Safe Zone H");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Occupancy is DISABLED inside this central box (half-size\n"
                                          "from screen center), so world markers that linger there are\n"
                                          "never flattened - panels live outside it. Shrink to suppress\n"
                                          "a more central panel; 0.5 protects the whole screen.");
                    }
                    ImGui::Unindent();
                }

                m_flat3d_hud_reject_fills->draw("Reject Large UI Fills");
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("A big contiguous UI fill (menu backdrop, blurred scene scrim)\n"
                                      "is never a world marker - a marker is a small island. Forces\n"
                                      "flat immediately (no occupancy delay) and works dead-center,\n"
                                      "unlike the safe zone. Fixes menu backdrops warping the HUD.");
                }
                if (m_flat3d_hud_reject_fills->value()) {
                    ImGui::Indent();
                    m_flat3d_hud_fill_radius->draw("Fill Radius (tiles)");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("How large a filled region counts as a backdrop/panel.\n"
                                          "Bigger = only very large fills are rejected (safer for\n"
                                          "big markers); smaller catches smaller panels too.");
                    }
                    m_flat3d_hud_fill_gate->draw("Fill Coverage");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Fraction of the block that must be covered to call it a\n"
                                          "fill. Lower to also catch a backdrop's edge; raise if real\n"
                                          "markers near dense HUD get flattened.");
                    }
                    ImGui::Unindent();
                }

                m_flat3d_hud_trans_gate->draw("Translation Gate");
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Evidence a tile must show WHILE YOU STRAFE to be called\n"
                                      "world-anchored (the weak \"UI changed while walking\" proxy).\n"
                                      "Higher = stronger motion demanded (fewer false positives, may\n"
                                      "miss subtle markers); lower = more sensitive.");
                }
                m_flat3d_hud_rot_gate->draw("Rotation Gate");
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("How well a tile must track the predicted LOOK-ROTATION flow to\n"
                                      "be called world-anchored (the strong, direction-verified\n"
                                      "signal). Higher = stricter; lower = more sensitive.");
                }
                m_flat3d_hud_trans_floor->draw("Translation Floor");
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Dead-band on CAMERA lateral motion: below this you're treated\n"
                                      "as not translating, so no translation evidence is gathered.\n"
                                      "Higher = ignores more camera drift/jitter; lower = even tiny\n"
                                      "movement feeds the Translation Gate.");
                }

                if (ImGui::TreeNode("Exclusion Zones")) {
                    ImGui::TextWrapped("Rectangles that are always flat HUD. Center + half-size in "
                                       "output UV (0..1). Set a zone's Half Width or Half Height to 0 "
                                       "to disable it.");
                    for (int e = 0; e < 4; ++e) {
                        ImGui::PushID(e);
                        ImGui::Text("Zone %d", e + 1);
                        ImGui::Indent();
                        m_flat3d_hud_excl_cx[e]->draw("Center X");
                        m_flat3d_hud_excl_cy[e]->draw("Center Y");
                        m_flat3d_hud_excl_hw[e]->draw("Half Width");
                        m_flat3d_hud_excl_hh[e]->draw("Half Height");
                        ImGui::Unindent();
                        ImGui::PopID();
                    }
                    ImGui::TreePop();
                }

                ImGui::TreePop();
            }
        }

        if (m_flat3d_hud_depth_mode->value() == 2) {
            m_flat3d_hud_marker_radius->draw("Marker Region Radius");

            if (auto* f = get_flat3d_runtime()) {
                std::scoped_lock _{f->anchors_mtx};
                ImGui::Text("Detected markers this frame: %zu", f->anchors_published.size());
            }
        }

        m_flat3d_gui_depth->draw("GUI Depth");
        m_flat3d_menu_depth->draw("UU3D Menu Depth");
        m_flat3d_cursor_mode->draw("Stereo Cursor");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Replaces the system cursor (drawn flat by the OS at screen depth,\n"
                              "one copy) with a per-eye cursor whenever the game shows one.\n"
                              "None: off. GUI Depth: at the GUI plane. Geometry: lands on the\n"
                              "scene surface under the tip (needs a scene depth source; falls\n"
                              "back to GUI depth over full-screen menus).");
        }
        if (flat3d_effective_cursor_mode() != 0) {
            m_flat3d_cursor_size->draw("Cursor Size (px)");
        }
        if (m_flat3d_cursor_mode->value() == 0 && flat3d_native_pack_engaged()) {
            text_disabled_wrapped("Full Side-by-Side / Frame Packed output: the per-eye cursor is used at "
                                  "GUI Depth (the system cursor would show in one eye only), and the mouse "
                                  "is kept inside the game's view.");
        }
        text_disabled_wrapped("Depths are relative to the (auto-)convergence: 1.0 = at the "
                              "screen plane (no shift, no scaling). Below 1 pops out, above 1 "
                              "sits behind; layers scale down as they shift so nothing is "
                              "pushed off screen. "
                              "Menu font size: main UU3D menu > Configuration > Font Size.");

        if (ImGui::Button("Reset to Defaults##flat3d_gui")) {
            m_flat3d_hud_depth_mode->value() = 0;
            m_flat3d_hud_marker_radius->value() = 0.06f;
            m_flat3d_hud_icon_radius->value() = 0.035f;
            m_flat3d_hud_stem_reach->value() = 0.0f;
            m_flat3d_gui_depth->value() = 1.0f;
            m_flat3d_menu_depth->value() = 1.0f;
            m_flat3d_cursor_mode->value() = 0;
            m_flat3d_cursor_size->value() = 32;

            // Mode-1 false-positive rejection.
            m_flat3d_hud_trans_gate->value() = 0.06f;
            m_flat3d_hud_rot_gate->value() = 0.05f;
            m_flat3d_hud_trans_floor->value() = 0.0015f;
            m_flat3d_hud_occlude_panels->value() = true;
            m_flat3d_hud_occ_gate->value() = 0.85f;
            m_flat3d_hud_panel_halo->value() = 2;
            m_flat3d_hud_occ_safe_hw->value() = 0.35f;
            m_flat3d_hud_occ_safe_hh->value() = 0.35f;
            m_flat3d_hud_reject_fills->value() = true;
            m_flat3d_hud_fill_radius->value() = 6;
            m_flat3d_hud_fill_gate->value() = 0.6f;
            for (int e = 0; e < 4; ++e) {
                m_flat3d_hud_excl_cx[e]->value() = 0.0f;
                m_flat3d_hud_excl_cy[e]->value() = 0.0f;
                m_flat3d_hud_excl_hw[e]->value() = 0.0f;
                m_flat3d_hud_excl_hh[e]->value() = 0.0f;
            }
        }

        ImGui::TreePop();
    }

    if (ImGui::TreeNode("Head Tracking (OpenTrack)")) {
        m_flat3d_opentrack_enabled->draw("Enable");
        m_flat3d_opentrack_port->draw("UDP Port");
        m_flat3d_opentrack_rot_scale->draw("Look Sensitivity");
        m_flat3d_opentrack_pos_scale->draw("Parallax Sensitivity");
        text_disabled_wrapped("Point OpenTrack's 'UDP over network' output at 127.0.0.1:<port>. "
                              "Use OpenTrack's own Center hotkey to zero the neutral pose.");
        if (flat3d != nullptr && flat3d->opentrack_active.load()) {
            ImGui::Text("Head: yaw %.1f pitch %.1f (deg)",
                        glm::degrees(flat3d->head_yaw.load()), glm::degrees(flat3d->head_pitch.load()));
        }

        if (ImGui::Button("Reset to Defaults##flat3d_opentrack")) {
            m_flat3d_opentrack_enabled->value() = false;
            m_flat3d_opentrack_port->value() = 4242;
            m_flat3d_opentrack_rot_scale->value() = 1.0f;
            m_flat3d_opentrack_pos_scale->value() = 1.0f;
        }

        ImGui::TreePop();
    }

    if (ImGui::TreeNode("Ghost Reduction (Crosstalk)")) {
        // The LeiaSR weaver's own anti-crosstalk. Shown only while the weaver is
        // actually weaving and its runtime accepted the settings interface.
        const bool leia_act_visible =
            (vrmod::flat3d::Flat3DOutputMode)flat3d_output_mode_value() == vrmod::flat3d::Flat3DOutputMode::LEIA_SR &&
            flat3d != nullptr && flat3d->leiasr_crosstalk_controls.load();

        if (leia_act_visible) {
            ImGui::TextUnformatted("LeiaSR Weaver");

            m_flat3d_leia_act_mode->draw("Weaver Crosstalk Mode");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "The panel's own crosstalk cancellation, applied by the LeiaSR weaver.\n\n"
                    "Display Default - the panel's own choice (Dynamic on current panels).\n"
                    "Dynamic - follows your tracked eye position.\n"
                    "Static - a fixed correction.\n"
                    "Off - no cancellation.");
            }

            m_flat3d_leia_act_strength->draw("Weaver Crosstalk Strength");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "How hard the panel cancels crosstalk, as a multiple of its own measured\n"
                    "factors. 1.00 = the display as shipped.\n\n"
                    "Higher removes more ghosting but clips more in dark areas - pair it with\n"
                    "Black Lift below. Lower cancels less and clips less.\n\n"
                    "Try 1.30 first.");
            }

            m_flat3d_leia_act_contrast->draw("Weaving Contrast");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "The weaver's own contrast, as a multiple of the panel's. Squeezes the\n"
                    "image much like Contrast below, but inside the weaver.\n\n"
                    "1.00 = the display as shipped. Try 0.97 first.");
            }

            text_disabled_wrapped("The display's own settings, applied to the weaver - independent of "
                                  "the shader levers below and not captured in 3D screenshots.");

            if (ImGui::Button("Display Defaults##flat3d_leia_act")) {
                m_flat3d_leia_act_mode->value() = 0;
                m_flat3d_leia_act_strength->value() = 1.0f;
                m_flat3d_leia_act_contrast->value() = 1.0f;
            }

            ImGui::Separator();
        }

        m_flat3d_ghost_contrast->draw("Contrast");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Reduces ghosting (crosstalk) by compressing both eyes toward mid-grey\n"
                "before they reach the display.\n\n"
                "Every stereo display leaks some of each eye's image into the other, and how\n"
                "visible that leak is depends on the brightness difference between the eyes.\n"
                "Shrinking that difference makes what leaks through harder to see.\n\n"
                "On displays that cancel crosstalk themselves, it does a second job: the\n"
                "cancellation pre-subtracts part of the opposite eye, which pushes values\n"
                "past the ends of the range where they get clipped - and the clipped part is\n"
                "what survives as a ghost. Compressing first leaves room for it to land.\n\n"
                "The cost is real: less contrast and lifted blacks across the whole image.\n"
                "Turn it down only until the ghosting stops.\n\n"
                "1.00 = off. Try 0.90 first, and go lower only if edges still ghost.\n\n"
                "Runs in linear light with a 0.5 pivot.");
        }

        m_flat3d_ghost_lift->draw("Black Lift");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "The other way to give a display's own crosstalk cancellation room to work:\n"
                "raise the black floor instead of squeezing the whole range. White is left\n"
                "alone, so it costs black level rather than contrast.\n\n"
                "Cancellation clips at the BOTTOM - it subtracts part of the opposite eye,\n"
                "driving dark pixels below zero where they get clamped. Lifting blacks\n"
                "targets that directly, while Contrast spends most of its effect squeezing\n"
                "highlights that were never the problem. The stereo literature calls the\n"
                "resulting margin 'foot-room'.\n\n"
                "Only helps on displays that actually cancel. Where nothing subtracts there\n"
                "is no clipping to relieve and this will mostly just wash out blacks - use\n"
                "Contrast there.\n\n"
                "0.00 = off. Try 0.02 to 0.05; blacks turn grey quickly above that.\n\n"
                "Applied after Contrast, so the two stack. Test one at a time.");
        }

        text_disabled_wrapped("Two levers for the same problem. Contrast shrinks the difference "
                              "between the eyes; Black Lift gives a display's own crosstalk "
                              "cancellation room to land. SDR only, and 3D screenshots are "
                              "captured without either.");
        text_disabled_wrapped("SDR only - no effect while the game is outputting HDR. "
                              "3D screenshots are captured without it.");

        if (ImGui::Button("Reset to Defaults##flat3d_act")) {
            m_flat3d_ghost_contrast->value() = 1.0f;
            m_flat3d_ghost_lift->value() = 0.0f;
        }

        ImGui::TreePop();
    }

    if (ImGui::TreeNode("Advanced")) {
        m_flat3d_d3d12_debug_layer->draw("D3D12 Debug Layer Log");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Logs D3D12 validation messages (e.g. SceneDepthZ resource-barrier state\n"
                "mismatches) into the UEVR log to diagnose depth-feature crashes.\n"
                "Requires the debug layer on the GAME's device, which must be enabled BEFORE\n"
                "it creates the device:\n"
                "  - Install the Windows 'Graphics Tools' optional feature, then run dxcpl.exe,\n"
                "    Add the game's .exe, set the Direct3D Debug Layer to 'Force On' (scope: this\n"
                "    app), Apply, and relaunch; OR\n"
                "  - Set the environment variable UEVR_D3D12_DEBUG=1 if UEVR injects at startup.\n"
                "If neither is done, the log explains that no debug layer was found. D3D12 only.");
        }

        // Frame generation debug (advanced view only).
        if (m_flat3d_framegen_debug_show->should_draw_option()) {
            m_flat3d_framegen_debug_show->draw("Frame Gen Debug Show");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Debug for Frame Generation. Generated Frames Only shows each generated\n"
                    "pair twice (over the real pair after it), so artifacts are easy to see.\n"
                    "Real Frames Only shows the real pair on every present: frame generation\n"
                    "keeps running (the game still at half the pair rate), nothing generated\n"
                    "is shown. Normal = alternate generated and real.");
            }
        }
        if (m_flat3d_framegen_debug_view->should_draw_option()) {
            m_flat3d_framegen_debug_view->draw("Frame Gen FSR Debug View");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Debug for Frame Generation: FSR draws its own debug view into the\n"
                                  "generated eyes. Leave off.");
            }
        }

        // Advanced option: drawn (and given a tooltip) only in the advanced view.
        if (m_flat3d_framegen_probe->should_draw_option()) {
            m_flat3d_framegen_probe->draw("Frame Gen Cadence Probe");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Debug, Native Stereo only. Skips every other engine tick (or viewport\n"
                    "draw, per the Synced Sequential Method setting) with no redraw, so the\n"
                    "game runs at half its frame rate, and logs a [Flat3D][framegen-probe]\n"
                    "line every 5 seconds showing whether the skipped frames still present.\n"
                    "Leave off.");
            }
        }
        if (m_flat3d_framegen_nsf_left_probe->should_draw_option()) {
            m_flat3d_framegen_nsf_left_probe->draw("Frame Gen NSF Left Depth Probe");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Debug, Native Stereo Fix + Frame Generation, Depth Source = DSV Observer\n"
                    "or DLSS Depth. The crosshair / auto-convergence depth readback samples\n"
                    "the LEFT eye's depth copy (the DSV Observer's first-pass copy, or the\n"
                    "first of the frame's two DLSS evaluates) instead of the right eye's.\n"
                    "With the reticle on a near object, the [Flat3D][depth-sample] line\n"
                    "should show eye=L and the near depth under probe aim= (not mirror=).\n"
                    "Leave off.");
            }
        }

        // HDR measurement aid (advanced view only, like the debug options above).
        if (g_framework->is_advanced_view_enabled()) {
            if (ImGui::Button("Save Raw Eye Textures (debug)")) {
                request_flat3d_raw_eye_dump();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Saves both eyes as the 3D output receives them - before the HUD,\n"
                                  "in the game's own format - as DDS files in flat3d_screenshots,\n"
                                  "plus the Native Stereo Fix capture texture.\n"
                                  "Temporary: also 8 consecutive presents of the final output and\n"
                                  "both eyes as shown (out_NN / seqL_NN / seqR_NN, [Flat3D][burst] log).");
            }
        }

        ImGui::TreePop();
    }
}
