#pragma once

#include <span>

#include <d3d12.h>
#include <dxgi.h>
#include <mutex>
#include <wrl.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <../../directxtk12-src/Inc/GraphicsMemory.h>
#include <../../directxtk12-src/Inc/SpriteBatch.h>
#include <../../directxtk12-src/Inc/DescriptorHeap.h>
#include <../../directxtk12-src/Src/d3dx12.h>

#include "d3d12/CommandContext.hpp"
#include "d3d12/TextureContext.hpp"
#include "d3d12/DepthStencilObserver.hpp"

#include "flat3d/Flat3DCompositorD3D12.hpp"
#include "flat3d/Flat3DKatangaD3D12.hpp"

#include "PDAFWPlugin.h"

class VR;

namespace vrmod {
class D3D12Component {
public:
    EyeFrameBuffers m_eyeFrameBuffers;

public:
    D3D12Component()
        : m_openvr{this}
    {

    }

    vr::EVRCompositorError on_frame(VR* vr);
    vr::EVRCompositorError on_frame_flat3d(VR* vr);
    void on_post_present(VR* vr);
    void on_reset(VR* vr);

    void force_reset() { m_force_reset = true; }

    const auto& get_backbuffer_size() const { return m_backbuffer_size; }

    auto is_initialized() const { return m_openvr.left_eye_tex[0].texture != nullptr; }

    auto& openxr() { return m_openxr; }
    auto& get_openvr_ui_tex() { return m_openvr.ui_tex; }

private:
    bool setup();
    std::unique_ptr<DirectX::DX12::SpriteBatch> setup_sprite_batch_pso(
        DXGI_FORMAT output_format, 
        std::span<const uint8_t> vs = {}, std::span<const uint8_t> ps = {},
        std::optional<DirectX::SpriteBatchPipelineStateDescription> pd = std::nullopt
    );

    void draw_spectator_view(ID3D12GraphicsCommandList* command_list, bool is_right_eye_frame);
    void clear_backbuffer();
    bool ensure_2d_screen_textures(ID3D12Device* device, const D3D12_RESOURCE_DESC& base_desc);
    // [legacy-afw] The SHf / Dune mono-scene expansion, the UE5.8 converted-UI
    // slot pool, the Halo Electra staging texture and the UI alpha-invert
    // texture are all Joey-Merged features; they are not carried on this branch.

    enum class ShfSceneMode {
        Unknown,
        Stereo3D,
        Mono2D,
    };

    static const char* shf_scene_mode_name(ShfSceneMode mode);
    ShfSceneMode classify_shf_scene_mode(const D3D12_RESOURCE_DESC& source_desc, const D3D12_RESOURCE_DESC& real_desc) const;

    // Flat3D AFW: reproject the freshly-rendered eye (left half of double_wide)
    // into the other eye via the PDAFWPlugin, consuming the globally-harvested
    // DLSS / raw-buffer depth + motion vectors. Returns the warped other-eye
    // texture (left in ALL_SHADER_RESOURCE), or nullptr when AFW is inactive /
    // the plugin is the dummy / depth isn't live yet (caller falls back to plain
    // AFR). Defined in D3D12Component_Flat3D.cpp. See on_frame_flat3d.
    ID3D12Resource* run_flat3d_framewarp(
        VR* vr,
        ID3D12Resource* double_wide,
        uint32_t eye_w, uint32_t eye_h,
        DXGI_FORMAT eye_format,
        DXGI_FORMAT backbuffer_format,
        bool extreme,
        uint32_t backbuffer_index,
        ID3D12Resource* fallback_depth,                 // Flat3D depth-source scene depth for this frame (may be null)
        D3D12_RESOURCE_STATES fallback_depth_state);   // the state that resource rests in

    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    ComPtr<ID3D12Resource> m_prev_backbuffer{};
    std::array<d3d12::CommandContext, 3> m_generic_commands{};

    d3d12::TextureContext m_backbuffer_copy{};

