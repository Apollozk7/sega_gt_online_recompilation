#include "app/crash_report.h"
#include "app/graphics_settings.h"
#include "settings_defaults.h"
#include "render/frame_generation.h"
#include "render/render_resolution.h"
#include "input/game_input.h"
#include <vector>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <cmath>
#include <memory>
#include <set>
#include <map>
#include <sstream>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace sgt::host
{
namespace
{
Uint64 graphics_toggle_serial = 0;

struct GameplayFlag
{
    const char* key;
    bool GameplaySettings::* member;
};

constexpr GameplayFlag qol_flags[]{
    {"hood_camera", &GameplaySettings::hood_camera},
    {"speedometer_mph", &GameplaySettings::speedometer_mph},
    {"modern_controls", &GameplaySettings::modern_controls},
    {"shop_car_comparison", &GameplaySettings::shop_car_comparison},
    {"garage_sorting_favourites", &GameplaySettings::garage_sorting_favourites},
    {"quick_race_retry", &GameplaySettings::quick_race_retry},
    {"custom_single_race_opponents", &GameplaySettings::custom_single_race_opponents},
    {"unrestricted_upgrades", &GameplaySettings::unrestricted_upgrades},
    {"custom_paint_studio", &GameplaySettings::custom_paint_studio},
    {"all_cars_buyable", &GameplaySettings::all_cars_buyable},
    {"randomize_car_prices", &GameplaySettings::randomize_car_prices},
    {"remember_menu_selections", &GameplaySettings::remember_menu_selections},
    {"ps5_controller_prompts", &GameplaySettings::ps5_controller_prompts},
    {"showroom_inspection_controls", &GameplaySettings::showroom_inspection_controls},
    {"grounded_road_markings", &GameplaySettings::grounded_road_markings},
    {"save_backup_rotation", &GameplaySettings::save_backup_rotation}};

bool apply_qol(SDL_PropertiesID props, const GameplaySettings& game)
{
    for (const auto& flag : qol_flags)
        if (!SDL_SetBooleanProperty(props, (std::string("sgt.") + flag.key).c_str(),
                                    game.*flag.member))
            return false;
    return true;
}

bool apply_camera_tuning(SDL_PropertiesID props, const GameplaySettings& game)
{
    return SDL_SetNumberProperty(props, "sgt.camera_fov", game.camera_fov) &&
           SDL_SetNumberProperty(props, "sgt.camera_speed_fov", game.camera_speed_fov) &&
           SDL_SetFloatProperty(props, "sgt.camera_chase_distance", game.camera_chase_distance) &&
           SDL_SetFloatProperty(props, "sgt.camera_chase_height", game.camera_chase_height) &&
           SDL_SetNumberProperty(props, "sgt.camera_chase_stiffness", game.camera_chase_stiffness) &&
           SDL_SetNumberProperty(props, "sgt.camera_look_to_apex", game.camera_look_to_apex);
}

bool apply_randomizer_settings(SDL_PropertiesID props, const GameplaySettings& game)
{
    return SDL_SetStringProperty(props, "sgt.randomize_prize_cars",
                                 game.randomize_prize_cars.c_str()) &&
           SDL_SetStringProperty(props, "sgt.randomize_career_rivals",
                                 game.randomize_career_rivals.c_str()) &&
           SDL_SetStringProperty(props, "sgt.random_starter_car",
                                 game.random_starter_car.c_str()) &&
           SDL_SetNumberProperty(props, "sgt.starting_cash", game.starting_cash) &&
           SDL_SetNumberProperty(props, "sgt.career_grid_size", game.career_grid_size) &&
           SDL_SetStringProperty(props, "sgt.career_prize_multiplier", game.career_prize_multiplier.c_str()) &&
           SDL_SetStringProperty(props, "sgt.randomizer_seed",
                                 game.randomizer_seed.c_str());
}

std::string trim(std::string s)
{
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

std::string lower(std::string s)
{
    for (char& c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

struct FloatOption
{
    const char* key;
    float OcclusionSettings::* member;
    float minimum, maximum;
};

constexpr FloatOption float_options[]{
    {"gtao_radius", &OcclusionSettings::gtao_radius, 0.01f, 100.0f},
    {"gtao_intensity", &OcclusionSettings::gtao_intensity, 0.0f, 4.0f},
    {"screen_space_shadows_intensity", &OcclusionSettings::screen_space_shadows_intensity, 0.0f,
     4.0f},
    {"screen_space_shadows_surface_thickness",
     &OcclusionSettings::screen_space_shadows_surface_thickness, 0.0001f, 0.1f},
    {"screen_space_shadows_bilinear_threshold",
     &OcclusionSettings::screen_space_shadows_bilinear_threshold, 0.0f, 1.0f},
    {"screen_space_shadows_contrast", &OcclusionSettings::screen_space_shadows_contrast, 1.0f,
     100.0f},
};

struct IntOption
{
    const char* key;
    unsigned OcclusionSettings::* member;
    unsigned minimum, maximum;
};

constexpr IntOption int_options[]{
    {"screen_space_shadows_samples", &OcclusionSettings::screen_space_shadows_samples, 4, 256},
    {"screen_space_shadows_hard_samples", &OcclusionSettings::screen_space_shadows_hard_samples, 0,
     256},
    {"screen_space_shadows_fade_samples", &OcclusionSettings::screen_space_shadows_fade_samples, 0,
     256},
};

struct BoolOption
{
    const char* key;
    bool OcclusionSettings::* member;
};

constexpr BoolOption bool_options[]{
    {"gtao_bent_normals", &OcclusionSettings::gtao_bent_normals},
    {"screen_space_shadows_ignore_edge_pixels",
     &OcclusionSettings::screen_space_shadows_ignore_edge_pixels},
    {"screen_space_shadows_bilinear_sampling_offset",
     &OcclusionSettings::screen_space_shadows_bilinear_sampling_offset},
    {"screen_space_shadows_precision_offset",
     &OcclusionSettings::screen_space_shadows_precision_offset},
};

struct GraphicsFlag
{
    const char* key;
    bool GraphicsSettings::* member;
};

constexpr GraphicsFlag graphics_flags[]{
    {"graphics_upgrades", &GraphicsSettings::graphics_upgrades},
    {"frame_generation", &GraphicsSettings::frame_generation},
    {"pbr", &GraphicsSettings::pbr},
    {"screen_space_lighting", &GraphicsSettings::screen_space_lighting},
    {"gtao", &GraphicsSettings::gtao},
    {"shadows", &GraphicsSettings::shadows},
    {"ssr", &GraphicsSettings::ssr},
    {"ssgi", &GraphicsSettings::ssgi},
    {"path_traced_gi", &GraphicsSettings::path_traced_gi},
    {"volumetric_lighting", &GraphicsSettings::volumetric_lighting},
    {"bloom", &GraphicsSettings::bloom},
    {"gran_turismo_7_tonemapping", &GraphicsSettings::gran_turismo_7_tonemapping},
    {"track_lighting", &GraphicsSettings::track_lighting},
    {"headlight_illumination", &GraphicsSettings::headlight_illumination},
    {"dynamic_reflections", &GraphicsSettings::dynamic_reflections},
    {"auto_exposure", &GraphicsSettings::auto_exposure},

    {"fidelityfx_cas", &GraphicsSettings::fidelityfx_cas},
    {"motion_blur", &GraphicsSettings::motion_blur},
    {"depth_of_field", &GraphicsSettings::depth_of_field},
    {"hd_textures", &GraphicsSettings::hd_textures},
    {"vsync", &GraphicsSettings::vsync},
    {"hdr", &GraphicsSettings::hdr},
    {"anisotropic_filtering", &GraphicsSettings::anisotropic_filtering},
};

template <class Fail>
bool parse_boolean(const std::string& key, const std::string& value, const Fail& fail)
{
    if (value != "true" && value != "false")
        fail(key + " must be true or false");
    return value == "true";
}

bool retired_lighting_option(const std::string& key)
{
    for (const auto& option : float_options)
        if (key == option.key)
            return true;
    for (const auto& option : int_options)
        if (key == option.key)
            return true;
    for (const auto& option : bool_options)
        if (key == option.key)
            return true;
    return false;
}

void migrate_settings_file(const std::filesystem::path& path, const PcSettings& result)
{
    std::ifstream input(path, std::ios::binary);
    const std::string original{std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>()};
    if (input.bad())
        throw std::runtime_error("Cannot read settings for migration");
    input.close();

    // Reuse the documented template, preserving only options still exposed to players.
    std::map<std::string, std::string> values;
    std::istringstream existing(original);
    std::string line, section;
    while (std::getline(existing, line))
    {
        const auto entry = trim(line.substr(0, line.find_first_of(";#")));
        if (!entry.empty() && entry.front() == '[' && entry.back() == ']')
        {
            section = lower(trim(entry.substr(1, entry.size() - 2)));
            continue;
        }
        const auto equal = entry.find('=');
        if (equal != std::string::npos)
            values[section + "." + lower(trim(entry.substr(0, equal)))] =
                trim(entry.substr(equal + 1));
    }
    // Move legacy anti-aliasing choices without changing their values.
    if (values.count("game.iso") && !values.count("files.iso"))
        values["files.iso"] = values["game.iso"];
    values["graphics.upscaler"] = result.graphics.upscaler == "auto" ? "fsr" : result.graphics.upscaler;
    values["graphics.upscaler_mode"] = result.graphics.upscaler_mode;
    values["graphics.shadows"] = result.graphics.shadows ? "true" : "false";
    values["game.aspect_ratio"] =
        result.graphics.ultrawide ? "2" : result.graphics.widescreen ? "1" : "0";
    values["game.skip_intro"] = result.skip_intro ? "true" : "false";
    values["game.developer_cheats"] = result.developer_cheats ? "true" : "false";
    values["game.ps5_controller"] = result.graphics.gameplay.ps5_controller_prompts &&
                                            result.graphics.gameplay.ps5_haptics
                                        ? "true"
                                        : "false";

    std::istringstream defaults(settings_defaults);
    std::string updated;
    section.clear();
    while (std::getline(defaults, line))
    {
        line = trim(line);
        if (!line.empty() && line.front() == '[' && line.back() == ']')
            section = lower(trim(line.substr(1, line.size() - 2)));
        else if (!line.empty() && line.front() != ';' && line.front() != '#')
        {
            const auto equal = line.find('=');
            if (equal != std::string::npos)
            {
                const auto key = lower(trim(line.substr(0, equal)));
                const auto saved = values.find(section + "." + key);
                if (saved != values.end())
                    line = key + " = " + saved->second;
            }
        }
        updated += line + "\n";
    }
    if (updated == original)
        return;

    std::ofstream output(path, std::ios::binary);
    if (!(output << updated))
        throw std::runtime_error("Cannot migrate settings.ini");
}

bool apply_lighting_switches(SDL_Renderer* renderer, const GraphicsSettings& settings)
{
    const auto properties = SDL_GetRendererProperties(renderer);
    // Font atlases are rebuilt during asset loading, never during a race frame.
    if (!SDL_HasProperty(properties, "sgt.high_quality_fonts") &&
        !SDL_SetBooleanProperty(properties, "sgt.high_quality_fonts", settings.high_quality_fonts))
        return false;
    if (!SDL_SetBooleanProperty(properties, "sgt.track_lighting", settings.track_lighting))
        return false;
    if (!SDL_SetBooleanProperty(properties, "sgt.headlight_illumination",
                                settings.headlight_illumination))
        return false;
    if (!SDL_SetBooleanProperty(properties, "sgt.dynamic_reflections",
                                settings.dynamic_reflections))
        return false;
    if (!SDL_SetBooleanProperty(properties, "sgt.auto_exposure", settings.auto_exposure))
        return false;
    return SDL_SetBooleanProperty(properties, "sgt.pbr", settings.pbr) &&
           SDL_SetBooleanProperty(properties, "sgt.gtao", settings.gtao) &&
           SDL_SetBooleanProperty(properties, "sgt.ssr", settings.ssr) &&
           SDL_SetBooleanProperty(properties, "sgt.ssgi", settings.ssgi) &&
           SDL_SetBooleanProperty(properties, "sgt.path_traced_gi", settings.path_traced_gi) &&
           SDL_SetBooleanProperty(properties, "sgt.volumetric_lighting",
                                  settings.volumetric_lighting) &&
           SDL_SetBooleanProperty(properties, "sgt.bloom", settings.bloom) &&
           SDL_SetBooleanProperty(properties, "sgt.fidelityfx_cas", settings.fidelityfx_cas) &&
           SDL_SetBooleanProperty(properties, "sgt.shadows", settings.shadows);
}

bool apply_occlusion_settings(SDL_Renderer* renderer, const OcclusionSettings& settings)
{
    auto props = SDL_GetRendererProperties(renderer);

    for (const auto& option : float_options)
        if (!SDL_SetFloatProperty(props, (std::string("sgt.") + option.key).c_str(),
                                  settings.*option.member))
            return false;
    for (const auto& option : int_options)
        if (!SDL_SetNumberProperty(props, (std::string("sgt.") + option.key).c_str(),
                                   settings.*option.member))
            return false;
    for (const auto& option : bool_options)
        if (!SDL_SetBooleanProperty(props, (std::string("sgt.") + option.key).c_str(),
                                    settings.*option.member))
            return false;
    return true;
}

struct FileStamp
{
    std::filesystem::file_time_type modified{};
    std::uintmax_t size = 0;

    bool operator==(const FileStamp& other) const
    {
        return modified == other.modified && size == other.size;
    }
};

bool stamp(const std::filesystem::path& path, FileStamp& result)
{
    std::error_code error;
    result.modified = std::filesystem::last_write_time(path, error);
    if (error)
        return false;
    result.size = std::filesystem::file_size(path, error);
    return !error;
}

bool apply_aspect_ratio(SDL_Renderer* renderer, SDL_Window* window, bool widescreen, bool ultrawide, bool resize_window)
{
    int logical_width = 640, logical_height = widescreen ? 360 : 480;
    float scale_x = 1.f, scale_y = widescreen ? .75f : 1.f;
    if (ultrawide)
    {
        logical_width = 1120;
        logical_height = 480;
        if (window)
        {
            if (const auto* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
                mode && mode->h > 0 && float(mode->w) / mode->h >= 2.25f &&
                float(mode->w) / mode->h <= 2.6f)
            {
                logical_width = mode->w;
                logical_height = mode->h;
            }
        }
        scale_x = logical_width / 640.f;
        scale_y = logical_height / 480.f;
    }
    if (resize_window && window && !(SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)))
    {
        int width = 0, height = 0;
        if (!SDL_GetWindowSize(window, &width, &height))
            return false;
        int target_width = width;
        int target_height = std::max(1, int(std::lround(double(width) * logical_height / logical_width)));
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window), &usable) && usable.h > 0 && target_height > usable.h)
        {
            target_height = usable.h;
            target_width = std::max(1, int(std::lround(double(target_height) * logical_width / logical_height)));
        }
        if (!SDL_SetWindowSize(window, target_width, target_height))
            return false;
    }
    const auto props = SDL_GetRendererProperties(renderer);
    return SDL_SetBooleanProperty(props, "sgt.widescreen", widescreen || ultrawide) &&
           SDL_SetBooleanProperty(props, "sgt.ultrawide", ultrawide) &&
           SDL_SetFloatProperty(props, "sgt.ultrawide_aspect", float(logical_width) / logical_height) &&
           SDL_SetRenderLogicalPresentation(renderer, logical_width, logical_height,
                                            SDL_LOGICAL_PRESENTATION_LETTERBOX) &&
           SDL_SetRenderScale(renderer, scale_x, scale_y);
}

struct SettingsWatcher
{
    GraphicsSettings applied;
    FileStamp observed{};
    Uint64 next_poll = 0, stable_since = 0;
    bool pending = false;
};

constexpr const char* watcher_property = "sgt.settings_watcher";

void attach_settings_watcher(SDL_Renderer* renderer, const GraphicsSettings& graphics)
{
    if (graphics.settings_file.empty())
        return;
    auto watcher = std::make_unique<SettingsWatcher>();
    watcher->applied = graphics;
    stamp(graphics.settings_file, watcher->observed);
    auto cleanup = [](void*, void* value)
    {
        delete static_cast<SettingsWatcher*>(value);
    };
    if (!SDL_SetPointerPropertyWithCleanup(SDL_GetRendererProperties(renderer), watcher_property,
                                           watcher.release(), cleanup, nullptr))
        throw std::runtime_error("Cannot attach settings watcher: " + std::string(SDL_GetError()));
    std::printf("Watching settings: %s\n", graphics.settings_file.u8string().c_str());
}
} // namespace

