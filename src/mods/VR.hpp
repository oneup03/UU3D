#pragma once

#define NOMINMAX

#include <memory>
#include <string>
#include <string_view>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sdk/Math.hpp>

#include "vr/runtimes/OpenVR.hpp"
#include "vr/runtimes/OpenXR.hpp"
#include "vr/runtimes/Flat3D.hpp"

#include "vr/D3D11Component.hpp"
#include "vr/D3D12Component.hpp"
#include "vr/OverlayComponent.hpp"
#include "vr/flat3d/Flat3DHdr.hpp"

#include "vr/FFakeStereoRenderingHook.hpp"
#include "vr/RenderTargetPoolHook.hpp"
#include "vr/CVarManager.hpp"

#include "Mod.hpp"
#include "vr/SteamFrameInput.hpp"
#include "vr/GamepadRecovery.hpp"
#include "vr/NativeOpenXRAsyncWorker.hpp"
#include "vr/NativeOpenXRWaitOnly.hpp"

#undef max
#include <tracy/Tracy.hpp>

#include "PDAFWPlugin.h"

#include "vr/UpscaleHelper.hpp"

class VR : public Mod {
public:
    CameraData cameraData[2];
    CameraDataMVCorrection cameraDataForMV[2];
    D3D12RendererAPI* d3d12Renderer = nullptr;
    // AFW init is retried until it succeeds: the plugin device + raw D3D12 hooks
    // once (m_framewarp_device_initialized), and the DLSS/NGX hooks once nvngx.dll
    // has loaded (m_ngx_hooks_installed — it loads lazily when the game first uses
    // DLSS, which can be well after the VR mod initializes).
    bool m_framewarp_device_initialized = false;
    bool m_ngx_hooks_installed = false;

    // Plugin-free capture of the DLSS input depth for the Flat3D "DLSS Depth"
    // source: an owned per-eye copy made with our OWN D3D12 (game device +
    // CopyResource on the game's command list), independent of PDAFWPlugin.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_dlss_depth[2]{};
    std::mutex m_dlss_depth_mutex{};
    // Flat3D frame generation: the view's sub-rectangle of the DLSS input depth
    // (input depth subrect base + render subrect size) as of the last
    // EvaluateFeature, and the render frame it was recorded in (-1 = none).
    std::atomic<uint32_t> fg_dlss_depth_rect[4]{};
    std::atomic<int> fg_dlss_depth_rect_frame{-1};
    // The same per view of the frame (Native Stereo: one EvaluateFeature per
    // view, named by its subrect position: left at x = 0, right at x >= half its
    // width; Native Stereo Fix: by evaluate order, the primary pass = left eye).
    std::atomic<uint32_t> fg_dlss_depth_rect_view[2][4]{};
    std::atomic<int> fg_dlss_depth_rect_view_frame[2]{-1, -1};
    // Evaluates seen since the present serial in fg_dlss_eval_serial (the NSF
    // evaluate order above).
    std::atomic<uint64_t> fg_dlss_eval_serial{0};
    std::atomic<uint32_t> fg_dlss_eval_count{0};
    std::atomic<uint32_t> fg_dlss_eval_views{0}; // Native: views named in that serial (bit per view)

    ID3D12Resource* rawDepthTex = NULL;
    ID3D12Resource* rawMotionVectorsTex = NULL;

    TextureDesc rawMVDesc[2];

    TextureDesc rawVelocityDesc[2]{{}, {}};

    TextureDesc uiBufferDesc{};
    TextureDesc depthDesc[2]{{}, {}};
    TextureDesc motionVectorsDesc[2]{{}, {}};

    // AFW depth feed bookkeeping. The two harvest paths (NGX EvaluateFeature hook,
    // NeverDLSS stencil-clear hook) stamp the render frame they last copied depth
    // into depthDesc[eye]; the Flat3D warp driver uses it to know whether this
    // frame's depth arrived, and otherwise feeds the warp from the Flat3D depth
    // source (DSV Observer / Engine Pool / Per-Draw) so AFW engages without DLSS.
    enum AfwDepthFeed : int32_t { AFW_DEPTH_FEED_NONE = 0, AFW_DEPTH_FEED_DLSS = 1, AFW_DEPTH_FEED_RAW = 2, AFW_DEPTH_FEED_FLAT3D = 3 };
    uint32_t afw_depth_fed_frame[2]{0, 0};
    std::atomic<int32_t> afw_depth_feed{AFW_DEPTH_FEED_NONE};

    // AFW motion-vector feed bookkeeping, same scheme. NONE = the plugin samples
    // the zeroed placeholder (depth-only reprojection). UE_VELOCITY = no DLSS /
    // raw MV harvest landed, so the Flat3D warp driver decoded UE's velocity
    // buffer (harvested per eye by the ResourceBarrier hook) into per-object
    // pixel motion vectors in motionVectorsDesc[eye] (D3D12Component's
    // run_afw_velocity_decode) and told the plugin they are ObjectOnly.
    enum AfwMvFeed : int32_t { AFW_MV_FEED_NONE = 0, AFW_MV_FEED_DLSS = 1, AFW_MV_FEED_RAW = 2, AFW_MV_FEED_UE_VELOCITY = 3 };
    uint32_t afw_mv_fed_frame[2]{0, 0};
    uint32_t afw_velocity_fed_frame[2]{0, 0};
    std::atomic<int32_t> afw_mv_feed{AFW_MV_FEED_NONE};

    UINT renderSize[2] = {0, 0};
    UINT finalSize[2] = {1, 1};
    float mvScale[2] = {1.0, 1.0};
    float jitterOffset[2] = {1.0, 1.0};

    int afw_since_inject_frame_count = 0;
    int last_dlss_frame_count = 0;
    int dlss_continue_frame_count = 0;

    bool is_afw_last_frame = false;
    int afw_switching_skip_frames = 0;
    int afw_resolution_change_skip_frames = 0;

    bool mDebug1 = false;
    bool mDebug2 = false;
    bool mDebug3 = false;
    int mDebug5 = 0;

    std::map<NVSDK_NGX_Handle*, NVSDK_NGX_Feature> vrNoneDLSSHandleMap;

    struct MatrixPair {
        Matrix4x4f curr;
        Matrix4x4f other;
    };
    MatrixPair render_view_inv_matrix[2][3]{};
    MatrixPair render_projection_matrix[2]{};
    int last_update_matrix_frame_count[2] = {0, 0};

    int last_update_camera_data_frame_count = 0;
    void update_camera_data(int frame_count);

    int get_render_frame_count() { return m_render_frame_count; };
    int get_vr_frame_count() { return m_frame_count; };

    bool is_enable_sharpening() { return m_enable_sharpening->value(); };
    float get_sharpness() { return m_sharpness->value(); };

    float get_ignore_motion_threshold() { return m_ignore_motion_threshold->value(); };

    bool is_left_eye() { return m_frame_count % 2 == m_left_eye_interval; };
    uint8_t get_left_eye_interval() const { return m_left_eye_interval; };

    bool is_use_uint64() { return m_use_uint64->value(); };
    bool is_fix_object_motion_vector() { return m_fix_object_motion_vector->value(); };
    bool is_afw_velocity_feed_enabled() { return m_afw_velocity_feed->value(); };
    float get_fix_object_motion_range() { return m_fix_object_motion_range->value(); };

    ShadingRate get_framewarp_shading_rate() { 
        auto value = m_framewarp_shading_rate->value();
        auto shading_rate = ShadingRate::ShadingRate_1X1;
        if (value == 0) {
            shading_rate = ShadingRate::ShadingRate_1X1;
        } else if (value == 1) {
            shading_rate = ShadingRate::ShadingRate_1X2;
        } else if (value == 2) {
            shading_rate = ShadingRate::ShadingRate_1X4;
        } else if (value == 3) {
            shading_rate = ShadingRate::ShadingRate_2X1;
        } else if (value == 4) {
            shading_rate = ShadingRate::ShadingRate_2X2;
        } else if (value == 5) {
            shading_rate = ShadingRate::ShadingRate_2X4;
        } else if (value == 6) {
            shading_rate = ShadingRate::ShadingRate_4X1;
        } else if (value == 7) {
            shading_rate = ShadingRate::ShadingRate_4X2;
        } else if (value == 8) {
            shading_rate = ShadingRate::ShadingRate_4X4;
        } 
        return shading_rate;
    }

    bool is_using_ultra_responsive() { return m_ultra_responsive->value(); };
    bool is_fix_moving_object_brightness_flickering() { return m_fix_moving_object_brightness_flickering->value(); };

    bool is_dlss_for_n_frame(int count) { return dlss_continue_frame_count > count; };
    bool is_no_dlss() { return (m_render_frame_count - last_dlss_frame_count) > 10; };
    bool is_never_dlss() { return (m_render_frame_count - last_dlss_frame_count) > 10 && last_dlss_frame_count == 0; };

    bool is_renderdoc = false;

public:
    nlohmann::json get_support_diagnostics();
    nlohmann::json get_health_snapshot();
    void draw_health_diagnostics();
    ~VR() override;

    enum RenderingMethod {
        NATIVE_STEREO = 0,
        SYNCHRONIZED = 1,
        ALTERNATING = 2,
        ALTERNATE_FRAMEWARP = 3,
    };

    enum SynchronizeStage {
        EARLY = 0,
        LATE = 1,
        VERY_LATE = 2,
    };

    enum SyncedSequentialMethod {
        SKIP_TICK = 0,
        SKIP_DRAW = 1,
    };

    enum AimMethod : int32_t {
        GAME,
        HEAD,
        RIGHT_CONTROLLER,
        LEFT_CONTROLLER,
        TWO_HANDED_RIGHT,
        TWO_HANDED_LEFT,
    };

    enum DPadMethod : int32_t {
        RIGHT_TOUCH,
        LEFT_TOUCH,
        LEFT_JOYSTICK,
        RIGHT_JOYSTICK,
        GESTURE_HEAD,
        GESTURE_HEAD_RIGHT,
        RIGHT_JOYSTICK_CLICK,
        LEFT_JOYSTICK_CLICK
    };

    enum HORIZONTAL_PROJECTION_OVERRIDE : int32_t {
        HORIZONTAL_DEFAULT,
        HORIZONTAL_SYMMETRIC,
        HORIZONTAL_MIRROR
    };

    enum VERTICAL_PROJECTION_OVERRIDE : int32_t {
        VERTICAL_DEFAULT,
        VERTICAL_SYMMETRIC,
        VERTICAL_MATCHED
    };

    static const inline std::string s_action_pose = "/actions/default/in/Pose";
    static const inline std::string s_action_grip_pose = "/actions/default/in/GripPose";
    static const inline std::string s_action_trigger = "/actions/default/in/Trigger";
    static const inline std::string s_action_grip = "/actions/default/in/Grip";
    static const inline std::string s_action_joystick = "/actions/default/in/Joystick";
    static const inline std::string s_action_joystick_click = "/actions/default/in/JoystickClick";

    static const inline std::string s_action_a_button_left = "/actions/default/in/AButtonLeft";
    static const inline std::string s_action_b_button_left = "/actions/default/in/BButtonLeft";
    static const inline std::string s_action_a_button_touch_left = "/actions/default/in/AButtonTouchLeft";
    static const inline std::string s_action_b_button_touch_left = "/actions/default/in/BButtonTouchLeft";

    static const inline std::string s_action_a_button_right = "/actions/default/in/AButtonRight";
    static const inline std::string s_action_b_button_right = "/actions/default/in/BButtonRight";
    static const inline std::string s_action_a_button_touch_right = "/actions/default/in/AButtonTouchRight";
    static const inline std::string s_action_b_button_touch_right = "/actions/default/in/BButtonTouchRight";

    static const inline std::string s_action_dpad_up = "/actions/default/in/DPad_Up";
    static const inline std::string s_action_dpad_right = "/actions/default/in/DPad_Right";
    static const inline std::string s_action_dpad_down = "/actions/default/in/DPad_Down";
    static const inline std::string s_action_dpad_left = "/actions/default/in/DPad_Left";
    static const inline std::string s_action_system_button = "/actions/default/in/SystemButton";
    static const inline std::string s_action_bumper = "/actions/default/in/Bumper";
    static const inline std::string s_action_start_button = "/actions/default/in/StartButton";
    static const inline std::string s_action_back_button = "/actions/default/in/BackButton";
    static const inline std::string s_action_trigger_axis = "/actions/default/in/TriggerAxis";
    static const inline std::string s_action_squeeze = "/actions/default/in/Squeeze";
    static const inline std::array<std::string, 10> s_touch_actions{
        "/actions/default/in/TriggerTouch", "/actions/default/in/GripTouch",
        "/actions/default/in/BumperTouch", "/actions/default/in/JoystickTouch",
        "/actions/default/in/DPad_UpTouch", "/actions/default/in/DPad_RightTouch",
        "/actions/default/in/DPad_DownTouch", "/actions/default/in/DPad_LeftTouch",
        "/actions/default/in/StartButtonTouch", "/actions/default/in/BackButtonTouch"
    };
    static const inline std::string s_action_thumbrest_touch_left = "/actions/default/in/ThumbrestTouchLeft";
    static const inline std::string s_action_thumbrest_touch_right = "/actions/default/in/ThumbrestTouchRight";

public:
    static std::shared_ptr<VR>& get();

    std::string_view get_name() const override { return "VR"; }

    std::optional<std::string> clean_initialize();
    std::optional<std::string> on_initialize_d3d_thread() {
        return clean_initialize();
    }

    // AFW (Async Frame Warp) plugin + DLSS/NGX hook init. Idempotent and retryable:
    // runs for every runtime (incl. Flat3D) and re-attempts the NGX hooks each frame
    // until nvngx.dll is present. Safe when the plugin is the no-op dummy (InitDevice
    // returns null -> AFW stays disabled instead of crashing).
    void init_framewarp_module();

    // Snapshot the DLSS input depth into m_dlss_depth[eye] using our own D3D12
    // (no plugin), recorded onto the game's command list. Called from the NGX
    // EvaluateFeature hook when the Flat3D "DLSS Depth" source is selected.
    void capture_dlss_depth_copy(ID3D12GraphicsCommandList* cmd_list, ID3D12Resource* depth, int eye);
    // The owned copy for a given eye (AddRef'd under the lock), or null. In
    // D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE.
    Microsoft::WRL::ComPtr<ID3D12Resource> get_dlss_depth_copy(int eye);

    std::vector<SidebarEntryInfo> get_sidebar_entries() override {
        return {
            {"Runtime", false},
            {"Unreal", false},
            {"Input", false},
            {"Camera", false},
            {"Keybinds", false},
            {"3D Display", false},
            {"Console/CVars", true},
            {"Compatibility", true},
            {"Health / Diagnostics", false},
            {"Debug", true},
        };
    }

    // texture bounds to tell OpenVR which parts of the submitted texture to render (default - use the whole texture).
    // Will be modified to accommodate forced symmetrical eye projection
    vr::VRTextureBounds_t m_right_bounds{0.0f, 0.0f, 1.0f, 1.0f};
    vr::VRTextureBounds_t m_left_bounds{0.0f, 0.0f, 1.0f, 1.0f};

    void on_config_load(const utility::Config& cfg, bool set_defaults) override;
    void on_config_save(utility::Config& cfg) override;
    
    void on_draw_ui() override;
    void on_draw_sidebar_entry(std::string_view name) override;
    void on_pre_imgui_frame() override;

    void handle_keybinds();
    void on_frame() override;

    void on_present() override;
    void on_post_present() override;

    void on_device_reset() override {
        get_runtime()->on_device_reset();

        if (m_fake_stereo_hook != nullptr) {
            m_fake_stereo_hook->on_device_reset();
        }

        // Drop our owned DLSS depth copies; they're lazily re-created on the next
        // capture (also self-heals on a resolution change via the size check).
        {
            std::scoped_lock lock(m_dlss_depth_mutex);
            m_dlss_depth[0].Reset();
            m_dlss_depth[1].Reset();
        }

        if (m_is_d3d12) {
            m_d3d12.on_reset(this);
        } else {
            m_d3d11.on_reset(this);
        }
    }

    bool on_message(HWND wnd, UINT message, WPARAM w_param, LPARAM l_param) override;
    void on_xinput_get_state(uint32_t* retval, uint32_t user_index, XINPUT_STATE* state) override;
    void on_xinput_set_state(uint32_t* retval, uint32_t user_index, XINPUT_VIBRATION* vibration) override;
    void update_imgui_state_from_xinput_state(XINPUT_STATE& state, bool is_vr_controller);

    void on_pre_engine_tick(sdk::UGameEngine* engine, float delta) override;
    void on_post_engine_tick(sdk::UGameEngine* engine, float delta) override;
    void on_pre_calculate_stereo_view_offset(void* stereo_device, const int32_t view_index, Rotator<float>* view_rotation, 
                                             const float world_to_meters, Vector3f* view_location, bool is_double) override;
    void on_pre_viewport_client_draw(void* viewport_client, void* viewport, void* canvas) override;

    void update_hmd_state(bool from_view_extensions = false, uint32_t frame_count = 0);
    void update_action_states(bool from_stalled_xinput = false);
    void update_dpad_gestures();

    void reinitialize_renderer() {
        if (m_is_d3d12) {
            m_d3d12.force_reset();
        } else {
            m_d3d11.force_reset();
        }
    }

    bool on_openxr_resolution_scale_changed(
        uint32_t old_width,
        uint32_t old_height,
        uint32_t new_width,
        uint32_t new_height);


    Vector4f get_position(uint32_t index, bool grip = true)  const;
    Vector4f get_velocity(uint32_t index)  const;
    Vector4f get_angular_velocity(uint32_t index)  const;
    Matrix4x4f get_hmd_rotation(uint32_t frame_count) const;
    Matrix4x4f get_hmd_transform(uint32_t frame_count) const;
    Matrix4x4f get_rotation(uint32_t index, bool grip = true)  const;
    Matrix4x4f get_transform(uint32_t index, bool grip = true) const;
    vr::HmdMatrix34_t get_raw_transform(uint32_t index) const;

    Vector4f get_grip_position(uint32_t index) const {
        return get_position(index, true);
    }

    Vector4f get_aim_position(uint32_t index) const {
        return get_position(index, false);
    }

    Matrix4x4f get_grip_rotation(uint32_t index) const {
        return get_rotation(index, true);
    }

    Matrix4x4f get_aim_rotation(uint32_t index) const {
        return get_rotation(index, false);
    }

    glm::vec3 get_controller_position_with_offset(VRRuntime::Hand hand, bool grip = false) const {
        const auto controller_index = hand == VRRuntime::Hand::LEFT ? get_left_controller_index() : get_right_controller_index();
        const auto position = glm::vec3{get_position(controller_index, grip)};
        const auto x_offset = hand == VRRuntime::Hand::LEFT ? get_left_controller_position_offset_x() : get_right_controller_position_offset_x();
        const auto y_offset = hand == VRRuntime::Hand::LEFT ? get_left_controller_position_offset_y() : get_right_controller_position_offset_y();
        const auto z_offset = hand == VRRuntime::Hand::LEFT ? get_left_controller_position_offset_z() : get_right_controller_position_offset_z();

        if (x_offset == 0.0f && y_offset == 0.0f && z_offset == 0.0f) {
            return position;
        }

        // Offsets are relative to the controller's adjusted aim rotation, so attached-controller props
        // behave like they are mounted on a rigid object held by the controller.
        const auto rotated_offset = glm::vec3{
            glm::mat4{get_controller_rotation_with_offset(hand)} * glm::vec4{-x_offset, -y_offset, z_offset, 0.0f}
        };

        return position - rotated_offset;
    }

    Matrix4x4f get_controller_rotation_with_offset(VRRuntime::Hand hand) const {
        const auto controller_index = hand == VRRuntime::Hand::LEFT ? get_left_controller_index() : get_right_controller_index();
        const auto rotation = get_rotation(controller_index, false);
        const auto x_offset_degrees = hand == VRRuntime::Hand::LEFT ? get_left_controller_rotation_offset_x() : get_right_controller_rotation_offset_x();
        const auto y_offset_degrees = hand == VRRuntime::Hand::LEFT ? get_left_controller_rotation_offset_y() : get_right_controller_rotation_offset_y();
        const auto z_offset_degrees = hand == VRRuntime::Hand::LEFT ? get_left_controller_rotation_offset_z() : get_right_controller_rotation_offset_z();

        if (x_offset_degrees == 0.0f && y_offset_degrees == 0.0f && z_offset_degrees == 0.0f) {
            return rotation;
        }

        const auto requested_rotation_offset =
            utility::math::ue_rotation_matrix(glm::vec3{y_offset_degrees, z_offset_degrees, -x_offset_degrees});
        return rotation * requested_rotation_offset;
    }

    Matrix4x4f get_grip_transform(uint32_t hand_index) const;
    Matrix4x4f get_aim_transform(uint32_t hand_index) const;

    Vector4f get_eye_offset(VRRuntime::Eye eye) const;
    Vector4f get_current_offset();
    
    Matrix4x4f get_eye_transform(uint32_t index);
    Matrix4x4f get_current_eye_transform(bool flip = false);
    Matrix4x4f get_projection_matrix(VRRuntime::Eye eye, bool flip = false);
    Matrix4x4f get_current_projection_matrix(bool flip = false);

    bool is_action_active(vr::VRActionHandle_t action, vr::VRInputValueHandle_t source = vr::k_ulInvalidInputValueHandle) const;

    bool is_action_active_any_joystick(vr::VRActionHandle_t action) const {
        if (is_action_active(action, m_left_joystick)) {
            return true;
        }

        if (is_action_active(action, m_right_joystick)) {
            return true;
        }

        return false;
    }
    Vector2f get_joystick_axis(vr::VRInputValueHandle_t handle) const;
    std::string get_controller_profile(vr::VRInputValueHandle_t source) const;
    const char* get_controller_type(vr::VRInputValueHandle_t source) const;
    uevr::steam_frame::DigitalInput get_action_state(vr::VRActionHandle_t action, vr::VRInputValueHandle_t source) const;
    uevr::steam_frame::AnalogInput get_action_axis(vr::VRActionHandle_t action, vr::VRInputValueHandle_t source) const;

    vr::VRActionHandle_t get_action_handle(std::string_view action_path) {
        if (auto it = m_action_handles.find(action_path.data()); it != m_action_handles.end()) {
            return it->second;
        }

        return vr::k_ulInvalidActionHandle;
    }

    Vector2f get_left_stick_axis() const;
    Vector2f get_right_stick_axis() const;

    void trigger_haptic_vibration(float seconds_from_now, float duration, float frequency, float amplitude, vr::VRInputValueHandle_t source = vr::k_ulInvalidInputValueHandle);
    
    float get_standing_height();
    Vector4f get_standing_origin();
    void set_standing_origin(const Vector4f& origin);

    glm::quat get_rotation_offset();
    void set_rotation_offset(const glm::quat& offset);
    void recenter_view();
    void recenter_horizon();

    template<typename T = VRRuntime>
    T* get_runtime() const {
        return (T*)m_runtime.get();
    }

    runtimes::OpenXR* get_openxr_runtime() const {
        return m_openxr.get();
    }

    runtimes::OpenVR* get_openvr_runtime() const {
        return m_openvr.get();
    }

    runtimes::Flat3D* get_flat3d_runtime() const {
        return m_flat3d.get();
    }

    bool is_using_flat3d() const {
        return m_runtime != nullptr && m_runtime->is_flat3d();
    }

    // Drops the Flat3D native-output window hold (see VR_Flat3D.cpp). Static so
    // the non-flat3d frame path can release it without a runtime.
    static void flat3d_release_window_hold();

    // Called by the stereo hook with the size the engine requests its render
    // target at (= its viewport size). While native output pins the swapchain,
    // this is the only reliable signal for a viewport change that lands ON the
    // pinned size (no ResizeBuffers follows), so it refreshes the D3D hooks'
    // "engine believed" size, which the UI texture and the native-output nudge
    // are keyed on. No-op outside native output.
    static void flat3d_note_engine_viewport_size(uint32_t w, uint32_t h);