    d3d12::TextureContext m_game_ui_tex{};
    // Off-screen destination for the UI alpha-invert pass. The invert used to
    // render the UI texture onto ITSELF (src == dst), an illegal simultaneous
    // SRV+RTV bind that removed the device on some titles (FF7 Rebirth). We now
    // invert into this separate texture and route the UI through it.
    d3d12::TextureContext m_ui_invert_tex{};
    static constexpr uint32_t UE58_CONVERTED_UI_SLOT_COUNT = 3;
    // Slate can rotate native D3D12 resources between frames. Keep each source
    // SRV alive until the conversion command list that binds it has completed.
    static constexpr uint32_t UE58_SLATE_UI_SOURCE_SLOT_COUNT = UE58_CONVERTED_UI_SLOT_COUNT + 1;
    struct UE58SlateUiSourceSlot {
        d3d12::TextureContext texture{};
        uint32_t conversion_references{};
    };
    std::array<UE58SlateUiSourceSlot, UE58_SLATE_UI_SOURCE_SLOT_COUNT> m_ue58_ui_source_slots{};
    std::array<d3d12::TextureContext, UE58_CONVERTED_UI_SLOT_COUNT> m_ue58_converted_ui_tex{};
    uint32_t m_ue58_converted_ui_slot_cursor{};
    d3d12::TextureContext* m_ue58_active_converted_ui_tex{};
    uint32_t m_ue58_active_converted_ui_slot{UE58_CONVERTED_UI_SLOT_COUNT};
    std::array<int32_t, UE58_CONVERTED_UI_SLOT_COUNT> m_ue58_converted_ui_source_slots{ -1, -1, -1 };
    std::array<uint64_t, UE58_CONVERTED_UI_SLOT_COUNT> m_ue58_converted_ui_consumer_fence_values{};
    ComPtr<ID3D12Fence> m_ue58_converted_ui_consumer_fence{};
    uint64_t m_ue58_converted_ui_consumer_fence_value{};
    d3d12::TextureContext m_game_tex{};
    d3d12::TextureContext m_scene_capture_tex{};
    std::array<d3d12::CommandContext, 3> m_game_tex_commands{};
    std::array<d3d12::TextureContext, 2> m_2d_screen_tex{};
    std::vector<std::unique_ptr<d3d12::TextureContext>> m_backbuffer_textures{};

    std::unique_ptr<DirectX::DX12::GraphicsMemory> m_graphics_memory{};
    std::unique_ptr<DirectX::DX12::SpriteBatch> m_backbuffer_batch{};
    std::unique_ptr<DirectX::DX12::SpriteBatch> m_game_batch{};
    std::unique_ptr<DirectX::DX12::SpriteBatch> m_ui_batch_alpha_invert{};

    ID3D12Resource* m_last_checked_native{nullptr};

    // Mimicking what OpenXR does.
    struct OpenVR {
        OpenVR(D3D12Component* p) : parent{p} {}
        
        d3d12::TextureContext& get_left() {
            auto& ctx = this->left_eye_tex[this->texture_counter % left_eye_tex.size()];

            return ctx;
        }

        d3d12::TextureContext& get_right() {
            auto& ctx = this->right_eye_tex[this->texture_counter % right_eye_tex.size()];

            return ctx;
        }

        d3d12::TextureContext& acquire_left() {
            auto& ctx = get_left();
            ctx.commands.wait(INFINITE);

            return ctx;
        }

        d3d12::TextureContext& acquire_right() {
            auto& ctx = get_right();
            ctx.commands.wait(INFINITE);

            return ctx;
        }