std::filesystem::path renderer_settings_file(SDL_Renderer* renderer)
{
    const auto* watcher = static_cast<SettingsWatcher*>(
        SDL_GetPointerProperty(SDL_GetRendererProperties(renderer), watcher_property, nullptr));
    return watcher ? watcher->applied.settings_file : std::filesystem::path{};
}

void request_graphics_toggle()
{
    ++graphics_toggle_serial;
}

bool apply_window_mode(SDL_Window* window, const std::string& mode)
{
    if (!window)
        return false;
    if (mode == "windowed")
    {
        if (!SDL_SetWindowFullscreen(window, false))
            return false;
        if (!SDL_SetWindowFullscreenMode(window, nullptr))
            return false;
        SDL_SyncWindow(window);
        SDL_ShowCursor();
        return true;
    }
    if (mode == "borderless")
    {
        if (!SDL_SetWindowFullscreenMode(window, nullptr))
            return false;
        if (!SDL_SetWindowFullscreen(window, true))
            return false;
        SDL_SyncWindow(window);
        SDL_HideCursor();
        return true;
    }
    if (mode == "fullscreen")
    {
        SDL_DisplayID display = SDL_GetDisplayForWindow(window);
        if (!display)
            display = SDL_GetPrimaryDisplay();
        SDL_DisplayMode exclusive{};
        const SDL_DisplayMode* target_mode = nullptr;
        if (const SDL_DisplayMode* desktop = display ? SDL_GetDesktopDisplayMode(display) : nullptr)
        {
            if (SDL_GetClosestFullscreenDisplayMode(display, desktop->w, desktop->h, desktop->refresh_rate, true, &exclusive))
                target_mode = &exclusive;
        }
        if (!target_mode && display)
        {
            int count = 0;
            if (SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(display, &count))
            {
                if (count > 0 && modes[0])
                {
                    exclusive = *modes[0];
                    target_mode = &exclusive;
                }
                SDL_free(modes);
            }
        }
        if (!SDL_SetWindowFullscreenMode(window, target_mode))
            return false;
        if (!SDL_SetWindowFullscreen(window, true))
            return false;
        SDL_SyncWindow(window);
        SDL_HideCursor();
        return true;
    }
    SDL_SetError("Unknown window mode: %s", mode.c_str());
    return false;
}

void toggle_window_fullscreen(SDL_Window* window, SDL_Renderer* renderer)
{
    if (!window)
        return;
    const bool is_fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
    if (is_fullscreen)
    {
        if (!apply_window_mode(window, "windowed"))
            std::fprintf(stderr, "Cannot switch to windowed mode: %s\n", SDL_GetError());
        else if (renderer)
        {
            const auto props = SDL_GetRendererProperties(renderer);
            const bool ultrawide = SDL_GetBooleanProperty(props, "sgt.ultrawide", false);
            const bool widescreen = !ultrawide && SDL_GetBooleanProperty(props, "sgt.widescreen", false);
            apply_aspect_ratio(renderer, window, widescreen, ultrawide, true);
        }
        return;
    }
    const char* configured = renderer
        ? SDL_GetStringProperty(SDL_GetRendererProperties(renderer), "sgt.window_mode", "borderless")
        : "borderless";
    const std::string target = (configured && std::strcmp(configured, "fullscreen") == 0) ? "fullscreen" : "borderless";
    if (!apply_window_mode(window, target))
        std::fprintf(stderr, "Cannot switch to %s mode: %s\n", target.c_str(), SDL_GetError());
}

