#include "input/wheel_input.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <stdexcept>

namespace sgt::host
{
namespace
{
WheelSettings active_settings;
}

const WheelSettings& wheel_settings()
{
    return active_settings;
}

void apply_wheel_settings(const WheelSettings& settings)
{
    active_settings = settings;
}

std::string WheelBinding::encode() const
{
    if (index < 0 || device.empty())
        return "none";
    return device + "/" + (hat ? "hat" : "control") + "/" + std::to_string(index) + "/" +
           std::to_string(low) + "/" + std::to_string(high);
}

WheelBinding WheelBinding::decode(const std::string& source, bool axis)
{
    WheelBinding binding;
    if (source == "none")
        return binding;
    std::istringstream stream(source);
    std::array<std::string, 5> parts;
    for (auto& part : parts)
        if (!std::getline(stream, part, '/'))
            throw std::runtime_error("Invalid wheel binding");
    if (stream.peek() != EOF || parts[0].empty() || (parts[1] != "hat" && parts[1] != "control"))
        throw std::runtime_error("Invalid wheel binding");
    const auto integer = [](const std::string& text)
    {
        size_t end;
        int n = std::stoi(text, &end);
        if (end != text.size())
            throw std::runtime_error("Invalid wheel binding number");
        return n;
    };
    binding.device = parts[0];
    binding.hat = parts[1] == "hat";
    binding.index = integer(parts[2]);
    binding.low = integer(parts[3]);
    binding.high = integer(parts[4]);
    if (binding.index < 0 || binding.index > 255 || binding.low < -32768 || binding.low > 32767 ||
        binding.high < -32768 || binding.high > 32767 ||
        (axis && (binding.hat || std::abs(binding.high - binding.low) < 1024)) ||
        (!axis && binding.hat && (binding.low < 1 || binding.low > 15)))
        throw std::runtime_error("Invalid wheel calibration or control index");
    return binding;
}

void parse_wheel_setting(WheelSettings& settings, const std::string& key, const std::string& value)
{
    if (key == "enabled" || key == "force_feedback")
    {
        if (value != "true" && value != "false")
            throw std::runtime_error(key + " must be true or false");
        (key == "enabled" ? settings.enabled : settings.force_feedback) = value == "true";
        return;
    }
    float* number = key == "steering_deadzone"    ? &settings.deadzone
                    : key == "steering_linearity" ? &settings.linearity
                    : key == "feedback_gain"      ? &settings.feedback_gain
                                                  : nullptr;
    if (number)
    {
        size_t end;
        float v = std::stof(value, &end);
        const float minimum = key == "steering_linearity" ? .25f : 0.f;
        const float maximum = key == "steering_deadzone"    ? .25f
                              : key == "steering_linearity" ? 4.f
                                                            : 1.f;
        if (end != value.size() || !std::isfinite(v) || v < minimum || v > maximum)
            throw std::runtime_error("Invalid wheel " + key);
        *number = v;
        return;
    }
    for (unsigned i = 0; i < settings.axes.size(); ++i)
        if (key == wheel_axes[i])
        {
            settings.axes[i] = WheelBinding::decode(value, true);
            return;
        }
    for (unsigned i = 0; i < settings.buttons.size(); ++i)
        if (key == wheel_buttons[i])
        {
            settings.buttons[i] = WheelBinding::decode(value, false);
            return;
        }
    throw std::runtime_error("Unknown wheel setting: " + key);
}

float calibrated_wheel_axis(const WheelBinding& binding, int value, bool steering)
{
    if (binding.high == binding.low)
        return 0;
    const float v =
        std::clamp(float(value - binding.low) / float(binding.high - binding.low), 0.f, 1.f);
    return steering ? v * 2 - 1 : v;
}

void WheelInput::add(SDL_JoystickID id)
{
    for (const auto& device : devices_)
        if (SDL_GetJoystickID(device.joystick) == id)
            return;
    auto* joystick = SDL_OpenJoystick(id);
    if (!joystick)
        return;
    char guid[33];
    SDL_GUIDToString(SDL_GetJoystickGUID(joystick), guid, sizeof(guid));
    std::string base = guid;
    if (const char* serial = SDL_GetJoystickSerial(joystick))
    {
        base += ':';
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(serial); *p; ++p)
        {
            constexpr char hex[] = "0123456789abcdef";
            base += hex[*p >> 4];
            base += hex[*p & 15];
        }
    }
    unsigned instance = 0;
    std::string key;
    do
    {
        key = base + ':' + std::to_string(instance++);
    } while (std::any_of(devices_.begin(), devices_.end(),
                         [&](const Device& d)
                         {
                             return d.key == key;
                         }));
    const char* name = SDL_GetJoystickName(joystick);
    devices_.push_back({joystick, key, name ? name : "Unnamed joystick"});
    auto& device = devices_.back();
    for (int i = 0; i < SDL_GetNumJoystickButtons(joystick); ++i)
        device.buttons.push_back(SDL_GetJoystickButton(joystick, i));
    for (int i = 0; i < SDL_GetNumJoystickHats(joystick); ++i)
        device.hats.push_back(SDL_GetJoystickHat(joystick, i));
    if (!SDL_IsGamepad(id) || SDL_GetJoystickType(joystick) == SDL_JOYSTICK_TYPE_WHEEL)
        std::printf("Wheel input device: %s; %d axes, %d buttons, %d hats; %s\n",
                    devices_.back().name.c_str(), SDL_GetNumJoystickAxes(joystick),
                    SDL_GetNumJoystickButtons(joystick), SDL_GetNumJoystickHats(joystick),
                    key.c_str());
}

