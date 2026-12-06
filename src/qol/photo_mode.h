#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>

namespace sgt::host
{

enum class PhotoCameraMode : int
{
    free_cam = 0,
    orbit_car = 1,
    count = 2
};

enum class PhotoDofMode : int
{
    auto_car = 0,
    manual = 1,
    off = 2,
    count = 3
};

enum class PhotoFilterPreset : int
{
    none = 0,
    cinematic = 1,
    warm_sunset = 2,
    cool_drift = 3,
    classic_film = 4,
    bw_noir = 5,
    vintage_2002 = 6,
    count = 7
};

enum class PhotoGridMode : int
{
    off = 0,
    thirds = 1,
    golden = 2,
    crosshair = 3,
    count = 4
};

enum class PhotoLetterboxMode : int
{
    off = 0,
    cinema_239 = 1,
    wide_169 = 2,
    count = 3
};

struct PhotoRenderState
{
    bool active = false;
    bool camera_modified = false;
    std::array<float, 16> view{};
    std::array<float, 16> inv_view{};
    std::array<float, 16> projection{};
    std::array<float, 16> proj980{};
    float fov_scale = 1.0f;
    float fov_deg = 56.0f;

    PhotoDofMode dof_mode = PhotoDofMode::auto_car;
    float focus_distance = 6.0f;
    float aperture_fstop = 2.8f;
    float bokeh_intensity = 1.0f;

    PhotoFilterPreset preset = PhotoFilterPreset::none;
    float exposure_ev = 0.0f;
    float contrast = 1.0f;
    float saturation = 1.0f;
    float temperature = 0.0f;
    float vignette = 0.0f;
    float grain = 0.0f;

    PhotoLetterboxMode letterbox = PhotoLetterboxMode::off;
    bool hide_game_hud = true;

    bool needs_grade() const;
    float letterbox_aspect() const;
};

class PhotoMode
{
public:
    explicit PhotoMode(SDL_Renderer* renderer = nullptr, bool automated = false);

    // Main thread: intercept SDL keyboard/mouse events. Returns true if consumed by Photo Mode.
    bool handle_event(const SDL_Event& event);

    // Main thread: called from XboxInput::sample() with raw port 0 Xbox report.
    void sample_gamepad(const std::array<uint8_t, 18>& report, bool focused);

    // Emulation thread: mask guest input while active or exiting.
    void mask_guest_input(std::array<uint8_t, 18>& report) const;

    // Fast lock-free checks for runtime/graphics.
    bool is_active() const { return active_.load(std::memory_order_acquire); }
    bool enter_requested() const { return enter_requested_.load(std::memory_order_acquire); }
    bool consume_enter_request() { return enter_requested_.exchange(false, std::memory_order_acq_rel); }
    void clear_enter_request() { enter_requested_.store(false, std::memory_order_release); }

    // Session lifecycle (called from game thread inside XboxGraphics).
    void begin_session(const std::array<float, 16>& orig_view,
                       const std::array<float, 16>& orig_proj,
                       const std::array<float, 16>& orig_proj980,
                       const std::array<float, 16>& car_world,
                       bool has_car_world,
                       float scene_aspect);
    void end_session();

    // Advance camera physics & input actions; returns false when user requests exit.
    bool update(float dt, bool& out_capture_requested);

    // Current snapshot for replay_recording / filter_scene.
    PhotoRenderState render_state() const;

    // Called on main thread after saving a clean PNG capture.
    void notify_photo_saved(const std::string& filename);
    void notify_photo_failed(const std::string& reason);

    // Main thread: draw viewfinder, composition grid, parameter sidebar, controls bar, flash & toast.
    void draw_overlay(SDL_Renderer* renderer, bool capturing_clean_photo);

    // Main thread: save a clean PNG from the current SDL_Renderer backbuffer (SDR & HDR FP16 safe).
    static std::string capture_png(SDL_Renderer* renderer, float paper_white_nits, bool hdr_output);

private:
    static constexpr int k_tab_count = 4;