namespace
{
void apply_graphics_shortcut(SDL_Renderer* renderer)
{
    const auto props = SDL_GetRendererProperties(renderer);
    const auto seen = Uint64(SDL_GetNumberProperty(props, "sgt.graphics_toggle_serial", 0));
    if (seen != graphics_toggle_serial)
    {
        SDL_SetNumberProperty(props, "sgt.graphics_toggle_serial", Sint64(graphics_toggle_serial));
        if ((graphics_toggle_serial - seen) & 1)
        {
            const bool enabled = !SDL_GetBooleanProperty(props, "sgt.graphics_upgrades", true);
            SDL_SetBooleanProperty(props, "sgt.graphics_upgrades", enabled);
            std::printf(
                "Graphics comparison: upgrades %s (Ctrl+G); individual choices preserved.\n",
                enabled ? "ON" : "OFF");
        }
    }
}
} // namespace

bool renderer_graphics_upgrades(SDL_Renderer* renderer)
{
    apply_graphics_shortcut(renderer);
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.graphics_upgrades",
                                  true);
}

void poll_graphics_settings(SDL_Renderer* renderer)
{
    apply_graphics_shortcut(renderer);
    const auto props = SDL_GetRendererProperties(renderer);
    auto* watcher =
        static_cast<SettingsWatcher*>(SDL_GetPointerProperty(props, watcher_property, nullptr));
    if (!watcher)
        return;
    const Uint64 now = SDL_GetTicksNS();
    if (now < watcher->next_poll)
        return;
    watcher->next_poll = now + 100000000; // 10 Hz; no background thread touches GPU state.
    FileStamp current;
    if (!stamp(watcher->applied.settings_file, current))
        return; // Atomic save/delete gap.
    if (!(current == watcher->observed))
    {
        watcher->observed = current;
        watcher->stable_since = now;
        watcher->pending = true;
        return;
    }
    if (!watcher->pending || now - watcher->stable_since < 200000000)
        return;
    watcher->pending = false;
    try
    {
        if (!current.size)
            throw std::runtime_error("Settings file is empty; waiting for a complete edit");
        // Hot reload validates but never rewrites the file or migrates incomplete saves.
        const auto parsed = load_pc_settings(watcher->applied.settings_file, true, false);
        FileStamp after;
        if (!stamp(watcher->applied.settings_file, after) || !(after == current))
        {
            watcher->pending = true;
            watcher->stable_since = now;
            watcher->observed = after;
            return;
        }

        const auto& next = parsed.graphics;
        auto& previous = watcher->applied;
        if (next.graphics_upgrades != previous.graphics_upgrades)
            SDL_SetBooleanProperty(props, "sgt.graphics_upgrades", next.graphics_upgrades);
        if (next.vsync != previous.vsync && !SDL_SetRenderVSync(renderer, next.vsync ? 1 : 0))
            throw std::runtime_error(SDL_GetError());
        if (next.race_frame_limit != previous.race_frame_limit &&
            !SDL_SetNumberProperty(props, "sgt.race_frame_limit", next.race_frame_limit))
            throw std::runtime_error(SDL_GetError());
        if (next.high_quality_fonts != previous.high_quality_fonts)
        {
            if (!SDL_SetBooleanProperty(props, "sgt.high_quality_fonts", next.high_quality_fonts))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: HD fonts updated.");
        }
        if (next.widescreen != previous.widescreen || next.ultrawide != previous.ultrawide)
        {
            if (!apply_aspect_ratio(renderer, SDL_GetRenderWindow(renderer), next.widescreen, next.ultrawide, true))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: aspect ratio updated.");
        }
        if (next.window_mode != previous.window_mode)
        {
            SDL_Window* window = SDL_GetRenderWindow(renderer);
            if (!apply_window_mode(window, next.window_mode))
                throw std::runtime_error(SDL_GetError());
            SDL_SetStringProperty(props, "sgt.window_mode", next.window_mode.c_str());
            if (next.window_mode == "windowed")
                apply_aspect_ratio(renderer, window, next.widescreen, next.ultrawide, true);
            std::printf("Settings: display mode updated (%s).\n", next.window_mode.c_str());
        }
        const bool restart =
            next.backend != previous.backend || next.hdr != previous.hdr ||
            next.resolution_multiplier != previous.resolution_multiplier ||
            next.mirror_resolution_multiplier != previous.mirror_resolution_multiplier ||
            next.dlss_enabled != previous.dlss_enabled || next.dlss_mode != previous.dlss_mode ||
            next.upscaler != previous.upscaler || next.fsr_mode != previous.fsr_mode ||
            next.xess_mode != previous.xess_mode || next.upscaler_mode != previous.upscaler_mode ||
            next.frame_generation != previous.frame_generation;
        if (restart)
            std::puts("Settings: backend, HDR, resolution, temporal upscalers and frame generation apply after restarting the game.");
        if (next.fxaa != previous.fxaa || next.anisotropic_filtering != previous.anisotropic_filtering ||
            next.gran_turismo_7_tonemapping != previous.gran_turismo_7_tonemapping ||
            next.motion_blur != previous.motion_blur || next.depth_of_field != previous.depth_of_field || next.hd_textures != previous.hd_textures || next.pbr != previous.pbr ||
            next.gtao != previous.gtao || next.shadows != previous.shadows ||
            next.ssr != previous.ssr || next.track_lighting != previous.track_lighting ||
            next.headlight_illumination != previous.headlight_illumination ||
            next.dynamic_reflections != previous.dynamic_reflections ||
            next.auto_exposure != previous.auto_exposure ||
            next.fidelityfx_cas != previous.fidelityfx_cas || next.ssgi != previous.ssgi ||
            next.path_traced_gi != previous.path_traced_gi ||
            next.bloom != previous.bloom ||
            next.volumetric_lighting != previous.volumetric_lighting)
        {
            // Every scene owns resident effect resources; switches only choose passes.
            if (!SDL_SetBooleanProperty(props, "sgt.fxaa", next.fxaa) ||
                !SDL_SetBooleanProperty(props, "sgt.anisotropic_filtering", next.anisotropic_filtering) ||
                !SDL_SetBooleanProperty(props, "sgt.gran_turismo_7_tonemapping", next.gran_turismo_7_tonemapping) ||
                !SDL_SetBooleanProperty(props, "sgt.motion_blur", next.motion_blur) ||
                !SDL_SetBooleanProperty(props, "sgt.depth_of_field", next.depth_of_field) ||
                !SDL_SetBooleanProperty(props, "sgt.hd_textures", next.hd_textures) ||
                !apply_lighting_switches(renderer, next))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: effect switches updated without rebuilding GPU resources.");
        }
        if (next.gameplay.ai_difficulty != previous.gameplay.ai_difficulty)
        {
            if (!SDL_SetNumberProperty(props, "sgt.ai_difficulty", next.gameplay.ai_difficulty))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: opponent difficulty updated.");
        }
        if (next.gameplay.race_extra_laps != previous.gameplay.race_extra_laps)
        {
            if (!SDL_SetNumberProperty(props, "sgt.race_extra_laps", next.gameplay.race_extra_laps))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: extra race laps updated.");
        }
        if (next.gameplay.camera_fov != previous.gameplay.camera_fov ||
            next.gameplay.camera_speed_fov != previous.gameplay.camera_speed_fov ||
            next.gameplay.camera_chase_distance != previous.gameplay.camera_chase_distance ||
            next.gameplay.camera_chase_height != previous.gameplay.camera_chase_height ||
            next.gameplay.camera_chase_stiffness != previous.gameplay.camera_chase_stiffness ||
            next.gameplay.camera_look_to_apex != previous.gameplay.camera_look_to_apex)
        {
            if (!apply_camera_tuning(props, next.gameplay))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: camera tuning updated.");
        }
        if (next.gameplay.goods_preview_360_rotation !=
                previous.gameplay.goods_preview_360_rotation ||
            next.gameplay.driving_camera_orbit != previous.gameplay.driving_camera_orbit ||
            next.gameplay.ps5_haptics != previous.gameplay.ps5_haptics ||
            next.gameplay.car_shop_turntable != previous.gameplay.car_shop_turntable ||
            next.gameplay.hide_car_scene_ui_on_idle !=
                previous.gameplay.hide_car_scene_ui_on_idle ||
            next.gameplay.enable_unused_cars != previous.gameplay.enable_unused_cars ||
            next.gameplay.enable_online_prize_cars != previous.gameplay.enable_online_prize_cars ||
            next.gameplay.enable_online_upgrade_parts !=
                previous.gameplay.enable_online_upgrade_parts)
        {
            if (!SDL_SetBooleanProperty(props, "sgt.goods_preview_360_rotation",
                                        next.gameplay.goods_preview_360_rotation) ||
                !SDL_SetBooleanProperty(props, "sgt.driving_camera_orbit",
                                        next.gameplay.driving_camera_orbit) ||
                !SDL_SetBooleanProperty(props, "sgt.ps5_haptics", next.gameplay.ps5_haptics) ||
                !SDL_SetBooleanProperty(props, "sgt.car_shop_turntable",
                                        next.gameplay.car_shop_turntable) ||
                !SDL_SetBooleanProperty(props, "sgt.hide_car_scene_ui_on_idle",
                                        next.gameplay.hide_car_scene_ui_on_idle) ||
                !SDL_SetBooleanProperty(props, "sgt.enable_unused_cars",
                                        next.gameplay.enable_unused_cars) ||
                !SDL_SetBooleanProperty(props, "sgt.enable_online_prize_cars",
                                        next.gameplay.enable_online_prize_cars) ||
                !SDL_SetBooleanProperty(props, "sgt.enable_online_upgrade_parts",
                                        next.gameplay.enable_online_upgrade_parts))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: quality of life improvements updated.");
        }
        if (!apply_qol(props, next.gameplay))
            throw std::runtime_error(SDL_GetError());
        if (next.gameplay.randomize_prize_cars != previous.gameplay.randomize_prize_cars ||
            next.gameplay.randomize_career_rivals != previous.gameplay.randomize_career_rivals ||
            next.gameplay.random_starter_car != previous.gameplay.random_starter_car ||
            next.gameplay.starting_cash != previous.gameplay.starting_cash ||
            next.gameplay.career_grid_size != previous.gameplay.career_grid_size ||
            next.gameplay.career_prize_multiplier != previous.gameplay.career_prize_multiplier ||
            next.gameplay.randomizer_seed != previous.gameplay.randomizer_seed)
        {
            if (!apply_randomizer_settings(props, next.gameplay))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: career randomizer updated.");
        }
        if (next.gameplay.speedometer_mph != previous.gameplay.speedometer_mph)
        {
            std::printf("Settings: speedometer units updated (%s).\n", next.gameplay.speedometer_mph ? "MPH" : "km/h");
        }
        apply_wheel_settings(next.wheel);
        previous = next;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "Settings reload rejected; keeping current rendering: %s\n",
                     error.what());
    }
}