    // Queues a 3D screenshot of the next composited stereo frame (Ctrl+F12 /
    // the menu-header button drawn by Framework).
    void request_flat3d_screenshot();
    // Debug: save the two eyes as the compositor ingests them (before overlays,
    // in their own format) plus the Native Stereo Fix capture, as DDS files
    // (3D Display > Advanced > Save Raw Eye Textures). The components take the
    // request on their next present.
    void request_flat3d_raw_eye_dump() { m_flat3d_raw_eye_dump_requested.store(true, std::memory_order_release); }
    bool take_flat3d_raw_eye_dump_request() {
        return m_flat3d_raw_eye_dump_requested.exchange(false, std::memory_order_acq_rel);
    }
    // Steps the Convergence slider to the next entry of Flat3D_ConvergenceCycleValues.
    void cycle_flat3d_convergence();

    float get_flat3d_opentrack_rot_scale() const { return m_flat3d_opentrack_rot_scale->value(); }
    float get_flat3d_opentrack_pos_scale() const { return m_flat3d_opentrack_pos_scale->value(); }

    bool is_hmd_active() const {
        if (m_disable_vr) {
            return false;
        }

        auto runtime = get_runtime();

        if (runtime == nullptr) {
            return false;
        }

        return runtime->ready() || (m_stereo_emulation_mode && runtime->loaded);
    }

    auto get_hmd() const {
        return m_openvr->hmd;
    }

    auto& get_openvr_poses() const {
        return m_openvr->render_poses;
    }

    auto& get_overlay_component() {
        return m_overlay_component;
    }

    vrmod::UILayerPoseBasis build_ui_layer_pose_basis(uint32_t render_frame_count);
    void record_ui_layer_pose_sample(
        const vrmod::UILayerPoseBasis* basis,
        runtimes::OpenXR::SwapchainIndex swapchain,
        XrEyeVisibility eye,
        bool follow_view,
        bool stabilizer_used,
        const glm::quat& hmd_rotation,
        const glm::quat& live_ui_rotation,
        const glm::quat& applied_rotation,
        const char* refusal_reason);

    uint32_t get_hmd_width() const;
    uint32_t get_hmd_height() const;

    const auto& get_eyes() const {
        return get_runtime()->eyes;
    }

    auto get_frame_count() const {
        return m_frame_count;
    }

    auto& get_controllers() const {
        return m_controllers;
    }

    bool is_using_controllers() const {
        return m_controller_test_mode || (m_controllers_allowed->value() &&
        is_hmd_active() && !m_controllers.empty() && (std::chrono::steady_clock::now() - m_last_controller_update) <= std::chrono::seconds((int32_t)m_motion_controls_inactivity_timer->value()));
    }

    bool is_using_controllers_within(std::chrono::seconds seconds) const {
        return m_controllers_allowed->value() && is_hmd_active() && !m_controllers.empty() && (std::chrono::steady_clock::now() - m_last_controller_update) <= seconds;
    }

    int get_hmd_index() const {
        return 0;
    }

    int get_left_controller_index() const {
        const auto wants_swap = m_swap_controllers->value();

        if (m_runtime->is_openxr()) {
            return wants_swap ? 2 : 1;
        } else if (m_runtime->is_openvr()) {
            return !m_controllers.empty() ? (wants_swap ? m_controllers[1] : m_controllers[0]) : -1;
        }

        return -1;
    }

    int get_right_controller_index() const {
        const auto wants_swap = m_swap_controllers->value();

        if (m_runtime->is_openxr()) {
            return wants_swap ? 1 : 2;
        } else if (m_runtime->is_openvr()) {
            return !m_controllers.empty() ? (wants_swap ? m_controllers[0] : m_controllers[1]) : -1;
        }

        return -1;
    }

    auto get_left_joystick() const {
        if (!m_swap_controllers->value()) {
            return m_left_joystick;
        }

        return m_right_joystick;
    }

    auto get_right_joystick() const {
        if (!m_swap_controllers->value()) {
            return m_right_joystick;
        }

        return m_left_joystick;
    }

    bool is_gui_enabled() const {
        return m_enable_gui->value();
    }

    auto get_camera_forward_offset() const {
        if (m_match_game_fov->value() && m_match_game_fov_dolly->value()) {
            return m_camera_forward_offset->value() + m_game_fov_dolly_offset.load(std::memory_order_relaxed);
        }

        return m_camera_forward_offset->value();
    }

    auto get_camera_right_offset() const {
        return m_camera_right_offset->value();
    }

    auto get_camera_up_offset() const {
        return m_camera_up_offset->value();
    }

    // World Scale has no meaning in Flat3D: there is no head translation for it
    // to scale, so it degrades to a silent second separation multiplier that
    // breaks the "separation == on-screen disparity fraction" invariant. Force
    // it to 1 there. This also covers get_world_to_meters() below, so the AFW
    // warp camera data stays consistent with the projection we hand the engine.
    auto get_world_scale() const {
        return is_using_flat3d() ? 1.0f : m_world_scale->value();
    }

    auto is_stereo_emulation_enabled() const {
        return m_stereo_emulation_mode;
    }

    void reset_present_event() {
        ResetEvent(m_present_finished_event);
    }

    void wait_for_present() {
        if (!m_wait_for_present) {
            return;
        }

        if (m_frame_count <= m_game_frame_count) {
            //return;
        }

        if (WaitForSingleObject(m_present_finished_event, 11) == WAIT_TIMEOUT) {
            //timed_out = true;
        }

        m_game_frame_count = m_frame_count;
        //ResetEvent(m_present_finished_event);
    }

    auto& get_vr_mutex() {
        return m_openvr_mtx;
    }

    bool is_using_afr() const {
        return m_rendering_method->value() == RenderingMethod::ALTERNATING ||
               m_rendering_method->value() == RenderingMethod::SYNCHRONIZED ||
               m_rendering_method->value() == RenderingMethod::ALTERNATE_FRAMEWARP ||
               m_extreme_compat_mode->value() == true;
    }

    // Whether the 3D Display VSync Override owns t.MaxFPS: No-Tear Fast (2)
    // caps it at the display rate, Force 1/2 (3) uncaps it while the present
    // interval paces the game. update_hmd_state must not write its
    // UncapFramerate value over either.
    bool flat3d_owns_max_fps() {
        return is_using_flat3d() && m_flat3d_vsync->value() >= 2;
    }

    // Why per-eye frame generation is not armed (FG_ARMED = it is). Cheap and
    // safe from the game thread and the present thread: option values, the
    // render method, and atomics published by the D3D12 side. VR_Flat3D.cpp.
    enum Flat3DFrameGenBlock : uint8_t {
        FG_ARMED = 0,
        FG_OPTION_OFF,
        FG_NOT_FLAT3D,
        FG_NOT_DX12,
        FG_BACKEND_PENDING,   // provider not loaded yet (loads on the next present)
        FG_BACKEND_FAILED,    // DLL missing / FFX error latched / resources failed
        FG_METHOD_NATIVE,     // unused since Native Stereo arms (kept for the enum's order)
        FG_METHOD_AFW,
        FG_EXTREME_COMPAT,    // unused since Extreme Compatibility Mode arms (kept for the enum's order)
        FG_GAME_FRAMEGEN,     // the game's own frame generation is active (flat3d_game_framegen_cause)
        FG_SCREENSHOT,        // a 3D screenshot is being captured (real pairs only)
        FG_NO_PRESENT_ON_SKIP, // Native: skipped ticks / draws do not present in this game (session latch)
        FG_NSF_DEPTH_SOURCE,  // unused since the Native Stereo Fix arms with any depth source (kept for the enum's order)
        FG_NSF_LEFT_DEPTH,    // Native Stereo Fix: not even the right eye's depth (the source's depth at Present) is usable
    };
    // Native Stereo Fix: can the eyes' depth be obtained, as the D3D12 side last
    // measured it (m_fg_nsf_left_depth, any depth source)? Every source holds the
    // RIGHT eye's depth at Present (the capture pass renders after the primary
    // pass on the same pooled depth); the left eye's comes from a copy of the
    // first pass when there is one, else it is reprojected from the right eye's.
    // So both are obtainable exactly when the right eye's is. CHECKING until a
    // scene-fresh frame was judged; anything but CHECKING / OK held for 3 s
    // blocks arming (FG_NSF_LEFT_DEPTH). m_fg_nsf_windows carries the number
    // behind a reason (DSV windows, DLSS evaluates, or the DLSS render size).
    enum class Flat3DNsfLeftDepth : uint8_t {
        CHECKING = 0,
        OK,                  // the right eye's depth is this frame's (the left eye's follows)
        DSV_NO_CAPTURE,      // DSV Observer: no capture at all (no matching scene depth seen)
        DSV_PREVIOUS_FRAME,  // DSV Observer: only closing windows, the previous frame's depth
        DSV_WINDOWS,         // DSV Observer: more same-frame windows than it captures and no even split (count in m_fg_nsf_windows)
        DSV_STALE,           // DSV Observer: no capture this frame although it captured before
        DLSS_NO_INPUT,       // DLSS Depth: no DLSS input depth yet (DLSS off in the game)
        DLSS_STALE,          // DLSS Depth: DLSS did not evaluate this frame
        DLSS_ONE_PASS,       // DLSS Depth: one evaluate per frame - one scene pass only uses DLSS
        POOL_MISSING,        // Engine Pool: SceneDepthZ not found
        PER_DRAW_MISSING,    // Per-Draw Capture: no draw-attributed depth
    };
    Flat3DFrameGenBlock flat3d_framegen_block() const;
    // The checks before the game's own frame generation (option, runtime, API,
    // backend, method). The game-side neutraliser runs only when these pass.
    Flat3DFrameGenBlock flat3d_framegen_block_before_game() const;
    // Per-eye frame generation armed: Flat3D_FrameGen on, Flat3D, D3D12, backend
    // loaded and healthy, Synced Sequential (strict: not the AFW warmup /
    // resolution-change windows), plain Alternating/AFR (not extreme
    // compatibility) or Native Stereo, the game's own frame generation not
    // active, no 3D screenshot in progress. Never under Alternate Frame Warping
    // (FG_METHOD_AFW). Armed is not "generating": the compositor still shows
    // real pairs until it has proven frames (evidence rule).
    bool is_flat3d_framegen_armed() const { return flat3d_framegen_block() == FG_ARMED; }
    // The option alone (Flat3D + D3D12): the D3D12 side loads the provider for it.
    bool is_flat3d_framegen_requested() const {
        return m_flat3d_framegen->value() && is_using_flat3d() && m_is_d3d12;
    }
    // The AFR cadence (plain Alternating/AFR: one eye per present, each eye's
    // history two engine frames old) as opposed to Synced Sequential. Extreme
    // Compatibility Mode with Alternating is the same cadence: only the eye
    // source differs (the real backbuffer).
    bool is_flat3d_framegen_afr_cadence() const {
        return m_rendering_method->value() == RenderingMethod::ALTERNATING;
    }
    // Plain AFR with frame generation requested: the view-offset hook pushes one
    // measured eye record per draw and build_flat3d_frame_params consumes it
    // (the eye of each frame for the frame generation evidence, never parity).
    bool flat3d_framegen_wants_afr_eye_records() const {
        return is_flat3d_framegen_requested() && is_flat3d_framegen_afr_cadence();
    }
    // The Native cadence (Native Stereo incl. the Native Stereo Fix layout, not
    // extreme compatibility): both eyes every engine frame; while armed and
    // healthy the engine skips every other tick / draw and the presents in
    // between are present-only.
    bool is_flat3d_framegen_native_cadence() const { return is_using_native_stereo(); }
    // Native with frame generation requested: the view-offset hook pushes one
    // draw record per eye per frame (both eyes of a frame = the fresh-scene
    // evidence), consumed in build_flat3d_frame_params.
    bool flat3d_framegen_wants_native_eye_records() const {
        return is_flat3d_framegen_requested() && is_flat3d_framegen_native_cadence();
    }
    // Even Frame Pacing option (Flat3D_FrameGenEvenPacing). The D3D12 side
    // applies it to the Native cadence only (FrameGenInput::even_pacing).
    bool flat3d_framegen_even_pacing() const { return m_flat3d_framegen_even_pacing->value(); }
    // The Native skip runs now: armed, healthy (the D3D12 side has every input
    // for both eyes) and not latched off. Game thread (the skip gate) and present
    // thread (scheduler cadence_on, pacing). VR_Flat3D.cpp.
    bool flat3d_framegen_native_skip_wanted() const;
    // Why FG_GAME_FRAMEGEN blocks (set by the neutraliser on the game thread).
    enum class GameFrameGenCause : uint8_t {
        NONE = 0,
        CHECKING,          // not checked since the other arming checks passed
        DLSSG_ON,          // r.Streamline.DLSSG.Enable non-zero after our write
        DLSSG_UNREADABLE,  // nvngx_dlssg.dll loaded, cvar missing or unreadable
        FSRFI_ON,          // r.FidelityFX.FI.Enabled non-zero after our write
        FSRFI_UNREADABLE,  // a game-loaded FSR frame generation provider, cvar missing or unreadable
    };
    GameFrameGenCause flat3d_game_framegen_cause() const {
        return (GameFrameGenCause)m_fg_game_cause.load(std::memory_order_acquire);
    }
    // Why frame generation is not running, one line for the 3D Display page
    // (empty once armed). VR_Flat3D.cpp.
    std::string flat3d_framegen_status_reason() const;
    // One log line per arm / disarm transition, with the reason (present thread).
    void flat3d_framegen_log_transition();
    // Game thread: keep the game's own frame generation off while ours is armed.
    void flat3d_framegen_neutralise_game_framegen();
    // One-word method token for the [Flat3D][framegen] log line.
    const char* flat3d_framegen_method_tag() const;
    int32_t flat3d_framegen_debug_show() const { return m_flat3d_framegen_debug_show->value(); }
    bool flat3d_framegen_debug_view() const { return m_flat3d_framegen_debug_view->value(); }
    // Set by the D3D12 side every present while the option is on.
    void set_flat3d_framegen_screenshot(bool active) {
        m_flat3d_framegen_screenshot.store(active, std::memory_order_relaxed);
    }
    // Every Present carries one complete new stereo pair: Native Stereo always, any
    // method once frame generation is armed. The pacing code (No-Tear Fast t.MaxFPS
    // multiplier, Force 1/2 interval) keys on this, not on is_using_afr().
    // "Native" here is !is_using_afr(), so extreme-compat Native (which renders
    // as AFR) stays one eye per present.
    bool flat3d_presents_full_pairs() const { return !is_using_afr() || is_flat3d_framegen_armed(); }
    // Native frame generation pacing (the skip runs): the generated and the real
    // pair are submitted back to back (the present-only frame costs almost
    // nothing), so the display queue must space them - No-Tear Fast and Use
    // In-Game Setting present at interval 1 (No-Tear Fast with t.MaxFPS
    // uncapped), Force On stays 1, Force 1/2 stays 2 + the vblank guard. Reverts
    // the moment the skip stops.
    bool flat3d_framegen_native_pacing() const { return flat3d_framegen_native_skip_wanted(); }
    // Debug cadence probe (Flat3D_FrameGenCadenceProbe): Flat3D + Native Stereo only.
    bool is_flat3d_framegen_probe_active() const {
        return m_flat3d_framegen_probe->value() && is_using_flat3d() && is_using_native_stereo();
    }
    // Debug: the NSF left-eye depth copy feeds the depth readback (see the option).
    bool flat3d_framegen_nsf_left_depth_probe() const { return m_flat3d_framegen_nsf_left_probe->value(); }

    bool is_using_native_stereo() const {
        return m_rendering_method->value() == RenderingMethod::NATIVE_STEREO &&
               !is_using_afr();
    }

    bool is_using_synchronized_afr() const {
        return m_rendering_method->value() == RenderingMethod::SYNCHRONIZED ||
               (m_extreme_compat_mode->value() && m_rendering_method->value() == RenderingMethod::NATIVE_STEREO) ||
               (m_rendering_method->value() == RenderingMethod::ALTERNATE_FRAMEWARP &&
                   (afw_since_inject_frame_count < 90 || afw_resolution_change_skip_frames > 0 || is_using_2d_screen()));
    }

    bool is_using_afw() {
        return m_rendering_method->value() == RenderingMethod::ALTERNATE_FRAMEWARP && afw_since_inject_frame_count >= 90 &&
               afw_switching_skip_frames == 0 && afw_resolution_change_skip_frames == 0 && g_framework->is_dx12() && !is_using_2d_screen();
    }

    bool is_using_afw_without_api_check() {
        return m_rendering_method->value() == RenderingMethod::ALTERNATE_FRAMEWARP && afw_since_inject_frame_count >= 90 &&
               afw_switching_skip_frames == 0 && afw_resolution_change_skip_frames == 0;
    }


    bool is_using_strict_synchronized_afr() const {
        return m_rendering_method->value() == RenderingMethod::SYNCHRONIZED;
    }

    bool is_nascar_code_preserving_mode() const {
        static_assert(RenderingMethod::NATIVE_STEREO == 0 && RenderingMethod::SYNCHRONIZED == 1);
        return uevr::nascar::is_target() &&
            uevr::nascar::supports_rendering_method(m_rendering_method->value(), m_extreme_compat_mode->value());
    }

    bool should_ignore_native_stereo_fix_for_avowed_sync() const;
    bool should_force_native_stereo_fix_same_pass() const;

    SynchronizeStage get_synchronize_stage() {
        return (SynchronizeStage) m_sync_mode->value();
    }

    SyncedSequentialMethod get_synced_sequential_method() const {
        if (uevr::nascar::is_target() && is_using_strict_synchronized_afr()) {
            return SyncedSequentialMethod::SKIP_TICK;
        }
        return (SyncedSequentialMethod)m_synced_afr_method->value();
    }

    uint32_t get_lowest_xinput_index() const {
        return m_lowest_xinput_user_index;
    }

    auto& get_render_target_pool_hook() const {
        return m_render_target_pool_hook;
    }

    void set_world_to_meters(float value) {
        m_world_to_meters = value;
    }

    float get_world_to_meters() const {
        return m_world_to_meters * m_world_scale->value();
    }

    float get_depth_scale() const {
        return m_depth_scale->value();
    }

    // Resolve the effective near clipping plane for the Flat3D stereo/depth
    // path. Wraps the SDK's GNearClippingPlane scan so the UESDK submodule can
    // stay pristine: on obfuscated/inlined builds where the scan fails (e.g.
    // Expedition 33) the SDK returns its 1.0 dummy, so we substitute the game's
    // r.SetNearClipPlane cvar (if it set one) or UE's own default of 10.
    // An explicit Custom Z Near override is always honored verbatim.
    float flat3d_effective_nearz();

    bool is_depth_enabled() const {
        return m_enable_depth->value();
    }

    // Flat3D scene-depth source for the Adaptive Crosshair / HUD-depth /
    // Auto-Convergence features.
    enum Flat3DDepthSource : int32_t {
        FLAT3D_DEPTH_PER_DRAW = 0,     // API-level per-draw capture (safe default)
        FLAT3D_DEPTH_ENGINE_POOL = 1,  // UE render-target pool SceneDepthZ (engine hook)
        FLAT3D_DEPTH_DSV_OBSERVER = 2, // D3D12Hook DSV/barrier observer snapshot (no engine hook)
        FLAT3D_DEPTH_DLSS = 3,         // our own copy of the game's DLSS input depth (any mode)
    };

    int32_t flat3d_depth_source() const {
        const auto v = m_flat3d_depth_source->value();

        // Legacy promotion: configs saved before the combo existed used the
        // Flat3D_UseEngineDepth toggle. Honor it while the combo still sits at
        // its default; the UI mirrors the toggle on any explicit combo change.
        if (v == FLAT3D_DEPTH_PER_DRAW && m_flat3d_use_engine_depth->value()) {
            return FLAT3D_DEPTH_ENGINE_POOL;
        }

        return v;
    }

    bool flat3d_use_engine_depth() const {
        return flat3d_depth_source() == FLAT3D_DEPTH_ENGINE_POOL;
    }

    // Multiplier applied to the game's live FoV when the render frustum is
    // rebuilt. 1.0 = use the game camera's FoV unchanged.
    float flat3d_fov_multiplier() const {
        const auto v = m_flat3d_fov_multiplier->value();
        return (std::isfinite(v) && v > 0.05f) ? v : 1.0f;
    }

    // 3D render resolution as a fraction of native, applied through
    // r.ScreenPercentage (see flat3d_apply_screen_percentage) — it does NOT size
    // the stereo target. 0 = Auto: leave the engine's screen percentage alone.
    float flat3d_render_scale() const {
        const auto v = (size_t)m_flat3d_render_scale->value();
        return v < s_flat3d_render_scale_values.size() ? s_flat3d_render_scale_values[v] : 0.0f;
    }

    // Raw Flat3D output mode (vrmod::flat3d::Flat3DOutputMode). Returned as int
    // to avoid pulling the compositor header into VR.hpp; callers classify it.
    // The launcher's global override wins over the profile's value without ever
    // being written to the profile (load_flat3d_frontend_overrides).
    int32_t flat3d_output_mode_value() const {
        const auto over = m_flat3d_output_mode_override.load(std::memory_order_relaxed);
        return over >= 0 ? over : (int32_t)m_flat3d_output_mode->value();
    }
    // The launcher's override of the output mode, -1 when there is none.
    int32_t flat3d_output_mode_override() const {
        return m_flat3d_output_mode_override.load(std::memory_order_relaxed);
    }
    // Reads %APPDATA%\UU3D\frontend_overrides.txt (Key=Value lines written by
    // the launcher; "Flat3D_OutputMode=<index>"). Called on every config load,
    // so the launcher's reload command applies a change live. VR_Flat3D.cpp.
    void load_flat3d_frontend_overrides();