WheelInput::WheelInput(bool discover, SDL_JoystickID only) : discover_(discover)
{
    if (only) add(only);
    if (!discover)
        return;
    int count = 0;
    auto* ids = SDL_GetJoysticks(&count);
    for (int i = 0; i < count; ++i)
        add(ids[i]);
    SDL_free(ids);
}

WheelInput::~WheelInput()
{
    stop_feedback();
    for (auto& device : devices_)
    {
        if (device.haptic)
            SDL_CloseHaptic(device.haptic);
        SDL_CloseJoystick(device.joystick);
    }
}

void WheelInput::event(const SDL_Event& event)
{
    if (discover_ && event.type == SDL_EVENT_JOYSTICK_ADDED)
        add(event.jdevice.which);
    if (event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN || event.type == SDL_EVENT_JOYSTICK_BUTTON_UP)
        for (auto& d : devices_)
            if (SDL_GetJoystickID(d.joystick) == event.jbutton.which &&
                event.jbutton.button < d.buttons.size())
                d.buttons[event.jbutton.button] = event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN;
    if (event.type == SDL_EVENT_JOYSTICK_HAT_MOTION)
        for (auto& d : devices_)
            if (SDL_GetJoystickID(d.joystick) == event.jhat.which && event.jhat.hat < d.hats.size())
                d.hats[event.jhat.hat] = event.jhat.value;
    if (discover_ && event.type == SDL_EVENT_JOYSTICK_REMOVED)
        for (auto it = devices_.begin(); it != devices_.end(); ++it)
            if (SDL_GetJoystickID(it->joystick) == event.jdevice.which)
            {
                if (it->haptic)
                {
                    SDL_StopHapticEffects(it->haptic);
                    SDL_CloseHaptic(it->haptic);
                }
                SDL_CloseJoystick(it->joystick);
                devices_.erase(it);
                break;
            }
    if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST)
    {
        focused_ = false;
        stop_feedback();
    }
    if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
        focused_ = true;
}

std::string WheelInput::device_key(SDL_JoystickID id) const
{
    for (const auto& device : devices_)
        if (SDL_GetJoystickID(device.joystick) == id)
            return device.key;
    return {};
}

WheelInput::State WheelInput::state() const
{
    return state_for(wheel_settings(), false);
}