PcSettings load_pc_settings(const std::filesystem::path& path, bool required, bool migrate)
{
    if (!std::filesystem::exists(path) && !required)
    {
        std::ofstream defaults(path);
        if (!(defaults << settings_defaults))
            throw std::runtime_error(
                "Cannot create settings.ini beside the executable; game folder must be writable");
        std::printf("Created settings.ini beside the executable.\n");
        defaults.close();
        return load_pc_settings(path, true);
    }

    std::ifstream file(path);
    if (!file)
        throw std::runtime_error("Cannot read settings: " + path.u8string());
    auto result = parse_pc_settings(file, path, migrate);
    file.close();
    if (migrate)
        migrate_settings_file(path, result);
    return result;
}

PcSettings parse_pc_settings(std::istream& file, const std::filesystem::path& path, bool migrate)
{
    PcSettings result;
    result.graphics.settings_file = std::filesystem::absolute(path).lexically_normal();
    auto base = path.filename() == "launcher.ini" ? std::filesystem::absolute(path).parent_path().parent_path()
                                                        : std::filesystem::absolute(path).parent_path();
    if (base.filename() == "cache") base = base.parent_path();
    result.iso = base / "sega_gt_online.iso";
    std::string line, section;
    unsigned number = 0;
    bool seen = false, seen_multiplier = false, seen_skip = false, seen_iso = false,
         seen_quality_of_life = false, seen_goods_rotation = false, seen_camera_orbit = false,
         seen_ai_difficulty = false;
    int aspect_ratio = -1, ps5_controller = -1;
    std::set<std::string> seen_flags;

    while (std::getline(file, line))
    {
        ++number;
        if (number == 1 && line.compare(0, 3, "\xef\xbb\xbf") == 0)
            line.erase(0, 3);
        line = trim(line.substr(0, line.find_first_of(";#")));
        if (line.empty())
            continue;
        auto fail = [&](const std::string& message)
        {
            throw std::runtime_error(path.u8string() + ":" + std::to_string(number) + ": " +
                                     message);
        };
        if (line.front() == '[' && line.back() == ']')
        {
            section = lower(trim(line.substr(1, line.size() - 2)));
            if (section != "files" && section != "graphics" && section != "startup" &&
                section != "game" && section != "dlss" && section != "anti_aliasing" &&
                section != "wheel")
                fail("Unknown section [" + section + "]");
            continue;
        }

        const auto equal = line.find('=');
        if (equal == std::string::npos)
            fail("Expected key = value");
        auto key = lower(trim(line.substr(0, equal)));
        const auto raw_value = trim(line.substr(equal + 1)), value = lower(raw_value);
        if (section == "game" && (key == "online_directory" || key == "online_directory_key"))
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate " + key);
            if (raw_value.size() > (key == "online_directory" ? 512u : 128u))
                fail("Online directory setting is too long");
            (key == "online_directory" ? result.online_directory : result.online_directory_key) = raw_value;
            continue;
        }
        if (section == "game" && key == "system_link_peer")
        {
            if (!seen_flags.insert(key).second) fail("Duplicate " + key);
            result.system_link_peer = raw_value;
            continue;
        }
        if (section == "game" && key == "language")
        {
            if (!seen_flags.insert(key).second) fail("Duplicate " + key);
            const auto found = std::find(xbox_languages.begin(), xbox_languages.end(), value);
            if (found == xbox_languages.end()) fail("Unknown Xbox language: " + value);
            result.console_language = unsigned(found - xbox_languages.begin()) + 1;
            continue;
        }
        if (section == "game" && key == "online_name")
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate " + key);
            if (raw_value.empty() || raw_value.size() > 16 ||
                std::any_of(raw_value.begin(), raw_value.end(),
                            [](unsigned char c)
                            {
                                return !std::isalnum(c) && c != ' ' && c != '-' && c != '_';
                            }))
                fail("online_name must be 1 to 16 letters, digits, spaces, - or _");
            result.online_name = raw_value;
            continue;
        }
        if (section == "game" && key == "randomize_prize_cars")
        {
            if (!seen_flags.insert("game.randomize_prize_cars").second)
                fail("Duplicate randomize_prize_cars");
            if (value != "off" && value != "shuffle" && value != "any")
                fail("randomize_prize_cars must be off, shuffle or any");
            result.graphics.gameplay.randomize_prize_cars = value;
            continue;
        }
        if (section == "game" && key == "randomize_career_rivals")
        {
            if (!seen_flags.insert("game.randomize_career_rivals").second)
                fail("Duplicate randomize_career_rivals");
            if (value != "off" && value != "class" && value != "any")
                fail("randomize_career_rivals must be off, class or any");
            result.graphics.gameplay.randomize_career_rivals = value;
            continue;
        }
        if (section == "game" && key == "random_starter_car")
        {
            if (!seen_flags.insert("game.random_starter_car").second)
                fail("Duplicate random_starter_car");
            if (value != "off" && value != "starter" && value != "any")
                fail("random_starter_car must be off, starter or any");
            result.graphics.gameplay.random_starter_car = value;
            continue;
        }
        if (section == "game" && key == "starting_cash")
        {
            if (!seen_flags.insert("game.starting_cash").second)
                fail("Duplicate starting_cash");
            if (value != "13000" && value != "25000" && value != "50000" &&
                value != "100000" && value != "250000" && value != "1000000")
                fail("starting_cash must be 13000, 25000, 50000, 100000, 250000 or 1000000");
            result.graphics.gameplay.starting_cash = std::stoi(value);
            continue;
        }
        if (section == "game" && key == "career_grid_size")
        {
            if (!seen_flags.insert("game.career_grid_size").second)
                fail("Duplicate career_grid_size");
            if (value != "6" && value != "8" && value != "10" &&
                value != "12" && value != "14" && value != "16")
                fail("career_grid_size must be 6, 8, 10, 12, 14 or 16");
            result.graphics.gameplay.career_grid_size = std::stoi(value);
            continue;
        }
        if (section == "game" && key == "career_prize_multiplier")
        {
            if (!seen_flags.insert("game.career_prize_multiplier").second)
                fail("Duplicate career_prize_multiplier");
            if (value != "1x" && value != "1.5x" && value != "2x" &&
                value != "2.5x" && value != "3x")
                fail("career_prize_multiplier must be 1x, 1.5x, 2x, 2.5x or 3x");
            result.graphics.gameplay.career_prize_multiplier = value;
            continue;
        }
        if (section == "game" && key == "randomizer_seed")
        {
            if (!seen_flags.insert("game.randomizer_seed").second)
                fail("Duplicate randomizer_seed");
            if (raw_value.size() > 16 ||
                std::any_of(raw_value.begin(), raw_value.end(),
                            [](unsigned char c)
                            {
                                return !std::isalnum(c) && c != ' ' && c != '-' && c != '_';
                            }))
                fail("randomizer_seed must be up to 16 letters, digits, spaces, - or _");
            result.graphics.gameplay.randomizer_seed = raw_value;
            continue;
        }
        if (section == "game" && key == "aspect_ratio")
        {
            if (aspect_ratio >= 0)
                fail("Duplicate aspect_ratio");
            if (value != "0" && value != "1" && value != "2")
                fail("aspect_ratio must be 0 (4:3), 1 (16:9) or 2 (21:9)");
            aspect_ratio = value[0] - '0';
            continue;
        }
        if (section == "game" && key == "ps5_controller")
        {
            if (ps5_controller >= 0)
                fail("Duplicate ps5_controller");
            ps5_controller = parse_boolean(key, value, fail);
            continue;
        }
        // Legacy boolean; aspect_ratio replaces it and takes precedence.
        if (section == "game" && key == "ultrawide")
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate ultrawide");
            result.graphics.ultrawide = parse_boolean(key, value, fail);
            continue;
        }
        if (section == "wheel")
        {
            if (!seen_flags.insert("wheel." + key).second)
                fail("Duplicate wheel " + key);
            try
            {
                parse_wheel_setting(result.graphics.wheel, key, raw_value);
            }
            catch (const std::exception& error)
            {
                fail(error.what());
            }
            continue;
        }
        if (section == "graphics" && key == "inferred_pbr_materials")
        {
            parse_boolean(key, value, fail);
            continue; // Accept legacy field; pbr owns inferred materials.
        }
        if (section == "game" && key == "garage_idle_hide_ui")
            key = "hide_car_scene_ui_on_idle"; // Accept settings written before the rename.
        if (section == "game" && key == "automatic_controller_prompts")
            key = "ps5_controller_prompts";
        if (section == "game")
        {
            bool handled = false;
            for (const auto& flag : qol_flags)
                if (key == flag.key)
                {
                    if (!seen_flags.insert("game." + key).second)
                        fail("Duplicate " + key);
                    result.graphics.gameplay.*flag.member = parse_boolean(key, value, fail);
                    handled = true;
                    break;
                }
            if (handled)
                continue;
        }
        if (section == "game" && key == "high_quality_fonts")
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate " + key);
            result.graphics.high_quality_fonts = parse_boolean(key, value, fail);
            continue;
        }
        // Retired option: runtime AI UI upscaler replaced by pre-authored HD texture packs.
        if (section == "game" && key == "high_quality_ui")
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate " + key);
            (void)parse_boolean(key, value, fail);
            continue;
        }
        // Retired option: menus always use the original presentation.
        if ((section == "game" || section == "graphics") &&
            (key == "minimal_ui" || key == "modern_ui"))
        {
            if (!seen_flags.insert("minimal_ui").second)
                fail("Duplicate minimal_ui");
            (void)parse_boolean(key, value, fail);
            continue;
        }
        // Legacy boolean, also accepted in the old graphics location; aspect_ratio replaces it.
        if ((section == "game" || section == "graphics") && key == "widescreen")
        {
            if (!seen_flags.insert("widescreen").second)
                fail("Duplicate widescreen");
            result.graphics.widescreen = parse_boolean(key, value, fail);
            continue;
        }
        // Retired options remain readable and are omitted during settings migration.
        if (section == "graphics" &&
            (key == "temporal_refinement" || key == "geometry_reflections" ||
             key == "geometry_indirect_lighting"))
        {
            parse_boolean(key, value, fail);
            continue;
        }
        if ((section == "graphics" || section == "anti_aliasing") && key == "upscaler")
        {
            if (!seen_flags.insert("upscaler").second)
                fail("Duplicate upscaler");
            if (value != "auto" && value != "off" && value != "dlss" && value != "fsr" &&
                value != "xess")
                fail("upscaler must be auto, off, dlss, fsr or xess");
            result.graphics.upscaler = value;
            continue;
        }
        if ((section == "graphics" || section == "anti_aliasing" || section == "dlss") &&
            (key == "upscaler_mode" || key == "mode" || key == "dlss_mode" || key == "fsr_mode" ||
             key == "xess_mode"))
        {
            const auto mode_key =
                key == "mode" ? (section == "graphics" ? "upscaler_mode" : "dlss_mode") : key;
            if (!seen_flags.insert(mode_key).second)
                fail("Duplicate " + key);
            if (value != "quality" && value != "balanced" && value != "performance" &&
                value != "ultra_performance" && value != "native" && value != "dlaa")
                fail(key + " must be quality, balanced, performance, ultra_performance or native");
            if (mode_key == "upscaler_mode")
                result.graphics.upscaler_mode = value == "dlaa" ? "native" : value;
            else if (key == "fsr_mode")
                result.graphics.fsr_mode = value;
            else if (key == "xess_mode")
                result.graphics.xess_mode = value;
            else
                result.graphics.dlss_mode = value;
            continue;
        }
        if ((section == "graphics" || section == "anti_aliasing" || section == "dlss") &&
            (key == "dlss" || key == "enabled"))
        {
            if (!seen_flags.insert("dlss.enabled").second)
                fail("Duplicate DLSS enabled");
            result.graphics.dlss_enabled = parse_boolean(key, value, fail);
            continue;
        }
        if ((section == "game" || section == "startup") && key == "skip_intro")
        {
            if (seen_skip)
                fail("Duplicate skip_intro");
            seen_skip = true;
            result.skip_intro = parse_boolean(key, value, fail);
            continue;
        }
        if (section == "game" || section == "files")
        {
            if (section == "game" && key == "developer_cheats")
            {
                if (!seen_flags.insert("game.developer_cheats").second)
                    fail("Duplicate developer_cheats");
                result.developer_cheats = parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" && key == "ai_upscaled_ui")
            {
                if (!seen_flags.insert("game.ai_upscaled_ui").second)
                    fail("Duplicate ai_upscaled_ui");
                (void)parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" &&
                (key == "realistic_car_physics" || key == "better_car_simulation"))
            {
                continue;
            }
            if (section == "game" && key == "enable_unused_cars")
            {
                if (!seen_flags.insert("game.enable_unused_cars").second)
                    fail("Duplicate enable_unused_cars");
                result.graphics.gameplay.enable_unused_cars = parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" && key == "enable_online_prize_cars")
            {
                if (!seen_flags.insert("game.enable_online_prize_cars").second)
                    fail("Duplicate enable_online_prize_cars");
                result.graphics.gameplay.enable_online_prize_cars =
                    parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" && key == "enable_online_upgrade_parts")
            {
                if (!seen_flags.insert("game.enable_online_upgrade_parts").second)
                    fail("Duplicate enable_online_upgrade_parts");
                result.graphics.gameplay.enable_online_upgrade_parts =
                    parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" && key == "hide_car_scene_ui_on_idle")
            {
                if (!seen_flags.insert("game.hide_car_scene_ui_on_idle").second)
                    fail("Duplicate hide_car_scene_ui_on_idle");
                result.graphics.gameplay.hide_car_scene_ui_on_idle =
                    parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" && key == "car_shop_turntable")
            {
                if (!seen_flags.insert("game.car_shop_turntable").second)
                    fail("Duplicate car_shop_turntable");
                result.graphics.gameplay.car_shop_turntable = parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" && key == "remove_car_shop_shadow")
            {
                if (!seen_flags.insert("game.remove_car_shop_shadow").second)
                    fail("Duplicate remove_car_shop_shadow");
                // Retired option: authored shadow overlays now follow dynamic shadows.
                (void)parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" && key == "widescreen_ui_layout")
            {
                if (!seen_flags.insert("game.widescreen_ui_layout").second)
                    fail("Duplicate widescreen_ui_layout");
                // Retired key: the UI layout follows widescreen automatically.
                (void)parse_boolean(key, value, fail);
                continue;
            }
            // Legacy boolean; ps5_controller replaces it together with ps5_controller_prompts.
            if (section == "game" && key == "ps5_haptics")
            {
                if (!seen_flags.insert("game.ps5_haptics").second)
                    fail("Duplicate ps5_haptics");
                result.graphics.gameplay.ps5_haptics = parse_boolean(key, value, fail);
                continue;
            }
            if (section == "game" && key == "ai_difficulty")
            {
                if (seen_ai_difficulty)
                    fail("Duplicate ai_difficulty");
                seen_ai_difficulty = true;
                if (value == "auto")
                    result.graphics.gameplay.ai_difficulty = -1;
                else if (value.size() == 1 && value[0] >= '1' && value[0] <= '5')
                    result.graphics.gameplay.ai_difficulty = value[0] - '1';
                else
                    fail("ai_difficulty must be auto or an integer from 1 to 5");
                continue;
            }
            if (section == "game" && key == "race_extra_laps")
            {
                if (!seen_flags.insert("game.race_extra_laps").second)
                    fail("Duplicate race_extra_laps");
                const bool digits = !value.empty() && std::all_of(value.begin(), value.end(),
                    [](unsigned char ch) { return ch >= '0' && ch <= '9'; });
                unsigned parsed_laps = 0;
                if (!digits || value.size() > 2 || (parsed_laps = unsigned(std::stoi(value))) > 20u)
                    fail("race_extra_laps must be an integer from 0 to 20");
                result.graphics.gameplay.race_extra_laps = int(parsed_laps);
                continue;
            }
            if (section == "game" && (key == "camera_fov" || key == "camera_speed_fov" ||
                                      key == "camera_chase_stiffness" || key == "camera_look_to_apex"))
            {
                if (!seen_flags.insert("game." + key).second)
                    fail("Duplicate " + key);
                const bool digits = !value.empty() && std::all_of(value.begin(), value.end(),
                    [](unsigned char ch) { return ch >= '0' && ch <= '9'; });
                const int min_val = key == "camera_fov" ? 40 : 0;
                const int max_val = key == "camera_fov" ? 85
                                    : key == "camera_chase_stiffness" ? 10
                                                                      : 15;
                int parsed = -1;
                if (!digits || value.size() > 3 || (parsed = std::stoi(value)) < min_val || parsed > max_val)
                    fail(key + " must be an integer from " + std::to_string(min_val) + " to " + std::to_string(max_val));
                if (key == "camera_fov")
                    result.graphics.gameplay.camera_fov = parsed;
                else if (key == "camera_speed_fov")
                    result.graphics.gameplay.camera_speed_fov = parsed;
                else if (key == "camera_chase_stiffness")
                    result.graphics.gameplay.camera_chase_stiffness = parsed;
                else
                    result.graphics.gameplay.camera_look_to_apex = parsed;
                continue;
            }
            if (section == "game" && (key == "camera_chase_distance" || key == "camera_chase_height"))
            {
                if (!seen_flags.insert("game." + key).second)
                    fail("Duplicate " + key);
                const float min_val = key == "camera_chase_distance" ? -2.0f : -0.4f;
                const float max_val = key == "camera_chase_distance" ? 3.0f : 1.2f;
                float parsed = 0.f;
                size_t end = 0;
                try
                {
                    parsed = std::stof(value, &end);
                }
                catch (...)
                {
                    fail("Invalid " + key);
                }
                if (end != value.size() || !std::isfinite(parsed) ||
                    parsed < min_val - 0.001f || parsed > max_val + 0.001f)
                    fail(key + " out of range");
                parsed = std::clamp(parsed, min_val, max_val);
                if (std::abs(parsed) < 0.0005f)
                    parsed = 0.f;
                if (key == "camera_chase_distance")
                    result.graphics.gameplay.camera_chase_distance = parsed;
                else
                    result.graphics.gameplay.camera_chase_height = parsed;
                continue;
            }
            if (section == "game" && key == "extra_rival_braking")
            {
                if (!seen_flags.insert("game.extra_rival_braking").second)
                    fail("Duplicate extra_rival_braking");
                // Retired option: standard rivals always use the recovered controller's pedals.
                (void)parse_boolean(key, value, fail);
                continue;
            }
            if (key == "driving_camera_orbit")
            {
                if (seen_camera_orbit)
                    fail("Duplicate driving_camera_orbit");
                seen_camera_orbit = true;
                result.graphics.gameplay.driving_camera_orbit = parse_boolean(key, value, fail);
                continue;
            }
            if (key == "goods_preview_360_rotation")
            {
                if (seen_goods_rotation)
                    fail("Duplicate goods_preview_360_rotation");
                seen_goods_rotation = true;
                result.graphics.gameplay.goods_preview_360_rotation =
                    parse_boolean(key, value, fail);
                continue;
            }
            if (key == "quality_of_life_improvements")
            {
                if (seen_quality_of_life)
                    fail("Duplicate quality_of_life_improvements");
                seen_quality_of_life = true;
                // Accept retired keys in older files; migration removes this
                // master switch while preserving each individual preference.
                parse_boolean(key, value, fail);
                continue;
            }
            if (key != "iso")
                fail("Unknown game setting: " + key);
            if (seen_iso)
                fail("Duplicate iso");
            seen_iso = true;
            if (raw_value.empty())
                fail("iso must contain a path");
            result.iso = std::filesystem::u8path(raw_value);
            if (result.iso.is_relative())
                result.iso = base / result.iso;
            result.iso = result.iso.lexically_normal();
            continue;
        }
        if (section == "startup")
        {
            fail("Unknown startup setting: " + key);
        }
        if (section != "graphics" && !(section == "anti_aliasing" && key == "fxaa"))
            fail("Setting outside [graphics]: " + key);
        // Old tuning is retired; engine defaults now apply to the entire lighting preset.
        if (key == "modern_lighting" || key == "texture_delighting" || retired_lighting_option(key))
            continue;

        bool matched_flag = false;
        // Legacy settings: filtering follows shadows; material refinements follow PBR; FXAA is retired.
        if (key == "fxaa" || key == "soft_shadows" || key == "material_detail" || key == "specular_antialiasing" ||
            key == "ggx_multiscattering" || key == "environment_lighting" ||
            key == "reflection_parallax" || key == "histogram_exposure" || key == "temporal_gtao" ||
            key == "headlight_projector" || key == "headlight_shadows" ||
            key == "distributed_reflection_filtering" || key == "screen_space_shadows")
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate " + key);
            (void)parse_boolean(key, value, fail);
            continue;
        }
        for (const auto& option : graphics_flags)
        {
            // Accept the old race-only name once and migrate it to the general setting.
            if (key != option.key &&
                !(key == "sun_shadows" && std::string(option.key) == "shadows"))
                continue;
            if (!seen_flags.insert(option.key).second)
                fail("Duplicate " + key);
            result.graphics.*option.member = parse_boolean(key, value, fail);
            matched_flag = true;
            break;
        }
        if (matched_flag)
            continue;

        if (key == "window_mode")
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate " + key);
            if (value != "windowed" && value != "borderless" && value != "fullscreen")
                fail("window_mode must be windowed, borderless or fullscreen");
            result.graphics.window_mode = value;
            continue;
        }
        if (key == "race_frame_limit")
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate " + key);
            if (value.empty() || value.size() > 4 ||
                value.find_first_not_of("0123456789") != std::string::npos)
                fail("race_frame_limit must be 0 (uncapped) or 30 to 1000");
            const unsigned limit = unsigned(std::stoul(value));
            if (limit != 0 && (limit < 30 || limit > 1000))
                fail("race_frame_limit must be 0 (uncapped) or 30 to 1000");
            result.graphics.race_frame_limit = limit;
            continue;
        }
        if (key == "mirror_resolution_multiplier")
        {
            if (!seen_flags.insert(key).second)
                fail("Duplicate " + key);
            if (value != "1" && value != "2" && value != "4" && value != "8")
                fail("mirror_resolution_multiplier must be 1, 2, 4 or 8");
            result.graphics.mirror_resolution_multiplier = unsigned(value[0] - '0');
            continue;
        }
        if (key == "resolution_multiplier")
        {
            if (seen_multiplier)
                fail("Duplicate resolution_multiplier");
            seen_multiplier = true;
            try
            {
                result.graphics.resolution_multiplier = parse_resolution_multiplier(value);
                render_resolution(result.graphics.resolution_multiplier);
            }
            catch (const std::exception& error)
            {
                fail(error.what());
            }
            continue;
        }
        if (key != "backend")
            fail("Unknown setting: " + key);
        if (seen)
            fail("Duplicate graphics backend");
        seen = true;
        if (value != "direct3d12" && value != "vulkan" && value != "auto")
            fail("backend must be direct3d12, vulkan or auto");
        result.graphics.backend = value;
    }
    if (aspect_ratio >= 0)
    {
        result.graphics.widescreen = aspect_ratio == 1;
        result.graphics.ultrawide = aspect_ratio == 2;
    }
    if (ps5_controller >= 0)
        result.graphics.gameplay.ps5_haptics = result.graphics.gameplay.ps5_controller_prompts =
            ps5_controller == 1;
    // Merged controls drive their grouped passes unless a legacy file sets a sub-key explicitly.
    result.graphics.fxaa = false;
    if (!seen_flags.count("screen_space_lighting") && (seen_flags.count("gtao") || seen_flags.count("ssgi")))
        result.graphics.screen_space_lighting = result.graphics.gtao || result.graphics.ssgi;
    if (!seen_flags.count("gtao"))
        result.graphics.gtao = result.graphics.screen_space_lighting;
    if (!seen_flags.count("ssgi"))
        result.graphics.ssgi = result.graphics.screen_space_lighting;
    if (!seen_flags.count("track_lighting"))
        result.graphics.track_lighting = result.graphics.pbr;
    if (!seen_flags.count("headlight_illumination"))
        result.graphics.headlight_illumination = result.graphics.pbr;
    if (result.graphics.path_traced_gi)
    {
        result.graphics.ssr = false;
        result.graphics.screen_space_lighting = false;
        result.graphics.gtao = false;
        result.graphics.ssgi = false;
    }
    if (!seen_flags.count("dynamic_reflections"))
        result.graphics.dynamic_reflections = result.graphics.ssr || result.graphics.path_traced_gi;
    if (!seen_flags.count("auto_exposure"))
        result.graphics.auto_exposure = result.graphics.gran_turismo_7_tonemapping;
    if (!seen_flags.count("game.car_shop_turntable"))
        result.graphics.gameplay.car_shop_turntable = result.graphics.gameplay.showroom_inspection_controls;
    if (!seen_flags.count("game.shop_car_comparison"))
        result.graphics.gameplay.shop_car_comparison = result.graphics.gameplay.showroom_inspection_controls;
    if (!seen_goods_rotation)
        result.graphics.gameplay.goods_preview_360_rotation = result.graphics.gameplay.showroom_inspection_controls;
    if (!seen_flags.count("game.remember_menu_selections"))
        result.graphics.gameplay.remember_menu_selections = result.graphics.gameplay.garage_sorting_favourites;
    if (!migrate && !seen)
        throw std::runtime_error("Incomplete settings edit: graphics backend is missing");
    if (!seen_flags.count("upscaler_mode"))
    {
        const auto& old_mode = result.graphics.upscaler == "fsr"    ? result.graphics.fsr_mode
                               : result.graphics.upscaler == "xess" ? result.graphics.xess_mode
                                                                    : result.graphics.dlss_mode;
        result.graphics.upscaler_mode = old_mode == "dlaa" ? "native" : old_mode;
    }
    if (result.graphics.upscaler == "auto" && !result.graphics.dlss_enabled)
        result.graphics.upscaler = "off";
    if (file.bad())
        throw std::runtime_error("Failed reading settings: " + path.u8string());
    std::printf("Graphics settings: %s; requested backend=%s, window_mode=%s, resolution multiplier=%u, "
                "anisotropic filtering=%s.\n",
                path.u8string().c_str(), result.graphics.backend.c_str(),
                result.graphics.window_mode.c_str(),
                result.graphics.resolution_multiplier,
                result.graphics.anisotropic_filtering ? "16x" : "off");

    std::printf("Presentation: %s.\n",
                result.graphics.ultrawide ? "21:9 ultrawide" : result.graphics.widescreen ? "16:9 widescreen" : "4:3 standard");
    std::printf("Lighting passes: pbr=%s, gtao=%s, screen_space_shadows=%s.\n",
                result.graphics.pbr ? "on" : "off", result.graphics.gtao ? "on" : "off",
                result.graphics.shadows ? "on" : "off");
    std::printf("Volumetric sunlight (races): %s.\n",
                result.graphics.volumetric_lighting ? "on" : "off");
    std::printf("Graphics quality: GT7 tone mapping=%s, material detail=%s, FidelityFX CAS=%s, "
                "temporal refinement=automatic.\n",
                result.graphics.gran_turismo_7_tonemapping ? "on" : "off",
                result.graphics.pbr ? "on" : "off", result.graphics.fidelityfx_cas ? "on" : "off");
    std::printf("Bloom: %s.\n", result.graphics.bloom ? "on" : "off");
    std::printf("HDR requested: %s.\n", result.graphics.hdr ? "true" : "false");
    std::printf("Temporal upscaler: %s; mode=%s; frame generation=%s.\n", result.graphics.upscaler.c_str(),
                result.graphics.upscaler_mode.c_str(), result.graphics.frame_generation ? "on" : "off");
    return result;
}

SDL_GPUDevice* GraphicsSettings::create_gpu() const
{
    auto* gpu = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_SPIRV, false,
                                    driver());
    if (!gpu)
        throw std::runtime_error("Cannot create GPU backend '" + backend +
                                 "' (settings.ini): " + SDL_GetError());
    return gpu;
}

SDL_Renderer* GraphicsSettings::create_renderer(SDL_Window* window) const
{
    const auto props = SDL_CreateProperties();
    if (!props)
        throw std::runtime_error(SDL_GetError());
    SDL_SetStringProperty(props, SDL_PROP_RENDERER_CREATE_NAME_STRING, "gpu");
    SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_PRESENT_VSYNC_NUMBER, vsync ? 1 : 0);
    SDL_SetPointerProperty(props, SDL_PROP_RENDERER_CREATE_WINDOW_POINTER, window);
    if (driver())
        SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, driver());
    const bool gpu_debug = SDL_getenv("SGT_GPU_DEBUG") != nullptr;
    if (gpu_debug)
    {
        SDL_SetLogPriority(SDL_LOG_CATEGORY_GPU, SDL_LOG_PRIORITY_VERBOSE);
        SDL_SetLogPriority(SDL_LOG_CATEGORY_RENDER, SDL_LOG_PRIORITY_VERBOSE);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, true);
    }
    SDL_SetBooleanProperty(props, SDL_PROP_RENDERER_CREATE_GPU_SHADERS_DXIL_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_RENDERER_CREATE_GPU_SHADERS_SPIRV_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN,
                           true); // Reserve sampler capability for live filtering changes.
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, true);
    SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER,
                          hdr ? SDL_COLORSPACE_SRGB_LINEAR : SDL_COLORSPACE_SRGB);
    const auto window_props = SDL_GetWindowProperties(window);
    std::printf(
        "Window display %u (%s): HDR=%s, white=%.2f, headroom=%.2f; SDL %d.\n",
        SDL_GetDisplayForWindow(window), SDL_GetDisplayName(SDL_GetDisplayForWindow(window)),
        SDL_GetBooleanProperty(window_props, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false) ? "on"
                                                                                         : "off",
        SDL_GetFloatProperty(window_props, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1),
        SDL_GetFloatProperty(window_props, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1),
        SDL_GetVersion());