    // --- HDR Output (vrmod::flat3d::hdr, Flat3DHdr.hpp; VR_Flat3D.cpp) ---------
    // The option (Flat3D_HDROutput). The old Flat3D_ForceSDR toggle only feeds
    // the one-time config migration (migrate_flat3d_hdr_output).
    vrmod::flat3d::hdr::Policy flat3d_hdr_policy() const {
        return vrmod::flat3d::hdr::policy_from_value(m_flat3d_hdr_output->value());
    }
    // What the engine outputs, from its console variables (game thread, about
    // once a second while 3D Display is the runtime; flat3d_hdr_poll_engine).
    vrmod::flat3d::hdr::EngineHdr flat3d_engine_hdr() const {
        return vrmod::flat3d::hdr::unpack_engine_hdr(m_flat3d_engine_hdr.load(std::memory_order_acquire));
    }
    // The current decision: the encoding the eyes carry, the stereo target /
    // back buffer formats to request, whether the engine's HDR is switched off.
    // Re-decided every present in update_flat3d_params; until the first one,
    // the default (8-bit SDR, nothing forced) - what the stereo hook always did.
    vrmod::flat3d::hdr::Decision flat3d_hdr_decision() const {
        return m_flat3d_hdr_decision.load(std::memory_order_acquire);
    }
    // Set by the render target hooks when the HDR stereo target could not be
    // created (or came back in another format); the decision then falls back
    // to SDR and switches the engine's HDR off.
    void set_flat3d_hdr_eye_format_failed(bool failed) {
        m_flat3d_hdr_eye_format_failed.store(failed, std::memory_order_release);
    }
    bool flat3d_hdr_eye_format_failed() const {
        return m_flat3d_hdr_eye_format_failed.load(std::memory_order_acquire);
    }
    // Set by the compositors when the LeiaSR HDR weave could
    // not be set up or threw; sticky for the session: the decision then keeps
    // LeiaSR SDR and switches the engine's HDR off, as without the option.
    void set_flat3d_leia_hdr_failed() {
        m_flat3d_leia_hdr_failed.store(true, std::memory_order_release);
    }
    bool flat3d_leia_hdr_failed() const {
        return m_flat3d_leia_hdr_failed.load(std::memory_order_acquire);
    }
    // Titles whose stereo capture target must stay BGRA8 (their capture paths
    // have BGRA8-only validators or copies). VR_Flat3D.cpp.
    bool flat3d_hdr_capture_must_stay_8bit() const;
    // Force HDR On, UE4 on D3D11 (hdr::D3D11Route, driven in update_flat3d_params;
    // the D3D11 present path does the swap chain part, hdr::ChainColorSpace):
    // what the present path is asked for (hdr::pack_chain_request), what it found
    // (hdr::pack_chain_report), and whether the tonemapper's device is UU3D's
    // (hdr::D3D11Route::tonemapper_ours: the eyes carry what the device encodes).
    uint32_t flat3d_hdr_d3d11_request() const {
        return m_flat3d_hdr_d3d11_request.load(std::memory_order_acquire);
    }
    void set_flat3d_hdr_d3d11_report(uint8_t report) {
        m_flat3d_hdr_d3d11_report.store(report, std::memory_order_release);
    }
    bool flat3d_hdr_d3d11_tonemapper() const {
        return m_flat3d_hdr_d3d11_tonemapper.load(std::memory_order_acquire);
    }
    // Game thread (on_pre_engine_tick): read the engine's HDR cvars into
    // m_flat3d_engine_hdr, at most once a second (at once after the D3D11 route
    // wrote one, m_flat3d_hdr_poll_now), while 3D Display is the runtime.
    void flat3d_hdr_poll_engine();
    // Game thread, from the poll: Force HDR On's "Use Windows HDR Calibration"
    // hand-over (the cvars' current values: UE5.1+ MaxLuminance /
    // MinLuminanceLog10, absent before UE5.1).
    void flat3d_hdr_apply_windows_calibration(const vrmod::flat3d::hdr::EngineHdr& engine,
                                              std::optional<int32_t> max_luminance,
                                              std::optional<float> min_luminance_log10);

    // The 3D output always holds on the PRIMARY display (3D users keep the 3D
    // panel primary); this makes the native-output hold deterministic.
    bool flat3d_output_on_primary() const {
        return true;
    }

    // True while the output is packed-native (a full-SbS panel or two-monitor
    // span, a full top-and-bottom surface, an HDMI frame-packed timing): drives
    // Native Render + Upscale automatically. See flat3d::NativePack.
    bool flat3d_native_pack_engaged() const {
        return m_flat3d_native_pack.load(std::memory_order_acquire);
    }

    // The Stereo Cursor mode in effect (0 None, 1 GUI Depth, 2 Geometry). On a
    // packed-native output the system cursor can only ever show inside ONE
    // eye's slice of the display, so "None" becomes GUI Depth there: the
    // per-eye cursor is the only one both eyes can see.
    int32_t flat3d_effective_cursor_mode() const {
        const auto mode = m_flat3d_cursor_mode->value();
        return (mode == 0 && flat3d_native_pack_engaged()) ? 1 : mode;
    }


    // The DSV-observer depth source is D3D12-only. It installs no engine hook
    // (unlike the pool path) and sees depth allocated at any time (unlike the
    // per-draw path).
    bool flat3d_wants_dsv_depth() const {
        return flat3d_depth_source() == FLAT3D_DEPTH_DSV_OBSERVER && m_is_d3d12;
    }
    // NGX EvaluateFeature hook: the DLSS depth input is the scene depth. Tells
    // the DSV Observer which of several same-shaped depth targets to capture.
    void note_flat3d_scene_depth(ID3D12Resource* depth, ID3D12GraphicsCommandList* command_list) {
        m_d3d12.note_flat3d_scene_depth(depth, command_list);
    }

    // The "DLSS Depth" source snapshots the game's DLSS input depth into our own
    // per-eye copy (m_dlss_depth[], via capture_dlss_depth_copy in the NGX hook) —
    // the exact render-res scene depth the game feeds DLSS. Plugin-free and works
    // in any rendering method (not just AFW). D3D12-only; needs DLSS active in-game.
    bool flat3d_wants_dlss_depth() const {
        return flat3d_depth_source() == FLAT3D_DEPTH_DLSS && m_is_d3d12;
    }

    bool is_decoupled_pitch_enabled() const {
        return m_decoupled_pitch->value();
    }

    bool is_decoupled_pitch_ui_adjust_enabled() const {
        return m_decoupled_pitch_ui_adjust->value();
    }

    void set_decoupled_pitch(bool value) {
        m_decoupled_pitch->value() = value;
    }

    void set_aim_allowed(bool value) {
        m_aim_temp_disabled = !value;
    }

    bool is_aim_allowed() const {
        return !m_aim_temp_disabled;
    }

    AimMethod get_aim_method() const {
        if (m_aim_temp_disabled) {
            return AimMethod::GAME;
        }

        return (AimMethod)m_aim_method->value();
    }

    void set_aim_method(AimMethod method) {
        if ((size_t)method >= s_aim_method_names.size()) {
            method = AimMethod::GAME;
        }

        m_aim_method->value() = method;
    }

    AimMethod get_movement_orientation() const {
        return (AimMethod)m_movement_orientation->value();
    }

    float get_aim_speed() const {
        return m_aim_speed->value();
    }
    
    bool is_aim_multiplayer_support_enabled() const {
        return m_aim_multiplayer_support->value();
    }

    bool is_aim_pawn_control_rotation_enabled() const {
        return m_aim_use_pawn_control_rotation->value();
    }

    bool is_aim_modify_player_control_rotation_enabled() const {
        return m_aim_modify_player_control_rotation->value();
    }

    bool is_aim_interpolation_enabled() const {
        return m_aim_interp->value();
    }
    
    bool is_any_aim_method_active() const {
        return m_aim_method->value() > AimMethod::GAME && !m_aim_temp_disabled;
    }

    bool is_headlocked_aim_enabled() const {
        return m_aim_method->value() == AimMethod::HEAD && !m_aim_temp_disabled;
    }

    bool is_controller_aim_enabled() const {
        const auto value = m_aim_method->value();
        return !m_aim_temp_disabled && (value == AimMethod::LEFT_CONTROLLER || value == AimMethod::RIGHT_CONTROLLER || value == AimMethod::TWO_HANDED_LEFT || value == AimMethod::TWO_HANDED_RIGHT);
    }

    bool is_controller_movement_enabled() const {
        const auto value = m_movement_orientation->value();
        return value == AimMethod::LEFT_CONTROLLER || value == AimMethod::RIGHT_CONTROLLER || value == AimMethod::TWO_HANDED_LEFT || value == AimMethod::TWO_HANDED_RIGHT;
    }

    bool wants_blueprint_load() const {
        return m_load_blueprint_code->value();
    }

    bool is_splitscreen_compatibility_enabled() const {
        if (uevr::nascar::is_target()) { return false; }
        return m_splitscreen_compatibility_mode->value();
    }

    uint32_t get_requested_splitscreen_index() const {
        return m_splitscreen_view_index->value();
    }

    // Flat3D single-view render target. In AFR/Synced/AFW the engine renders ONE
    // view per frame, and it sizes that view's VIEWPORT from the whole stereo
    // target: with a 2W surface it spans 2W while only the left half is covered,
    // so we read the left portion of a frame cut at the halfway line (widening
    // the FoV rescales inside the cut instead of revealing the right side —
    // Fantasy Life i). Advertising a single-eye surface makes viewport == eye
    // rect. NOT for Native Stereo Fix: that still builds two views (the second is
    // redirected to the scene capture) and a half-width surface renders nothing.
    // Pair with 3D Render Resolution = 100%, or the surface still disagrees with
    // the scale the engine lays the scene out at.
    // One view per frame owns the WHOLE stereo surface (Alternating, Synced
    // Sequential, AFW, and Extreme Compatibility, which reads one backbuffer at
    // a time) — so a double-wide target leaves the engine's viewport spanning 2W
    // with only the left half covered. Native Stereo renders both views into the
    // double-wide and must keep it.
    //
    // The Native Stereo Fix checkbox is deliberately NOT consulted: NSF only
    // does anything in Native Stereo, so testing it here would silently disable
    // single-view for an AFR run just because the box was left ticked.
    bool flat3d_single_view_target() const {
        return m_compatibility_single_view_render_target->value() &&
               is_using_flat3d() && is_using_afr();
    }

    // Drives the screen percentage from the 3D Render Resolution combo.
    void flat3d_apply_screen_percentage();

    // Which stage the render resolution drives: 0 = primary (r.ScreenPercentage,
    // the upscaler's own input resolution), 1 = secondary (a separate pass after
    // the temporal upscale, so it stacks with DLSS instead of fighting it),
    // 2 = shrink our stereo render target directly (legacy).
    int32_t flat3d_render_scale_stage() const {
        return (int32_t)m_flat3d_render_scale_stage->value();
    }

    // Legacy stage: size the stereo target by the percentage instead of asking
    // the engine to render less. Kept because some titles honour neither screen
    // percentage cvar (Jedi Survivor), but it can leave the frame a top-left
    // corner of a full-size render when the engine sizes scene work from its
    // viewport rather than from the target we hand it.
    bool flat3d_render_scale_sizes_target() const {
        return flat3d_render_scale_stage() == 2 && flat3d_render_scale() > 0.0f;
    }

    bool is_sceneview_compatibility_enabled() const {
        if (uevr::nascar::is_target()) { return false; }
        return m_sceneview_compatibility_mode->value();
    }

    bool is_native_stereo_fix_enabled() const {
        if (uevr::nascar::is_target()) {
            return is_nascar_native_stereo_fix_requested() && m_fake_stereo_hook && m_fake_stereo_hook->is_nascar_native_ready();
        }
        if (should_ignore_native_stereo_fix_for_avowed_sync()) {
            return false;
        }

        return m_native_stereo_fix->value() &&
            m_rendering_method->value() == RenderingMethod::NATIVE_STEREO &&
            !is_using_afr();
    }

    bool is_native_stereo_fix_same_pass_enabled() const {
        if (should_force_native_stereo_fix_same_pass()) {
            return true;
        }

        return m_native_stereo_fix_same_pass->value();
    }

    bool is_native_stereo_fix_preserve_secondary_pass_enabled() const {
        return m_native_stereo_fix_preserve_secondary_pass->value();
    }

    bool is_native_stereo_fix_texture_array_submit_enabled() const;
    bool is_native_stereo_array_ready() const;

    bool is_stalker2_native_fix_experiment_enabled() const;
    bool is_stalker2_sharpen_priority_enabled() const {
        return m_stalker2_sharpen_priority->value() && is_stalker2_native_fix_experiment_enabled();
    }

    bool is_native_stereo_fix_async_openxr_wait_enabled() const {
        const auto runtime = get_runtime();
        return m_native_stereo_fix_async_openxr_wait->value() &&
            is_native_stereo_fix_texture_array_submit_enabled() &&
            runtime != nullptr &&
            runtime->is_openxr();
    }

    bool is_hitch_diagnostics_enabled() const {
        return m_enable_hitch_diagnostics->value();
    }

    bool is_ahud_compatibility_enabled() const {
        if (uevr::nascar::is_target()) { return false; }
        return m_compatibility_ahud->value();
    }

    bool is_direct_aim_compatibility_enabled() const {
        return m_compatibility_direct_aim->value();
    }

    bool is_controller_camera_conflict_guard_enabled() const {
        return m_compatibility_controller_camera_guard->value();
    }

    bool is_head_turn_camera_stabilizer_enabled() const {
        return m_compatibility_head_turn_camera_stabilizer->value();
    }

    bool is_ui_layer_pose_telemetry_enabled() const {
        return m_compatibility_ui_layer_pose_telemetry->value();
    }

    bool is_ui_layer_pose_stabilizer_enabled() const {
        return m_compatibility_ui_layer_pose_stabilizer->value();
    }

    bool is_pre57_slate_ui_observation_enabled() const {
        return m_compatibility_pre57_slate_ui_observation->value();
    }

    bool is_swgr_bink_seek_budget_enabled() const {
        return m_compatibility_swgr_bink_seek_budget->value();
    }

    bool is_dune_true_stereo_enabled() const {
        const auto runtime = get_runtime();
        return m_compatibility_dune_true_stereo->value() &&
            m_is_d3d12 &&
            runtime != nullptr &&
            runtime->ready() &&
            runtime->is_openxr() &&
            is_hmd_active() &&
            is_using_strict_synchronized_afr() &&
            !is_using_2d_screen();
    }

    bool is_dune_native_dual_view_probe_enabled() const {
        const auto runtime = get_runtime();
        return m_compatibility_dune_native_dual_view_probe->value() &&
            m_is_d3d12 &&
            runtime != nullptr &&
            runtime->ready() &&
            runtime->is_openxr() &&
            is_hmd_active() &&
            m_rendering_method->value() == RenderingMethod::NATIVE_STEREO &&
            !is_using_afr() &&
            !is_native_stereo_fix_enabled() &&
            !is_using_2d_screen();
    }

    bool is_daysgone_bend_ui_placement_fix_enabled() const {
        return m_compatibility_daysgone_bend_ui_placement_fix->value();
    }

    bool is_xinput_gamepad_active_within(std::chrono::seconds seconds) const {
        const auto last_update = m_last_xinput_update.load(std::memory_order_relaxed);
        return last_update.time_since_epoch().count() != 0 &&
            (std::chrono::steady_clock::now() - last_update) <= seconds;
    }

    bool is_controller_camera_conflict_guard_active() const;
    void note_stalker2_transition_stress(const char* reason);
    bool should_defer_stalker2_openxr_frame_for_transition(const char* reason);
    bool is_native_openxr_async_wait_active() const;
    uevr::openxr_wait::Scope native_openxr_wait_only_scope() const;
    const char* native_openxr_wait_only_status() const;
    bool request_native_openxr_async_wait();
    void stop_native_openxr_async_wait_worker();
    void shutdown_native_openxr_async_wait_worker();

    bool is_ghosting_fix_enabled() const {
        if (uevr::nascar::is_target()) { return false; }
        return m_ghosting_fix->value();
    }

    bool is_nascar_native_stereo_fix_requested() const {
        return uevr::nascar::is_validated_build() && m_native_stereo_fix->value() &&
            is_nascar_code_preserving_mode() && m_rendering_method->value() == RenderingMethod::NATIVE_STEREO &&
            !is_using_afr() && !is_stereo_emulation_enabled() && !is_using_2d_screen();
    }

    bool is_nascar_ghosting_fix_requested() const {
        return uevr::nascar::is_target() && m_ghosting_fix->value() &&
            is_nascar_code_preserving_mode() && is_using_strict_synchronized_afr() &&
            !is_stereo_emulation_enabled();
    }

    // True only when the stereo hook reports the ghosting fix ACTIVE (a second
    // scene state learned/bootstrapped), not merely enabled in remap-only mode.
    bool is_ghosting_fix_active() const;

    bool is_ghosting_fix_bootstrap_enabled() const {
        return m_ghosting_fix_bootstrap_view_states->value();
    }

    auto& get_fake_stereo_hook() {
        return m_fake_stereo_hook;
    }

    void set_pre_flattened_rotation(const glm::quat& rot) {
        std::unique_lock _{m_decoupled_pitch_data.mtx};
        m_decoupled_pitch_data.pre_flattened_rotation = rot;
    }

    auto get_pre_flattened_rotation() const {
        std::shared_lock _{m_decoupled_pitch_data.mtx};
        return m_decoupled_pitch_data.pre_flattened_rotation;
    }

    bool is_using_2d_screen() const {
        // Mutually exclusive with 3D Display mode (which reuses its view-path
        // neutralization but owns the projection and presentation).
        return m_2d_screen_mode->value() && !is_using_flat3d();
    }

    bool is_mixtape_auto_2d_active() const {
        return m_mixtape_auto_2d_active.load(std::memory_order_relaxed);
    }

    bool is_halo_electra_cinematic_active() const {
        return m_halo_electra_cinematic_active.load(std::memory_order_relaxed);
    }

    bool is_the_sinking_city_2_bink_ui_active() const {
        return m_the_sinking_city_2_bink_ui_active.load(std::memory_order_acquire);
    }

    void set_windrose_meta_ui_2d_state_active(
        std::string_view state_name,
        uintptr_t state_id,
        std::string_view source,
        bool force_2d,
        bool active);
    void clear_windrose_meta_ui_2d_state(std::string_view reason);
    std::string get_windrose_meta_ui_2d_status_text() const;

    bool is_roomscale_enabled() const {
        return m_roomscale_movement->value() && !m_aim_temp_disabled;
    }

    bool is_roomscale_sweep_enabled() const {
        return m_roomscale_sweep->value();
    }

    bool is_dpad_shifting_enabled() const {
        return m_dpad_shifting->value();
    }

    DPadMethod get_dpad_method() const {
        return (DPadMethod)m_dpad_shifting_method->value();
    }

    bool is_snapturn_enabled() const {
        return m_snapturn->value();
    }

    void set_snapturn_enabled(bool value) {
        m_snapturn->value() = value;
    }

    float get_snapturn_js_deadzone() const {
        return m_snapturn_joystick_deadzone->value();
    }

    int get_snapturn_angle() const {
        return m_snapturn_angle->value();
    }

    float get_controller_pitch_offset() const {
        return m_controller_pitch_offset->value();
    }

    float get_left_controller_rotation_offset_x() const {
        return m_left_controller_rotation_offset_x->value();
    }

    float get_left_controller_rotation_offset_y() const {
        return m_left_controller_rotation_offset_y->value();
    }

    float get_left_controller_rotation_offset_z() const {
        return m_left_controller_rotation_offset_z->value();
    }

    float get_right_controller_rotation_offset_x() const {
        return m_right_controller_rotation_offset_x->value();
    }

    float get_right_controller_rotation_offset_y() const {
        return m_right_controller_rotation_offset_y->value();
    }

    float get_right_controller_rotation_offset_z() const {
        return m_right_controller_rotation_offset_z->value();
    }

    float get_left_controller_position_offset_x() const {
        return m_left_controller_position_offset_x->value();
    }

    float get_left_controller_position_offset_y() const {
        return m_left_controller_position_offset_y->value();
    }

    float get_left_controller_position_offset_z() const {
        return m_left_controller_position_offset_z->value();
    }

    float get_right_controller_position_offset_x() const {
        return m_right_controller_position_offset_x->value();
    }

    float get_right_controller_position_offset_y() const {
        return m_right_controller_position_offset_y->value();
    }

    float get_right_controller_position_offset_z() const {
        return m_right_controller_position_offset_z->value();
    }

    bool should_skip_post_init_properties() const {
        return m_compatibility_skip_pip->value();
    }
    
    bool should_skip_uobjectarray_init() const {
        return m_compatibility_skip_uobjectarray_init->value();
    }

    bool is_extreme_compatibility_mode_enabled() const {
        return m_extreme_compat_mode->value();
    }

    auto get_horizontal_projection_override() const {
        return m_horizontal_projection_override->value();
    }

    auto get_vertical_projection_override() const {
        return m_vertical_projection_override->value();
    }

    // World-marker HUD: post-hook body for the projection UFunction hooks
    // (the raw callback is a free function in VR_Flat3D.cpp; this needs
    // member access). ufunction is an sdk::UFunction*.
    void flat3d_marker_hook_post(void* ufunction, void* params);

    bool should_grow_rectangle_for_projection_cropping() const {
        return m_grow_rectangle_for_projection_cropping->value();
    }

    vrmod::D3D11Component& d3d11() {
        return m_d3d11;
    }

    vrmod::D3D12Component& d3d12() {
        return m_d3d12;
    }

    bool has_d3d12_game_ui_textures() const {
        return m_is_d3d12 && m_d3d12.has_game_and_ui_textures();
    }

    uint32_t get_present_thread_id() const {
        return m_present_thread_id;
    }

private:
    Vector4f get_position_unsafe(uint32_t index) const;
    Vector4f get_velocity_unsafe(uint32_t index) const;
    Vector4f get_angular_velocity_unsafe(uint32_t index) const;

private:
    std::optional<std::string> initialize_openvr();
    std::optional<std::string> initialize_openvr_input();
    std::optional<std::string> initialize_openxr();
    std::optional<std::string> initialize_openxr_input();
    std::optional<std::string> initialize_openxr_swapchains();

    // Flat 3D monitor mode (implemented in VR_Flat3D.cpp)
    std::optional<std::string> initialize_flat3d();
    void on_draw_sidebar_flat3d();
    void handle_flat3d_keybinds();
    void update_flat3d_params(); // per-frame effective separation/convergence
    // One-shot config conversion from the pre-clip-space Depth/ReferenceFOV knobs.
    void migrate_flat3d_separation(const utility::Config& cfg, bool set_defaults);
    // A config without Flat3D_HDROutput takes its policy from Flat3D_ForceSDR. VR_Flat3D.cpp.
    void migrate_flat3d_hdr_output(const utility::Config& cfg, bool set_defaults);
    void update_flat3d_ensure_windowed(); // Katanga: force the game into a normal window
    // Samples the game camera's live FoV (deg, horizontal) via
    // APlayerCameraManager::GetFOVAngle. Game thread only (ProcessEvent);
    // returns fallback_deg when no world/camera is available yet.
    float sample_flat3d_game_fov(float fallback_deg);
    // Reads APlayerController::bShowMouseCursor (drives the stereo cursor).
    // Game thread only; returns fallback when no world/controller yet.
    bool sample_flat3d_show_cursor(bool fallback);
    // Resolves whether APlayerCameraManager::GetFOVAngle's angle is a VERTICAL
    // one. Self-contained on purpose — it never carries the previous frame's
    // answer forward, so a failed probe cannot latch the wrong axis.
    bool sample_flat3d_fov_is_vertical();

    // Everything the live camera says about the FoV axis. Split out from the
    // answer itself because several independent things matter and the caller has
    // to weigh them in UE's order (see VR::sample_flat3d_fov_is_vertical).
    struct Flat3DCameraAxisProbe {
        // --- APlayerCameraManager's cached POV (FMinimalViewInfo) -----------
        // This is the exact struct UE hands to
        // FMinimalViewInfo::CalculateProjectionMatrixGivenViewRectangle, so it
        // is authoritative where it is available. Reached by reflection through
        // ViewTarget -> POV, which needs no non-stock UFunction.
        bool pov_found{false};
        // POV.bConstrainAspectRatio. When set, UE builds the projection from
        // FOV/2 as a HORIZONTAL half-angle and never consults
        // EAspectRatioAxisConstraint at all.
        bool pov_constrains_aspect{false};
        float pov_aspect_ratio{0.0f};
        uint8_t pov_projection_mode{0xFF}; // ECameraProjectionMode: 0 Perspective
        // POV.FOV, the number UE itself feeds to the projection builder. Worth
        // reading separately from GetFOVAngle: if the two disagree, the game is
        // not driving the view through the camera manager's cached POV.
        float pov_fov{0.0f};

        // --- the ACTIVE camera component, when reachable --------------------
        // Only adds the per-component axis override; its own
        // bConstrainAspectRatio is the same value the POV already carries.
        bool component_found{false};
        bool has_axis_override{false};
        uint8_t override_constraint{0xFF};
    };

    Flat3DCameraAxisProbe probe_camera_fov_axis();