WheelInput::State WheelInput::state_for(const WheelSettings& settings, bool ignore_enabled) const
{
    State state;
    if (!focused_ || (!ignore_enabled && !settings.enabled))
        return state;
    const auto find = [&](const WheelBinding& b) -> SDL_Joystick*
    {
        for (const auto& d : devices_)
            if (d.key == b.device && SDL_JoystickConnected(d.joystick))
                return d.joystick;
        return nullptr;
    };
    for (unsigned i = 0; i < settings.axes.size(); ++i)
    {
        const auto& b = settings.axes[i];
        auto* j = find(b);
        if (!j || b.index < 0 || b.index >= SDL_GetNumJoystickAxes(j))
            continue;
        state.present[i] = true;
        state.any_bound = true;
        state.axes[i] = calibrated_wheel_axis(b, SDL_GetJoystickAxis(j, b.index), i == 0);
        if (i == 0)
        {
            const float v = state.axes[i];
            state.axes[i] = std::abs(v) <= settings.deadzone
                                ? 0
                                : std::copysign(std::pow((std::abs(v) - settings.deadzone) /
                                                             (1 - settings.deadzone),
                                                         settings.linearity),
                                                v);
        }
    }
    // Preserve the game's LT/RT menu actions (including showroom zoom) too.
    if (state.present[1] && state.axes[1] > 30.f / 255)
        state.bits |= 128;
    if (state.present[2] && state.axes[2] > 30.f / 255)
        state.bits |= 64;
    bool have_shifter = false;
    unsigned selected = 0;
    for (unsigned i = 0; i < settings.buttons.size(); ++i)
    {
        const auto& b = settings.buttons[i];
        auto* j = find(b);
        if (!j || b.index < 0 ||
            b.index >= (b.hat ? SDL_GetNumJoystickHats(j) : SDL_GetNumJoystickButtons(j)))
            continue;
        state.any_bound = true;
        const auto device = std::find_if(devices_.begin(), devices_.end(),
                                         [&](const Device& d)
                                         {
                                             return d.joystick == j;
                                         });
        const bool pressed =
            b.hat ? (device->hats[b.index] & b.low) == b.low : device->buttons[b.index];
        if (i == 2)
        {
            state.shift_up_bound = true;
            state.shift_up = pressed;
        }
        else if (i == 3)
        {
            state.shift_down_bound = true;
            state.shift_down = pressed;
        }
        else if (i == 18)
        {
            state.handbrake_button_bound = true;
            state.handbrake_button = pressed;
        }
        if (i >= 11 && i <= 17)
        {
            have_shifter = true;
            if (pressed)
            {
                ++selected;
                state.gear = i == 17 ? -1 : int(i) - 10;
            }
        }
        else if (pressed)
            state.bits |= wheel_bits[i];
    }
    // Ambiguous simultaneous gear switches resolve to neutral, never an arbitrary ratio.
    if (have_shifter && selected != 1)
        state.gear = 0;
    return state;
}

SDL_Joystick* WheelInput::rumble_wheel()
{
    const auto& settings = wheel_settings();
    if (!focused_ || !settings.enabled || !settings.force_feedback)
        return nullptr;
    for (auto& d : devices_)
    {
        if (d.key != settings.axes[0].device)
            continue;
        if (SDL_GetBooleanProperty(SDL_GetJoystickProperties(d.joystick),
                                   SDL_PROP_JOYSTICK_CAP_RUMBLE_BOOLEAN, false))
            return d.joystick;
        // Some steering wheels expose their actuator only through SDL haptics.
        if (!d.rumble_checked)
        {
            d.rumble_checked = true;
            if (!d.haptic && SDL_IsJoystickHaptic(d.joystick))
                d.haptic = SDL_OpenHapticFromJoystick(d.joystick);
            d.haptic_rumble = d.haptic && SDL_HapticRumbleSupported(d.haptic) && SDL_InitHapticRumble(d.haptic);
        }
        if (d.haptic_rumble)
            return d.joystick;
    }
    return nullptr;
}

