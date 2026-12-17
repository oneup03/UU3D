#pragma once

#include <cstdint>
#include <unordered_map>

#include <d3d11on12.h>
#include <d3d12.h>
#include <wrl.h>

#include "Flat3DKatanga.hpp"

// DX12 Katanga publisher. The Katanga shared texture is a D3D11 (KMT) shared
// resource, so we bridge via D3D11On12: an interop D3D11 device wraps the
// composited D3D12 eye textures as D3D11 resources, and the embedded D3D11
// Flat3DKatanga renders the shared side-by-side texture + publishes the handle
// on that device. The interop context is isolated from the game's, so the
// shader pass has no game-state concern.
namespace vrmod::flat3d {

class Flat3DKatangaD3D12 {
public:
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    bool ensure(ID3D12Device* device, ID3D12CommandQueue* queue,
                uint32_t eye_w, uint32_t eye_h, DXGI_FORMAT eye_format);

    // eye_left/eye_right are the composited D3D12 per-eye textures (in
    // PIXEL_SHADER_RESOURCE state). Wraps them as D3D11, hands them to the
    // shared D3D11 Katanga helper, then releases the wrap.
    //
    // ready_on_gpu: when the frame-ready event is signalled.
    //   false - at once, as always: the draws are queued, and the viewer's own
    //           wake-to-copy path covers the short time until they run.
    //   true  - when the game's queue has reached those draws (a fence). With
    //           frame generation the generated pair's draws sit behind the
    //           whole rendered frame (12-19 ms measured), so an event at
    //           submit time woke the viewer for a picture that was not there
    //           yet, and the real pair - published later by exactly that lag,
    //           so that both LAND evenly - had its event only a few ms after
    //           the generated one's. A viewer that takes one frame per event
    //           (NV3D-Glass, WibbleWobble) then dropped one of the two.
    void present(ID3D12Resource* eye_left, ID3D12Resource* eye_right, bool ready_on_gpu = false);

    void shutdown();
    bool available() const { return m_katanga.available(); }

private:
    ID3D11Texture2D* wrap(ID3D12Resource* d3d12_res); // cached per resource

    ComPtr<ID3D11Device> m_d11{};
    ComPtr<ID3D11DeviceContext> m_ctx{};
    ComPtr<ID3D11On12Device> m_on12{};

    // For ready_on_gpu: the queue the interop device submits to, and a fence on it.
    ComPtr<ID3D12CommandQueue> m_queue{};
    ComPtr<ID3D12Fence> m_fence{};
    uint64_t m_fence_value{0};

    struct Wrapped {
        ComPtr<ID3D11Texture2D> tex11{};
    };
    std::unordered_map<ID3D12Resource*, Wrapped> m_wrapped{};

    Flat3DKatanga m_katanga{}; // reused D3D11 publisher path
    bool m_ready{false};
};

} // namespace vrmod::flat3d
