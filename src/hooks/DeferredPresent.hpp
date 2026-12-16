#pragma once

// Deferred Present for Even Frame Pacing (Flat3D frame generation, Native
// cadence). The real pair's Present is not waited for on the engine's present
// thread (the RHI thread, which also submits the next frame): the present hook
// returns to the engine at once and the SAME original Present call (same
// arguments, not an extra one) is made from one worker thread at the target
// time - what FSR / DLSS frame generation do inside their proxy swap chains,
// done here without a proxy.
//
// Ordering: every Present / ResizeBuffers / ResizeTarget / SetColorSpace1
// entering the D3D12 hook first calls flush(), which makes a pending deferred
// Present NOW and blocks until it returned, so presents stay in order and the
// back buffer index is the one the next present expects.
//
// One job at a time. The worker waits until the deadline (high-resolution
// waitable timer for all but the last 0.5 ms, then a short spin; a flush or
// shutdown interrupts it), signals a fence on the queue right before the
// Present call, calls it, and wakes the flush waiters as soon as it returned.
// Then, for measurement only, it waits (up to 100 ms, or until the next job /
// shutdown) for that fence: the time the queue had finished everything
// submitted before the Present call, i.e. when the present could reach the
// display (Result::t_queue_idle_s).

#include <atomic>
#include <chrono>
#include <functional>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

class DeferredPresent {
public:
    using Clock = std::chrono::steady_clock;
    // The original Present / Present1 (Present ignores the 4th argument).
    using PresentFn = HRESULT (*)(IDXGISwapChain3*, UINT, UINT, DXGI_PRESENT_PARAMETERS*);

    // What made a pending deferred Present happen before its deadline.
    enum class FlushBy : uint8_t { NONE = 0, PRESENT, RESIZE, COLOR_SPACE, OTHER };

    // One-shot request from the pacer (D3D12Hook::defer_next_present).
    struct Request {
        Clock::time_point deadline{};
        uint64_t id{0}; // comes back in Result::id
        // Runs on the worker right before the deferred Present call (Katanga:
        // the pair's publish to the shared texture, which is what the viewer
        // shows). When the present is NOT deferred the hook runs it inline, at
        // once - it runs exactly once either way.
        std::function<void()> before_present{};
    };

    // The last completed job's measurements. Times are steady_clock seconds
    // (time_since_epoch), the frame pacer's time base.
    struct Result {
        uint64_t id{0};
        double t_present_call_s{0.0};
        double t_present_return_s{0.0};
        double t_queue_idle_s{0.0}; // the fence before the call completed (= return time when not measured)
        bool flushed{false};        // presented before the deadline because the next Present (or a resize) arrived
        FlushBy flushed_by{FlushBy::NONE}; // which of them
        HRESULT hr{S_OK};
    };

    DeferredPresent() = default;
    ~DeferredPresent();
    DeferredPresent(const DeferredPresent&) = delete;
    DeferredPresent& operator=(const DeferredPresent&) = delete;

    // DXGI_PRESENT_PARAMETERS points at caller memory (dirty rects, scroll):
    // only parameters without any of it can be copied and presented later.
    static bool can_defer_params(const DXGI_PRESENT_PARAMETERS* params);

    // Present thread, at the original Present call of the present in progress.
    // Hands it to the worker when everything allows it and returns true (the
    // caller then does not present). Otherwise logs why (once per reason)
    // and returns false: the caller presents inline, now, as usual (nothing
    // waits on the present thread - that costs frame rate).
    // plain_swap_chain: not a Proton / frame generation proxy swap chain;
    // outermost: not a nested Present.
    bool try_submit(const Request& request, PresentFn fn, IDXGISwapChain3* swap_chain, UINT sync_interval,
                    UINT flags, const DXGI_PRESENT_PARAMETERS* params, ID3D12CommandQueue* queue,
                    bool plain_swap_chain, bool outermost);

    // Stores the one job (a pending one is flushed first), holds references to
    // the swap chain and the queue until its Present returned, copies *params.
    // False: the worker could not be started (nothing was taken).
    bool submit(uint64_t id, PresentFn fn, IDXGISwapChain3* swap_chain, UINT sync_interval, UINT flags,
                const DXGI_PRESENT_PARAMETERS* params, Clock::time_point deadline, ID3D12CommandQueue* queue,
                std::function<void()> before_present = {});

    // A job pending or running: present it NOW and block until its Present
    // call returned. One atomic load when there is none. A no-op on the worker
    // thread (its own Present re-entering the hook).
    void flush(FlushBy by = FlushBy::OTHER);

    bool pending() const { return m_busy.load(std::memory_order_acquire); }
    bool on_worker_thread() const;

    // The last try_submit() was refused (present thread only).
    bool last_refused() const { return m_last_refused; }

    // The last completed job's Result, once.
    bool take_result(Result& out);

private:
    struct Job {
        uint64_t id{0};
        PresentFn fn{nullptr};
        Microsoft::WRL::ComPtr<IDXGISwapChain3> swap_chain{};
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue{};
        UINT sync_interval{0};
        UINT flags{0};
        bool has_params{false};
        DXGI_PRESENT_PARAMETERS params{};
        Clock::time_point deadline{};
        std::function<void()> before_present{}; // Request::before_present
    };

    void worker();
    void run(Job& job);
    // False: interrupted by a flush or shutdown before the deadline.
    bool wait_deadline(Clock::time_point deadline);
    void ensure_fence(ID3D12CommandQueue* queue);
    double measure_queue_idle(uint64_t value, double t_return);
    void refuse(const char* reason);
    void log_failure(HRESULT hr);

    mutable std::mutex m_mtx{};
    std::condition_variable m_done_cv{};
    std::thread m_thread{};
    std::atomic<DWORD> m_worker_tid{0};
    std::atomic<bool> m_busy{false};     // a job is pending or its Present call is running
    std::atomic<bool> m_flush{false};    // present the job now
    std::atomic<uint8_t> m_flush_by{0};  // FlushBy of the flush that set it
    std::atomic<bool> m_shutdown{false};
    std::atomic<bool> m_has_result{false};
    bool m_has_job{false};               // m_mtx
    bool m_start_failed{false};          // m_mtx, sticky
    Job m_job{};                         // m_mtx
    Result m_result{};                   // m_mtx
    HANDLE m_wake{nullptr};              // auto-reset: job / flush / shutdown

    // Present thread only.
    bool m_last_refused{false};
    const char* m_refused_logged{nullptr};

    // Worker thread only.
    HANDLE m_timer{nullptr};
    HANDLE m_fence_event{nullptr};
    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence{};
    ID3D12Device* m_fence_device{nullptr}; // identity only
    uint64_t m_fence_value{0};
    bool m_fence_failed_logged{false};
    HRESULT m_failures_logged[8]{};
    uint32_t m_failures_logged_n{0};
};