    // Screen-percentage state: the value we last wrote (0 = we are not managing
    // it, so Auto leaves whatever the game does alone) and the stage we wrote it
    // to, so a stage switch can hand the previous one back first.
    int32_t m_flat3d_screen_percentage_applied{0};
    int32_t m_flat3d_screen_percentage_mode{0};
    bool sample_flat3d_game_paused(bool fallback);
    // Samples the camera position/forward and publishes the HUD marker
    // anchors collected this frame. Game thread only.
    void sample_flat3d_camera_and_publish_anchors();
    // The camera read and the per-sample motion (cam_dyaw / cam_dpitch /
    // cam_dtrans_lat) behind the depth-adaptive HUD's world/static
    // classification. Game thread only.
    void sample_flat3d_camera_motion();
    // Synchronized Sequential: one camera sample per executed engine tick
    // (pre-tick callback) instead of one per drawn frame.
    void sample_flat3d_camera_per_tick();
    std::chrono::steady_clock::time_point m_flat3d_cam_tick_sampled{}; // game thread
    // Installs the ProjectWorldLocationToScreen / ProjectWorldToScreen
    // UFunction hooks that feed the world-marker HUD mode. Idempotent.
    void setup_flat3d_marker_hooks();
    // Crosshair depth or Laser Sight toggle state.
    bool m_flat3d_crosshair_activated{false};
    bool m_flat3d_crosshair_key_down{false};
    bool m_flat3d_crosshair_mouse_button_down{false};
    // Per-frame parameter block for the D3D compositors (UI/crosshair shifts,
    // HDR colorspace comes from the component side).
    vrmod::flat3d::Flat3DFrameParams build_flat3d_frame_params(uint32_t eye_w, uint32_t eye_h);

    bool detect_controllers();
    bool is_any_action_down();
    bool can_recover_gamepad_input() const;
    void update_shf_auto_2d_mode(sdk::UGameEngine* engine);
    void update_dispatch_movie_state(sdk::UGameEngine* engine);
    void update_mixtape_auto_2d_mode(sdk::UGameEngine* engine);
    void update_the_sinking_city_2_bink_ui_state(sdk::UGameEngine* engine);
    void update_halo_electra_cinematic_state(sdk::UGameEngine* engine);
    void update_windrose_meta_ui_auto_2d_mode();
    void update_imgui_state_from_vr_controller_fallback();
    void update_subnautica2_save_thumbnail_guard(sdk::UGameEngine* engine);
    void update_subnautica2_native_water_compatibility(sdk::UGameEngine* engine);
    void restore_subnautica2_native_water_cvars();
    void update_1666amsterdam_native_postprocess_compatibility(sdk::UGameEngine* engine);
    void restore_1666amsterdam_native_postprocess_cvars();
    void update_daysgone_gbuffer_compatibility(sdk::UGameEngine* engine);
    void restore_daysgone_gbuffer_cvar();
    void update_everspace2_cinematic_bars(sdk::UGameEngine* engine);
    struct HitchSnapshotDumpRequest;
    void record_hitch_snapshot_sample(std::chrono::steady_clock::time_point now);
    void dump_hitch_snapshot(std::chrono::steady_clock::duration tick_gap, const char* suspected_stall);
    void enqueue_hitch_snapshot_dump(HitchSnapshotDumpRequest&& request);
    void hitch_snapshot_writer_loop(std::stop_token stop_token);
    void stop_hitch_snapshot_writer();
    static void write_hitch_snapshot_request(HitchSnapshotDumpRequest&& request);
    struct UILayerPoseTelemetrySnapshot;
    UILayerPoseTelemetrySnapshot get_ui_layer_pose_telemetry_snapshot();

    std::optional<std::string> reinitialize_openvr() {
        spdlog::info("Reinitializing OpenVR");
        std::scoped_lock _{m_openvr_mtx};

        m_runtime.reset();
        m_runtime = std::make_shared<VRRuntime>();
        m_openvr.reset();

        // Reinitialize openvr input, hopefully this fixes the issue
        m_controllers.clear();
        m_controllers_set.clear();

        auto e = initialize_openvr();

        if (e) {
            spdlog::error("Failed to reinitialize OpenVR: {}", *e);
        }

        return e;
    }

    std::optional<std::string> reinitialize_openxr() {
        spdlog::info("Reinitializing OpenXR");
        m_native_openxr_async_worker.cancel_pending();
        if (m_native_openxr_async_worker.busy()) {
            // Reinitialization is retried by post-present; never join an XR wait
            // while holding a lock its callback might need.
            return "Waiting for the previous OpenXR worker before reinitializing";
        }
        stop_native_openxr_async_wait_worker();
        std::scoped_lock _{m_openvr_mtx};

        if (m_is_d3d12) {
            m_d3d12.openxr().destroy_swapchains();
        } else {
            m_d3d11.openxr().destroy_swapchains();
        }

        m_openxr.reset();
        m_runtime.reset();
        m_runtime = std::make_shared<VRRuntime>();
        
        m_controllers.clear();
        m_controllers_set.clear();

        auto e = initialize_openxr();

        if (e) {
            spdlog::error("Failed to reinitialize OpenXR: {}", *e);
        }

        return e;
    }

    float m_nearz{ 0.1f };
    float m_farz{ 3000.0f };
    float m_world_to_meters{1.0f}; // Placeholder, it gets set later in a hook

    std::unique_ptr<FFakeStereoRenderingHook> m_fake_stereo_hook{ std::make_unique<FFakeStereoRenderingHook>() };
    std::unique_ptr<RenderTargetPoolHook> m_render_target_pool_hook{ std::make_unique<RenderTargetPoolHook>() };
    std::unique_ptr<CVarManager> m_cvar_manager{ std::make_unique<CVarManager>() };

    void add_components_vr() {
        m_components = {
            m_fake_stereo_hook.get(),
            m_render_target_pool_hook.get(),
            m_cvar_manager.get(),
            &m_overlay_component
        };
    }

    std::shared_ptr<VRRuntime> m_runtime{std::make_shared<VRRuntime>()}; // will point to the real runtime if it exists
    std::shared_ptr<runtimes::OpenVR> m_openvr{std::make_shared<runtimes::OpenVR>()};
    std::shared_ptr<runtimes::OpenXR> m_openxr{std::make_shared<runtimes::OpenXR>()};
    std::shared_ptr<runtimes::Flat3D> m_flat3d{std::make_shared<runtimes::Flat3D>()};

    mutable TracyLockable(std::recursive_mutex, m_openvr_mtx);
    mutable TracyLockable(std::recursive_mutex, m_reinitialize_mtx);
    mutable TracyLockable(std::recursive_mutex, m_actions_mtx);
    mutable std::shared_mutex m_rotation_mtx{};

    uevr::steam_frame::DigitalInput read_digital_input(vr::VRActionHandle_t action, vr::VRInputValueHandle_t source) const;
    uevr::steam_frame::AnalogInput read_trigger_axis(vr::VRInputValueHandle_t source) const;
    bool is_native_frame_source(vr::VRInputValueHandle_t source) const;
    bool is_gamepad_shoulder_pressed(vr::VRInputValueHandle_t source) const;
    uint8_t gamepad_trigger_value(vr::VRInputValueHandle_t source, uint8_t existing) const;
    void apply_frame_gamepad_input(XINPUT_GAMEPAD& gamepad) const;
    bool is_gamepad_face_action_active(vr::VRActionHandle_t normal, vr::VRActionHandle_t swapped) const;

    std::vector<int32_t> m_controllers{};
    std::unordered_set<int32_t> m_controllers_set{};

    glm::vec3 m_overlay_rotation{-1.550f, 0.0f, -1.330f};
    glm::vec4 m_overlay_position{0.0f, 0.06f, -0.07f, 1.0f};
    
    Vector4f m_standing_origin{ 0.0f, 1.5f, 0.0f, 0.0f };
    glm::quat m_rotation_offset{ glm::identity<glm::quat>() };

    HANDLE m_present_finished_event{CreateEvent(nullptr, TRUE, FALSE, nullptr)};

    Vector4f m_raw_projections[2]{};

    vrmod::D3D11Component m_d3d11{};
    vrmod::D3D12Component m_d3d12{};
    vrmod::OverlayComponent m_overlay_component;
    bool m_disable_overlay{false};

    // Action set handles
    vr::VRActionSetHandle_t m_action_set{};
    vr::VRActiveActionSet_t m_active_action_set{};

    // Action handles
    vr::VRActionHandle_t m_action_pose{ };
    vr::VRActionHandle_t m_action_trigger{ };
    vr::VRActionHandle_t m_action_grip{ };
    vr::VRActionHandle_t m_action_grip_pose{ };
    vr::VRActionHandle_t m_action_joystick{};
    vr::VRActionHandle_t m_action_joystick_click{};

    vr::VRActionHandle_t m_action_a_button_right{};
    vr::VRActionHandle_t m_action_a_button_touch_right{};
    vr::VRActionHandle_t m_action_b_button_right{};
    vr::VRActionHandle_t m_action_b_button_touch_right{};

    vr::VRActionHandle_t m_action_a_button_left{};
    vr::VRActionHandle_t m_action_a_button_touch_left{};
    vr::VRActionHandle_t m_action_b_button_left{};
    vr::VRActionHandle_t m_action_b_button_touch_left{};

    vr::VRActionHandle_t m_action_dpad_up{};
    vr::VRActionHandle_t m_action_dpad_right{};
    vr::VRActionHandle_t m_action_dpad_down{};
    vr::VRActionHandle_t m_action_dpad_left{};

    vr::VRActionHandle_t m_action_system_button{};
    vr::VRActionHandle_t m_action_bumper{};
    vr::VRActionHandle_t m_action_start_button{};
    vr::VRActionHandle_t m_action_back_button{};
    vr::VRActionHandle_t m_action_trigger_axis{};
    vr::VRActionHandle_t m_action_squeeze{};
    std::array<vr::VRActionHandle_t, 10> m_touch_actions{};
    vr::VRActionHandle_t m_action_haptic{};
    vr::VRActionHandle_t m_action_thumbrest_touch_left{};
    vr::VRActionHandle_t m_action_thumbrest_touch_right{};

    std::unordered_map<std::string, std::reference_wrapper<vr::VRActionHandle_t>> m_action_handles {
        { s_action_pose, m_action_pose },
        { s_action_grip_pose, m_action_grip_pose },
        { s_action_trigger, m_action_trigger },
        { s_action_grip, m_action_grip },
        { s_action_joystick, m_action_joystick },
        { s_action_joystick_click, m_action_joystick_click },

        { s_action_a_button_left, m_action_a_button_left },
        { s_action_b_button_left, m_action_b_button_left },
        { s_action_a_button_touch_left, m_action_a_button_touch_left },
        { s_action_b_button_touch_left, m_action_b_button_touch_left },

        { s_action_a_button_right, m_action_a_button_right },
        { s_action_b_button_right, m_action_b_button_right },
        { s_action_a_button_touch_right, m_action_a_button_touch_right },
        { s_action_b_button_touch_right, m_action_b_button_touch_right },

        { s_action_dpad_up, m_action_dpad_up },
        { s_action_dpad_right, m_action_dpad_right },
        { s_action_dpad_down, m_action_dpad_down },
        { s_action_dpad_left, m_action_dpad_left },

        { s_action_system_button, m_action_system_button },
        { s_action_bumper, m_action_bumper },
        { s_action_start_button, m_action_start_button },
        { s_action_back_button, m_action_back_button },
        { s_action_trigger_axis, m_action_trigger_axis },
        { s_action_squeeze, m_action_squeeze },
        { s_touch_actions[0], m_touch_actions[0] },
        { s_touch_actions[1], m_touch_actions[1] },
        { s_touch_actions[2], m_touch_actions[2] },
        { s_touch_actions[3], m_touch_actions[3] },
        { s_touch_actions[4], m_touch_actions[4] },
        { s_touch_actions[5], m_touch_actions[5] },
        { s_touch_actions[6], m_touch_actions[6] },
        { s_touch_actions[7], m_touch_actions[7] },
        { s_touch_actions[8], m_touch_actions[8] },
        { s_touch_actions[9], m_touch_actions[9] },
        { s_action_thumbrest_touch_left, m_action_thumbrest_touch_left },
        { s_action_thumbrest_touch_right, m_action_thumbrest_touch_right },

        // Out
        { "/actions/default/out/Haptic", m_action_haptic },
    };

    // Input sources
    vr::VRInputValueHandle_t m_left_joystick{};
    vr::VRInputValueHandle_t m_right_joystick{};

    std::chrono::steady_clock::time_point m_last_controller_update{};
    std::atomic<std::chrono::steady_clock::time_point> m_last_xinput_update{};
    std::atomic<std::chrono::steady_clock::time_point> m_last_xinput_spoof_sent{};
    std::chrono::steady_clock::time_point m_last_xinput_l3_r3_menu_open{};
    std::chrono::steady_clock::time_point m_last_interaction_display{};
    std::atomic<std::chrono::steady_clock::time_point> m_last_engine_tick{};
    std::chrono::steady_clock::time_point m_last_mod_frame{};
    std::chrono::steady_clock::time_point m_last_tick_gap_log{};
    std::atomic_bool m_has_observed_xinput{false};
    std::mutex m_gamepad_recovery_mtx{};
    uevr::input_recovery::GamepadRecovery m_gamepad_recovery{}; // protected by m_gamepad_recovery_mtx

    struct UILayerPoseTelemetrySnapshot {
        uint64_t sample_count{};
        uint64_t stabilizer_used_count{};
        uint64_t invalid_basis_count{};
        uint64_t follow_view_count{};
        uint32_t last_render_frame_count{};
        uint32_t last_openxr_internal_frame_count{};
        uint32_t last_openxr_internal_render_frame_count{};
        uint32_t last_pose_update_frame_count{};
        uint32_t last_swapchain_index{};
        int last_eye{};
        bool last_basis_valid{};
        bool last_stabilizer_used{};
        bool last_follow_view{};
        int last_ui_image_age_frames{-1};
        int64_t last_pose_age_ms{-1};
        double last_orientation_delta_deg{};
        double max_orientation_delta_deg{};
        double last_hmd_angular_velocity_deg_s{};
        double max_hmd_angular_velocity_deg_s{};
    };

    struct HitchSnapshotSample {
        std::chrono::steady_clock::time_point timestamp{};
        uint64_t sequence{};
        int frame_count{};
        int render_frame_count{};
        int rendering_method{};
        bool hmd_active{};
        bool runtime_loaded{};
        bool runtime_ready{};
        bool using_controllers{};
        bool using_afr{};
        bool native_stereo_fix{};
        bool submitted{};
        int64_t framework_frame_age_ms{-1};
        int64_t mod_frame_age_ms{-1};
        int64_t d3d12_frame_age_ms{-1};
        int64_t xr_wait_age_ms{-1};
        int64_t xr_begin_age_ms{-1};
        int64_t xr_end_age_ms{-1};
        int64_t pose_update_age_ms{-1};
        int session_state{};
        bool session_ready{};
        bool frame_synced{};
        bool frame_began{};
        bool got_first_poses{};
        bool got_first_valid_poses{};
        bool accepted_relaxed_startup_poses{};
        uint64_t cvar_change_counter{};
        vrmod::D3D12Component::HitchFrameSnapshot d3d12{};
        UILayerPoseTelemetrySnapshot ui_layer_pose{};
    };

    struct HitchSnapshotDumpRequest {
        std::filesystem::path path{};
        std::chrono::steady_clock::time_point dump_time{};
        int64_t tick_gap_ms{};
        std::string suspected_stall{};
        CVarManager::ChangeSnapshot latest_cvar_change{};
        std::vector<HitchSnapshotSample> samples{};
    };

    static constexpr size_t HITCH_SNAPSHOT_RING_SIZE = 600;
    static constexpr size_t HITCH_SNAPSHOT_MAX_PENDING_DUMPS = 1;
    static constexpr auto HITCH_SNAPSHOT_SAMPLE_INTERVAL = std::chrono::microseconds{16667}; // ~60 Hz.
    std::array<HitchSnapshotSample, HITCH_SNAPSHOT_RING_SIZE> m_hitch_snapshot_samples{};
    size_t m_hitch_snapshot_cursor{};
    bool m_hitch_snapshot_wrapped{};
    uint64_t m_hitch_snapshot_sequence{};
    uint32_t m_hitch_snapshot_dump_count{};
    std::chrono::steady_clock::time_point m_last_hitch_snapshot_sample{};
    std::chrono::steady_clock::time_point m_last_hitch_snapshot_dump{};
    std::jthread m_hitch_snapshot_writer_thread{};
    std::mutex m_hitch_snapshot_writer_mutex{};
    std::condition_variable m_hitch_snapshot_writer_cv{};
    std::deque<HitchSnapshotDumpRequest> m_hitch_snapshot_dump_queue{};

    std::chrono::steady_clock::time_point m_shf_auto_2d_last_sample{};
    bool m_shf_auto_2d_active{false};
    bool m_shf_auto_2d_previous_mode{false};
    std::chrono::steady_clock::time_point m_mixtape_auto_2d_last_sample{};
    std::atomic_bool m_mixtape_auto_2d_active{false};
    bool m_mixtape_auto_2d_previous_mode{false};
    std::chrono::steady_clock::time_point m_the_sinking_city_2_bink_ui_last_sample{};
    std::atomic_bool m_the_sinking_city_2_bink_ui_active{false};
    std::chrono::steady_clock::time_point m_halo_electra_restore_after{};
    std::atomic_bool m_halo_electra_cinematic_active{false};
    struct WindroseMetaUiToken {
        std::string name{};
        std::string source{};
        std::chrono::steady_clock::time_point entered_at{};
    };

    mutable std::mutex m_windrose_meta_ui_auto_2d_mtx{};
    std::unordered_map<uintptr_t, WindroseMetaUiToken> m_windrose_meta_ui_auto_2d_tokens{};
    std::chrono::steady_clock::time_point m_windrose_meta_ui_auto_2d_restore_after{};
    bool m_windrose_meta_ui_auto_2d_active{false};
    bool m_windrose_meta_ui_auto_2d_previous_mode{false};
    std::string m_windrose_meta_ui_auto_2d_last_state{};
    std::string m_windrose_meta_ui_auto_2d_last_source{};
    uint32_t m_windrose_meta_ui_auto_2d_stale_clears{};
    uint32_t m_post_focus_tick_gap_count{};
    uint32_t m_post_focus_long_tick_gap_count{};

    struct UILayerPoseSample {
        std::chrono::steady_clock::time_point timestamp{};
        uint64_t sequence{};
        uint32_t render_frame_count{};
        uint32_t openxr_internal_frame_count{};
        uint32_t openxr_internal_render_frame_count{};
        uint32_t pose_update_frame_count{};
        uint32_t swapchain_index{};
        int eye{};
        bool basis_valid{};
        bool stabilizer_allowed{};
        bool stabilizer_used{};
        bool follow_view{};
        int ui_image_age_frames{-1};
        int64_t pose_age_ms{-1};
        double orientation_delta_deg{};
        double hmd_angular_velocity_deg_s{};
        const char* refusal_reason{"none"};
    };

    static constexpr size_t UI_LAYER_POSE_TELEMETRY_RING_SIZE = 512;
    std::array<UILayerPoseSample, UI_LAYER_POSE_TELEMETRY_RING_SIZE> m_ui_layer_pose_samples{};
    size_t m_ui_layer_pose_cursor{};
    uint64_t m_ui_layer_pose_sequence{};
    UILayerPoseTelemetrySnapshot m_ui_layer_pose_snapshot{};
    std::chrono::steady_clock::time_point m_ui_layer_pose_last_log{};
    std::chrono::steady_clock::time_point m_ui_layer_pose_last_rotation_time{};
    glm::quat m_ui_layer_pose_last_live_rotation{1.0f, 0.0f, 0.0f, 0.0f};
    std::mutex m_ui_layer_pose_telemetry_mtx{};

    std::atomic<int64_t> m_stalker2_transition_stress_until_ms{0};
    std::atomic<int64_t> m_stalker2_transition_first_stress_ms{0};
    std::atomic<int64_t> m_stalker2_transition_last_stress_ms{0};
    std::atomic<int64_t> m_stalker2_transition_last_defer_ms{0};
    std::atomic<uint32_t> m_stalker2_transition_stress_events{0};
    std::atomic<uint32_t> m_stalker2_transition_deferred_frames{0};

    std::atomic_uint32_t m_lowest_xinput_user_index{};

    std::chrono::nanoseconds m_last_input_delay{};
    std::chrono::nanoseconds m_avg_input_delay{};

    static const inline std::vector<std::string> s_rendering_method_names {
        "Native Stereo",
        "Synchronized Sequential",
        "Alternating/AFR",
        "Alternate Frame Warping",
    };

    static const inline std::vector<std::string> s_sync_mode_names{
        "Early",
        "Late",
        "Very Late",
    };

    static const inline std::vector<std::string> s_synced_afr_method_names {
        "Skip Tick",
        "Skip Draw",
    };

    static const inline std::vector<std::string> s_aim_method_names {
        "Game",
        "Head/HMD",
        "Right Controller",
        "Left Controller",
        "Two Handed (Right)",
        "Two Handed (Left)",
    };

    static const inline std::vector<std::string> s_dpad_method_names {
        "Right Thumbrest + Left Joystick",
        "Left Thumbrest + Right Joystick",
        "Left Joystick (Disables Standard Joystick Input)",
        "Right Joystick (Disables Standard Joystick Input)",
        "Gesture (Head) + Left Joystick",
        "Gesture (Head) + Right Joystick",
        "Right Joystick Press + Left Joystick (Disables R3)",
        "Left Joystick Press + Right Joystick (Disables L3)"
    };

    static const inline std::vector<std::string> s_horizontal_projection_override_names{
        "Raw / default",
        "Symmetrical",
        "Mirrored",
    };

    static const inline std::vector<std::string> s_vertical_projection_override_names{
        "Raw / default",
        "Symmetrical",
        "Matched",
    };

    enum DesktopMirrorMode : int32_t {
        DESKTOP_MIRROR_FULL = 0,
        DESKTOP_MIRROR_SCENE_ONLY = 1,
    };

    static const inline std::vector<std::string> s_desktop_mirror_mode_names{
        "Full",
        "Scene Only",
    };

    enum Subnautica2NativeWaterMode : int32_t {
        SUBNAUTICA2_NATIVE_WATER_SAFE_REFLECTIONS = 0,
        SUBNAUTICA2_NATIVE_WATER_NO_REFLECTIONS = 1,
        SUBNAUTICA2_NATIVE_WATER_DISABLE_SINGLE_LAYER = 2,
    };

    static const inline std::vector<std::string> s_subnautica2_native_water_mode_names{
        "Native Water Safe Reflections",
        "Native Water No Reflections",
        "Disable SingleLayerWater Fallback",
    };

