#include <algorithm>
#include <exception>
#include <iterator>

#include <spdlog/spdlog.h>

#include "DeferredPresent.hpp"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {
using namespace std::chrono;

constexpr auto kSpin = microseconds(500);  // spun, not slept, before a deadline
constexpr auto kMaxAhead = milliseconds(100); // a deadline further away is clamped (sanity)
constexpr DWORD kQueueIdleWaitMs = 100;    // measurement only

double steady_seconds(DeferredPresent::Clock::time_point t) {
    return duration<double>(t.time_since_epoch()).count();
}

HANDLE create_timer() {
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (h == nullptr) {
        h = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    return h;
}

// Arms `timer` to fire kSpin before `deadline` (relative due time). False when
// the deadline is within kSpin or the timer could not be set.
bool arm_timer(HANDLE timer, DeferredPresent::Clock::time_point deadline) {
    const auto left = deadline - DeferredPresent::Clock::now();
    if (timer == nullptr || left <= kSpin) {
        return false;
    }
    // 100 ns units, negative = relative.
    const auto sleep_for = duration_cast<duration<long long, std::ratio<1, 10000000>>>(left - kSpin);
    LARGE_INTEGER due{};
    due.QuadPart = -sleep_for.count();
    return due.QuadPart < 0 && SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0);
}
} // namespace

DeferredPresent::~DeferredPresent() {
    flush();
    {
        std::scoped_lock lock{m_mtx};
        m_shutdown.store(true, std::memory_order_release);
    }
    if (m_wake != nullptr) {
        SetEvent(m_wake);
    }
    if (m_thread.joinable()) {
        m_thread.join();
    }
    if (m_wake != nullptr) {
        CloseHandle(m_wake);
        m_wake = nullptr;
    }
}

bool DeferredPresent::can_defer_params(const DXGI_PRESENT_PARAMETERS* params) {
    return params == nullptr ||
           (params->DirtyRectsCount == 0 && params->pScrollRect == nullptr && params->pScrollOffset == nullptr);
}

bool DeferredPresent::on_worker_thread() const {
    const DWORD tid = m_worker_tid.load(std::memory_order_acquire);
    return tid != 0 && tid == GetCurrentThreadId();
}

void DeferredPresent::refuse(const char* reason) {
    m_last_refused = true;
    if (m_refused_logged != reason) {
        m_refused_logged = reason;
        spdlog::warn("[Flat3D][pace] deferred Present not available: {} - frame pacing is off", reason);
    }
}

bool DeferredPresent::try_submit(const Request& request, PresentFn fn, IDXGISwapChain3* swap_chain, UINT sync_interval,
                                 UINT flags, const DXGI_PRESENT_PARAMETERS* params, ID3D12CommandQueue* queue,
                                 bool plain_swap_chain, bool outermost) {
    const char* why = nullptr;
    BOOL fullscreen = FALSE;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if (fn == nullptr || swap_chain == nullptr) {
        why = "no Present to call";
    } else if (!plain_swap_chain) {
        why = "Proton or frame generation swap chain";
    } else if (!outermost) {
        why = "nested Present";
    } else if (!can_defer_params(params)) {
        why = "Present1 with dirty rects or scrolling";
    } else if (SUCCEEDED(swap_chain->GetFullscreenState(&fullscreen, nullptr)) && fullscreen) {
        why = "exclusive fullscreen";
    } else if (FAILED(swap_chain->GetDesc1(&desc)) || desc.BufferCount < 3) {
        // With two buffers the engine's next frame can write the buffer that is
        // still on screen before the deferred Present is queued.
        why = "fewer than 3 back buffers";
    } else if (!submit(request.id, fn, swap_chain, sync_interval, flags, params, request.deadline, queue,
                       request.before_present)) {
        why = "worker thread could not be started";
    }

    if (why == nullptr) {
        m_last_refused = false;
        return true;
    }
    refuse(why);
    return false;
}