#ifdef _WIN32
    const bool want_d3d12 = !driver() || std::strcmp(driver(), "direct3d12") == 0;
    if (want_d3d12)
    {
        enable_d3d12_dred();
    }
    if (frame_generation)
    {
        if (want_d3d12)
        {
            frame_generation::install_hooks();
        }
        else
        {
            std::printf("FSR 3.1 frame generation requires Direct3D 12; skipped on backend '%s'.\n", backend.c_str());
        }
    }
#endif
    auto* renderer = SDL_CreateRendererWithProperties(props);
    if (hdr && renderer)
    {
        auto* device = SDL_GetGPURendererDevice(renderer);
        if (!device || SDL_GetGPUSwapchainTextureFormat(device, window) !=
                           SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT)
        {
            SDL_DestroyRenderer(renderer);
            renderer = nullptr;
            SDL_SetError("16-bit floating-point swapchain unavailable");
        }
    }
    if (hdr && !renderer)
    {
        std::printf("HDR unavailable: %s. Using SDR on the requested backend.\n", SDL_GetError());
        SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER,
                              SDL_COLORSPACE_SRGB);
        renderer = SDL_CreateRendererWithProperties(props);
    }
    SDL_DestroyProperties(props);
    if (!renderer)
        throw std::runtime_error("Cannot create renderer backend '" + backend +
                                 "' (settings.ini): " + SDL_GetError());
    if (!SDL_SetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.race_frame_limit",
                               race_frame_limit) ||
        !SDL_SetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.resolution_multiplier",
                               resolution_multiplier) ||
        !SDL_SetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.mirror_resolution_multiplier",
                               mirror_resolution_multiplier) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.hd", xbox_hd) ||
        !apply_aspect_ratio(renderer, window, widescreen, ultrawide, ultrawide) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.anisotropic_filtering",
                                anisotropic_filtering))
    {
        const std::string message = SDL_GetError();
        SDL_DestroyRenderer(renderer);
        throw std::runtime_error("Cannot set renderer settings: " + message);
    }
    if (!apply_qol(SDL_GetRendererProperties(renderer), gameplay) ||
        !apply_camera_tuning(SDL_GetRendererProperties(renderer), gameplay) ||
        !SDL_SetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.ai_difficulty",
                               gameplay.ai_difficulty) ||
        !SDL_SetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.race_extra_laps",
                               gameplay.race_extra_laps) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer),
                                "sgt.goods_preview_360_rotation",
                                gameplay.goods_preview_360_rotation) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.driving_camera_orbit",
                                gameplay.driving_camera_orbit) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.ps5_haptics",
                                gameplay.ps5_haptics) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.car_shop_turntable",
                                gameplay.car_shop_turntable) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer),
                                "sgt.hide_car_scene_ui_on_idle",
                                gameplay.hide_car_scene_ui_on_idle) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.enable_unused_cars",
                                gameplay.enable_unused_cars) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer),
                                "sgt.enable_online_prize_cars",
                                gameplay.enable_online_prize_cars) ||
        !SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer),
                                "sgt.enable_online_upgrade_parts",
                                gameplay.enable_online_upgrade_parts) ||
        !apply_randomizer_settings(SDL_GetRendererProperties(renderer), gameplay))
    {
        const std::string message = SDL_GetError();
        SDL_DestroyRenderer(renderer);
        throw std::runtime_error("Cannot set gameplay preferences: " + message);
    }
    SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.fxaa", fxaa);
    SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.motion_blur", motion_blur);
    SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.depth_of_field", depth_of_field);
    SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.hd_textures", hd_textures);
    SDL_SetStringProperty(SDL_GetRendererProperties(renderer), "sgt.window_mode", window_mode.c_str());
    SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.dlss.enabled", dlss_enabled);
    SDL_SetStringProperty(SDL_GetRendererProperties(renderer), "sgt.upscaler", upscaler.c_str());
    SDL_SetStringProperty(SDL_GetRendererProperties(renderer), "sgt.fsr.mode",
                          upscaler_mode.c_str());
    SDL_SetStringProperty(SDL_GetRendererProperties(renderer), "sgt.xess.mode",
                          upscaler_mode.c_str());
    SDL_SetStringProperty(SDL_GetRendererProperties(renderer), "sgt.dlss.mode",
                          (upscaler_mode == "native" ? "dlaa" : upscaler_mode.c_str()));
    SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.frame_generation",
                           frame_generation && frame_generation::active());
    SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.gran_turismo_7_tonemapping",
                           gran_turismo_7_tonemapping);
    SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.graphics_upgrades",
                           graphics_upgrades);
    SDL_SetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.graphics_toggle_serial",
                          Sint64(graphics_toggle_serial));
    if (!apply_lighting_switches(renderer, *this) || !apply_occlusion_settings(renderer, occlusion))
    {
        const std::string message = SDL_GetError();
        SDL_DestroyRenderer(renderer);
        throw std::runtime_error("Cannot set material/AO settings: " + message);
    }

    const auto properties = SDL_GetRendererProperties(renderer);
    std::printf("Display output: %s; HDR output=%s; SDR white=%.2f, HDR headroom=%.2fx.\n",
                renderer_hdr(renderer) ? "linear scRGB / RGBA16F" : "sRGB / 8-bit",
                SDL_GetBooleanProperty(properties, SDL_PROP_RENDERER_HDR_ENABLED_BOOLEAN, false)
                    ? "enabled"
                    : "disabled",
                SDL_GetFloatProperty(properties, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1),
                SDL_GetFloatProperty(properties, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1));
    try
    {
        attach_settings_watcher(renderer, *this);
        apply_wheel_settings(wheel);
    }
    catch (...)
    {
        SDL_DestroyRenderer(renderer);
        throw;
    }

    if (auto* gpu_device = SDL_GetGPURendererDevice(renderer))
    {
        const char* active_driver = SDL_GetGPUDeviceDriver(gpu_device);
        char milestone[192]{};
        std::snprintf(milestone, sizeof(milestone),
                      "GPU ready: %s %dx (mirror %dx) hdr=%d upscaler=%s/%s fg=%d upgrades=%d",
                      active_driver ? active_driver : "unknown", resolution_multiplier,
                      mirror_resolution_multiplier, renderer_hdr(renderer) ? 1 : 0,
                      upscaler.c_str(), upscaler_mode.c_str(), frame_generation::active() ? 1 : 0,
                      graphics_upgrades ? 1 : 0);
        crash_context(milestone);
#ifdef _WIN32
        if (active_driver && std::strcmp(active_driver, "direct3d12") == 0)
        {
            using NativeDevice = void*(SDLCALL*)(SDL_GPUDevice*);
            if (auto* sdl_mod = GetModuleHandleW(L"SDL3.dll"))
            {
                auto get_device = reinterpret_cast<NativeDevice>(
                    GetProcAddress(sdl_mod, "SDL_SGT_GetD3D12Device_v1"));
                if (get_device)
                {
                    set_crash_d3d12_device(get_device(gpu_device));
                }
            }
        }
#endif
    }

    return renderer;
}

