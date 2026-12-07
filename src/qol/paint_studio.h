#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

namespace sgt::host
{

enum class PaintFinish : int
{
    gloss = 0,
    metallic = 1,
    pearlescent = 2,
    candy = 3,
    satin = 4,
    matte = 5,
    chrome = 6,
    count = 7
};

struct CustomPaint
{
    float hue_deg = 210.0f;
    float saturation = 0.85f;
    float value = 0.82f;
    PaintFinish finish = PaintFinish::metallic;
    float metallic = 0.62f;
    float roughness = 0.16f;
    float clear_coat = 1.0f;
};

struct ResolvedPaint
{
    bool active = false;
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float amb_r = 0.35f;
    float amb_g = 0.35f;
    float amb_b = 0.35f;
    float spec_r = 1.0f;
    float spec_g = 1.0f;
    float spec_b = 1.0f;
    float roughness = 0.08f;
    float metallic = 0.08f;
    float clear_coat = 1.0f;
    float clear_coat_roughness = 0.03f;
};

class PaintStudio
{
public:
    static constexpr uint32_t k_respray_cost_credits = 1500u;
    static constexpr uint32_t k_respray_cost_units = k_respray_cost_credits * 100u;

    PaintStudio();

    void attach_renderer(SDL_Renderer* renderer);
    void set_enabled(bool enabled);
    bool enabled() const;

    bool is_open() const;
    bool can_open() const;

    // Called from guest hooks in XboxQol to publish the current scene and garage state.
    void update_garage_context(bool eligible_garage_ui, uint16_t slot, uint16_t model, uint32_t balance_units, uint64_t now_ms);
    void update_shop_suppression(uint64_t now_ms);
    void set_race_slot_car(uint32_t race_slot, bool is_garage_car, uint16_t garage_slot, uint16_t model);
    void clear_race_slots();

    // Consumes queued credit deductions (in internal 1/100 credit units) on the guest thread.
    uint32_t consume_pending_debit_units();

    // Hot-path query used by the D3DMaterial hook (sega_material_services.cpp) and PBR/RTGI renderer (xbox_draw.cpp).
    ResolvedPaint resolve_paint_for_draw(uint32_t scene_id, uint32_t car_owner, uint32_t race_model_id = 0xffffu) const;

    // Input hooks (main.cpp & xbox_input.cpp).
    bool handle_event(const SDL_Event& event, bool photo_mode_active);
    void sample_gamepad(const std::array<uint8_t, 18>& report, bool focused, bool photo_mode_active);
    void mask_guest_input(std::array<uint8_t, 18>& report, bool photo_mode_active) const;

    // Overlay rendering (xbox_graphics.cpp & xbox_interpolation.cpp).
    void draw_overlay(SDL_Renderer* renderer, bool photo_mode_active);

    // Prompt hint string for the garage HUD when Paint Studio can be opened.
    std::string garage_hint() const;

private:
    struct CarKey
    {
        uint16_t slot = 0;
        uint16_t model = 0;
        bool operator<(const CarKey& o) const
        {
            if (slot != o.slot)
                return slot < o.slot;
            return model < o.model;
        }
    };

    static ResolvedPaint resolve_from_paint(const CustomPaint& p);
    static void apply_finish_defaults(CustomPaint& p, PaintFinish finish);

    void load_locked();
    void save_locked() const;
    void open_locked();
    void close_locked();
    void adjust_selected_locked(int delta, bool fine);
    void apply_current_paint_locked();
    void restore_factory_locked();
    void set_toast_locked(const std::string& text, bool is_error);
    void refresh_resolved_cache_locked();
    bool hit_test_ui_locked(float lx, float ly, bool click, bool drag);

    mutable std::mutex lock_;
    SDL_Renderer* renderer_ = nullptr;
    std::atomic<bool> enabled_{false};
    std::atomic<bool> open_{false};

    uint64_t garage_eligible_ms_ = 0;
    uint64_t shop_suppress_ms_ = 0;
    uint16_t current_slot_ = 0;
    uint16_t current_model_ = 0xffffu;
    uint32_t balance_units_ = 0;
    uint32_t pending_debit_units_ = 0;

    struct RaceCarBinding
    {
        bool active = false;
        uint16_t garage_slot = 0;
        uint16_t model = 0xffffu;
    };
    std::array<RaceCarBinding, 16> race_slots_{};

    std::map<CarKey, CustomPaint> saved_paints_;
    CustomPaint draft_{};
    bool preview_active_ = false;
    int selected_row_ = 0;
    int selected_swatch_ = -1;
    bool mouse_dragging_slider_ = false;
    int dragging_row_ = -1;

    // Cached resolved paints for minimal-contention hot-path lookup.
    ResolvedPaint cached_garage_paint_{};
    std::array<ResolvedPaint, 16> cached_race_paints_{};

    std::array<uint8_t, 18> prev_pad_{};
    uint64_t last_repeat_ms_ = 0;
    int last_nav_dir_ = 0;
    int last_adj_dir_ = 0;

    uint64_t toast_until_ms_ = 0;
    std::string toast_text_;
    bool toast_error_ = false;
};

} // namespace sgt::host