    const ModCombo::Ptr m_rendering_method{ ModCombo::create(generate_name("RenderingMethod"), s_rendering_method_names, RenderingMethod::NATIVE_STEREO) };
    const ModCombo::Ptr m_synced_afr_method{ ModCombo::create(generate_name("SyncedSequentialMethod"), s_synced_afr_method_names, 1) };
    const ModToggle::Ptr m_extreme_compat_mode{ ModToggle::create(generate_name("ExtremeCompatibilityMode"), false, true) };
    const ModToggle::Ptr m_uncap_framerate{ ModToggle::create(generate_name("UncapFramerate"), true) };
    const ModToggle::Ptr m_disable_blur_widgets{ ModToggle::create(generate_name("DisableBlurWidgets"), true) };
    const ModToggle::Ptr m_disable_hdr_compositing{ ModToggle::create(generate_name("DisableHDRCompositing"), true, true) };
    const ModToggle::Ptr m_disable_hzbocclusion{ ModToggle::create(generate_name("DisableHZBOcclusion"), true, true) };
    const ModToggle::Ptr m_disable_instance_culling{ ModToggle::create(generate_name("DisableInstanceCulling"), true, true) };
    const ModToggle::Ptr m_desktop_fix{ ModToggle::create(generate_name("DesktopRecordingFix_V2"), true) };
    const ModCombo::Ptr m_desktop_mirror_mode{ ModCombo::create(generate_name("DesktopSpectatorViewMode"), s_desktop_mirror_mode_names, DESKTOP_MIRROR_FULL) };
    const ModToggle::Ptr m_enable_gui{ ModToggle::create(generate_name("EnableGUI"), true) };
    const ModToggle::Ptr m_enable_depth{ ModToggle::create(generate_name("PassDepthToRuntime"), false, true) };
    std::string m_health_snapshot_text{}, m_health_export_status{};
    nlohmann::json m_health_snapshot{};
    uint64_t m_health_cvar_revision{};
    const ModToggle::Ptr m_enable_hitch_diagnostics{ ModToggle::create(generate_name("EnableHitchDiagnostics"), false, true) };
    const ModToggle::Ptr m_ktjl_openxr_factory_repair{ ModToggle::create(generate_name("KTJLOpenXRFactoryRepair"), false, true) };
    const ModToggle::Ptr m_decoupled_pitch{ ModToggle::create(generate_name("DecoupledPitch"), false) };
    const ModToggle::Ptr m_decoupled_pitch_ui_adjust{ ModToggle::create(generate_name("DecoupledPitchUIAdjust"), true) };
    const ModToggle::Ptr m_load_blueprint_code{ ModToggle::create(generate_name("LoadBlueprintCode"), false, true) };
    const ModToggle::Ptr m_2d_screen_mode{ ModToggle::create(generate_name("2DScreenMode"), false) };
    const ModToggle::Ptr m_roomscale_movement{ ModToggle::create(generate_name("RoomscaleMovement"), false) };
    const ModToggle::Ptr m_roomscale_sweep{ ModToggle::create(generate_name("RoomscaleMovementSweep"), true) };
    const ModToggle::Ptr m_swap_controllers{ ModToggle::create(generate_name("SwapControllerInputs"), false) };
    const ModCombo::Ptr m_horizontal_projection_override{ModCombo::create(generate_name("HorizontalProjectionOverride"), s_horizontal_projection_override_names)};
    const ModCombo::Ptr m_vertical_projection_override{ModCombo::create(generate_name("VerticalProjectionOverride"), s_vertical_projection_override_names)};
    const ModToggle::Ptr m_grow_rectangle_for_projection_cropping{ModToggle::create(generate_name("GrowRectangleForProjectionCropping"), false)};
    const ModCombo::Ptr m_sync_mode{ ModCombo::create(generate_name("SynchronizationMode"), s_sync_mode_names, 2) };

    const ModToggle::Ptr m_use_uint64{ModToggle::create(generate_name("AFW_UseUINT64"), false)};
    const ModToggle::Ptr m_clear_before_framewarp{ModToggle::create(generate_name("AFW_ClearBeforeFramewarp"), false)};
    const ModToggle::Ptr m_fix_object_motion_vector{ModToggle::create(generate_name("AFW_FixObjectMotionVector"), true)};
    const ModSlider::Ptr m_fix_object_motion_range{ModSlider::create(generate_name("AFW_FixObjectMotionRange"), 0.0f, 10.0f, 3.0f)};
    // No-DLSS per-object motion vectors (Flat3D): harvest UE's velocity buffer per
    // eye and decode it into pixel motion for moving objects only (static pixels
    // stay zero), handed to the warp as ObjectOnly. Off by default: a title
    // without a usable velocity buffer is better served by depth-only warping.
    // The decode writes vectors in the DLSS/plugin convention (previous minus
    // current, y-down pixels). With MV Type Normal / FromOtherEye (Auto) a moving
    // pixel gets camera motion (from depth + the camera matrices) plus its UE
    // object motion, and static pixels stay zero, so the plugin's Ignore Motion
    // Threshold keeps acting on static pixels exactly as with no vectors fed.
    // With ObjectOnly a moving pixel gets object motion only and the plugin adds
    // the camera part itself (static pixels then carry no residual to threshold).
    // The scales multiply the final vector: flip a sign if moving objects shift
    // the wrong way, halve/double if the trailing copy lands short or long.
    const ModToggle::Ptr m_afw_velocity_feed{ModToggle::create(generate_name("AFW_VelocityFeed"), false)};
    const ModCombo::Ptr m_afw_mv_type{ModCombo::create(generate_name("AFW_MotionVectorsType"), {"Auto", "Normal", "FromOtherEye", "ObjectOnly"}, 0)};
    const ModSlider::Ptr m_afw_velocity_mv_scale_x{ModSlider::create(generate_name("AFW_VelocityMVScaleX"), -4.0f, 4.0f, 1.0f)};
    const ModSlider::Ptr m_afw_velocity_mv_scale_y{ModSlider::create(generate_name("AFW_VelocityMVScaleY"), -4.0f, 4.0f, 1.0f)};
    const ModToggle::Ptr m_ultra_responsive{ModToggle::create(generate_name("AFW_UltraResponsive"), false)};
    const ModToggle::Ptr m_fix_moving_object_brightness_flickering{ModToggle::create(generate_name("AFW_FixMovingObjectBrightnessFlickering"), false)};
    const ModToggle::Ptr m_enable_sharpening{ModToggle::create(generate_name("AFW_EnableSharpening"), false)};
    const ModSlider::Ptr m_sharpness{ModSlider::create(generate_name("AFW_Sharpness"), 0.0f, 1.0f, 0.6f)};
    const ModToggle::Ptr m_framewarp_debug{ModToggle::create(generate_name("AFW_FramewarpDebug"), false)};
    const ModSlider::Ptr m_ignore_motion_threshold{ModSlider::create(generate_name("AFW_IgnoreMotionThreshold"), 0.1f, 100.0f, 2.5f)};
    const ModCombo::Ptr m_framewarp_mode{ModCombo::create(generate_name("AFW_FramewarpMode"),
        {
            "None",
            "AlternateEyeWarping",
            "PreviousFrameWarping",
            "CombinedWarping"
        },
        (int)FrameWarpMode::CombinedWarping)
    };
    const ModCombo::Ptr m_framewarp_shading_rate{ModCombo::create(generate_name("AFW_ShadingRate"),
        {
            "1 X 1 (Full Resolution)",
            "1 X 2 (Full Width x Half Height)",
            "1 X 4 (Full Width x Quarter Height)",
            "2 X 1 (Half Width x Full Height)",
            "2 X 2 (Half Width x Half Height)",
            "2 X 4 (Half Width x Quarter Height)",
            "4 X 1 (Quarter Width x Full Height)",
            "4 X 2 (Quarter Width x Half Height)",
            "4 X 4 (Quarter Width x Quarter Height)"
        },
        (int)0)
    };

    // Snap turn settings and globals
    void gamepad_snapturn(XINPUT_STATE& state);
    void process_snapturn();
    
    const ModToggle::Ptr m_snapturn{ ModToggle::create(generate_name("SnapTurn"), false) };
    const ModSlider::Ptr m_snapturn_joystick_deadzone{ ModSlider::create(generate_name("SnapturnJoystickDeadzone"), 0.01f, 0.99f, 0.2f) };
    const ModInt32::Ptr m_snapturn_angle{ ModSliderInt32::create(generate_name("SnapturnTurnAngle"), 1, 359, 45) };
    bool m_snapturn_on_frame{false};
    bool m_snapturn_left{false};
    bool m_was_snapturn_run_on_input{false};

    const ModSlider::Ptr m_controller_pitch_offset{ ModSlider::create(generate_name("ControllerPitchOffset"), -90.0f, 90.0f, 0.0f) };
    const ModSlider::Ptr m_left_controller_rotation_offset_x{ ModSlider::create(generate_name("LeftControllerRotationOffsetX"), -180.0f, 180.0f, 0.0f) };
    const ModSlider::Ptr m_left_controller_rotation_offset_y{ ModSlider::create(generate_name("LeftControllerRotationOffsetY"), -180.0f, 180.0f, 0.0f) };
    const ModSlider::Ptr m_left_controller_rotation_offset_z{ ModSlider::create(generate_name("LeftControllerRotationOffsetZ"), -180.0f, 180.0f, 0.0f) };
    const ModSlider::Ptr m_right_controller_rotation_offset_x{ ModSlider::create(generate_name("RightControllerRotationOffsetX"), -180.0f, 180.0f, 0.0f) };
    const ModSlider::Ptr m_right_controller_rotation_offset_y{ ModSlider::create(generate_name("RightControllerRotationOffsetY"), -180.0f, 180.0f, 0.0f) };
    const ModSlider::Ptr m_right_controller_rotation_offset_z{ ModSlider::create(generate_name("RightControllerRotationOffsetZ"), -180.0f, 180.0f, 0.0f) };
    const ModSlider::Ptr m_left_controller_position_offset_x{ ModSlider::create(generate_name("LeftControllerPositionOffsetX"), -1.0f, 1.0f, 0.0f) };
    const ModSlider::Ptr m_left_controller_position_offset_y{ ModSlider::create(generate_name("LeftControllerPositionOffsetY"), -1.0f, 1.0f, 0.0f) };
    const ModSlider::Ptr m_left_controller_position_offset_z{ ModSlider::create(generate_name("LeftControllerPositionOffsetZ"), -1.0f, 1.0f, 0.0f) };
    const ModSlider::Ptr m_right_controller_position_offset_x{ ModSlider::create(generate_name("RightControllerPositionOffsetX"), -1.0f, 1.0f, 0.0f) };
    const ModSlider::Ptr m_right_controller_position_offset_y{ ModSlider::create(generate_name("RightControllerPositionOffsetY"), -1.0f, 1.0f, 0.0f) };
    const ModSlider::Ptr m_right_controller_position_offset_z{ ModSlider::create(generate_name("RightControllerPositionOffsetZ"), -1.0f, 1.0f, 0.0f) };

    // Aim method and movement orientation are not the same thing, but they can both have the same options
    const ModCombo::Ptr m_aim_method{ ModCombo::create(generate_name("AimMethod"), s_aim_method_names, AimMethod::GAME) };
    const ModCombo::Ptr m_movement_orientation{ ModCombo::create(generate_name("MovementOrientation"), s_aim_method_names, AimMethod::GAME) };
    AimMethod m_previous_aim_method{ AimMethod::GAME };
    const ModToggle::Ptr m_aim_use_pawn_control_rotation{ ModToggle::create(generate_name("AimUsePawnControlRotation"), false) };
    const ModToggle::Ptr m_aim_modify_player_control_rotation{ ModToggle::create(generate_name("AimModifyPlayerControlRotation"), false) };
    const ModToggle::Ptr m_aim_multiplayer_support{ ModToggle::create(generate_name("AimMPSupport"), false) };
    const ModToggle::Ptr m_aim_interp{ ModToggle::create(generate_name("AimInterp"), true, true) };
    const ModSlider::Ptr m_aim_speed{ ModSlider::create(generate_name("AimSpeed"), 0.01f, 25.0f, 15.0f) };
    const ModToggle::Ptr m_dpad_shifting{ ModToggle::create(generate_name("DPadShifting"), true) };
    const ModCombo::Ptr m_dpad_shifting_method{ ModCombo::create(generate_name("DPadShiftingMethod"), s_dpad_method_names, DPadMethod::RIGHT_TOUCH) };
    
    struct DPadGestureState {
        std::recursive_mutex mtx{};
        enum Direction : uint8_t {
            NONE,
            UP = 1 << 0,
            RIGHT = 1 << 1,
            DOWN = 1 << 2,
            LEFT = 1 << 3,
        };
        uint8_t direction{NONE};
    } m_dpad_gesture_state{};

