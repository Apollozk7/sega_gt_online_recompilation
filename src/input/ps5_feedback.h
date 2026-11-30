#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace sgt::host
{
using Ps5EffectPacket = std::array<std::uint8_t, 47>;

inline float feedback_unit(float value)
{
    return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0.f;
}

// SDL 3.4.16 DS5EffectsState_t: no report ID or USB/Bluetooth framing.
// SDL owns transport and CRC. Only the trigger update flags are set;
// audio, LEDs and SDL's independent rumble packets remain untouched.
inline Ps5EffectPacket ps5_trigger_packet(float throttle, float brake, float rpm, float speed,
                                          float slip)
{
    Ps5EffectPacket packet{};
    packet[0] = 0x0c;
    throttle = feedback_unit(throttle);
    brake = feedback_unit(brake);
    rpm = feedback_unit(rpm);
    speed = feedback_unit(speed);
    slip = feedback_unit(slip);
    const bool idle = throttle == 0.f && brake == 0.f && rpm == 0.f && speed == 0.f && slip == 0.f;
    const auto trigger = [&](unsigned offset, float pressure, bool braking)
    {
        if (idle)
        {
            packet[offset] = 0x05; // Release the trigger mechanism cleanly outside driving.
            return;
        }
        // Keep a smooth progressive pedal spring active during driving instead of snapping from off to stiff.
        const bool abs_pulse = braking && pressure > .2f && speed > .08f && (slip > .18f || pressure > .72f);
        const bool wheelspin = !braking && pressure > .1f && speed > .05f && slip > .22f;
        const bool vibrating = abs_pulse || wheelspin;
        packet[offset] = vibrating ? 0x26 : 0x21;
        std::uint16_t zones = 0;
        std::uint32_t strengths = 0;
        for (unsigned zone = 2; zone < 10; ++zone)
        {
            // Leave initial travel free; braking firms up progressively like a hydraulic pedal,
            // while throttle tracks pedal travel and engine load without fatiguing fingers.
            const float resistance = braking
                                         ? 1.f + 3.2f * pressure + (zone - 2) * .35f
                                         : 1.f + 1.6f * pressure + 1.2f * rpm + (zone - 2) * .12f;
            const unsigned strength = std::clamp(unsigned(resistance), 1u, braking ? 6u : 5u);
            zones |= std::uint16_t(1u << zone);
            strengths |= (strength - 1u) << (zone * 3);
        }
        packet[offset + 1] = std::uint8_t(zones);
        packet[offset + 2] = std::uint8_t(zones >> 8);
        for (unsigned byte = 0; byte < 4; ++byte)
            packet[offset + 3 + byte] = std::uint8_t(strengths >> (byte * 8));
        if (vibrating)
            packet[offset + 9] = braking ? std::uint8_t(18 + unsigned(speed * 8.f)) : std::uint8_t(22 + unsigned(rpm * 14.f));
    };
    trigger(10, throttle, false);
    trigger(21, brake, true);
    return packet;
}

struct Ps5FeedbackState
{
    float low = 0, high = 0, shift_pulse = 0, phase = 0;
    unsigned gear = 0;
    bool initialized = false;

    std::array<float, 2> update(float base_low, float base_high, float throttle, float rpm,
                                float speed, float slip, float impact, unsigned current_gear,
                                float seconds)
    {
        seconds = std::isfinite(seconds) ? std::clamp(seconds, 0.f, .1f) : 0.f;
        if (initialized && current_gear != gear)
            shift_pulse = .28f;
        initialized = true;
        gear = current_gear;
        phase = std::fmod(phase + seconds * (22.f + 48.f * feedback_unit(rpm)), 1.f);
        const float engine =
            (.015f + .045f * feedback_unit(throttle)) * (.5f + .5f * std::sin(phase * 6.2831853f));
        const float moving_slip = feedback_unit(speed * 4) * feedback_unit(slip);
        const float target_low = feedback_unit(feedback_unit(base_low) * .75f +
                                               feedback_unit(impact) * .35f + shift_pulse);
        const float target_high = feedback_unit(feedback_unit(base_high) * .7f + engine +
                                                moving_slip * .2f + shift_pulse * .5f);
        const float blend = 1.f - std::exp(-seconds * 35.f);
        low += (target_low - low) * blend;
        high += (target_high - high) * blend;
        shift_pulse *= std::exp(-seconds * 22.f);
        return {low, high};
    }
};
} // namespace sgt::host