bool DeferredPresent::submit(uint64_t id, PresentFn fn, IDXGISwapChain3* swap_chain, UINT sync_interval, UINT flags,
                             const DXGI_PRESENT_PARAMETERS* params, Clock::time_point deadline,
                             ID3D12CommandQueue* queue, std::function<void()> before_present) {
    if (fn == nullptr || swap_chain == nullptr || !can_defer_params(params)) {
        return false;
    }

    flush(); // one job at a time, in order

    {
        std::unique_lock lock{m_mtx};
        if (m_shutdown.load(std::memory_order_acquire) || m_start_failed) {
            return false;
        }

        if (!m_thread.joinable()) {
            if (m_wake == nullptr) {
                m_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
            if (m_wake == nullptr) {
                m_start_failed = true;
                spdlog::error("[Flat3D][pace] deferred Present: CreateEvent failed ({})", GetLastError());
                return false;
            }
            try {
                m_thread = std::thread{[this] { worker(); }};
            } catch (const std::exception& e) {
                m_start_failed = true;
                spdlog::error("[Flat3D][pace] deferred Present: the worker thread could not be started: {}", e.what());
                return false;
            }
            spdlog::info("[Flat3D][pace] deferred Present: worker thread started");
        }

        Job job{};
        job.id = id;
        job.fn = fn;
        job.swap_chain = swap_chain; // AddRef until the Present returned
        job.queue = queue;
        job.sync_interval = sync_interval;
        job.flags = flags;
        job.has_params = params != nullptr;
        if (params != nullptr) {
            job.params = *params; // no pointers in it (can_defer_params)
        }
        job.deadline = (std::min)(deadline, Clock::now() + kMaxAhead);
        job.before_present = std::move(before_present);

        m_job = std::move(job);
        m_has_job = true;
        m_flush.store(false, std::memory_order_release);
        m_flush_by.store(0, std::memory_order_release);
        m_busy.store(true, std::memory_order_release);
    }

    SetEvent(m_wake);
    return true;
}

void DeferredPresent::flush(FlushBy by) {
    if (!m_busy.load(std::memory_order_acquire)) {
        return;
    }
    if (on_worker_thread()) {
        // The worker's own Present re-entering the hook: it is the job.
        return;
    }

    std::unique_lock lock{m_mtx};
    if (!m_busy.load(std::memory_order_acquire)) {
        return;
    }
    if (!m_flush.exchange(true, std::memory_order_acq_rel)) {
        m_flush_by.store((uint8_t)by, std::memory_order_release);
    }
    SetEvent(m_wake);
    while (!m_done_cv.wait_for(lock, seconds(1), [this] { return !m_busy.load(std::memory_order_acquire); })) {
        spdlog::warn("[Flat3D][pace] still waiting for the deferred Present to return");
    }
}

bool DeferredPresent::take_result(Result& out) {
    if (!m_has_result.load(std::memory_order_acquire)) {
        return false;
    }
    std::scoped_lock lock{m_mtx};
    if (!m_has_result.load(std::memory_order_relaxed)) {
        return false;
    }
    out = m_result;
    m_has_result.store(false, std::memory_order_relaxed);
    return true;
}

void DeferredPresent::worker() {
    // First: a Present re-entering the hook from this thread must see it.
    m_worker_tid.store(GetCurrentThreadId(), std::memory_order_release);
    SetThreadDescription(GetCurrentThread(), L"UU3D deferred present");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    m_timer = create_timer();
    m_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (m_timer == nullptr) {
        spdlog::warn("[Flat3D][pace] deferred Present: no waitable timer ({}), sleeping in 1 ms steps",
                     GetLastError());
    }

    for (;;) {
        Job job{};
        bool have = false;
        {
            std::scoped_lock lock{m_mtx};
            if (m_has_job) {
                job = m_job; // copies the references; m_job keeps its own until done
                have = true;
            } else if (m_shutdown.load(std::memory_order_acquire)) {
                break;
            }
        }
        if (!have) {
            WaitForSingleObject(m_wake, INFINITE);
            continue;
        }
        run(job);
    }

    m_fence.Reset();
    if (m_fence_event != nullptr) {
        CloseHandle(m_fence_event);
        m_fence_event = nullptr;
    }
    if (m_timer != nullptr) {
        CloseHandle(m_timer);
        m_timer = nullptr;
    }
}

bool DeferredPresent::wait_deadline(Clock::time_point deadline) {
    const auto interrupted = [this] {
        return m_flush.load(std::memory_order_acquire) || m_shutdown.load(std::memory_order_acquire);
    };

    for (;;) {
        if (interrupted()) {
            return false;
        }
        const auto left = deadline - Clock::now();
        if (left <= kSpin) {
            break;
        }
        if (arm_timer(m_timer, deadline)) {
            const HANDLE handles[2]{m_timer, m_wake};
            WaitForMultipleObjects(2, handles, FALSE, (DWORD)kMaxAhead.count());
        } else {
            // No timer: sleep on the wake event (whole ms, coarse), then spin.
            const auto ms = duration_cast<milliseconds>(left - kSpin).count();
            WaitForSingleObject(m_wake, (DWORD)(std::max)(ms - 1, 1LL));
        }
        // Woken by the timer, a flush / shutdown, or a stale wake: check again.
    }

    while (Clock::now() < deadline) {
        if (interrupted()) {
            return false;
        }
        YieldProcessor();
    }
    return true;
}

void DeferredPresent::run(Job& job) {
    const bool on_time = wait_deadline(job.deadline);
    const FlushBy flushed_by = on_time ? FlushBy::NONE : (FlushBy)m_flush_by.load(std::memory_order_acquire);

    // What goes with this present (Katanga: the pair's publish), first: the
    // fence below then also covers the GPU work it submits.
    if (job.before_present) {
        try {
            job.before_present();
        } catch (const std::exception& e) {
            spdlog::error("[Flat3D][pace] deferred Present: the pre-present step threw: {}", e.what());
        } catch (...) {
            spdlog::error("[Flat3D][pace] deferred Present: the pre-present step threw an unknown exception");
        }
    }

    // Measurement: a fence on the queue right before the Present call.
    uint64_t fence_value = 0;
    if (job.queue != nullptr) {
        ensure_fence(job.queue.Get());
        if (m_fence != nullptr) {
            fence_value = ++m_fence_value;
            if (FAILED(job.queue->Signal(m_fence.Get(), fence_value))) {
                fence_value = 0;
            }
        }
    }

    const double t_call = steady_seconds(Clock::now());
    HRESULT hr = E_FAIL;
    try {
        hr = job.fn(job.swap_chain.Get(), job.sync_interval, job.flags, job.has_params ? &job.params : nullptr);
    } catch (const std::exception& e) {
        spdlog::error("[Flat3D][pace] deferred Present threw: {}", e.what());
        hr = E_FAIL;
    } catch (...) {
        spdlog::error("[Flat3D][pace] deferred Present threw an unknown exception");
        hr = E_FAIL;
    }
    const double t_return = steady_seconds(Clock::now());

    job.swap_chain.Reset();
    job.queue.Reset();

    // Done: the next present (or resize) may go on.
    {
        std::scoped_lock lock{m_mtx};
        m_job = {};
        m_has_job = false;
        m_flush.store(false, std::memory_order_release);
        m_busy.store(false, std::memory_order_release);
    }
    m_done_cv.notify_all();

    if (FAILED(hr)) {
        log_failure(hr);
    }

    Result r{};
    r.id = job.id;
    r.t_present_call_s = t_call;
    r.t_present_return_s = t_return;
    r.t_queue_idle_s = fence_value != 0 ? measure_queue_idle(fence_value, t_return) : t_return;
    r.flushed = !on_time;
    r.flushed_by = flushed_by;
    r.hr = hr;

    std::scoped_lock lock{m_mtx};
    m_result = r;
    m_has_result.store(true, std::memory_order_release);
}

void DeferredPresent::ensure_fence(ID3D12CommandQueue* queue) {
    Microsoft::WRL::ComPtr<ID3D12Device> device{};
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr) {
        return;
    }
    if (m_fence != nullptr && m_fence_device == device.Get()) {
        return;
    }

    m_fence.Reset();
    m_fence_value = 0;
    m_fence_device = device.Get();
    if (m_fence_event == nullptr || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)))) {
        m_fence.Reset();
        if (!m_fence_failed_logged) {
            m_fence_failed_logged = true;
            spdlog::warn("[Flat3D][pace] deferred Present: no fence - the shown time is the Present return");
        }
    }
}