OcclusionSettings renderer_occlusion_settings(SDL_Renderer* renderer)
{
    OcclusionSettings settings;
    auto props = SDL_GetRendererProperties(renderer);

    for (const auto& option : float_options)
        settings.*option.member = SDL_GetFloatProperty(
            props, (std::string("sgt.") + option.key).c_str(), settings.*option.member);
    for (const auto& option : int_options)
        settings.*option.member = unsigned(SDL_GetNumberProperty(
            props, (std::string("sgt.") + option.key).c_str(), settings.*option.member));
    for (const auto& option : bool_options)
        settings.*option.member = SDL_GetBooleanProperty(
            props, (std::string("sgt.") + option.key).c_str(), settings.*option.member);
    return settings;
}

bool renderer_screen_space_shadows(SDL_Renderer* renderer)
{
    return renderer_shadows(renderer);
}

bool renderer_gtao(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           !renderer_path_traced_gi(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.gtao", false);
}

bool renderer_pbr(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.pbr", false);
}

bool renderer_ssr(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           !renderer_path_traced_gi(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.ssr", true);
}

bool renderer_gt7_tonemapping(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.gran_turismo_7_tonemapping", true);
}

bool renderer_track_lighting(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.track_lighting", true);
}

bool renderer_headlight_illumination(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.headlight_illumination",
                                  true);
}

bool renderer_headlight_shadows(SDL_Renderer* renderer)
{
    return renderer_headlight_illumination(renderer) && renderer_shadows(renderer);
}

bool renderer_dynamic_reflections(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.dynamic_reflections",
                                  true);
}