        void copy_left(ID3D12Resource* src, D3D12_RESOURCE_STATES src_state = D3D12_RESOURCE_STATE_PRESENT) {
            auto& ctx = this->acquire_left();
            //ctx.commands.copy(src, ctx.texture.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            // Copy the left half of the backbuffer to the left eye texture.
            D3D12_BOX src_box{};
            src_box.left = 0;
            src_box.top = 0;
            src_box.right = parent->m_backbuffer_size[0] / 2;
            src_box.bottom = parent->m_backbuffer_size[1];
            src_box.front = 0;
            src_box.back = 1;
            ctx.commands.copy_region(src, ctx.texture.Get(), &src_box, src_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            ctx.commands.execute();
        }

        void copy_right(ID3D12Resource* src, D3D12_RESOURCE_STATES src_state = D3D12_RESOURCE_STATE_PRESENT) {
            auto& ctx = this->acquire_right();
            //ctx.commands.copy(src, ctx.texture.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            // Copy the right half of the backbuffer to the right eye texture.
            D3D12_BOX src_box{};
            src_box.left = parent->m_backbuffer_size[0] / 2;
            src_box.top = 0;
            src_box.right = parent->m_backbuffer_size[0];
            src_box.bottom = parent->m_backbuffer_size[1];
            src_box.front = 0;
            src_box.back = 1;
            ctx.commands.copy_region(src, ctx.texture.Get(), &src_box, src_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            ctx.commands.execute();
        }
        
        // For AFR
        void copy_left_to_right(ID3D12Resource* src, D3D12_RESOURCE_STATES src_state = D3D12_RESOURCE_STATE_PRESENT) {
            auto& ctx = this->acquire_right();
            //ctx.commands.copy(src, ctx.texture.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            // Copy the right half of the backbuffer to the right eye texture.
            D3D12_BOX src_box{};
            src_box.left = 0;
            src_box.top = 0;
            src_box.right = parent->m_backbuffer_size[0] / 2;
            src_box.bottom = parent->m_backbuffer_size[1];
            src_box.front = 0;
            src_box.back = 1;
            ctx.commands.copy_region(src, ctx.texture.Get(), &src_box, src_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            ctx.commands.execute();
        }

        std::array<d3d12::TextureContext, 3> left_eye_tex{};
        std::array<d3d12::TextureContext, 3> right_eye_tex{};
        d3d12::TextureContext ui_tex{};
        uint32_t texture_counter{0};
        D3D12Component* parent{};

        friend class D3D12Component;
    } m_openvr;

    struct OpenXR {
        void initialize(XrSessionCreateInfo& session_info);
        std::optional<std::string> create_swapchains();
        void destroy_swapchains();
        void copy(uint32_t swapchain_idx, ID3D12Resource* src,
            std::optional<std::function<void(d3d12::CommandContext&, ID3D12Resource*)>> pre_commands = std::nullopt,
            std::optional<std::function<void(d3d12::CommandContext&)>> additional_commands = std::nullopt,
            D3D12_RESOURCE_STATES src_state = D3D12_RESOURCE_STATE_PRESENT, D3D12_BOX* src_box = nullptr);

        void copy(uint32_t swapchain_idx, ID3D12Resource* src,
            D3D12_RESOURCE_STATES src_state = D3D12_RESOURCE_STATE_PRESENT, D3D12_BOX* src_box = nullptr)
        {
            this->copy(swapchain_idx, src, std::nullopt, std::nullopt, src_state, src_box);
        }
        void wait_for_all_copies() {
            std::scoped_lock _{this->mtx};

            for (auto& it : this->contexts) {
                for (auto& texture_ctx : it.second.texture_contexts) {
                    texture_ctx->commands.wait(INFINITE);
                }
            }
        }

        bool ever_acquired(uint32_t swapchain_idx) {
            std::scoped_lock _{this->mtx};

            auto it = this->contexts.find(swapchain_idx);
            if (it == this->contexts.end()) {
                return false;
            }

            return it->second.ever_acquired;
        }

        XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};

        struct SwapchainContext {
            std::vector<XrSwapchainImageD3D12KHR> textures{};
            std::vector<std::unique_ptr<d3d12::TextureContext>> texture_contexts{};
            uint32_t num_textures_acquired{0};
            uint32_t last_acquired_texture{0};
            bool ever_acquired{false};
        };

        std::unordered_map<uint32_t, SwapchainContext> contexts{};
        std::recursive_mutex mtx{};
        std::array<uint32_t, 2> last_resolution{};
        bool made_depth_with_null_defaults{false};

        friend class D3D12Component;
    } m_openxr;

    uint32_t m_backbuffer_size[2]{};

    flat3d::Flat3DCompositorD3D12 m_flat3d_compositor{};
    flat3d::Flat3DKatangaD3D12 m_flat3d_katanga12{};

    // Flat3D AFW per-object motion vectors (no DLSS): a compute pass that decodes
    // UE's velocity buffer (RGBA16_UNORM, moving objects only) into pixel-space
    // motion vectors in the plugin's R16G16_FLOAT MV buffer. Records on its own
    // command ring and executes on the game queue ahead of the plugin's warp
    // list. Defined in D3D12Component_Flat3D.cpp.
    struct AfwVelocityDecode {
        static constexpr uint32_t kRing = 3;
        ComPtr<ID3D12RootSignature> root_sig{};
        ComPtr<ID3D12PipelineState> pso{};
        d3d12::CommandContext cmds[kRing]{};
        ComPtr<ID3D12Resource> cb[kRing]{}; // upload-heap constant buffers, persistently mapped
        void* cb_mapped[kRing]{};
        uint32_t frame{0};
        bool attempted{false};
        bool ready{false};
    };
    struct AfwVelocityDecodeParams {
        const TextureDesc* velocity{};          // UE velocity copy (plugin TextureDesc, SRV in the plugin heap)
        TextureDesc* out_mv{};                  // plugin MV buffer (R16G16_FLOAT, UAV in the plugin heap)
        const TextureDesc* depth{};             // plugin per-eye depth (SRV); read when add_camera_motion
        ID3D12Resource* depth_copy_src{};       // optional: copied into *depth first (Flat3D depth-source fallback)
        D3D12_RESOURCE_STATES depth_copy_src_state{D3D12_RESOURCE_STATE_COMMON};
        glm::mat4 clip_to_view{1.0f};           // current eye
        glm::mat4 view_to_world{1.0f};
        glm::mat4 prev_world_to_view{1.0f};     // the frame the vectors must point at
        glm::mat4 prev_view_to_clip{1.0f};
        bool add_camera_motion{false};
        float scale_x{1.0f};
        float scale_y{1.0f};
    };
    AfwVelocityDecode m_afw_velocity_decode{};
    bool ensure_afw_velocity_decode(ID3D12Device* device);
    bool run_afw_velocity_decode(VR* vr, const AfwVelocityDecodeParams& p);

    // Flat3D "DSV Observer" depth source: API-level scene-depth capture via the
    // D3D12Hook depth-stencil observer (no engine hook). See DepthStencilObserver.
    d3d12::DepthStencilCaptureObserver m_flat3d_depth_observer{};

    // Frame generation: the DSV observer's capture generation seen by the last
    // present (a snapshot is this frame's only if the generation moved since).
    uint64_t m_flat3d_fg_dsv_generation{0};
    uint64_t m_flat3d_fg_timestamp_hz{0};
    // Native frame generation: the DSV observer generations (normal / first-pass
    // copy) at the last scene-fresh present - a Native snapshot is this frame's
    // when it moved since the previous fresh present, present-only frames in
    // between capture nothing. NSF left-depth verdict bookkeeping.
    uint64_t m_flat3d_fg_dsv_fresh_generation{0};
    uint64_t m_flat3d_fg_dsv_first_generation{0};
    uint32_t m_flat3d_fg_nsf_last_windows{0};
    std::chrono::steady_clock::time_point m_flat3d_fg_nsf_bad_since{};

public:
    // Native frame generation inputs ready (the skip may run). Any thread.
    bool get_flat3d_framegen_native_ready() const {
        return m_flat3d_compositor.framegen_native_ready();
    }
    // Diagnostic string for the 3D Display page's DSV Observer status line.
    std::string get_flat3d_depth_trace_summary() const {
        return m_flat3d_depth_observer.depth_trace_summary();
    }
    // The game's upscaler takes this resource as its depth input (NGX hook, any
    // thread): the DSV Observer's scene depth among same-shaped depth targets.
    void note_flat3d_scene_depth(ID3D12Resource* depth, ID3D12GraphicsCommandList* command_list) {
        m_flat3d_depth_observer.note_scene_depth_hint(depth, command_list);
    }

    // Per-eye frame generation (Flat3D, D3D12): backend state for the arming
    // predicate (cheap, any thread) and the 3D Display page's status block.
    flat3d::Flat3DCompositorD3D12::FrameGenBackend get_flat3d_framegen_backend() const {
        return m_flat3d_compositor.framegen_backend();
    }
    flat3d::Flat3DCompositorD3D12::FrameGenStatus get_flat3d_framegen_status() const {
        return m_flat3d_compositor.framegen_status();
    }

private:

    uint32_t m_last_rendered_frame{0};
    bool m_force_reset{true};
    bool m_last_afr_state{false};
    bool m_submitted_left_eye{false};
};
} // namespace vrmod