double DeferredPresent::measure_queue_idle(uint64_t value, double t_return) {
    if (m_fence->GetCompletedValue() >= value) {
        return t_return;
    }
    // Auto-reset event: clear a late signal of an earlier value first.
    ResetEvent(m_fence_event);
    if (FAILED(m_fence->SetEventOnCompletion(value, m_fence_event))) {
        return t_return;
    }

    const auto give_up = Clock::now() + milliseconds(kQueueIdleWaitMs);
    for (;;) {
        const auto left = duration_cast<milliseconds>(give_up - Clock::now()).count();
        if (left <= 0) {
            break;
        }
        const HANDLE handles[2]{m_fence_event, m_wake};
        const DWORD w = WaitForMultipleObjects(2, handles, FALSE, (DWORD)left);
        if (w == WAIT_OBJECT_0 && m_fence->GetCompletedValue() < value) {
            continue; // an earlier value's late signal
        }
        break; // done, a new job / shutdown (the loop sees it), or failed
    }
    return steady_seconds(Clock::now());
}

void DeferredPresent::log_failure(HRESULT hr) {
    for (uint32_t i = 0; i < m_failures_logged_n; ++i) {
        if (m_failures_logged[i] == hr) {
            return;
        }
    }
    if (m_failures_logged_n < (uint32_t)std::size(m_failures_logged)) {
        m_failures_logged[m_failures_logged_n++] = hr;
    }
    spdlog::error("[Flat3D][pace] deferred Present failed: 0x{:08x}", (uint32_t)hr);
}