bool WheelInput::set_xbox_motors(Uint16 low, Uint16 high)
{
    auto* wheel = rumble_wheel();
    requested_motors_ = wheel ? std::array<Uint16, 2>{low, high} : std::array<Uint16, 2>{};
    const float gain = wheel_settings().feedback_gain;
    bool delivered = false;
    for (auto& d : devices_)
    {
        const std::array<Uint16, 2> speeds = d.joystick == wheel
            ? std::array<Uint16, 2>{Uint16(low * gain), Uint16(high * gain)}
            : std::array<Uint16, 2>{};
        if (speeds != d.xbox_motors)
        {
            const auto peak = std::max(speeds[0], speeds[1]);
            if (d.haptic_rumble)
            {
                // A single actuator carries the stronger of the two original motor commands.
                if (!(peak ? SDL_PlayHapticRumble(d.haptic, peak / 65535.f, SDL_HAPTIC_INFINITY)
                           : SDL_StopHapticRumble(d.haptic)))
                    continue;
            }
            else if (!SDL_RumbleJoystick(d.joystick, speeds[0], speeds[1], peak ? SDL_HAPTIC_INFINITY : 0))
                continue;
            d.xbox_motors = speeds;
        }
        if (d.joystick == wheel) delivered = true;
    }
    return delivered;
}

void WheelInput::refresh_xbox_motors()
{
    set_xbox_motors(requested_motors_[0], requested_motors_[1]);
}

void WheelInput::stop_constant_feedback()
{
    for (auto& device : devices_)
        if (device.haptic && device.effect >= 0)
            SDL_StopHapticEffect(device.haptic, device.effect);
}

void WheelInput::stop_feedback()
{
    set_xbox_motors(0, 0);
    for (auto& device : devices_)
        if (device.haptic)
        {
            SDL_StopHapticEffects(device.haptic);
            SDL_SetHapticAutocenter(device.haptic, 0);
        }
}

void WheelInput::feedback(float steer, float speed, float slip, float impact)
{
    const auto& settings = wheel_settings();
    if (!focused_ || !settings.enabled || !settings.force_feedback || settings.feedback_gain <= 0)
    {
        stop_constant_feedback();
        return;
    }
    for (auto& device : devices_)
        if (device.key == settings.axes[0].device)
        {
            const auto now = SDL_GetTicks();
            if (now < device.next_feedback)
                return;
            device.next_feedback = now + 33;
            if (!device.feedback_checked)
            {
                device.feedback_checked = true;
                if (!device.haptic && SDL_IsJoystickHaptic(device.joystick))
                    device.haptic = SDL_OpenHapticFromJoystick(device.joystick);
                if (device.haptic)
                {
                    SDL_SetHapticAutocenter(device.haptic, 0);
                    SDL_HapticEffect effect{};
                    effect.constant.type = SDL_HAPTIC_CONSTANT;
                    effect.constant.direction.type = SDL_HAPTIC_CARTESIAN;
                    effect.constant.direction.dir[0] = 1;
                    effect.constant.length = 100;
                    effect.constant.level = 0;
                    if (SDL_HapticEffectSupported(device.haptic, &effect))
                        device.effect = SDL_CreateHapticEffect(device.haptic, &effect);
                }
                std::printf("Wheel force feedback (%s): %s.\n", device.name.c_str(),
                            device.effect >= 0
                                ? "available"
                                : "SDL constant-force effect unavailable; input remains available");
            }
            if (!device.haptic || device.effect < 0)
                return;
            // Conservative centering / grip / impact cue, bounded and leased. This is
            // not a measured tire self-aligning torque from the simulation.
            const float grip = 1 - std::clamp(slip, 0.f, 1.f) * .7f;
            const float force = -steer * std::clamp(std::abs(speed) / 20.f, 0.f, 1.f) * grip -
                                std::copysign(std::clamp(impact, 0.f, 1.f) * .2f, steer);
            SDL_HapticEffect effect{};
            effect.constant.type = SDL_HAPTIC_CONSTANT;
            effect.constant.direction.type = SDL_HAPTIC_CARTESIAN;
            effect.constant.direction.dir[0] = 1;
            const float direction = settings.axes[0].high < settings.axes[0].low ? -1.f : 1.f;
            effect.constant.length = 100;
            effect.constant.level =
                Sint16(std::clamp(force * direction * settings.feedback_gain, -1.f, 1.f) * 32767);
            if (SDL_UpdateHapticEffect(device.haptic, device.effect, &effect))
                SDL_RunHapticEffect(device.haptic, device.effect, 1);
        }
}

} // namespace sgt::host