    struct CameraPose
    {
        std::array<float, 3> eye{};
        float yaw = 0.0f;
        float pitch = 0.0f;
        float roll = 0.0f;
        float fov_deg = 56.0f;
        // Orbit state
        std::array<float, 3> target{};
        float orbit_yaw = 0.0f;
        float orbit_pitch = 0.15f;
        float orbit_distance = 5.5f;
        float orbit_height = 0.65f;
    };

    SDL_Renderer* renderer_ = nullptr;
    bool automated_ = false;
    mutable std::mutex lock_;

    std::atomic_bool active_{false};
    std::atomic_bool enter_requested_{false};
    bool exit_requested_ = false;
    bool capture_requested_ = false;
    bool ui_hidden_ = false;
    bool focused_ = true;
    uint64_t exit_mask_until_ms_ = 0;

    // Original captured frame camera basis & projection for zero-jump entry and reset.
    std::array<float, 16> orig_view_{};
    std::array<float, 16> orig_inv_view_{};
    std::array<float, 16> orig_proj_{};
    std::array<float, 16> orig_proj980_{};
    float z_sign_ = -1.0f;
    float cross_sign_ = 1.0f;
    float orig_fov_deg_ = 56.0f;
    float scene_aspect_ = 4.0f / 3.0f;
    std::array<float, 3> car_center_{};
    bool has_car_ = false;

    // Live camera & damped targets.
    PhotoCameraMode cam_mode_ = PhotoCameraMode::free_cam;
    CameraPose initial_pose_{};
    CameraPose cur_pose_{};
    CameraPose target_pose_{};
    float move_speed_ = 1.0f;

    // Photographic parameters.
    PhotoDofMode dof_mode_ = PhotoDofMode::auto_car;
    float focus_distance_ = 6.0f;
    float aperture_fstop_ = 2.8f;
    float bokeh_intensity_ = 1.0f;

    PhotoFilterPreset preset_ = PhotoFilterPreset::none;
    float exposure_ev_ = 0.0f;
    float contrast_ = 1.0f;
    float saturation_ = 1.0f;
    float temperature_ = 0.0f;
    float vignette_ = 0.0f;
    float grain_ = 0.0f;

    PhotoGridMode grid_mode_ = PhotoGridMode::off;
    PhotoLetterboxMode letterbox_ = PhotoLetterboxMode::off;
    bool hide_game_hud_ = true;

    // Cached render state rebuilt each update().
    PhotoRenderState cached_state_{};

    // UI menu state.
    int active_tab_ = 0;
    int selected_row_ = 0;
    bool mouse_dragging_camera_ = false;
    bool mouse_dragging_slider_ = false;
    float mouse_dx_ = 0.0f;
    float mouse_dy_ = 0.0f;
    float mouse_wheel_ = 0.0f;
    float mouse_logical_x_ = -1.0f;
    float mouse_logical_y_ = -1.0f;

    // Shutter feedback & toast.
    uint64_t flash_start_ms_ = 0;
    uint64_t toast_until_ms_ = 0;
    std::string toast_text_;
    bool toast_error_ = false;

    // Held keyboard & gamepad state.
    std::set<SDL_Keycode> keys_;
    bool shift_held_ = false;
    bool alt_held_ = false;
    std::array<uint8_t, 18> pad_report_{};
    std::array<uint8_t, 18> prev_pad_report_{};
    bool prev_sticks_combo_ = false;

    // D-pad / arrow repeat timing.
    int held_adj_dir_ = 0;
    uint64_t next_adj_ms_ = 0;

    int row_count_for_tab(int tab) const;
    void adjust_selected_locked(int dir, bool fine);
    void set_slider_normalized_locked(int tab, int row, float norm);
    void reset_camera_locked();
    void reset_all_settings_locked();
    void autofocus_car_locked();
    void toggle_camera_mode_locked();
    void rebuild_render_state_locked();
    bool hit_test_ui_locked(float lx, float ly, bool is_click, bool is_drag);
    float slider_normalized_locked(int tab, int row) const;
    std::string row_label_locked(int tab, int row) const;
    std::string row_value_locked(int tab, int row) const;
    bool row_is_slider_locked(int tab, int row) const;
};

} // namespace sgt::host