bool renderer_reflection_parallax(SDL_Renderer* renderer)
{
    return renderer_pbr(renderer);
}

bool renderer_environment_lighting(SDL_Renderer* renderer)
{
    return renderer_pbr(renderer);
}

bool renderer_auto_exposure(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.auto_exposure", true);
}

bool renderer_specular_antialiasing(SDL_Renderer* renderer)
{
    return renderer_pbr(renderer);
}

bool renderer_temporal_gtao(SDL_Renderer* renderer)
{
    return renderer_gtao(renderer);
}

bool renderer_material_detail(SDL_Renderer* renderer)
{
    return renderer_pbr(renderer);
}

bool renderer_cas(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.fidelityfx_cas", true);
}

bool renderer_bloom(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.bloom", true);
}

bool renderer_volumetric_lighting(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.volumetric_lighting",
                                  true);
}

bool renderer_ssgi(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           !renderer_path_traced_gi(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.ssgi", true);
}

bool renderer_path_traced_gi(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.path_traced_gi", false);
}

bool renderer_widescreen(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.widescreen", false);
}

bool renderer_hd(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.hd", false);
}

bool renderer_widescreen_ui_layout(SDL_Renderer* renderer)
{
    return renderer_widescreen(renderer) &&
           !SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.ui_original_layout",
                                   false);
}

