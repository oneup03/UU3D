#include "Framework.hpp"

#include "FrameworkConfig.hpp"

std::shared_ptr<FrameworkConfig>& FrameworkConfig::get() {
     static std::shared_ptr<FrameworkConfig> instance{std::make_shared<FrameworkConfig>()};
     return instance;
}

std::optional<std::string> FrameworkConfig::on_initialize() {
    return Mod::on_initialize();
}

void FrameworkConfig::draw_main() {
    m_menu_key->draw("Menu Key");
    m_show_cursor_key->draw("Show Cursor Key");
    m_remember_menu_state->draw("Remember Menu Open/Closed State");
    m_enable_l3_r3_toggle->draw("Enable L3 + R3 Toggle");
    ImGui::SameLine();
    m_l3_r3_long_press->draw("L3 + R3 Long Press Menu Toggle");
    m_always_show_cursor->draw("Always Show Cursor");

    ImGui::Separator();
    if (m_log_level->draw("Log Level")) {
        if (m_log_level->value() >= 0 && m_log_level->value() <= spdlog::level::level_enum::n_levels) {
            spdlog::set_level((spdlog::level::level_enum)m_log_level->value());   
        }
    }

    m_copy_descriptors_guard->draw("CopyDescriptors Guard (debug)");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Takes effect at the next injection.\n"
                          "For diagnosing a crash inside ID3D12Device::CopyDescriptors\n"
                          "(seen in Star Wars Jedi: Survivor with ray tracing enabled).\n"
                          "Log: logs each source descriptor that was never written (all zero),\n"
                          "with the code that asked for the copy, then copies as asked.\n"
                          "Log and Substitute: also copies a null descriptor in place of each\n"
                          "bad one, so the game can keep running.\n"
                          "Costs performance: every descriptor copy is checked. Leave Off otherwise.");
    }
}

void FrameworkConfig::draw_themes() {
    get_imgui_theme()->draw("Select GUI Theme");

    if (m_font_size->draw("Font Size")) {
        g_framework->set_font_size(m_font_size->value());
    }
}

void FrameworkConfig::on_draw_sidebar_entry(std::string_view in_entry) {
    on_draw_ui();
    ImGui::Separator();

    if (in_entry == "Main") {
        draw_main();
    } else if (in_entry == "GUI/Themes") {
        draw_themes();
    }
}

void FrameworkConfig::on_frame() {
    if (m_show_cursor_key->is_key_down_once()) {
        m_always_show_cursor->toggle();
    }
}

void FrameworkConfig::on_config_load(const utility::Config& cfg, bool set_defaults) {
    for (IModValue& option : m_options) {
        option.config_load(cfg, set_defaults);
    }

    if (m_remember_menu_state->value()) {
        g_framework->set_draw_ui(m_menu_open->value(), false);
    }
    
    g_framework->set_font_size(m_font_size->value());

    if (m_log_level->value() >= 0 && m_log_level->value() <= spdlog::level::level_enum::n_levels) {
        spdlog::set_level((spdlog::level::level_enum)m_log_level->value());   
    }

    m_config_loaded = true;
}

int32_t FrameworkConfig::get_copy_descriptors_guard_mode_for_hook() const {
    const auto max_mode = static_cast<int32_t>(s_copy_descriptors_guard_modes.size()) - 1;

    if (m_config_loaded) {
        return std::clamp<int32_t>(m_copy_descriptors_guard->value(), 0, max_mode);
    }

    // Framework hooks D3D12 from the hook monitor before the first Present,
    // and mods only load config.txt on that Present. Read the one key directly.
    try {
        const utility::Config cfg{Framework::get_persistent_dir("config.txt").string()};

        if (const auto mode = cfg.get<int32_t>(m_copy_descriptors_guard->get_config_name()); mode.has_value()) {
            return std::clamp<int32_t>(*mode, 0, max_mode);
        }
    } catch (...) {
        // Unreadable or malformed: stay Off.
    }

    return 0;
}

void FrameworkConfig::on_config_save(utility::Config& cfg) {
    for (IModValue& option : m_options) {
        option.config_save(cfg);
    }
}