    //const ModToggle::Ptr m_headlocked_aim{ ModToggle::create(generate_name("HeadLockedAim"), false) };
    //const ModToggle::Ptr m_headlocked_aim_controller_based{ ModToggle::create(generate_name("HeadLockedAimControllerBased"), false) };
    const ModSlider::Ptr m_motion_controls_inactivity_timer{ ModSlider::create(generate_name("MotionControlsInactivityTimer"), 30.0f, 100.0f, 30.0f) };
    const ModSlider::Ptr m_joystick_deadzone{ ModSlider::create(generate_name("JoystickDeadzone"), 0.01f, 0.9f, 0.2f) };
    const ModSlider::Ptr m_camera_forward_offset{ ModSlider::create(generate_name("CameraForwardOffset"), -4000.0f, 4000.0f, 0.0f) };
    const ModSlider::Ptr m_camera_right_offset{ ModSlider::create(generate_name("CameraRightOffset"), -4000.0f, 4000.0f, 0.0f) };
    const ModSlider::Ptr m_camera_up_offset{ ModSlider::create(generate_name("CameraUpOffset"), -4000.0f, 4000.0f, 0.0f) };
    const ModToggle::Ptr m_match_game_fov{ ModToggle::create(generate_name("MatchGameFOV"), false) };
    const ModToggle::Ptr m_match_game_fov_dolly{ ModToggle::create(generate_name("MatchGameFOVDolly"), false) };
    const ModSlider::Ptr m_match_game_fov_multiplier{ ModSlider::create(generate_name("MatchGameFOVMultiplier"), 0.1f, 3.0f, 1.0f) };
    const ModSlider::Ptr m_match_game_fov_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVDollyDistance"), 10.0f, 50000.0f, 3000.0f) };
    const ModToggle::Ptr m_match_game_fov_min_enabled{ ModToggle::create(generate_name("MatchGameFOVMinEnabled"), false) };
    const ModSlider::Ptr m_match_game_fov_min{ ModSlider::create(generate_name("MatchGameFOVMin"), 5.0f, 120.0f, 40.0f) };
    const ModToggle::Ptr m_match_game_fov_read_only_camera{ ModToggle::create(generate_name("MatchGameFOVReadOnlyCamera"), false) };
    const ModToggle::Ptr m_match_game_fov_camera_cut_stabilizer{ ModToggle::create(generate_name("MatchGameFOVCameraCutStabilizer"), false) };
    const ModSlider::Ptr m_match_game_fov_camera_cut_stabilizer_duration_ms{ ModSlider::create(generate_name("MatchGameFOVCameraCutStabilizerDurationMs"), 100.0f, 1500.0f, 500.0f) };
    const ModSlider::Ptr m_match_game_fov_camera_cut_stabilizer_fov_delta{ ModSlider::create(generate_name("MatchGameFOVCameraCutStabilizerFOVDelta"), 1.0f, 45.0f, 10.0f) };
    const ModSlider::Ptr m_match_game_fov_camera_cut_stabilizer_rotation_delta{ ModSlider::create(generate_name("MatchGameFOVCameraCutStabilizerRotationDelta"), 1.0f, 90.0f, 25.0f) };
    const ModSlider::Ptr m_match_game_fov_camera_cut_stabilizer_location_delta{ ModSlider::create(generate_name("MatchGameFOVCameraCutStabilizerLocationDelta"), 25.0f, 10000.0f, 750.0f) };
    const ModToggle::Ptr m_match_game_fov_generic_camera_presets{ ModToggle::create(generate_name("MatchGameFOVGenericCameraPresets"), false) };
    const ModToggle::Ptr m_match_game_fov_generic_camera_presets_auto_apply{ ModToggle::create(generate_name("MatchGameFOVGenericCameraPresetsAutoApply"), false) };
    const ModToggle::Ptr m_match_game_fov_prospi_actual_clamp{ ModToggle::create(generate_name("MatchGameFOVProSpiActualClamp"), false) };
    const ModSlider::Ptr m_match_game_fov_prospi_actual_min{ ModSlider::create(generate_name("MatchGameFOVProSpiActualMin"), 10.0f, 60.0f, 20.0f) };
    const ModSlider::Ptr m_match_game_fov_prospi_center_field_actual_min{ ModSlider::create(generate_name("MatchGameFOVProSpiCenterFieldActualMin"), 10.0f, 60.0f, 20.0f) };
    const ModSlider::Ptr m_match_game_fov_prospi_upper_deck_actual_min{ ModSlider::create(generate_name("MatchGameFOVProSpiUpperDeckActualMin"), 10.0f, 60.0f, 17.0f) };
    const ModSlider::Ptr m_match_game_fov_prospi_plate_high_actual_min{ ModSlider::create(generate_name("MatchGameFOVProSpiPlateHighActualMin"), 10.0f, 60.0f, 15.0f) };
    const ModSlider::Ptr m_match_game_fov_prospi_deep_outfield_actual_min{ ModSlider::create(generate_name("MatchGameFOVProSpiDeepOutfieldActualMin"), 10.0f, 60.0f, 18.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_telephoto_perf_override{ ModToggle::create(generate_name("MatchGameFOVProSpiTelephotoPerfOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_telephoto_perf_trigger_fov{ ModSlider::create(generate_name("MatchGameFOVProSpiTelephotoPerfTriggerFOV"), 10.0f, 40.0f, 26.0f) };
    const ModSlider::Ptr m_match_game_fov_prospi_telephoto_perf_view_distance_scale{ ModSlider::create(generate_name("MatchGameFOVProSpiTelephotoPerfViewDistanceScale"), 0.10f, 2.0f, 0.50f) };
    const ModSlider::Ptr m_match_game_fov_prospi_telephoto_perf_static_mesh_lod_distance_scale{ ModSlider::create(generate_name("MatchGameFOVProSpiTelephotoPerfStaticMeshLODDistanceScale"), 0.10f, 4.0f, 2.00f) };
    const ModSlider::Ptr m_match_game_fov_prospi_telephoto_perf_skeletal_mesh_lod_bias{ ModSlider::create(generate_name("MatchGameFOVProSpiTelephotoPerfSkeletalMeshLODBias"), 0.0f, 4.0f, 1.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_tv_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiTVDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_tv_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiTVDollyDistance"), 10.0f, 50000.0f, 10000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_opening_aerial_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiOpeningAerialDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_opening_aerial_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiOpeningAerialDollyDistance"), 10.0f, 50000.0f, 4000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_behind_plate_wide_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiBehindPlateWideDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_behind_plate_wide_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiBehindPlateWideDollyDistance"), 10.0f, 50000.0f, 2000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_home_plate_waist_high_reverse_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiHomePlateWaistHighReverseDollyOverride"), false) };
    const ModSlider::Ptr m_match_game_fov_prospi_home_plate_waist_high_reverse_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiHomePlateWaistHighReverseDollyDistance"), 10.0f, 50000.0f, 530.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_low_plate_corner_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiLowPlateCornerDollyOverride"), false) };
    const ModSlider::Ptr m_match_game_fov_prospi_low_plate_corner_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiLowPlateCornerDollyDistance"), 10.0f, 50000.0f, 530.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_third_base_sweep_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiThirdBaseSweepDollyOverride"), false) };
    const ModSlider::Ptr m_match_game_fov_prospi_third_base_sweep_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiThirdBaseSweepDollyDistance"), 10.0f, 50000.0f, 750.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_left_field_corner_wide_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiLeftFieldCornerWideDollyOverride"), false) };
    const ModSlider::Ptr m_match_game_fov_prospi_left_field_corner_wide_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiLeftFieldCornerWideDollyDistance"), 10.0f, 50000.0f, 3500.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_first_base_corner_low_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiFirstBaseCornerLowDollyOverride"), false) };
    const ModSlider::Ptr m_match_game_fov_prospi_first_base_corner_low_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiFirstBaseCornerLowDollyDistance"), 10.0f, 50000.0f, 750.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_center_field_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiCenterFieldDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_center_field_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiCenterFieldDollyDistance"), 10.0f, 50000.0f, 10000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_center_field_high_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiCenterFieldHighDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_center_field_high_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiCenterFieldHighDollyDistance"), 10.0f, 50000.0f, 10000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_deep_outfield_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiDeepOutfieldDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_deep_outfield_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiDeepOutfieldDollyDistance"), 10.0f, 50000.0f, 5000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_home_plate_sky_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiHomePlateSkyDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_home_plate_sky_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiHomePlateSkyDollyDistance"), 10.0f, 50000.0f, 4000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_upper_deck_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiUpperDeckDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_upper_deck_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiUpperDeckDollyDistance"), 10.0f, 50000.0f, 7000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_home_sky_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiHomeSkyDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_home_sky_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiHomeSkyDollyDistance"), 10.0f, 50000.0f, 7000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_third_base_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiThirdBaseDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_third_base_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiThirdBaseDollyDistance"), 10.0f, 50000.0f, 7000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_third_base_relay_low_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiThirdBaseRelayLowDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_third_base_relay_low_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiThirdBaseRelayLowDollyDistance"), 10.0f, 50000.0f, 250.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_third_base_wide_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiThirdBaseWideDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_third_base_wide_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiThirdBaseWideDollyDistance"), 10.0f, 50000.0f, 8000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_first_base_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiFirstBaseDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_first_base_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiFirstBaseDollyDistance"), 10.0f, 50000.0f, 7000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_first_base_wide_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiFirstBaseWideDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_first_base_wide_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiFirstBaseWideDollyDistance"), 10.0f, 50000.0f, 8000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_backstop_high_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiBackstopHighDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_backstop_high_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiBackstopHighDollyDistance"), 10.0f, 50000.0f, 5000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_right_field_corner_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiRightFieldCornerDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_right_field_corner_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiRightFieldCornerDollyDistance"), 10.0f, 50000.0f, 7000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_right_center_field_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiRightCenterFieldDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_right_center_field_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiRightCenterFieldDollyDistance"), 10.0f, 50000.0f, 10000.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_plate_high_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiPlateHighDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_plate_high_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiPlateHighDollyDistance"), 10.0f, 50000.0f, 1500.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_home_plate_overhead_dolly_override{ ModToggle::create(generate_name("MatchGameFOVProSpiHomePlateOverheadDollyOverride"), true) };
    const ModSlider::Ptr m_match_game_fov_prospi_home_plate_overhead_dolly_distance{ ModSlider::create(generate_name("MatchGameFOVProSpiHomePlateOverheadDollyDistance"), 10.0f, 50000.0f, 2500.0f) };
    const ModToggle::Ptr m_match_game_fov_prospi_camera_calibration_auto{ ModToggle::create(generate_name("MatchGameFOVProSpiCameraCalibrationAuto"), false) };
    const ModSlider::Ptr m_camera_fov_distance_multiplier{ ModSlider::create(generate_name("CameraFOVDistanceMultiplier"), 0.00f, 1000.0f, 0.0f) };
    const ModSlider::Ptr m_world_scale{ ModSlider::create(generate_name("WorldScale"), 0.01f, 10.0f, 1.0f) };
    const ModSlider::Ptr m_depth_scale{ ModSlider::create(generate_name("DepthScale"), 0.01f, 1.0f, 1.0f) };

    const ModToggle::Ptr m_ghosting_fix{ ModToggle::create(generate_name("GhostingFix"), true) };
    const ModToggle::Ptr m_ghosting_fix_bootstrap_view_states{ ModToggle::create(generate_name("GhostingFixBootstrapViewStates"), false) };
    const ModToggle::Ptr m_native_stereo_fix{ ModToggle::create(generate_name("NativeStereoFix"), false) };
    const ModToggle::Ptr m_native_stereo_fix_same_pass{ ModToggle::create(generate_name("NativeStereoFixSamePass"), true) };
    const ModToggle::Ptr m_native_stereo_fix_preserve_secondary_pass{ ModToggle::create(generate_name("NativeStereoFixPreserveSecondaryPass"), true) };
    const ModToggle::Ptr m_native_stereo_fix_texture_array_submit{ ModToggle::create(generate_name("NativeStereoFixTextureArraySubmit"), false) };
    const ModToggle::Ptr m_native_stereo_fix_async_openxr_wait{ ModToggle::create(generate_name("NativeStereoFixAsyncOpenXRWait"), false) };
    const ModToggle::Ptr m_native_openxr_wait_only{ ModToggle::create(generate_name("NativeOpenXRAsyncWaitOnly"), uevr::openxr_wait::default_enabled) };
    const ModToggle::Ptr m_stalker2_native_pair_experiment{ ModToggle::create(generate_name("Stalker2NativePairExperiment"), false) };
    const ModToggle::Ptr m_stalker2_sharpen_priority{ ModToggle::create(generate_name("Stalker2SharpenExistingPriority"), false) };

    const ModSlider::Ptr m_custom_z_near{ ModSlider::create(generate_name("CustomZNear"), 0.001f, 100.0f, 0.01f, true) };
    const ModToggle::Ptr m_custom_z_near_enabled{ ModToggle::create(generate_name("EnableCustomZNear"), false, true) };

    const ModToggle::Ptr m_splitscreen_compatibility_mode{ ModToggle::create(generate_name("Compatibility_SplitScreen"), false, true) };
    const ModInt32::Ptr m_splitscreen_view_index{ ModInt32::create(generate_name("SplitscreenViewIndex"), 0, true) };

    const ModToggle::Ptr m_sceneview_compatibility_mode{ ModToggle::create(generate_name("Compatibility_SceneView"), false, true) };
    const ModToggle::Ptr m_compatibility_single_view_render_target{ ModToggle::create(generate_name("Compatibility_SingleViewRenderTarget"), false, true) };

    const ModToggle::Ptr m_compatibility_skip_pip{ ModToggle::create(generate_name("Compatibility_SkipPostInitProperties"), false, true) };
    const ModToggle::Ptr m_compatibility_skip_uobjectarray_init{ ModToggle::create(generate_name("Compatibility_SkipUObjectArrayInit"), false, true) };

    const ModToggle::Ptr m_compatibility_ahud{ ModToggle::create(generate_name("Compatibility_AHUD"), false, true) };
    const ModToggle::Ptr m_compatibility_direct_aim{ ModToggle::create(generate_name("Compatibility_DirectAimFallback"), false, true) };
    const ModToggle::Ptr m_compatibility_controller_camera_guard{ ModToggle::create(generate_name("Compatibility_ControllerCameraGuard"), false, true) };
    const ModToggle::Ptr m_compatibility_head_turn_camera_stabilizer{ ModToggle::create(generate_name("Compatibility_HeadTurnCameraStabilizer"), false, true) };
    const ModToggle::Ptr m_compatibility_ui_layer_pose_telemetry{ ModToggle::create(generate_name("Compatibility_UILayerPoseTelemetry"), false, true) };
    const ModToggle::Ptr m_compatibility_ui_layer_pose_stabilizer{ ModToggle::create(generate_name("Compatibility_UILayerPoseStabilizer"), false, true) };
    const ModToggle::Ptr m_compatibility_dispatch_world_locked_movies{ ModToggle::create(generate_name("Compatibility_DispatchWorldLockedMovies"), false, true) };
    const ModToggle::Ptr m_compatibility_pre57_slate_ui_observation{ ModToggle::create(generate_name("Compatibility_Pre57SlateUIObservation"), false, true) };
    const ModToggle::Ptr m_compatibility_swgr_bink_seek_budget{ ModToggle::create(generate_name("Compatibility_SWGRBinkSeekBudget"), false, true) };
    const ModToggle::Ptr m_compatibility_swgr_disable_panini{ ModToggle::create(generate_name("Compatibility_SWGRDisablePanini"), false, true) };
    const ModToggle::Ptr m_compatibility_swgr_panini_component{ ModToggle::create(generate_name("Compatibility_SWGRPaniniComponentFallback"), false, true) };
    const ModToggle::Ptr m_compatibility_swgr_letterboxing{ ModToggle::create(generate_name("Compatibility_SWGRLetterboxingFix"), false, true) };
    const ModToggle::Ptr m_compatibility_fullscreen_16x9_cameras{ ModToggle::create(generate_name("Compatibility_Fullscreen16x9Cameras"), false, true) };
    const ModSlider::Ptr m_compatibility_fullscreen_16x9_camera_aspect{ ModSlider::create(generate_name("Compatibility_Fullscreen16x9CameraAspect"), 0.0f, 4.0f, 0.0f, true) };
    const ModToggle::Ptr m_compatibility_subnautica2_native_water{ ModToggle::create(generate_name("Compatibility_Subnautica2NativeWater"), false, true) };
    const ModCombo::Ptr m_subnautica2_native_water_mode{ ModCombo::create(generate_name("Subnautica2NativeWaterMode"), s_subnautica2_native_water_mode_names, SUBNAUTICA2_NATIVE_WATER_SAFE_REFLECTIONS) };
    const ModToggle::Ptr m_compatibility_1666amsterdam_native_postprocess{ ModToggle::create(generate_name("Compatibility_1666AmsterdamNativePostProcess"), true, true) };
    const ModToggle::Ptr m_compatibility_daysgone_bend_ui_placement_fix{ ModToggle::create(generate_name("Compatibility_DaysGoneBendUIPlacementFix"), false, true) };
    const ModToggle::Ptr m_compatibility_daysgone_gbuffer_safe_mode{ ModToggle::create(generate_name("Compatibility_DaysGoneGBufferSafeMode"), false, true) };
    const ModToggle::Ptr m_compatibility_everspace2_remove_cinematic_bars{ ModToggle::create(generate_name("Compatibility_Everspace2RemoveCinematicBars"), false, true) };
    const ModToggle::Ptr m_compatibility_dune_true_stereo{ ModToggle::create(generate_name("Compatibility_DuneTrueStereo"), false, true) };
    const ModToggle::Ptr m_compatibility_dune_native_dual_view_probe{ ModToggle::create(generate_name("Compatibility_DuneNativeDualViewProbe"), false, true) };

    struct Fullscreen16x9CameraCompatState {
        bool was_enabled{false};
        void* last_pcm{nullptr};
        void* last_camera{nullptr};
        void* last_camera_component{nullptr};
        float last_aspect{0.0f};
        std::chrono::steady_clock::time_point last_camera_poll{};
        std::chrono::steady_clock::time_point last_apply{};
        std::chrono::steady_clock::time_point last_log{};
        std::chrono::steady_clock::time_point burst_until{};
    } m_fullscreen_16x9_camera_compat{};

    // Keybinds
    const ModKey::Ptr m_keybind_recenter{ ModKey::create(generate_name("RecenterViewKey")) };
    const ModKey::Ptr m_keybind_recenter_horizon{ ModKey::create(generate_name("RecenterHorizonKey")) };
    const ModKey::Ptr m_keybind_set_standing_origin{ ModKey::create(generate_name("ResetStandingOriginKey")) };

    const ModKey::Ptr m_keybind_load_camera_0{ ModKey::create(generate_name("LoadCamera0Key")) };
    const ModKey::Ptr m_keybind_load_camera_1{ ModKey::create(generate_name("LoadCamera1Key")) };
    const ModKey::Ptr m_keybind_load_camera_2{ ModKey::create(generate_name("LoadCamera2Key")) };

    const ModKey::Ptr m_keybind_toggle_2d_screen{ ModKey::create(generate_name("Toggle2DScreenKey")) };
    const ModKey::Ptr m_keybind_disable_vr{ ModKey::create(generate_name("DisableVRKey")) };
    bool m_disable_vr{false}; // definitely should not be persistent

    const ModKey::Ptr m_keybind_toggle_gui{ ModKey::create(generate_name("ToggleSlateGUIKey")) };
    
    const ModString::Ptr m_requested_runtime_name{ ModString::create("Frontend_RequestedRuntime", "unset") };

    const ModToggle::Ptr m_lerp_camera_pitch{ ModToggle::create(generate_name("LerpCameraPitch"), false) };
    const ModToggle::Ptr m_lerp_camera_yaw{ ModToggle::create(generate_name("LerpCameraYaw"), false) };
    const ModToggle::Ptr m_lerp_camera_roll{ ModToggle::create(generate_name("LerpCameraRoll"), false) };
    const ModSlider::Ptr m_lerp_camera_speed{ ModSlider::create(generate_name("LerpCameraSpeed"), 0.01f, 10.0f, 1.0f) };

    // ------------------------------------------------------------------------
    // Flat 3D monitor mode (FLAT3D runtime) settings. Kept as one contiguous
    // block for upstream-rebase friendliness. Depth/Convergence/ReferenceFoV
    // form one calibrated triple: depth & convergence are defined AT the
    // reference FoV; separation is auto-scaled by tan(gameFov/2)/tan(refFov/2)
    // every frame (always on).
    static const inline std::vector<std::string> s_flat3d_output_mode_names{
        "Side by Side",
        "Top and Bottom",
        "Row Interlaced",
        "Column Interlaced",
        "Checkerboard",
        "LeiaSR (SR display)",
        "Frame Packed 720p60",
        "Frame Packed 1080p24",
        "Frame Packed 1080p60",
        "Dual Display",
        "Dual Display (Flip)",
        "Katanga (VR shared texture)",
        "Anaglyph Red/Cyan",
        "Anaglyph Red/Cyan (Dubois)",
        "Anaglyph Red/Cyan (Deghosted)",
        "Anaglyph Red/Cyan (Compromise)",
        "Anaglyph Green/Magenta",
        "Anaglyph Green/Magenta (Dubois)",
        "Anaglyph Green/Magenta (Deghosted)",
        "Anaglyph Blue/Amber",
    };
    static const inline std::vector<std::string> s_flat3d_crosshair_mode_names{
        "Off",
        "Game Crosshair",
        "Laser Sight",
    };
    static const inline std::vector<std::string> s_flat3d_crosshair_activated_mode_names{
        "Off",
        "Hold",
        "Toggle",
    };
    static const inline std::vector<std::string> s_flat3d_crosshair_mouse_button_names{
        "Right Button",
        "Middle Button",
        "Left Button",
    };
    static const inline std::vector<std::string> s_flat3d_vsync_names{
        "Use In-Game Setting",
        "Force On",
        "No-Tear Fast",
        "Force 1/2",
    };
    // Index - 1 == SimulatedReality::SRCrosstalkMode (Default = -1 ... Dynamic = 2).
    static const inline std::vector<std::string> s_flat3d_leia_act_mode_names{
        "Display Default",
        "Off",
        "Static",
        "Dynamic",
    };
    static const inline std::vector<std::string> s_flat3d_hud_depth_names{
        "Flat (GUI Depth)",
        "Depth-Adaptive (Auto-Classified)",
        "World Markers (Auto-Detected)",
    };

    static const inline std::vector<std::string> s_flat3d_cursor_mode_names{
        "None",
        "GUI Depth",
        "Geometry (Under Cursor)",
    };

    // Full-SbS UI aspect handling. Only engages when the game's UI target is a
    // different aspect than the per-eye slice (the double-wide 32:9 case); on a
    // normal 16:9 / half-SbS output every mode is a no-op.
    //   Crop    - cover: sample the central per-eye-aspect slice, fill the eye
    //             (correct for games that CONSTRAIN their HUD centrally, e.g. SMT5V)
    //   Fit     - contain: scale the whole UI to fit, letterboxed (shows the FULL
    //             menu at correct aspect for games that SPREAD it full-width)
    //   Stretch - no crop: sample 1:1, accept the squish (full coverage)
    static const inline std::vector<std::string> s_flat3d_ui_aspect_names{
        "Crop to Center",
        "Fit (Letterbox)",
        "Stretch to Fill",
    };


    // Per-eye 3D render resolution as a fraction of the native output size.
    // Auto preserves the game's own requested resolution (pre-rewrite) — but a
    // game that boots already at native (or persists native after our
    // borderless/native hold) never issues a sub-native request, so Auto
    // degrades to native-per-eye. The explicit fractions override everything.
    static const inline std::vector<std::string> s_flat3d_render_scale_names{
        "Auto (In-Game Resolution)",
        "100% of Display",
        "75% of Display",
        "67% of Display",
        "50% of Display",
        "33% of Display",
    };
    static constexpr inline std::array<float, 6> s_flat3d_render_scale_values{
        0.0f, 1.0f, 0.75f, 2.0f / 3.0f, 0.5f, 1.0f / 3.0f,
    };

    const ModCombo::Ptr m_flat3d_output_mode{ ModCombo::create(generate_name("Flat3D_OutputMode"), s_flat3d_output_mode_names) };
    std::atomic<int32_t> m_flat3d_output_mode_override{-1}; // the launcher's, never saved to the profile
    const ModCombo::Ptr m_flat3d_render_scale{ ModCombo::create(generate_name("Flat3D_RenderResolution"), s_flat3d_render_scale_names, 0) };
    static const inline std::vector<std::string> s_flat3d_render_scale_stage_names{
        "Primary (r.ScreenPercentage)",
        "Secondary (stacks with DLSS/TSR)",
        "Stereo Render Target (legacy)",
    };
    const ModCombo::Ptr m_flat3d_render_scale_stage{ ModCombo::create(generate_name("Flat3D_RenderResolutionStage"), s_flat3d_render_scale_stage_names, 0) };
    // Auto-detected each frame in the native-output block: true when the output
    // is packed-native - each eye shown 1:1 in its own slice of a surface with
    // twice a normal aspect (SbS on a ~32:9 display, Frame Packed at its
    // 1920x2205 timing; see flat3d::NativePack). Drives Native Render + Upscale
    // automatically (the engine is shown a one-slice client rect + top-left UI
    // crop); no user toggle. False on 16:9 / half-SbS / half-TaB.
    std::atomic<bool> m_flat3d_native_pack{ false };
    const ModToggle::Ptr m_flat3d_eye_swap{ ModToggle::create(generate_name("Flat3D_EyeSwap"), false) };
    // Present-interval override. The 2x mode disables vsync AND caps the game
    // at twice the display refresh so AFR/Synced Sequential update each eye
    // at the full refresh rate.
    // Default: No-Tear Fast (2) — on flip-model swapchains (all DX12, i.e. the
    // common case) it is tear-free AND presents both AFR eye frames per
    // refresh (t.MaxFPS auto-caps at 2x refresh under AFR, 1x under native).
    // Force On stays for DX11 blit-model exclusive fullscreen, which tears at
    // interval 0 no matter the flags.
    // Force 1/2 (3): stereo pair rate at half the display refresh, locked to
    // the display - Native Stereo presents at interval 2, AFR/Synced/AFW at
    // interval 1 (one eye per present). For frame-sequential outputs (3D
    // Vision via Katanga / NV3D-Glass / WibbleWobble) whose consumer covers
    // the game window: there DXGI no longer blocks the game, the No-Tear Fast
    // t.MaxFPS timer becomes its only pacer and beats against the panel clock
    // (a hitch every few minutes). The present hook's vblank guard enforces
    // the interval on the panel's vblank instead and t.MaxFPS stays uncapped.
    const ModCombo::Ptr m_flat3d_vsync{ ModCombo::create(generate_name("Flat3D_VSyncOverride"), s_flat3d_vsync_names, 2) };
    // Per-eye frame generation (AMD FSR 3.1, D3D12 only): each eye is
    // interpolated on its own before the 3D pack, so every present carries a
    // complete new pair. Native Stereo (incl. the Native Stereo Fix layout),
    // Synced Sequential and Alternating/AFR; never AFW (is_flat3d_framegen_armed()).
    const ModToggle::Ptr m_flat3d_framegen{ ModToggle::create(generate_name("Flat3D_FrameGen"), false) };
    // Even Frame Pacing (Native cadence only, on by default): the real pair's
    // original Present is made from the hook's worker thread so it lands half
    // a pair period after the generated one (framegen::FramePacer,
    // DeferredPresent); nothing waits on the present thread.
    const ModToggle::Ptr m_flat3d_framegen_even_pacing{ ModToggle::create(generate_name("Flat3D_FrameGenEvenPacing"), true) };
    // Debug (advanced): 0 = normal, 1 = show generated frames only (each held
    // over the real present after it), 2 = show real frames only (the real pair
    // every present: frame generation keeps running, nothing generated is shown).
    static const inline std::vector<std::string> s_flat3d_framegen_debug_show_names{
        "Normal",
        "Generated Frames Only",
        "Real Frames Only",
    };
    const ModCombo::Ptr m_flat3d_framegen_debug_show{ ModCombo::create(generate_name("Flat3D_FrameGenDebugShow"), s_flat3d_framegen_debug_show_names, 0, true) };
    // Debug (advanced): FSR's own debug view drawn into the generated eyes.
    const ModToggle::Ptr m_flat3d_framegen_debug_view{ ModToggle::create(generate_name("Flat3D_FrameGenDebugView"), false, true) };
    // A 3D screenshot capture is running (set by the D3D12 side; frame
    // generation stands down so the capture holds real pairs).
    std::atomic<bool> m_flat3d_framegen_screenshot{false};
    // The game's own frame generation as last checked (GameFrameGenCause).
    std::atomic<uint8_t> m_fg_game_cause{(uint8_t)GameFrameGenCause::CHECKING};
    // Debug (advanced): under Flat3D + Native Stereo, skip every other engine tick
    // or viewport draw (the Synced Sequential Method picks which) with no forced
    // redraw, and log whether the skipped frames still present. Off by default.
    const ModToggle::Ptr m_flat3d_framegen_probe{ ModToggle::create(generate_name("Flat3D_FrameGenCadenceProbe"), false, true) };
    // Debug (advanced): Native Stereo Fix + frame generation + DSV Observer or
    // DLSS Depth - the depth readback (crosshair / auto-convergence and the
    // [Flat3D][depth-sample] probe line) samples the first scene pass's copy (the
    // observer's first-pass copy / the first of the frame's two DLSS evaluates)
    // as the LEFT eye, so the probe(uncorr/aim/mirror) trace shows whether it is.
    const ModToggle::Ptr m_flat3d_framegen_nsf_left_probe{ ModToggle::create(generate_name("Flat3D_FrameGenNsfLeftDepthProbe"), false, true) };
    // Native Stereo frame generation, session latch: while the engine skipped
    // every other tick / draw, the skipped frames did not present (the
    // present-only frame does not exist in this game). Set once by the present
    // thread (VR_Flat3D.cpp, SkipPresentMonitor); never cleared.
    std::atomic<bool> m_fg_native_no_present{false};
    // Native Stereo Fix: whether the eyes' depth can be obtained (published by
    // the D3D12 side every scene-fresh present while frame generation is
    // requested; Flat3DNsfLeftDepth) and the number behind the reason (DSV
    // windows, DLSS evaluates).
    std::atomic<uint8_t> m_fg_nsf_left_depth{0};
    std::atomic<uint32_t> m_fg_nsf_windows{0};
    // HDR Output (vrmod::flat3d::hdr::Policy). Force SDR asks the engine to
    // switch its HDR output off (the behaviour before this option); Follow the
    // Game passes the game's own HDR through where the output can carry it;
    // Force HDR On also switches Unreal's HDR output on where the game left it
    // off (D3D12, and UE5 on D3D11; UE4 on D3D11 through UU3D's own route,
    // hdr::D3D11Route).
    static const inline std::vector<std::string> s_flat3d_hdr_output_names{
        "Force SDR",
        "Follow the Game",
        "Force HDR On (experimental)",
    };
    const ModCombo::Ptr m_flat3d_hdr_output{ ModCombo::create(generate_name("Flat3D_HDROutput"), s_flat3d_hdr_output_names, 0) };
    // The option before HDR Output. Not drawn; still loaded and saved so a config
    // from before the combo migrates (migrate_flat3d_hdr_output) and an older
    // build reading a newer config keeps the user's choice (the menu mirrors the
    // combo into it).
    const ModToggle::Ptr m_flat3d_force_sdr{ ModToggle::create(generate_name("Flat3D_ForceSDR"), true) };
    // hdr::pack(EngineHdr), written by the game-thread poll (0 = not known).
    std::atomic<uint64_t> m_flat3d_engine_hdr{0};
    std::atomic<vrmod::flat3d::hdr::Decision> m_flat3d_hdr_decision{vrmod::flat3d::hdr::Decision{}};
    static_assert(std::atomic<vrmod::flat3d::hdr::Decision>::is_always_lock_free);
    std::atomic<bool> m_flat3d_hdr_eye_format_failed{false};
    // Force HDR On: UU3D switched the engine's HDR on and has not given it back
    // (hdr::ForcedState::active, published by the present thread).
    std::atomic<bool> m_flat3d_hdr_forced_on{false};
    // Force HDR On, UE4 on D3D11 (flat3d_hdr_d3d11_request and its neighbours).
    std::atomic<uint32_t> m_flat3d_hdr_d3d11_request{0};
    std::atomic<uint8_t> m_flat3d_hdr_d3d11_report{0};
    std::atomic<bool> m_flat3d_hdr_d3d11_tonemapper{false};
    // Set by the D3D11 route's console variable writes (game thread): the next
    // engine poll runs at once, so the eye encoding follows within a tick.
    std::atomic<bool> m_flat3d_hdr_poll_now{false};
    // Force HDR On: hand the display's (Windows HDR Calibration) range to the
    // engine while UU3D holds its HDR on - UE5.1+ r.HDR.Display.MaxLuminance /
    // MinLuminanceLog10, UE4 the 1000 / 2000 nit output device. A game's own
    // HDR keeps its own values.
    const ModToggle::Ptr m_flat3d_hdr_use_windows_calibration{ ModToggle::create(generate_name("Flat3D_HDRUseWindowsCalibration"), true) };
    std::atomic<bool> m_flat3d_raw_eye_dump_requested{false};
    // Native output holds the game window borderless at the display's native
    // rect. Some engines re-apply their own window rect between our polls
    // (Hellblade 2 reshapes back to the in-game resolution ~40ms after every
    // kick) — with this on, the game's SetWindowPos/MoveWindow calls against
    // that window are rewritten to the held rect instead of obeyed.
    const ModToggle::Ptr m_flat3d_window_hold{ ModToggle::create(generate_name("Flat3D_WindowHold"), true) };
    // Katanga output: off (default) = the game is held borderless at the
    // display's native size like every other output mode, so the 3D render
    // resolution and its percentage modes mean the same there; on = the old
    // behaviour, a normal desktop window whose size is the render resolution.
    const ModToggle::Ptr m_flat3d_katanga_windowed{ ModToggle::create(generate_name("Flat3D_KatangaWindowed"), false) };
    // Native output imposes native + WindowedFullscreen through GameUserSettings;
    // games that save that (HB2, at exit) boot borderless at native next time. With
    // this on, a save of our imposed state writes the user's own resolution/mode.
    const ModToggle::Ptr m_flat3d_keep_saved_video_settings{ ModToggle::create(generate_name("Flat3D_KeepSavedVideoSettings"), true) };
    // Scales the Flat3D render FoV. The projection is rebuilt each frame from the
    // GAME's live FoV (APlayerCameraManager::GetFOVAngle, so ADS zoom and cine
    // cameras still drive it); this multiplies that, it does not replace it.
    // 1.0 = untouched. Scales the HORIZONTAL tangent, and the vertical follows
    // through the per-eye aspect, so it is a symmetric zoom with no stretch.
    // NOTE: it is a tangent scale, not a degree scale — at a 90 deg hFoV, 2.0
    // gives ~127 deg, not 180.
    // Which axis APlayerCameraManager::GetFOVAngle refers to. Auto reads UE's own
    // EAspectRatioAxisConstraint; the forced options are the escape hatch.
    //
    // Defaults to HORIZONTAL (index 1), not Auto. BaseEngine.ini ships
    // [/Script/Engine.LocalPlayer] AspectRatioAxisConstraint=AspectRatio_MaintainXFOV,
    // so horizontal is right for the large majority of titles, whereas Auto was
    // observed resolving to VERTICAL in games that are plainly horizontal — and a
    // wrongly-vertical frustum is very visible (the scene renders far too wide).
    // Auto is kept as an option, not as the default, until that is understood.
    // Vertical-FoV titles (Jedi Survivor) now need one manual switch, which
    // persists per game since Flat3D_FOVAxis is in m_options.
    //
    // The order of these names is load-bearing: saved configs store the INDEX, so
    // Auto has to stay at 0 or existing config.txt files change meaning.
    static const inline std::vector<std::string> s_flat3d_fov_axis_names{
        "Auto (engine constraint)",
        "Horizontal",
        "Vertical",
    };
    const ModCombo::Ptr m_flat3d_fov_axis{ ModCombo::create(generate_name("Flat3D_FOVAxis"), s_flat3d_fov_axis_names, 1) };
    const ModSlider::Ptr m_flat3d_fov_multiplier{ ModSlider::create(generate_name("Flat3D_FOVMultiplier"), 0.5f, 3.0f, 1.0f) };
    // Background disparity as a fraction of screen width (clip-space / NVIDIA
    // convention). See Flat3D::separation. 0.05 reproduces the old
    // 0.1m / 1.0m / 90deg default exactly.
    const ModSlider::Ptr m_flat3d_separation{ ModSlider::create(generate_name("Flat3D_Separation"), 0.0f, 0.15f, 0.05f) };
    // Max matches the Ctrl+F5/F6 hotkey clamp in handle_flat3d_keybinds; they
    // used to disagree (slider 5m, hotkeys 25m), so the hotkeys could drive
    // convergence into a range the slider could not display or recover from.
    const ModSlider::Ptr m_flat3d_convergence{ ModSlider::create(generate_name("Flat3D_Convergence"), 0.001f, 25.0f, 1.0f) };
    // Convergence presets: the key (keyboard or gamepad button - a ModKey holds
    // either) steps the Convergence slider through the comma-separated list.
    const ModKey::Ptr m_flat3d_conv_cycle_key{ ModKey::create(generate_name("Flat3D_ConvergenceCycleKey"), VK_F2) };
    const ModString::Ptr m_flat3d_conv_cycle_values{ ModString::create(generate_name("Flat3D_ConvergenceCycleValues"), "0.5, 1, 2, 4") };
    const ModToggle::Ptr m_flat3d_autoconv_enabled{ ModToggle::create(generate_name("Flat3D_AutoConvergence"), false) };
    const ModSlider::Ptr m_flat3d_autoconv_target_disparity{ ModSlider::create(generate_name("Flat3D_AutoConvTargetDisparity"), 0.001f, 0.03f, 0.005f) };
    const ModSlider::Ptr m_flat3d_autoconv_smoothing{ ModSlider::create(generate_name("Flat3D_AutoConvSmoothing"), 0.005f, 0.25f, 0.08f) };
    // Floor for the AUTO convergence pull-in only (the manual slider is not
    // clamped by this) — stops single close-flyby objects from dragging the
    // screen plane absurdly close.
    const ModSlider::Ptr m_flat3d_autoconv_min_conv{ ModSlider::create(generate_name("Flat3D_AutoConvMinConvergence"), 0.05f, 10.0f, 0.5f) };
    const ModToggle::Ptr m_flat3d_autoconv_logging{ ModToggle::create(generate_name("Flat3D_AutoConvLogging"), false, true) };
    const ModCombo::Ptr m_flat3d_crosshair_mode{ ModCombo::create(generate_name("Flat3D_CrosshairMode"), s_flat3d_crosshair_mode_names, 1) };
    const ModToggle::Ptr m_flat3d_crosshair_adaptive{ ModToggle::create(generate_name("Flat3D_CrosshairAdaptive"), true) };
    const ModSlider::Ptr m_flat3d_crosshair_region_radius{ ModSlider::create(generate_name("Flat3D_CrosshairRegionRadius"), 0.01f, 0.15f, 0.04f) };
    // Vertical center of the game-crosshair region in output UV (0 = top, 0.5 = screen center, 1 = bottom).
    const ModSlider::Ptr m_flat3d_crosshair_region_center_y{ ModSlider::create(generate_name("Flat3D_CrosshairRegionCenterY"), 0.0f, 1.0f, 0.5f) };
    const ModInt32::Ptr m_flat3d_crosshair_size{ ModSliderInt32::create(generate_name("Flat3D_CrosshairSize"), 4, 64, 8) };
    const ModInt32::Ptr m_flat3d_crosshair_color{ ModInt32::create(generate_name("Flat3D_CrosshairColorARGB"), (int32_t)0xFFFFFFFF, true) };
    const ModSlider::Ptr m_flat3d_crosshair_static_depth{ ModSlider::create(generate_name("Flat3D_CrosshairStaticDepth"), 0.1f, 100.0f, 2.0f) };
    // Dynamic game-crosshair activation.
    const ModCombo::Ptr m_flat3d_crosshair_key_activated{ ModCombo::create(generate_name("Flat3D_CrosshairKeyActivated"), s_flat3d_crosshair_activated_mode_names, 0) };
    const ModKey::Ptr m_flat3d_crosshair_key{ ModKey::create(generate_name("Flat3D_CrosshairKey"), ModKey::GAMEPAD_LEFT_TRIGGER) };
    const ModCombo::Ptr m_flat3d_crosshair_mouse_activated{ ModCombo::create(generate_name("Flat3D_CrosshairMouseActivated"), s_flat3d_crosshair_activated_mode_names, 0) };
    const ModCombo::Ptr m_flat3d_crosshair_mouse_button{ ModCombo::create(generate_name("Flat3D_CrosshairMouseButton"), s_flat3d_crosshair_mouse_button_names, 0) };
    // Replaces the system cursor with a per-eye cursor at GUI depth while
    // the game shows a mouse cursor (the hardware cursor is composited flat
    // by the OS — one copy at screen depth — which breaks in stereo).
    const ModCombo::Ptr m_flat3d_cursor_mode{ ModCombo::create(generate_name("Flat3D_CursorMode"), s_flat3d_cursor_mode_names, 0) };
    const ModInt32::Ptr m_flat3d_cursor_size{ ModSliderInt32::create(generate_name("Flat3D_CursorSize"), 8, 96, 32) };
    // HUD depth mode: flat plane at GUI depth, per-pixel depth-adaptive
    // (SceneDepthZ sampled below each pixel), or world-marker anchors from
    // hooked engine projection calls. Non-flat modes fall back to flat while
    // the game shows a mouse cursor (menus).
    const ModCombo::Ptr m_flat3d_hud_depth_mode{ ModCombo::create(generate_name("Flat3D_HUDDepthMode"), s_flat3d_hud_depth_names) };
    const ModSlider::Ptr m_flat3d_hud_marker_radius{ ModSlider::create(generate_name("Flat3D_HUDMarkerRadius"), 0.02f, 0.15f, 0.06f) };
    // Depth-adaptive: how far around a classified tile the depth shift
    // extends (fraction of screen width) — covers the whole icon + text.
    const ModSlider::Ptr m_flat3d_hud_icon_radius{ ModSlider::create(generate_name("Flat3D_HUDIconRadius"), 0.015f, 0.125f, 0.035f) };
    // Depth-adaptive: extend the icon-region dilation VERTICALLY, the way a
    // marker's leader-line stem hangs, so a thin stem inherits the icon's
    // classification + depth without the sideways bleed a bigger symmetric
    // radius causes. Signed fraction of screen width (converted to tiles like
    // the radius): >0 stem hangs DOWN, <0 hangs UP, 0 = off.
    const ModSlider::Ptr m_flat3d_hud_stem_reach{ ModSlider::create(generate_name("Flat3D_HUDStemReach"), -0.25f, 0.25f, 0.0f) };
    // DELIBERATELY absent from m_options, so it resets to off every session:
    // a debug overlay should not persist into a normal play session. Note that
    // absence from m_options is the ONLY way to express "do not save" - the
    // trailing `true` here is advanced_option, which affects UI visibility and
    // nothing else - so a deliberate omission is indistinguishable from the
    // accidental kind that makes a setting silently revert on every injection.
    // Leave it out on purpose; don't "fix" it.
    const ModToggle::Ptr m_flat3d_hud_debug{ ModToggle::create(generate_name("Flat3D_HUDDepthDebug"), false, true) };
    // Color-gated UI alpha: zero the redirected UI's alpha where it has ~no
    // color. Rescues the "UI Invert Alpha 0.5" workaround (P3R battles): that
    // collapses all alpha to a flat 0.5, tinting the scene through the EMPTY
    // UI regions; drawn UI has color, empty screen doesn't. 0 = off.
    const ModSlider::Ptr m_flat3d_ui_color_gate{ ModSlider::create(generate_name("Flat3D_UIColorGate"), 0.0f, 0.25f, 0.0f) };
    // Scene-depth source for the Adaptive Crosshair / HUD-depth features. OFF
    // (default) uses the safe API-level per-draw GameDepthCapture. ON reads the
    // engine's own render-target pool (SceneDepthZ by name), which finds a depth
    // buffer allocated once at load — invisible to the API path (e.g. SMT5V) —
    // but installs an inline FindFreeElement hook that crashes a few titles
    // (Jedi: Survivor), so it is opt-in per game.
    const ModToggle::Ptr m_flat3d_use_engine_depth{ ModToggle::create(generate_name("Flat3D_UseEngineDepth"), false) };
    static const inline std::vector<std::string> s_flat3d_depth_source_names {
        "Per-Draw Capture (Default)",
        "Engine Pool (SceneDepthZ)",
        "DSV Observer (D3D12)",
        "DLSS Depth",
    };
    // Successor to Flat3D_UseEngineDepth (kept above for config back-compat):
    // adds the hook-free D3D12 DSV-observer snapshot as a third source.
    const ModCombo::Ptr m_flat3d_depth_source{ ModCombo::create(generate_name("Flat3D_DepthSource"), s_flat3d_depth_source_names, FLAT3D_DEPTH_PER_DRAW) };
    // Mode-1 (Depth-Adaptive HUD) false-positive rejection — keeps animated but
    // screen-fixed HUD (minimap radar, gauges) and permanent panels from being
    // mistaken for world-tracking UI. See the classify shader in Flat3DShaders.
    const ModSlider::Ptr m_flat3d_hud_trans_gate{ ModSlider::create(generate_name("Flat3D_HUDTransGate"), 0.02f, 0.30f, 0.06f) };
    const ModSlider::Ptr m_flat3d_hud_rot_gate{ ModSlider::create(generate_name("Flat3D_HUDRotGate"), 0.01f, 0.20f, 0.05f) };
    const ModSlider::Ptr m_flat3d_hud_trans_floor{ ModSlider::create(generate_name("Flat3D_HUDTransFloor"), 0.0005f, 0.02f, 0.0015f) };
    const ModToggle::Ptr m_flat3d_hud_occlude_panels{ ModToggle::create(generate_name("Flat3D_HUDOccludePanels"), true) }; // #2
    const ModSlider::Ptr m_flat3d_hud_occ_gate{ ModSlider::create(generate_name("Flat3D_HUDOccGate"), 0.5f, 0.99f, 0.85f) };
    const ModInt32::Ptr m_flat3d_hud_panel_halo{ ModSliderInt32::create(generate_name("Flat3D_HUDPanelHalo"), 0, 6, 2) };
    // Central marker safe-zone: occupancy suppression is disabled inside this
    // box (half-extents in output UV from screen center) so world markers, which
    // live centrally, are never flattened when they linger. Panels sit outside it.
    const ModSlider::Ptr m_flat3d_hud_occ_safe_hw{ ModSlider::create(generate_name("Flat3D_HUDOccSafeHW"), 0.0f, 0.5f, 0.35f) };
    const ModSlider::Ptr m_flat3d_hud_occ_safe_hh{ ModSlider::create(generate_name("Flat3D_HUDOccSafeHH"), 0.0f, 0.5f, 0.35f) };
    // #5 Areal-fill reject: a large contiguous UI fill (menu backdrop / blurred
    // scrim) is never a world-marker. Coverage is measured over a +/-radius tile
    // block of the current UI; at/above the gate the tile is forced flat. Spatial
    // and immediate (no occupancy lag), and it works dead-center, unlike the
    // occupancy safe-zone which protects a central backdrop.
    const ModToggle::Ptr m_flat3d_hud_reject_fills{ ModToggle::create(generate_name("Flat3D_HUDRejectFills"), true) };
    const ModInt32::Ptr m_flat3d_hud_fill_radius{ ModSliderInt32::create(generate_name("Flat3D_HUDFillRadius"), 1, 16, 6) };
    const ModSlider::Ptr m_flat3d_hud_fill_gate{ ModSlider::create(generate_name("Flat3D_HUDFillGate"), 0.3f, 0.95f, 0.6f) };
    // #4 Up to 4 rectangular exclusion zones (always-flat HUD). cx/cy = center in
    // output UV, hw/hh = half extents; a zone with hw or hh == 0 is disabled.
    const std::array<ModSlider::Ptr, 4> m_flat3d_hud_excl_cx{
        ModSlider::create(generate_name("Flat3D_HUDExcl0CX"), 0.0f, 1.0f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl1CX"), 0.0f, 1.0f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl2CX"), 0.0f, 1.0f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl3CX"), 0.0f, 1.0f, 0.0f) };
    const std::array<ModSlider::Ptr, 4> m_flat3d_hud_excl_cy{
        ModSlider::create(generate_name("Flat3D_HUDExcl0CY"), 0.0f, 1.0f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl1CY"), 0.0f, 1.0f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl2CY"), 0.0f, 1.0f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl3CY"), 0.0f, 1.0f, 0.0f) };
    const std::array<ModSlider::Ptr, 4> m_flat3d_hud_excl_hw{
        ModSlider::create(generate_name("Flat3D_HUDExcl0HW"), 0.0f, 0.5f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl1HW"), 0.0f, 0.5f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl2HW"), 0.0f, 0.5f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl3HW"), 0.0f, 0.5f, 0.0f) };
    const std::array<ModSlider::Ptr, 4> m_flat3d_hud_excl_hh{
        ModSlider::create(generate_name("Flat3D_HUDExcl0HH"), 0.0f, 0.5f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl1HH"), 0.0f, 0.5f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl2HH"), 0.0f, 0.5f, 0.0f),
        ModSlider::create(generate_name("Flat3D_HUDExcl3HH"), 0.0f, 0.5f, 0.0f) };
    // Full-screen-GUI detector: flatten the HUD/crosshair depth once the
    // redirected UI covers at least this % of the screen (cursor-independent —
    // catches controller-driven menus, map/inventory screens). 0 disables the
    // coverage signal; the mouse-cursor and game-paused signals still apply.
    const ModInt32::Ptr m_flat3d_fullscreen_coverage{ ModSliderInt32::create(generate_name("Flat3D_FullscreenUICoveragePct"), 0, 100, 60) };
    // GUI / UEVR-menu depth as a MULTIPLE of the convergence distance:
    // 1.0 = exactly at the screen plane (zero shift — never clips at any
    // convergence), < 1 pops out, > 1 sits behind. Relative-to-convergence
    // keeps the overlays' disparity (and the cover-zoom that eats their
    // edges) from blowing up when convergence moves (slider or auto).
    const ModSlider::Ptr m_flat3d_gui_depth{ ModSlider::create(generate_name("Flat3D_GUIDepthFactor"), 0.25f, 8.0f, 1.0f) };
    const ModSlider::Ptr m_flat3d_menu_depth{ ModSlider::create(generate_name("Flat3D_MenuDepthFactor"), 0.25f, 4.0f, 1.0f) };
    const ModSlider::Ptr m_flat3d_hdr_paper_white{ ModSlider::create(generate_name("Flat3D_HDRPaperWhiteNits"), 80.0f, 400.0f, 200.0f) };
    // HUD / menu / cursor brightness on an HDR picture follows the Windows "SDR
    // content brightness" (Flat3DDisplayHdr); the slider above when it is off or
    // Windows' value cannot be read (hdr::paper_white_nits).
    const ModToggle::Ptr m_flat3d_hdr_paper_white_auto{ ModToggle::create(generate_name("Flat3D_HDRPaperWhiteAuto"), true) };
    // Diagnostic: enable the D3D12 debug layer's InfoQueue and log its validation
    // messages (resource-barrier state mismatches, etc.) to the UEVR log. Off by
    // default; requires the debug layer to be present on the game's device (early
    // injection with UEVR_D3D12_DEBUG=1, or dxcpl.exe "Force On"). Used to pin the
    // SceneDepthZ barrier mismatch behind the depth-feature crashes.
    const ModToggle::Ptr m_flat3d_d3d12_debug_layer{ ModToggle::create(generate_name("Flat3D_D3D12DebugLayer"), false, true) };

    // Ghost reduction: range compression in the compose shader to reduce visible
    // stereo crosstalk. 1.0 == off (exact no-op). This replaced the VRto3D-style
    // lift/gamma/gain colour correction, which existed to fight ghosting and
    // needed eleven sliders to do what this does with one.
    const ModSlider::Ptr m_flat3d_ghost_contrast{ ModSlider::create(generate_name("Flat3D_GhostContrast"), 0.5f, 1.0f, 1.0f) };
    // Black lift - the other way to give a display's own crosstalk cancellation
    // room to work. Cancellation clips at the bottom, so lifting the floor
    // targets that directly and costs black level instead of contrast. 0.0 == off.
    const ModSlider::Ptr m_flat3d_ghost_lift{ ModSlider::create(generate_name("Flat3D_GhostLift"), 0.0f, 0.25f, 0.0f) };
    // LeiaSR only: the weaver's own anti-crosstalk, through SR-lib's SetCrosstalk.
    // Strength and contrast are multiples of the panel's measured defaults, so
    // (Display Default, 1.0, 1.0) is the display as shipped. Independent of the
    // compose-shader levers above - these are the display's settings.
    const ModCombo::Ptr m_flat3d_leia_act_mode{ ModCombo::create(generate_name("Flat3D_LeiaCrosstalkMode"), s_flat3d_leia_act_mode_names, 0) };
    const ModSlider::Ptr m_flat3d_leia_act_strength{ ModSlider::create(generate_name("Flat3D_LeiaCrosstalkStrength"), 0.0f, 3.0f, 1.0f) };
    const ModSlider::Ptr m_flat3d_leia_act_contrast{ ModSlider::create(generate_name("Flat3D_LeiaWeavingContrast"), 0.5f, 1.0f, 1.0f) };
    // LeiaSR HDR weave (experimental; LeiaSR follows HDR Output like the other
    // layouts). The compositor could not set it up (sticky for the session):
    // the decision makes LeiaSR SDR again (hdr::Reason::LeiaHdrFailed).
    std::atomic<bool> m_flat3d_leia_hdr_failed{false};

    // OpenTrack head tracking (v2). UDP receiver feeds a small head-coupled
    // perspective offset; separate look (yaw/pitch coupling) + parallax gains.
    const ModToggle::Ptr m_flat3d_opentrack_enabled{ ModToggle::create(generate_name("Flat3D_OpenTrack"), false) };
    const ModInt32::Ptr m_flat3d_opentrack_port{ ModInt32::create(generate_name("Flat3D_OpenTrackPort"), 4242) };
    const ModSlider::Ptr m_flat3d_opentrack_pos_scale{ ModSlider::create(generate_name("Flat3D_OpenTrackPosScale"), 0.0f, 4.0f, 1.0f) };
    const ModSlider::Ptr m_flat3d_opentrack_rot_scale{ ModSlider::create(generate_name("Flat3D_OpenTrackRotScale"), 0.0f, 2.0f, 1.0f) };

    // Keybinds matching VRto3D's hotkeys/step sizes (Ctrl+F3/F4 depth, Ctrl+F5/F6 convergence).
    // ------------------------------------------------------------------------

    std::chrono::high_resolution_clock::time_point m_last_lerp_update{};

    struct DecoupledPitchData {
        mutable std::shared_mutex mtx{};
        glm::quat pre_flattened_rotation{};
    } m_decoupled_pitch_data{};

    struct CameraFreeze {
        glm::vec3 position{};
        glm::vec3 rotation{}; // euler
        bool position_frozen{false};
        bool rotation_frozen{false};

        bool position_wants_freeze{false};
        bool rotation_wants_freeze{false};
    } m_camera_freeze{};

    struct CameraLerp {
        glm::vec3 last_position{};
        glm::vec3 last_rotation{};
    } m_camera_lerp{};

    struct HeadTurnCameraStabilizer {
        bool has_camera_sample{false};
        bool has_hmd_sample{false};
        bool active{false};
        uint32_t stable_frames{0};
        glm::vec3 last_stable_position{};
        glm::vec3 last_stable_rotation{};
        glm::quat last_hmd_rotation{};
        std::chrono::steady_clock::time_point last_hmd_time{};
        std::chrono::steady_clock::time_point stabilize_until{};
    } m_head_turn_camera_stabilizer{};

    struct CameraData {
        glm::vec3 offset{};
        float world_scale{1.0f};
        bool decoupled_pitch{false};
        bool decoupled_pitch_ui_adjust{true};
    };

    struct ProSpiCameraCalibration {
        std::string camera_id{};
        std::string preset_name{};
        float actual_min_fov{20.0f};
        float dolly_distance{3000.0f};
        float projection_multiplier{1.0f};
    };

    struct GenericCameraPreset {
        std::string camera_id{};
        float min_fov{5.0f};
        float dolly_distance{3000.0f};
        float projection_multiplier{1.0f};
        bool read_only_camera{true};
    };

    struct GameCameraSample {
        bool valid{false};
        uintptr_t player_camera_manager{};
        glm::vec3 location{};
        glm::vec3 rotation{};
        float raw_fov{};
        std::string camera_id{};
        std::chrono::steady_clock::time_point timestamp{};
    };

    struct GameCameraProjectionState {
        bool valid{false};
        float game_fov_for_matching{};
        float effective_fov{};
        float active_dolly_distance{};
        float active_fov_multiplier{1.0f};
    };

    struct CameraCutState {
        bool has_previous_sample{false};
        bool has_last_output{false};
        bool stabilizing{false};
        GameCameraSample previous_sample{};
        GameCameraSample last_cut_from{};
        GameCameraSample last_cut_to{};
        GameCameraProjectionState last_output{};
        GameCameraProjectionState blend_from{};
        GameCameraProjectionState blend_to{};
        std::chrono::steady_clock::time_point cut_time{};
        std::chrono::steady_clock::time_point stabilize_until{};
    };

    std::array<CameraData, 3> m_camera_datas{};
    void save_cameras();
    void load_cameras();
    void load_camera(int index);
    void save_camera(int index);
    void save_prospi_camera_calibrations();
    void load_prospi_camera_calibrations();
    void save_current_prospi_camera_calibration();
    void clear_current_prospi_camera_calibration();
    void clear_current_prospi_preset_calibrations();
    std::string get_current_prospi_camera_id();
    void save_generic_camera_presets();
    void load_generic_camera_presets();
    void save_current_generic_camera_preset();
    void clear_current_generic_camera_preset();
    std::string get_current_game_camera_id();

    void update_fullscreen_16x9_camera_compatibility(sdk::UGameEngine* engine);
    void update_game_fov();
    float get_game_fov() const;
    float get_game_fov_scale(float base_half_fov) const;
    float get_game_fov_dolly_offset() const;
    auto get_desktop_mirror_mode() const { return static_cast<DesktopMirrorMode>(m_desktop_mirror_mode->value()); }

public:
    VR() {
        m_options = {
            *m_flat3d_output_mode,
            *m_flat3d_render_scale,
            // m_options is what config_save writes and config_load reads. A
            // ModValue that is declared and drawn but missing here still works
            // for the session and silently reverts to its default on the next
            // injection, which reads as a save bug rather than a missing entry.
            *m_flat3d_render_scale_stage,
            *m_flat3d_eye_swap,
            *m_flat3d_vsync,
            *m_flat3d_framegen,
            *m_flat3d_framegen_even_pacing,
            *m_flat3d_framegen_debug_show,
            *m_flat3d_framegen_debug_view,
            *m_flat3d_framegen_probe,
            *m_flat3d_framegen_nsf_left_probe,
            *m_flat3d_hdr_output,
            *m_flat3d_force_sdr,
            *m_flat3d_hdr_use_windows_calibration,
            *m_flat3d_window_hold,
            *m_flat3d_katanga_windowed,
            *m_flat3d_keep_saved_video_settings,
            *m_flat3d_fov_multiplier,
            *m_flat3d_fov_axis,
            *m_flat3d_separation,
            *m_flat3d_convergence,
            *m_flat3d_conv_cycle_key,
            *m_flat3d_conv_cycle_values,
            *m_flat3d_autoconv_enabled,
            *m_flat3d_autoconv_target_disparity,
            *m_flat3d_autoconv_smoothing,
            *m_flat3d_autoconv_min_conv,
            *m_flat3d_autoconv_logging,
            *m_flat3d_crosshair_mode,
            *m_flat3d_crosshair_adaptive,
            *m_flat3d_crosshair_region_radius,
            *m_flat3d_crosshair_region_center_y,
            *m_flat3d_crosshair_size,
            *m_flat3d_crosshair_color,
            *m_flat3d_crosshair_static_depth,
            *m_flat3d_crosshair_key_activated,
            *m_flat3d_crosshair_key,
            *m_flat3d_crosshair_mouse_activated,
            *m_flat3d_crosshair_mouse_button,
            *m_flat3d_hud_depth_mode,
            *m_flat3d_hud_marker_radius,
            *m_flat3d_hud_icon_radius,
            *m_flat3d_hud_stem_reach,
            *m_flat3d_ui_color_gate,
            *m_flat3d_use_engine_depth,
            *m_flat3d_depth_source,
            *m_flat3d_hud_trans_gate,
            *m_flat3d_hud_rot_gate,
            *m_flat3d_hud_trans_floor,
            *m_flat3d_hud_occlude_panels,
            *m_flat3d_hud_occ_gate,
            *m_flat3d_hud_panel_halo,
            *m_flat3d_hud_occ_safe_hw,
            *m_flat3d_hud_occ_safe_hh,
            *m_flat3d_hud_reject_fills,
            *m_flat3d_hud_fill_radius,
            *m_flat3d_hud_fill_gate,
            *m_flat3d_hud_excl_cx[0], *m_flat3d_hud_excl_cy[0], *m_flat3d_hud_excl_hw[0], *m_flat3d_hud_excl_hh[0],
            *m_flat3d_hud_excl_cx[1], *m_flat3d_hud_excl_cy[1], *m_flat3d_hud_excl_hw[1], *m_flat3d_hud_excl_hh[1],
            *m_flat3d_hud_excl_cx[2], *m_flat3d_hud_excl_cy[2], *m_flat3d_hud_excl_hw[2], *m_flat3d_hud_excl_hh[2],
            *m_flat3d_hud_excl_cx[3], *m_flat3d_hud_excl_cy[3], *m_flat3d_hud_excl_hw[3], *m_flat3d_hud_excl_hh[3],
            *m_flat3d_fullscreen_coverage,
            *m_flat3d_gui_depth,
            *m_flat3d_menu_depth,
            *m_flat3d_cursor_mode,
            *m_flat3d_cursor_size,
            *m_flat3d_hdr_paper_white,
            *m_flat3d_hdr_paper_white_auto,
            *m_flat3d_d3d12_debug_layer,
            *m_flat3d_ghost_contrast,
            *m_flat3d_ghost_lift,
            *m_flat3d_leia_act_mode,
            *m_flat3d_leia_act_strength,
            *m_flat3d_leia_act_contrast,
            *m_flat3d_opentrack_enabled,
            *m_flat3d_opentrack_port,
            *m_flat3d_opentrack_pos_scale,
            *m_flat3d_opentrack_rot_scale,
            *m_rendering_method,
            *m_synced_afr_method,
            *m_extreme_compat_mode,
            *m_uncap_framerate,
            *m_disable_hdr_compositing,
            *m_disable_hzbocclusion,
            *m_disable_instance_culling,
            *m_desktop_fix,
            *m_desktop_mirror_mode,
            *m_enable_gui,
            *m_enable_depth,
            *m_enable_hitch_diagnostics,
            *m_ktjl_openxr_factory_repair,
            *m_decoupled_pitch,
            *m_decoupled_pitch_ui_adjust,
            *m_load_blueprint_code,
            *m_2d_screen_mode,
            *m_roomscale_movement,
            *m_roomscale_sweep,
            *m_swap_controllers,
            *m_horizontal_projection_override,
            *m_vertical_projection_override,
            *m_grow_rectangle_for_projection_cropping,
            *m_snapturn,
            *m_snapturn_joystick_deadzone,
            *m_snapturn_angle,
            *m_controller_pitch_offset,
            *m_left_controller_rotation_offset_x,
            *m_left_controller_rotation_offset_y,
            *m_left_controller_rotation_offset_z,
            *m_right_controller_rotation_offset_x,
            *m_right_controller_rotation_offset_y,
            *m_right_controller_rotation_offset_z,
            *m_left_controller_position_offset_x,
            *m_left_controller_position_offset_y,
            *m_left_controller_position_offset_z,
            *m_right_controller_position_offset_x,
            *m_right_controller_position_offset_y,
            *m_right_controller_position_offset_z,
            *m_aim_method,
            *m_movement_orientation,
            *m_aim_use_pawn_control_rotation,
            *m_aim_modify_player_control_rotation,
            *m_aim_multiplayer_support,
            *m_aim_speed,
            *m_aim_interp,
            *m_dpad_shifting,
            *m_dpad_shifting_method,
            *m_motion_controls_inactivity_timer,
            *m_joystick_deadzone,
            *m_camera_forward_offset,
            *m_camera_right_offset,
            *m_camera_up_offset,
            *m_match_game_fov,
            *m_match_game_fov_dolly,
            *m_match_game_fov_multiplier,
            *m_match_game_fov_dolly_distance,
            *m_match_game_fov_min_enabled,
            *m_match_game_fov_min,
            *m_match_game_fov_read_only_camera,
            *m_match_game_fov_camera_cut_stabilizer,
            *m_match_game_fov_camera_cut_stabilizer_duration_ms,
            *m_match_game_fov_camera_cut_stabilizer_fov_delta,
            *m_match_game_fov_camera_cut_stabilizer_rotation_delta,
            *m_match_game_fov_camera_cut_stabilizer_location_delta,
            *m_match_game_fov_generic_camera_presets,
            *m_match_game_fov_generic_camera_presets_auto_apply,
            *m_match_game_fov_prospi_actual_clamp,
            *m_match_game_fov_prospi_actual_min,
            *m_match_game_fov_prospi_center_field_actual_min,
            *m_match_game_fov_prospi_upper_deck_actual_min,
            *m_match_game_fov_prospi_plate_high_actual_min,
            *m_match_game_fov_prospi_deep_outfield_actual_min,
            *m_match_game_fov_prospi_telephoto_perf_override,
            *m_match_game_fov_prospi_telephoto_perf_trigger_fov,
            *m_match_game_fov_prospi_telephoto_perf_view_distance_scale,
            *m_match_game_fov_prospi_telephoto_perf_static_mesh_lod_distance_scale,
            *m_match_game_fov_prospi_telephoto_perf_skeletal_mesh_lod_bias,
            *m_match_game_fov_prospi_tv_dolly_override,
            *m_match_game_fov_prospi_tv_dolly_distance,
            *m_match_game_fov_prospi_opening_aerial_dolly_override,
            *m_match_game_fov_prospi_opening_aerial_dolly_distance,
            *m_match_game_fov_prospi_behind_plate_wide_dolly_override,
            *m_match_game_fov_prospi_behind_plate_wide_dolly_distance,
            *m_match_game_fov_prospi_home_plate_waist_high_reverse_dolly_override,
            *m_match_game_fov_prospi_home_plate_waist_high_reverse_dolly_distance,
            *m_match_game_fov_prospi_low_plate_corner_dolly_override,
            *m_match_game_fov_prospi_low_plate_corner_dolly_distance,
            *m_match_game_fov_prospi_third_base_sweep_dolly_override,
            *m_match_game_fov_prospi_third_base_sweep_dolly_distance,
            *m_match_game_fov_prospi_left_field_corner_wide_dolly_override,
            *m_match_game_fov_prospi_left_field_corner_wide_dolly_distance,
            *m_match_game_fov_prospi_first_base_corner_low_dolly_override,
            *m_match_game_fov_prospi_first_base_corner_low_dolly_distance,
            *m_match_game_fov_prospi_center_field_dolly_override,
            *m_match_game_fov_prospi_center_field_dolly_distance,
            *m_match_game_fov_prospi_center_field_high_dolly_override,
            *m_match_game_fov_prospi_center_field_high_dolly_distance,
            *m_match_game_fov_prospi_deep_outfield_dolly_override,
            *m_match_game_fov_prospi_deep_outfield_dolly_distance,
            *m_match_game_fov_prospi_home_plate_sky_dolly_override,
            *m_match_game_fov_prospi_home_plate_sky_dolly_distance,
            *m_match_game_fov_prospi_upper_deck_dolly_override,
            *m_match_game_fov_prospi_upper_deck_dolly_distance,
            *m_match_game_fov_prospi_home_sky_dolly_override,
            *m_match_game_fov_prospi_home_sky_dolly_distance,
            *m_match_game_fov_prospi_third_base_dolly_override,
            *m_match_game_fov_prospi_third_base_dolly_distance,
            *m_match_game_fov_prospi_third_base_relay_low_dolly_override,
            *m_match_game_fov_prospi_third_base_relay_low_dolly_distance,
            *m_match_game_fov_prospi_third_base_wide_dolly_override,
            *m_match_game_fov_prospi_third_base_wide_dolly_distance,
            *m_match_game_fov_prospi_first_base_dolly_override,
            *m_match_game_fov_prospi_first_base_dolly_distance,
            *m_match_game_fov_prospi_first_base_wide_dolly_override,
            *m_match_game_fov_prospi_first_base_wide_dolly_distance,
            *m_match_game_fov_prospi_backstop_high_dolly_override,
            *m_match_game_fov_prospi_backstop_high_dolly_distance,
            *m_match_game_fov_prospi_right_field_corner_dolly_override,
            *m_match_game_fov_prospi_right_field_corner_dolly_distance,
            *m_match_game_fov_prospi_right_center_field_dolly_override,
            *m_match_game_fov_prospi_right_center_field_dolly_distance,
            *m_match_game_fov_prospi_plate_high_dolly_override,
            *m_match_game_fov_prospi_plate_high_dolly_distance,
            *m_match_game_fov_prospi_home_plate_overhead_dolly_override,
            *m_match_game_fov_prospi_home_plate_overhead_dolly_distance,
            *m_match_game_fov_prospi_camera_calibration_auto,
            *m_world_scale,
            *m_depth_scale,
            *m_custom_z_near,
            *m_custom_z_near_enabled,
            *m_ghosting_fix,
            *m_ghosting_fix_bootstrap_view_states,
            *m_native_stereo_fix,
            *m_native_stereo_fix_same_pass,
            *m_native_stereo_fix_preserve_secondary_pass,
            *m_native_stereo_fix_texture_array_submit,
            *m_native_stereo_fix_async_openxr_wait,
            *m_native_openxr_wait_only,
            *m_stalker2_native_pair_experiment,
            *m_stalker2_sharpen_priority,
            *m_splitscreen_compatibility_mode,
            *m_splitscreen_view_index,
            *m_compatibility_skip_pip,
            *m_compatibility_skip_uobjectarray_init,
            *m_compatibility_ahud,
            *m_compatibility_direct_aim,
            *m_compatibility_controller_camera_guard,
            *m_compatibility_head_turn_camera_stabilizer,
            *m_compatibility_ui_layer_pose_telemetry,
            *m_compatibility_ui_layer_pose_stabilizer,
            *m_compatibility_dispatch_world_locked_movies,
            *m_compatibility_pre57_slate_ui_observation,
            *m_compatibility_swgr_bink_seek_budget,
            *m_compatibility_swgr_disable_panini,
            *m_compatibility_swgr_panini_component,
            *m_compatibility_swgr_letterboxing,
            *m_compatibility_fullscreen_16x9_cameras,
            *m_compatibility_fullscreen_16x9_camera_aspect,
            *m_compatibility_subnautica2_native_water,
            *m_subnautica2_native_water_mode,
            *m_compatibility_1666amsterdam_native_postprocess,
            *m_compatibility_daysgone_bend_ui_placement_fix,
            *m_compatibility_daysgone_gbuffer_safe_mode,
            *m_compatibility_everspace2_remove_cinematic_bars,
            *m_compatibility_dune_true_stereo,
            *m_compatibility_dune_native_dual_view_probe,
            *m_sceneview_compatibility_mode,
            *m_compatibility_single_view_render_target,
            *m_keybind_recenter,
            *m_keybind_recenter_horizon,
            *m_keybind_set_standing_origin,
            *m_keybind_load_camera_0,
            *m_keybind_load_camera_1,
            *m_keybind_load_camera_2,
            *m_keybind_toggle_2d_screen,
            *m_keybind_disable_vr,
            *m_keybind_toggle_gui,
            *m_requested_runtime_name,
            *m_show_fps,
            *m_show_statistics,
            *m_controllers_allowed,
            *m_lerp_camera_pitch,
            *m_lerp_camera_yaw,
            *m_lerp_camera_roll,
            *m_lerp_camera_speed,
            *m_sync_mode,
            *m_framewarp_mode,
            *m_fix_object_motion_vector,
            *m_fix_object_motion_range,
            *m_afw_velocity_feed,
            *m_afw_mv_type,
            *m_afw_velocity_mv_scale_x,
            *m_afw_velocity_mv_scale_y,
            *m_ultra_responsive,
            *m_fix_moving_object_brightness_flickering,
            *m_enable_sharpening,
            *m_sharpness,
            *m_framewarp_shading_rate,
            *m_ignore_motion_threshold,
            *m_clear_before_framewarp
        };

        add_components_vr();
    }

private:
    bool m_stereo_emulation_mode{false}; // not a good config option, just for debugging
    bool m_wait_for_present{true};
    const ModToggle::Ptr m_controllers_allowed{ ModToggle::create(generate_name("ControllersAllowed"), true) };
    bool m_controller_test_mode{false};
    std::atomic<float> m_game_fov{0.0f};
    std::atomic<float> m_game_fov_raw{0.0f};
    std::atomic<float> m_game_fov_base{0.0f};
    std::atomic<float> m_game_fov_dolly_offset{0.0f};
    std::atomic<bool> m_game_fov_valid{false};
    std::atomic<int32_t> m_match_game_fov_prospi_preset{0};
    std::atomic<float> m_match_game_fov_prospi_actual_min_active{0.0f};
    std::atomic<bool> m_match_game_fov_prospi_calibration_applied{false};
    std::atomic<float> m_match_game_fov_prospi_calibration_dolly_distance_active{0.0f};
    std::atomic<float> m_match_game_fov_prospi_calibration_multiplier_active{1.0f};
    std::atomic<float> m_match_game_fov_prospi_calibration_actual_min_active{0.0f};
    std::atomic<bool> m_match_game_fov_prospi_tv_override_active{false};
    std::atomic<float> m_match_game_fov_prospi_auto_dolly_distance_active{0.0f};
    std::atomic<bool> m_match_game_fov_prospi_telephoto_perf_active{false};
    std::atomic<bool> m_match_game_fov_read_only_camera_active{false};
    std::atomic<bool> m_match_game_fov_would_write_game_camera{false};
    std::atomic<bool> m_match_game_fov_camera_cut_stabilizer_active{false};
    std::atomic<int32_t> m_match_game_fov_camera_cut_stabilizer_remaining_ms{0};
    std::atomic<bool> m_match_game_fov_generic_camera_preset_applied{false};
    std::atomic<bool> m_match_game_fov_generic_camera_tracking_active{false};
    std::mutex m_prospi_camera_calibration_mtx{};
    std::unordered_map<std::string, ProSpiCameraCalibration> m_prospi_camera_calibrations{};
    std::string m_prospi_current_camera_id{};
    bool m_prospi_sticky_preset_valid{false};
    int32_t m_prospi_sticky_preset{0};
    glm::vec3 m_prospi_sticky_location{};
    glm::vec3 m_prospi_sticky_rotation{};
    float m_prospi_sticky_raw_fov{0.0f};
    bool m_prospi_sticky_calibration_valid{false};
    ProSpiCameraCalibration m_prospi_sticky_calibration{};
    std::string m_prospi_sticky_camera_id{};
    bool m_prospi_telephoto_perf_baselines_valid{false};
    float m_prospi_telephoto_perf_baseline_view_distance_scale{1.0f};
    float m_prospi_telephoto_perf_baseline_static_mesh_lod_distance_scale{1.0f};
    int m_prospi_telephoto_perf_baseline_skeletal_mesh_lod_bias{0};
    bool m_prospi_telephoto_perf_override_applied{false};
    std::mutex m_generic_camera_preset_mtx{};
    std::unordered_map<std::string, GenericCameraPreset> m_generic_camera_presets{};
    std::string m_current_game_camera_id{};
    GenericCameraPreset m_active_generic_camera_preset{};
    CameraCutState m_camera_cut_state{};

    const ModToggle::Ptr m_show_fps{ ModToggle::create(generate_name("ShowFPSOverlay"), false) };
    bool m_show_fps_state{ false };

    const ModToggle::Ptr m_show_statistics{ ModToggle::create(generate_name("ShowStatsOverlay"), false) };
    bool m_show_statistics_state{ false };

    void update_statistics_overlay(sdk::UGameEngine* engine);
    

    int m_game_frame_count{};
    int m_frame_count{};
    int m_render_frame_count{};
    int m_last_frame_count{-1};
    int m_left_eye_frame_count{0};
    int m_right_eye_frame_count{0};

    bool m_submitted{false};

    // == 1 or == 0
    uint8_t m_left_eye_interval{0};
    uint8_t m_right_eye_interval{1};

    bool m_first_config_load{true};
    bool m_first_submit{true};
    bool m_is_d3d12{false};
    bool m_hitch_diagnostics_enabled_last_frame{false};
    bool m_backbuffer_inconsistency{false};
    bool m_init_finished{false};
    bool m_has_hw_scheduling{false}; // hardware accelerated GPU scheduling
    std::atomic_bool m_spoofed_gamepad_connection{false};
    bool m_aim_temp_disabled{false};
    bool m_subnautica2_save_thumbnail_guard_done{false};
    bool m_subnautica2_save_thumbnail_fallback_logged{false};
    bool m_subnautica2_save_thumbnail_guard_warned_exhausted{false};
    bool m_subnautica2_save_thumbnail_guard_found_candidate{false};
    struct NativeOpenXRAsyncRequest {
        std::shared_ptr<runtimes::OpenXR> runtime;
        uevr::native_array::FrameKey frame;
        uint64_t array_generation{};
        uevr::openxr_wait::Operation operation{uevr::openxr_wait::Operation::array_pre_acquire};
        uevr::openxr_wait::Reservation wait_only{};
    };
    uevr::native_array::AsyncWorker<NativeOpenXRAsyncRequest> m_native_openxr_async_worker;
    std::atomic<uevr::openxr_wait::Operation> m_native_openxr_async_operation{uevr::openxr_wait::Operation::array_pre_acquire};
    bool m_native_openxr_wait_only_was_requested{};
    uint32_t m_subnautica2_save_thumbnail_guard_full_sweeps{0};
    uint32_t m_subnautica2_save_thumbnail_guard_patched_objects{0};
    int32_t m_subnautica2_save_thumbnail_guard_cursor{0};
    std::unordered_map<uintptr_t, bool> m_subnautica2_save_thumbnail_guard_class_cache{};
    bool m_subnautica2_native_water_cvars_applied{false};
    bool m_subnautica2_native_water_cvars_logged{false};
    uint32_t m_subnautica2_native_water_cvar_attempts{0};
    int32_t m_subnautica2_native_water_last_mode{-1};
    std::chrono::steady_clock::time_point m_subnautica2_native_water_next_apply{};
    std::unordered_map<std::wstring, int> m_subnautica2_native_water_previous_ints{};
    bool m_1666amsterdam_native_postprocess_cvars_applied{false};
    bool m_1666amsterdam_native_postprocess_cvars_logged{false};
    uint32_t m_1666amsterdam_native_postprocess_cvar_attempts{0};
    std::chrono::steady_clock::time_point m_1666amsterdam_native_postprocess_next_apply{};
    std::unordered_map<std::wstring, int> m_1666amsterdam_native_postprocess_previous_ints{};
    bool m_daysgone_gbuffer_cvar_applied{false};
    bool m_daysgone_gbuffer_cvar_logged{false};
    bool m_daysgone_gbuffer_previous_valid{false};
    int m_daysgone_gbuffer_previous_value{1};
    uint32_t m_daysgone_gbuffer_cvar_attempts{0};
    std::chrono::steady_clock::time_point m_daysgone_gbuffer_next_apply{};
    struct Everspace2CinematicBarState {
        void* hud_class{nullptr};
        void* processed_hud{nullptr};
        int32_t processed_index{-1};
        int32_t processed_serial{0};
        int32_t scan_cursor{0};
        uint32_t removed_instances{0};
        bool was_enabled{false};
        bool invalid_layout_logged{false};
        std::chrono::steady_clock::time_point next_class_lookup{};
        std::chrono::steady_clock::time_point next_scan{};
    } m_everspace2_cinematic_bars{};

    struct {
        bool draw{false};
        bool was_moving_left{false};
        bool was_moving_right{false};
        uint8_t page{0};
        uint8_t num_pages{3};
    } m_rt_modifier{};

    bool m_disable_projection_matrix_override{ false };
    bool m_disable_view_matrix_override{false};
    bool m_disable_backbuffer_size_override{false};

    uint32_t m_present_thread_id{};

    struct XInputContext {
        struct PadContext {
            using Func = std::function<void(const XINPUT_STATE&, bool is_vr_controller)>;
            std::optional<Func> update{};
            XINPUT_STATE state{};
        };

        PadContext gamepad{};
        PadContext vr_controller{};
        
        TracyLockable(std::recursive_mutex, mtx);

        struct VRState {
            class StickState {
            public:
                bool was_pressed(bool current_state) {
                    if (!current_state) {
                        is_pressed = false;
                        return false;
                    }

                    const auto now = std::chrono::steady_clock::now();
                    if (is_pressed && now - initial_press > std::chrono::milliseconds(500)) {
                        return true;
                    }

                    if (!is_pressed) {
                        initial_press = now;
                        is_pressed = true;
                        return true;
                    }

                    return false;
                } 
            
            private:
                std::chrono::steady_clock::time_point initial_press{};
                bool is_pressed{false};
            };

            StickState left_stick_up{};
            StickState left_stick_down{};
            StickState left_stick_left{};
            StickState left_stick_right{};
        } vr;

        void enqueue(bool is_vr_controller, const XINPUT_STATE& in_state, PadContext::Func func) {
            ZoneScopedN(__FUNCTION__);

            std::scoped_lock _{mtx};
            if (is_vr_controller) {
                vr_controller.update = func;
                vr_controller.state = in_state;
            } else {
                gamepad.update = func;
                gamepad.state = in_state;
            }
        }

        void update() {
            ZoneScopedN(__FUNCTION__);

            std::scoped_lock _{mtx};

            if (vr_controller.update) {
                (*vr_controller.update)(vr_controller.state, true);
                vr_controller.update.reset();
            }

            if (gamepad.update) {
                (*gamepad.update)(gamepad.state, false);
                gamepad.update.reset();
            }
        }

        bool headlocked_begin_held{false};
        bool menu_longpress_begin_held{false};
        std::chrono::steady_clock::time_point headlocked_begin{};
        std::chrono::steady_clock::time_point menu_longpress_begin{};
    } m_xinput_context{};

    static std::string actions_json;
    static std::string binding_rift_json;
    static std::string bindings_oculus_touch_json;
    static std::string bindings_frame_controller_json;
    static std::string binding_vive;
    static std::string bindings_vive_controller;
    static std::string bindings_knuckles;

    const std::unordered_map<std::string, std::string> m_binding_files {
        { "actions.json", actions_json },
        { "binding_rift.json", binding_rift_json },
        { "bindings_oculus_touch.json", bindings_oculus_touch_json },
        { "bindings_frame_controller.json", bindings_frame_controller_json },
        { "binding_vive.json", binding_vive },
        { "bindings_vive_controller.json", bindings_vive_controller },
        { "bindings_knuckles.json", bindings_knuckles }
    };

    friend class vrmod::D3D11Component;
    friend class vrmod::D3D12Component;
    friend class vrmod::OverlayComponent;
    friend class FFakeStereoRenderingHook;
};