float renderer_camera_aspect(SDL_Renderer* renderer)
{
    if (renderer_widescreen(renderer) &&
        SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.ultrawide", false))
        return SDL_GetFloatProperty(SDL_GetRendererProperties(renderer), "sgt.ultrawide_aspect", 21.f / 9.f);
    // 0x16b7a0 stores these original standard/anamorphic camera aspects.
    return renderer_widescreen(renderer) ? 16.f / 9.f : 4.f / 3.f;
}

bool renderer_shadows(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.shadows", true);
}

bool renderer_fxaa(SDL_Renderer*)
{
    return false;
}

unsigned renderer_race_frame_limit(SDL_Renderer* renderer)
{
    return unsigned(SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.race_frame_limit", 60));
}

bool renderer_motion_blur(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.motion_blur", true);
}

bool renderer_depth_of_field(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.depth_of_field", true);
}

bool renderer_hd_textures(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.hd_textures", true);
}

unsigned renderer_ai_skill(SDL_Renderer* renderer, unsigned event_skill)
{
    const auto selected =
        SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.ai_difficulty", -1);
    return selected < 0 ? std::min(event_skill, 4u) : unsigned(std::min(selected, Sint64(4)));
}

bool renderer_driving_camera_orbit(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.driving_camera_orbit",
                                  true);
}

int renderer_camera_fov(SDL_Renderer* renderer)
{
    return int(std::clamp(SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.camera_fov", 56),
                          Sint64(40), Sint64(85)));
}

int renderer_camera_speed_fov(SDL_Renderer* renderer)
{
    return int(std::clamp(SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.camera_speed_fov", 0),
                          Sint64(0), Sint64(15)));
}

float renderer_camera_chase_distance(SDL_Renderer* renderer)
{
    return std::clamp(SDL_GetFloatProperty(SDL_GetRendererProperties(renderer), "sgt.camera_chase_distance", 0.0f),
                      -2.0f, 3.0f);
}

float renderer_camera_chase_height(SDL_Renderer* renderer)
{
    return std::clamp(SDL_GetFloatProperty(SDL_GetRendererProperties(renderer), "sgt.camera_chase_height", 0.0f),
                      -0.4f, 1.2f);
}

int renderer_camera_chase_stiffness(SDL_Renderer* renderer)
{
    return int(std::clamp(SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.camera_chase_stiffness", 0),
                          Sint64(0), Sint64(10)));
}

int renderer_camera_look_to_apex(SDL_Renderer* renderer)
{
    return int(std::clamp(SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.camera_look_to_apex", 0),
                          Sint64(0), Sint64(15)));
}

bool renderer_ps5_haptics(SDL_Renderer* renderer)
{
    return renderer_qol(renderer, "modern_controls") &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.ps5_haptics", true);
}

bool renderer_qol(SDL_Renderer* renderer, const char* key)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  (std::string("sgt.") + key).c_str(), true);
}

bool renderer_car_shop_turntable(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.car_shop_turntable",
                                  false);
}

bool renderer_enable_unused_cars(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.enable_unused_cars",
                                  false);
}

bool renderer_enable_online_prize_cars(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.enable_online_prize_cars", true);
}

bool renderer_enable_online_upgrade_parts(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.enable_online_upgrade_parts", true);
}

bool renderer_unrestricted_upgrades(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.unrestricted_upgrades", false);
}

bool renderer_custom_paint_studio(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.custom_paint_studio", false);
}

bool renderer_all_cars_buyable(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.all_cars_buyable", false);
}

bool renderer_randomize_car_prices(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.randomize_car_prices", false);
}

std::string renderer_randomize_prize_cars(SDL_Renderer* renderer)
{
    const char* value = SDL_GetStringProperty(SDL_GetRendererProperties(renderer),
                                              "sgt.randomize_prize_cars", "off");
    return value ? std::string(value) : std::string("off");
}

std::string renderer_randomize_career_rivals(SDL_Renderer* renderer)
{
    const char* value = SDL_GetStringProperty(SDL_GetRendererProperties(renderer),
                                              "sgt.randomize_career_rivals", "off");
    return value ? std::string(value) : std::string("off");
}

std::string renderer_random_starter_car(SDL_Renderer* renderer)
{
    const char* value = SDL_GetStringProperty(SDL_GetRendererProperties(renderer),
                                              "sgt.random_starter_car", "off");
    return value ? std::string(value) : std::string("off");
}

int renderer_starting_cash(SDL_Renderer* renderer)
{
    return int(SDL_GetNumberProperty(SDL_GetRendererProperties(renderer),
                                     "sgt.starting_cash", 13000));
}

int renderer_career_grid_size(SDL_Renderer* renderer)
{
    return int(SDL_GetNumberProperty(SDL_GetRendererProperties(renderer),
                                     "sgt.career_grid_size", 6));
}

std::string renderer_career_prize_multiplier(SDL_Renderer* renderer)
{
    const char* value = SDL_GetStringProperty(SDL_GetRendererProperties(renderer),
                                              "sgt.career_prize_multiplier", "1x");
    return value ? std::string(value) : std::string("1x");
}

std::string renderer_randomizer_seed(SDL_Renderer* renderer)
{
    const char* value = SDL_GetStringProperty(SDL_GetRendererProperties(renderer),
                                              "sgt.randomizer_seed", "");
    return value ? std::string(value) : std::string();
}

bool renderer_speedometer_mph(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.speedometer_mph",
                                  false);
}

bool renderer_hide_car_scene_ui_on_idle(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.hide_car_scene_ui_on_idle", true);
}

bool renderer_goods_preview_360_rotation(SDL_Renderer* renderer)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer),
                                  "sgt.goods_preview_360_rotation", true);
}

bool renderer_hdr(SDL_Renderer* renderer)
{
    return SDL_GetNumberProperty(SDL_GetRendererProperties(renderer),
                                 SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER,
                                 SDL_COLORSPACE_SRGB) == SDL_COLORSPACE_SRGB_LINEAR;
}

void verify_hdr_output(SDL_Renderer* renderer)
{
    if (!renderer_hdr(renderer))
        return;
    const auto props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                          SDL_PIXELFORMAT_RGBA128_FLOAT);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, 4);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, 1);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER,
                          SDL_COLORSPACE_SRGB_LINEAR);
    SDL_SetFloatProperty(props, SDL_PROP_TEXTURE_CREATE_HDR_HEADROOM_FLOAT, 0);
    std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> texture(
        SDL_CreateTextureWithProperties(renderer, props), SDL_DestroyTexture);
    SDL_DestroyProperties(props);
    const float pixels[] = {.18f, .18f, .18f, 1, 1, 1, 1, 1, 4, 4, 4, 1, 0, 0, 0, 1};
    auto check = [](bool ok)
    {
        if (!ok)
            throw std::runtime_error(SDL_GetError());
    };
    check(texture != nullptr);
    check(SDL_UpdateTexture(texture.get(), nullptr, pixels, sizeof(pixels)));
    check(SDL_SetTextureScaleMode(texture.get(), SDL_SCALEMODE_NEAREST));
    const SDL_FRect dst{0, 0, 4, 1};
    check(SDL_RenderTexture(renderer, texture.get(), nullptr, &dst));
    const SDL_Rect rect{0, 0, 4, 1};
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> raw(
        SDL_RenderReadPixels(renderer, &rect), SDL_DestroySurface);
    check(raw != nullptr);
    if (raw->format != SDL_PIXELFORMAT_RGBA64_FLOAT)
        throw std::runtime_error("HDR readback is not RGBA16F");
    const auto* half = static_cast<const std::uint16_t*>(raw->pixels);
    const auto decode = [](std::uint16_t h)
    {
        const int exponent = (h >> 10) & 31;
        const float mantissa = float(h & 1023) / 1024.f;
        if (exponent == 31)
            return INFINITY;
        const float value =
            exponent ? std::ldexp(1.f + mantissa, exponent - 15) : std::ldexp(mantissa, -14);
        return h & 0x8000 ? -value : value;
    };
    const float white = SDL_GetFloatProperty(SDL_GetRendererProperties(renderer),
                                             SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1);
    for (unsigned i = 0; i < 3; ++i)
    {
        const float expected = pixels[i * 4] * white, actual = decode(half[i * 4]);
        if (!std::isfinite(actual) || std::abs(actual - expected) > .015f * std::max(1.f, expected))
            throw std::runtime_error(
                "HDR linear output clipped or applied an unexpected transfer function");
    }

    std::printf("HDR GPU VERIFIED: linear 0.18 / 1 / 4 -> %.3f / %.3f / %.3f scRGB, SDR white "
                "%.3f; highlights preserved.\n",
                decode(half[0]), decode(half[4]), decode(half[8]), white);
}

unsigned renderer_resolution_multiplier(SDL_Renderer* renderer)
{
    return unsigned(
        SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), "sgt.resolution_multiplier", 4));
}

bool renderer_anisotropic_filtering(SDL_Renderer* renderer)
{
    return renderer_graphics_upgrades(renderer) &&
           SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.anisotropic_filtering",
                                  true);
}
} // namespace sgt::host

namespace sgt::host
{
bool renderer_headlight_projector(SDL_Renderer* renderer)
{
    return renderer_headlight_illumination(renderer);
}

bool renderer_ggx_multiscattering(SDL_Renderer* renderer)
{
    return renderer_pbr(renderer);
}

bool renderer_histogram_exposure(SDL_Renderer* renderer)
{
    return renderer_auto_exposure(renderer);
}

bool renderer_distributed_reflection_filtering(SDL_Renderer* renderer)
{
    return renderer_dynamic_reflections(renderer);
}
} // namespace sgt::host

