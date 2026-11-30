#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>
#include <vector>
#include <limits>
#include <initializer_list>
#include <stdexcept>

namespace sgt::host
{
// 0x2291ab fills missing bins and packs eight five-bit bin IDs. The second
// register retains its other fields. IDs/counts must fit the SDK's 32/8 limits.
inline std::array<std::uint32_t, 2> xbox_mix_bin_routes(const std::vector<unsigned>& authored,
                                                        std::uint32_t second)
{
    std::array<unsigned, 8> bins{};
    unsigned count = unsigned(authored.size());
    std::copy(authored.begin(), authored.end(), bins.begin());
    for (unsigned candidate = 0; count < 8; ++candidate)
        if (std::find(bins.begin(), bins.begin() + count, candidate) == bins.begin() + count)
            bins[count++] = candidate;
    std::uint32_t first = 0;
    for (unsigned i = 0; i < 6; ++i)
        first |= bins[i] << (i < 3 ? i * 5 : i * 5 + 1);
    second = (second & 0xfffffc00u) | bins[6] | (bins[7] << 5);
    return {first, second};
}

// 0x14e5d0: authored program/controller gain plus global master offset.
// The original adds as DWORD, then clamps the signed parent volume.
inline std::int32_t xbox_program_volume(std::int32_t authored, std::int32_t master)
{
    return std::clamp(std::int32_t(std::uint32_t(authored) + std::uint32_t(master)), -10000, 0);
}

// 0x229b14 stores the envelope mode in bits 28..31 of the voice word at +0x40.
// Mode 0, the value left by the zeroed voice client, stays at full scale.
inline float voice_envelope_scale(std::uint32_t voice_mode_word)
{
    if ((voice_mode_word >> 28) != 0)
        throw std::runtime_error("Voice envelope mode is not disabled");
    return 1.0f;
}

// 0x2bfb94. 0x148780 passes this to every layer of bank 2 cues 0..3.
inline constexpr std::array<std::uint32_t, 10> bank2_buffer_envelope{
    1u, 2u, 0u, 187u, 0u, 0u, 468u, 255u, 0u, 0u};

// Voice words SetEG writes. Offsets are +0x18, +0x1c, +0x20, +0x24, +0x28, +0x30, +0x40.
struct VoiceEnvelopeWords
{
    std::uint32_t filter_release = 0;
    std::uint32_t amplitude_attack = 0;
    std::uint32_t amplitude_decay = 0;
    std::uint32_t filter_attack = 0;
    std::uint32_t filter_decay = 0;
    std::uint32_t amplitude_release = 0;
    std::uint32_t mode = 0;
};

// 0x229b14. Generator 1 is amplitude and generator 0 is the filter.
// Times stay in the low or middle 12 bits. Sustain, pitch and cutoff are bytes.
// The APU register publish is not this function's stored result.
inline void xbox_voice_set_eg(VoiceEnvelopeWords& voice, const std::array<std::uint32_t, 10>& desc)
{
    const auto insert_low = [](std::uint32_t& word, std::uint32_t value)
    {
        word ^= (value ^ word) & 0xfffu;
    };
    const auto insert_mid = [](std::uint32_t& word, std::uint32_t value)
    {
        word = ((value << 12) ^ word) & 0xfff000u ^ word;
    };
    const auto store_high_byte = [](std::uint32_t& word, std::uint32_t value)
    {
        word = (word & 0x00ffffffu) | ((value & 0xffu) << 24);
    };
    if (desc[0] == 0)
    {
        voice.mode ^= ((desc[1] << 24) ^ voice.mode) & 0x0f000000u;
        insert_low(voice.filter_release, desc[6]);
        store_high_byte(voice.amplitude_attack, desc[8]);
        insert_low(voice.filter_attack, desc[3]);
        insert_mid(voice.filter_attack, desc[2]);
        store_high_byte(voice.filter_attack, desc[9]);
        insert_low(voice.filter_decay, desc[5]);
        insert_mid(voice.filter_decay, desc[4]);
        store_high_byte(voice.filter_decay, desc[7]);
    }
    else if (desc[0] == 1)
    {
        voice.mode = (desc[1] << 28) | (voice.mode & 0x0fffffffu);
        insert_low(voice.amplitude_release, desc[6]);
        insert_low(voice.amplitude_attack, desc[3]);
        insert_mid(voice.amplitude_attack, desc[2]);
        insert_low(voice.amplitude_decay, desc[5]);
        insert_mid(voice.amplitude_decay, desc[4]);
        store_high_byte(voice.amplitude_decay, desc[7]);
    }
}

// 0x618c5 and 0x6174c. A time becomes 512-sample units: (time * 48) >> 9.
inline std::uint32_t xbox_stream_envelope_units(std::uint32_t time)
{
    return (time * 48u) >> 9;
}

// 0x61907. Time 0 stores mode 0. Any other time stores amplitude mode 2.
inline std::array<std::uint32_t, 10> xbox_stream_attack_envelope(std::uint32_t time)
{
    const std::uint32_t mode = time == 0u ? 0u : 2u;
    return {1u, mode, 0u, xbox_stream_envelope_units(time), 0u, 0u, 0u, 255u, 0u, 0u};
}

// 0x6178f. Amplitude mode 3, with the converted time in the release field.
inline std::array<std::uint32_t, 10> xbox_stream_release_envelope(std::uint32_t time)
{
    return {1u, 3u, 0u, 0u, 0u, 0u, xbox_stream_envelope_units(time), 255u, 0u, 0u};
}

// One 8-byte record at 0x440d00. Indices 0..3 are bank 2 cues 0..3.
struct Bank2CueRecord
{
    std::uint32_t gate = 0;
    std::uint8_t bank = 0;
    std::uint8_t cue = 0;
    std::uint8_t copy = 0;
    std::uint8_t count = 0;
};

struct Bank2CuePlay
{
    std::uint8_t bank = 0;
    std::uint8_t cue = 0;
    std::uint8_t copy = 0;
};

// 0x149520 calls 0x154b00. 0x149183 uses the same gate and stores the same two bytes.
// A sequence byte below 0x7f indexes one record. Gate 1 starts. Gate 0 starts when the
// slot word is 1 or equals the ushort at object+0xc8 plus 1. The copy byte becomes
// (copy + 1) mod 3 and the count byte increments. A nonzero count skips the play and
// still increments. A set mute byte stores nothing. Bytes at or above 0x7f are not this play.
inline std::uint16_t bank2_cue_start(bool records_present, bool muted, std::int16_t slot_gate,
                                     std::uint16_t gate_field, std::uint16_t record_index,
                                     const std::uint8_t* sequence, std::uint32_t sequence_count,
                                     std::array<Bank2CueRecord, 4>& cues, std::vector<Bank2CuePlay>& plays)
{
    plays.clear();
    if (!records_present)
        return 0xffffu;
    if (!muted && sequence != nullptr)
    {
        const std::int32_t opened = std::int32_t(std::uint32_t(gate_field) + 1u);
        const bool slot_matches = slot_gate == 1 || std::int32_t(slot_gate) == opened;
        for (std::uint32_t index = 0; index < sequence_count; ++index)
        {
            const std::uint8_t entry = sequence[index];
            if (entry >= 0x7fu)
                continue;
            Bank2CueRecord& cue = cues.at(entry);
            const bool starts = cue.gate == 1u || (cue.gate == 0u && slot_matches);
            if (!starts)
                continue;
            if (cue.count == 0)
            {
                cue.copy = static_cast<std::uint8_t>((std::uint32_t(cue.copy) + 1u) % 3u);
                plays.push_back(Bank2CuePlay{cue.bank, cue.cue, cue.copy});
            }
            cue.count = static_cast<std::uint8_t>(cue.count + 1u);
        }
    }
    return record_index;
}

// Original DTPK bank 0 records: cue, 0x14d850 authored dB, and the
// 0x14eddb signed coarse/fine pitch result. These are menu and prize cues.
struct MenuSoundDefinition
{
    unsigned cue;
    int volume_db, pitch;
};

inline constexpr std::array<MenuSoundDefinition, 8> menu_sound_definitions{{{0, -1430, -4096},
                                                                            {1, -1950, -4096},
                                                                            {2, -1580, -4096},
                                                                            {4, -1430, 0},
                                                                            {5, -1430, 0},
                                                                            {6, -1200, -4096},
                                                                            {7, -1500, 0},
                                                                            {9, -1200, 0}}};

inline const MenuSoundDefinition& menu_sound_definition(unsigned cue)
{
    for (const auto& definition : menu_sound_definitions)
        if (definition.cue == cue)
            return definition;
    throw std::runtime_error("Invalid menu sound cue");
}

// Original DTPK bank 3 career garage ambience records (same 0x14eddb derivation).
inline constexpr std::array<MenuSoundDefinition, 9> garage_ambience_definitions{{{0, -1620, 0},
                                                                                 {1, -720, 0},
                                                                                 {2, -720, 0},
                                                                                 {3, -1090, 0},
                                                                                 {4, -1090, 0},
                                                                                 {5, -1090, 0},
                                                                                 {6, -1090, 0},
                                                                                 {7, -3340, -4096},
                                                                                 {8, -2030, -4096}}};

inline const MenuSoundDefinition& garage_ambience_definition(unsigned cue)
{
    for (const auto& definition : garage_ambience_definitions)
        if (definition.cue == cue)
            return definition;
    throw std::runtime_error("Invalid garage ambience cue");
}

// SDK 0x223269 / 0x223298. The stored gain is requested gain minus the
// headroom offset. Changing headroom preserves requested gain.
// Both operations wrap as DWORDs; clamping belongs to other SDK stages.
struct SoundVoiceVolume
{
    std::int32_t effective = 0, headroom = 0;

    void set_volume(std::int32_t requested)
    {
        effective = std::int32_t(std::uint32_t(requested) - std::uint32_t(headroom));
    }

    void set_headroom(std::int32_t value)
    {
        effective =
            std::int32_t(std::uint32_t(effective) + std::uint32_t(headroom) - std::uint32_t(value));
        headroom = value;
    }
};

struct SoundMixBinGain
{
    unsigned channels = 1, count = 0;
    std::int32_t volume = 0;
    std::array<unsigned, 8> bins{};
    std::array<std::int32_t, 32> bin_volume{};
    // SDK spatial result +4..+0x20, in original order.
    std::array<std::int32_t, 8> spatial{};
    bool spatial_enabled = false;
};

// 0x22925c: unsigned wrapping, spatial signed clamps, 6.25/100 dB units,
// 12-bit saturation and three hardware register planes. Valid SDK channels
// are nonzero; callers provide storage for channels+6 words.
inline std::vector<std::uint32_t> xbox_mix_bin_gains(const SoundMixBinGain& voice)
{
    const auto sum = [](std::initializer_list<std::int32_t> terms)
    {
        std::uint32_t value = 0;
        for (auto term : terms)
            value += std::uint32_t(term);
        return std::clamp(std::int32_t(value), -10000, 0);
    };
    const auto& s = voice.spatial;
    const int base = sum({s[0], s[1]});
    const int surround = sum({s[6], s[4], s[2], base});
    const int rear = sum({s[6], s[3], base});
    const int center = sum({s[6], s[5], s[2], base});
    const int lfe = sum({s[7], base});
    std::vector<std::uint32_t> output(voice.channels + 6, 0);
    const unsigned per_channel = voice.count / voice.channels;
    for (unsigned channel = 0; channel < voice.channels; ++channel)
    {
        std::array<std::uint32_t, 8> q;
        q.fill(0xfff);
        for (unsigned slot = channel * per_channel; slot < (channel + 1) * per_channel && slot < 8;
             ++slot)
        {
            const unsigned bin = voice.bins[slot];
            std::uint32_t attenuation =
                0u - std::uint32_t(voice.bin_volume[bin]) - std::uint32_t(voice.volume);
            if (voice.spatial_enabled)
            {
                const int spatial = bin == 2    ? center
                                    : bin <= 5  ? base
                                    : bin <= 7  ? surround
                                    : bin <= 9  ? rear
                                    : bin == 10 ? lfe
                                                : base;
                attenuation -= std::uint32_t(spatial);
            }
            q[slot] = std::min((attenuation << 6) / 100u, 0xfffu);
        }
        output[channel] =
            ((((q[7] & 15u) | (q[1] << 4)) << 12) | (q[0] & 0xfffu)) << 4 | (q[6] & 15u);
        output[channel + 3] =
            ((((q[7] & 0xf0u) | (q[3] << 8)) << 8) | (q[2] & 0xfffu)) << 4 | ((q[6] >> 4) & 15u);
        output[channel + 6] =
            ((((q[7] & 0xf00u) | (q[5] << 12)) << 4) | (q[4] & 0xfffu)) << 4 | ((q[6] >> 8) & 15u);
    }
    return output;
}

// SDK 0x22b588 uses CVTTSS2SI, independently of x87 rounding control.
inline std::int32_t xbox_sound_integer(float value)
{
    if (!(double(value) >= -2147483648.0 && double(value) < 2147483648.0))
        return std::numeric_limits<std::int32_t>::min();
    return std::int32_t(value);
}

// 0x222bab: linear custom-curve amplitude to hundredths of a dB.
inline int xbox_sound_amplitude_db(float amplitude)
{
    if (amplitude <= 0)
        return -10000;
    if (amplitude >= 1)
        return 0;
    return xbox_sound_integer(float(std::log10(double(amplitude)) * 2000.0));
}

// 0x226511, including the float store of the custom interval reciprocal.
template<class Curve = std::vector<float>>
inline int xbox_sound_distance(float rolloff, float minimum, float maximum, float distance,
                               bool mute_at_maximum, const Curve& curve = {})
{
    if (!(distance > minimum))
        return 0;
    if (mute_at_maximum && distance >= maximum)
        return -10000;
    if (distance > maximum)
        distance = maximum;
    if (curve.empty())
    {
        const float scaled = float((double(distance) / minimum - 1.0) * rolloff);
        // Original 0x2261c7's comparison also takes this branch for NaN.
        if (!(scaled >= 0))
            return 0;
        return xbox_sound_integer(float(-2000.0 * std::log10(double(scaled) + 1.0)));
    }
    const double offset = double(distance) - minimum;
    const double interval = (double(maximum) - minimum) / double(curve.size());
    const double reciprocal = 1.0 / interval;
    const double raw_index = std::trunc(reciprocal * offset);
    const auto index_word = raw_index >= -2147483648.0 && raw_index < 2147483648.0
                                ? std::uint32_t(std::int32_t(raw_index))
                                : 0x80000000u;
    const std::size_t index = std::min(std::size_t(index_word), curve.size() - 1);
    const float low = index ? curve[index - 1] : 1.f;
    const float high = curve[index];
    const double residual = index ? offset - double(index) * interval : offset;
    const double fraction = double(float(reciprocal)) * residual;
    const float amplitude = float((double(high) - low) * fraction + low);
    return xbox_sound_amplitude_db(amplitude);
}

// 0x2261a0: (x^2 + y^2) + z^2, then square root. The cone angle keeps one
// length unrounded and rounds the other with an explicit float store.
inline double xbox_sound_length(float x, float y, float z)
{
    return std::sqrt((double(x) * x + double(y) * y) + double(z) * z);
}

// 0x226430. Param 1 is the cone orientation and param 2 is the normalized
// source direction. Equal vectors return 360 and opposite vectors return 0.
inline float xbox_sound_cone_angle(const std::array<float, 3>& orientation,
                                   const std::array<float, 3>& direction)
{
    const float difference = float(xbox_sound_length(orientation[0] - direction[0],
                                                     orientation[1] - direction[1],
                                                     orientation[2] - direction[2]));
    const double total = xbox_sound_length(orientation[0] + direction[0],
                                            orientation[1] + direction[1],
                                            orientation[2] + direction[2]);
    if (!(double(difference) > total))
        return float((90.0 - (double(difference) / total) * 45.0) * 4.0);
    return float((total / double(difference)) * 45.0 * 4.0);
}

// 0x226622. Angle at or inside the inner cone is 0. Past the outer cone, when
// the inner angle is smaller, the result is the outside volume. Otherwise it
// truncates (angle - inner) * outside / span, and a zero span becomes 1.
inline int xbox_sound_cone(unsigned inside, unsigned outside, int outside_volume, float angle)
{
    const double inside_f = double(inside);
    if (double(angle) < inside_f || double(angle) == inside_f)
        return 0;
    if (inside < outside)
    {
        const double outside_f = double(outside);
        if (outside_f < double(angle) || outside_f == double(angle))
            return outside_volume;
    }
    unsigned span = outside - inside;
    if (span < 1)
        span = 1;
    return xbox_sound_integer(float((double(angle) - inside_f) * double(outside_volume) / double(span)));
}

struct SoundRelativePosition
{
    std::array<float, 3> direction{};
    float distance = 0;
};

// Xbox 0x226284 -> 0x22881f -> 0x2261a0. The reciprocal uses the
// unrounded length; the published distance is rounded only afterwards.
inline SoundRelativePosition xbox_sound_position(unsigned mode,
                                                 const std::array<float, 3>& listener,
                                                 const std::array<float, 3>& source)
{
    SoundRelativePosition result{source};
    if (mode != 1)
        for (unsigned axis = 0; axis < 3; ++axis)
            result.direction[axis] -= listener[axis];
    const auto& vector = result.direction;
    if (vector[0] == 0 && vector[1] == 0 && vector[2] == 0)
        return result;
    for (float component : vector)
        if (component == std::numeric_limits<float>::max())
        {
            result.distance = component;
            return result;
        }
    const double length =
        std::sqrt((double(vector[0]) * vector[0] + double(vector[1]) * vector[1]) +
                  double(vector[2]) * vector[2]);
    const double reciprocal = 1.0 / length;
    for (float& component : result.direction)
        component = float(double(component) * reciprocal);
    result.distance = float(length);
    return result;
}

struct SoundVoicePitch
{
    std::uint32_t flags = 0;
    std::int32_t authored = 0, doppler = 0;
    bool spatial = false;
};

// Xbox CMcpxVoiceClient 0x2294b0. Parent Doppler does not use the child's
// eligibility flag; all additions wrap before the final signed clamp.
inline std::uint32_t xbox_voice_pitch(const SoundVoicePitch& voice,
                                      const SoundVoicePitch* parent = nullptr)
{
    if (voice.flags & 0x182000)
        return 0;
    std::uint32_t sum = std::uint32_t(voice.authored);
    if (voice.spatial && (voice.flags & 0x1000000))
        sum += std::uint32_t(voice.doppler);
    if (parent)
    {
        sum += std::uint32_t(parent->authored);
        if (parent->spatial)
            sum += std::uint32_t(parent->doppler);
    }
    const auto pitch = std::clamp(std::int32_t(sum), -32767, 8191);
    return std::uint32_t(pitch) << 16;
}

// Xbox 0x2264c6: head-relative mode ignores listener velocity. x87 retains
// intermediate precision and accumulates Z, Y, X before its float store.
inline float xbox_radial_velocity(unsigned mode, const std::array<float, 3>& listener,
                                  const std::array<float, 3>& source,
                                  const std::array<float, 3>& direction)
{
    const auto component = [&](unsigned i)
    {
        return (double(source[i]) - (mode == 1 ? 0.0 : double(listener[i]))) * double(direction[i]);
    };
    return float((component(2) + component(1)) + component(0));
}

// Xbox DSOUND 0x226823 -> 0x2288a8. Positive radial velocity is receding.
// The SDK rounds the frequency ratio to float, then FISTP rounds pitch to nearest.
inline int xbox_doppler_pitch(float distance_factor, float doppler_factor, float radial_velocity)
{
    const double speed = double(distance_factor) * double(doppler_factor) * double(radial_velocity);
    if (speed == 0)
        return 0;
    if (speed >= 342)
        return -32767;
    if (speed <= -342)
        return 4096;
    const float ratio = float(1.0 - speed * double(0.002923976629972458f));
    if (!(ratio > 0))
        return std::numeric_limits<std::int32_t>::min();
    return int(std::nearbyint(std::log2(double(ratio)) * 4096.0));
}

struct SoundListenerState
{
    std::array<float, 3> position{}, velocity{}, forward{}, up{};
};

struct SoundListenerCamera
{
    std::array<float, 3> position{}, velocity{}, forward{}, up{};
    float blend_distance = 0; // Original camera +0x28, not inferred from eye distance.
};

struct SoundListenerCar
{
    std::array<float, 3> position{}, displacement{}, forward{}, up{};
    bool present = true;
};

// Original 0x9f900's contexts 0..2. Output is in DirectSound coordinates.
// Camera pointer must be valid, as in the original active-camera caller.
inline bool update_single_player_sound_listener(unsigned mode, const SoundListenerCamera& camera,
                                                const SoundListenerCar& car, unsigned tick_rate,
                                                SoundListenerState& listener)
{
    if (mode == 0x1d)
    {
        listener = {{0, 5000, 0}, {}, {0, 0, 1}, {0, 1, 0}};
        return true;
    }
    if (!car.present)
        return false;
    if (mode == 1)
    {
        listener.position = car.position;
        for (unsigned i = 0; i < 3; ++i)
            listener.velocity[i] = car.displacement[i] * float(std::int32_t(tick_rate));
        listener.forward = car.forward;
        listener.up = car.up;
    }
    else
    {
        if (mode == 0x21)
            listener.position = car.position;
        else
        {
            float fraction = 0.6666666865348816f;
            if (mode != 2 && mode != 3)
            {
                fraction = 1.f - camera.blend_distance * 0.01785714365541935f;
                if (mode != 4)
                    fraction -= 0.10000000149011612f;
                fraction = std::clamp(fraction, 0.f, 1.f);
            }
            for (unsigned i = 0; i < 3; ++i)
                listener.position[i] =
                    camera.position[i] + (car.position[i] - camera.position[i]) * fraction;
        }
        listener.velocity = camera.velocity;
        listener.forward = camera.forward;
        listener.up = camera.up;
    }
    for (auto* vector : {&listener.position, &listener.velocity, &listener.forward, &listener.up})
        (*vector)[2] = 0.f - (*vector)[2];
    return true;
}

// 0x34ba0: the filtered engine pedal is signed, including overrun below zero.
inline int engine_pedal_gain(float pedal)
{
    const float gain = pedal < 0 ? (pedal + 1.2999999523162842f) * -300.f : (1.f - pedal) * -600.f;
    return int(gain); // Xbox CVTTSS2SI truncates toward zero before setting volume.
}

struct CameraSoundMix
{
    std::array<int, 2> engine_gain, road_gain;
    std::array<bool, 2> engine_enabled;
    bool engine_spatial, absolute_road_gain;
};

// 0x32010 single-player camera voice routing; values are hundredths of a dB.
inline CameraSoundMix camera_sound_mix(unsigned mode)
{
    switch (mode)
    {
    case 1:
    case 0x21:
        return {{200, -320}, {100, 200}, {true, true}, false, false};
    case 2:
        return {{-300, 270}, {400, 0}, {false, true}, false, false};
    case 3:
        return {{-220, 100}, {250, 150}, {true, true}, false, false};
    default:
        return {{850, 850}, {0, 0}, {true, true}, true, true};
    }
}

// 0x32010 -> 0x150a20 -> 0x2247b6 writes rolloff (+0x48), not Doppler (+0x4c).
inline float camera_effects_rolloff(unsigned mode)
{
    return mode == 1 || mode == 2 || mode == 3 || mode == 0x21 ? .1f : 2.f;
}

inline std::array<float, 2> engine_channel_gains(bool spatial, float pan)
{
    // Non-spatial mono parents route to FL/FR at zero dB (0x22439d).
    return spatial ? std::array<float, 2>{std::sqrt((1 - pan) * .5f), std::sqrt((1 + pan) * .5f)}
                   : std::array<float, 2>{1, 1};
}

// Raw profile fields are retained: +0x238 gates this cue independently of turbo flags.
struct TurboSoundInput
{
    float pedal_delta = 0, rpm = 0, power_gain = 1;
    unsigned flags = 0, profile_flags = 0, variant = 0;
    bool enabled = false, player_enabled = false;
};

inline int advance_turbo_sound(int& cooldown, const TurboSoundInput& car)
{
    // Match the original wrapping decrement, even after long periods without a cue.
    cooldown = std::int32_t(std::uint32_t(cooldown) - 1);
    const bool permitted =
        car.flags & 1 ? car.player_enabled && car.power_gain > 1.350000023841858f : car.enabled;
    if (!permitted || !(car.profile_flags & 0x10) || car.pedal_delta >= -0.10000000149011612f ||
        car.rpm <= 5000.f || cooldown >= 0)
        return -1;
    cooldown = 60;
    constexpr std::array<int, 4> cues{5, 7, 6, 8};
    return car.variant < cues.size() ? cues[car.variant] : -1;
}

// 0x38430 contact sound branches. Cue bits refer to bank/cue pairs
// {4/1, 4/9, 4/11, 4/14, 5/0}; collision queries remain the physics service's job.
struct ContactSoundInput
{
    float movement = 0;
    unsigned car_contact = 0, wall_mask = 0;
    std::array<unsigned, 5> wall_types{};
    unsigned race_flags = 1, mode = 0, vehicle_mode = 0;
    int ticks_per_second = 60;
};

struct ContactSoundState
{
    int car_timer = 0, wall_timer = 0;
    unsigned scraping = 0; // Original byte +0x538.
};

struct ContactSoundEvents
{
    unsigned start = 0, stop = 0;
};

inline ContactSoundEvents advance_contact_sound(ContactSoundState& state,
                                                const ContactSoundInput& car)
{
    ContactSoundEvents events;
    const bool audible = (car.race_flags & 1) || car.mode != 5;
    const bool contact = car.mode != 1 && car.vehicle_mode != 1 && car.car_contact;
    if (!contact)
        state.car_timer =
            state.car_timer > 0 ? -1 : std::int32_t(std::uint32_t(state.car_timer) - 1);
    else if (state.car_timer < -20)
    {
        state.car_timer = 1;
        if (audible)
            events.start |= 1u << 1;
    }
    else
        state.car_timer = std::int32_t(std::uint32_t(state.car_timer) + 1);

    const auto decay = [&]
    {
        if (state.wall_timer > 0 && --state.wall_timer == 0 && state.scraping == 1)
        {
            events.stop |= (1u << 3) | (1u << 4);
            state.scraping = 0;
        }
    };
    if (!(car.wall_mask & 255))
        decay();
    else if (state.wall_timer < 20)
    {
        const float tick_scale = float(car.ticks_per_second) * 0.01666666753590107f;
        if (!audible || tick_scale * car.movement <= 0.02500000037252903f)
            decay();
        else
        {
            unsigned corner = 0;
            while (corner < 4 && !(car.wall_mask & (1u << corner)))
                ++corner;
            const bool special = car.wall_types[corner] == 3;
            if (state.wall_timer == 0)
                events.start |= 1u << (special ? 2 : 0);
            else if (state.scraping == 0)
            {
                events.start |= 1u << (special ? 3 : 4);
                state.scraping = 1;
            }
            state.wall_timer = 20;
        }
    }
    return events;
}

// 0x34ba0 road voice controller. Movement and lateral motion are metres per tick.
struct RoadSoundInput
{
    float movement = 0, lateral = 0, front_loss = 0, rear_loss = 0;
    float wheel_radius = 0, wheel_rpm = 0;
    unsigned flags = 0;
    std::array<int, 4> surfaces{};
};

struct RoadSoundState
{
    unsigned kind = 0, timer = 0;
    std::array<int, 2> control{}, pitch{}; // Bank 6 programs 2 and 3.
    std::array<bool, 2> active{};
    unsigned surface_start = 0, surface_stop = 0; // Bank 4 cue bit masks for this tick.
    unsigned surface_active = 0;
};

inline void advance_road_sound(RoadSoundState& state, const RoadSoundInput& car)
{
    state.surface_start = state.surface_stop = 0;

    struct SurfaceTransition
    {
        RoadSoundState& state;

        ~SurfaceTransition()
        {
            state.surface_active =
                (state.surface_active & ~state.surface_stop) | state.surface_start;
        }
    } transition{state};

    const auto any = [&](int low, int high)
    {
        return std::any_of(car.surfaces.begin(), car.surfaces.end(),
                           [&](int surface)
                           {
                               return surface >= low && surface <= high;
                           });
    };
    const bool wheelspin = (car.flags & 0x200) != 0;
    const bool paved = any(9, 0x7fffffff);
    const auto change = [&](unsigned kind)
    {
        state.kind = kind;
        state.timer = 0;
    };
    const auto stop = [&]
    {
        state.active = {false, false};
        state.surface_stop = (1 << 0) | (1 << 2) | (1 << 3) | (1 << 4);
        change(0);
    };
    // Original x87 conversions retain precision until the explicit float stores.
    const double speed = 60.0 * double(3.5999999046325684f) * car.movement;
    const auto spin_control = [&]
    {
        const float wheel_speed = float(double(car.wheel_rpm) * 6.283185005187988f *
                                        car.wheel_radius * 0.05999999865889549f);
        return std::min(255, int(std::abs(double(wheel_speed) - speed)) + 100);
    };
    if (car.movement <= 0.05000000074505806f)
    {
        if (!wheelspin || !paved)
            stop();
        else if (state.kind != 1)
        {
            state.control[0] = spin_control();
            state.pitch[0] = 1024;
            state.active[0] = true;
            change(1);
        }
        return;
    }
    const unsigned surface_kind = any(6, 6) ? 2 : any(5, 5) ? 3 : any(8, 8) ? 4 : 0;
    if (surface_kind)
    {
        const unsigned cue = surface_kind == 2 ? 3 : surface_kind == 3 ? 4 : 0;
        state.active = {false, false};
        state.surface_stop = ((1 << 0) | (1 << 2) | (1 << 3) | (1 << 4)) & ~(1 << cue);
        if (state.kind != surface_kind)
        {
            state.surface_start = 1 << cue;
            change(surface_kind);
        }
        return;
    }
    if (any(1, 3))
    {
        if (state.kind != 5)
        {
            state.active[1] = true;
            change(5);
        }
        state.control[1] = std::min(255, int(60.0 * double(3.5999999046325684f) *
                                             std::abs(car.lateral) * 0.03333333507180214f * 255.f));
        return;
    }
    if (!paved ||
        !(std::abs(car.lateral) > 0.10000000149011612f || car.front_loss > 0.10000000149011612f ||
          car.rear_loss > 0.10000000149011612f || wheelspin))
    {
        stop();
        return;
    }
    if (state.kind != 1)
    {
        state.active[0] = true;
        change(1);
    }
    if (wheelspin)
    {
        state.control[0] = spin_control();
        state.pitch[0] = 1024;
    }
    else
    {
        state.control[0] = std::min(255, int(60.0 * double(3.5999999046325684f) *
                                             std::abs(car.lateral) * 0.02500000037252903f * 255.f));
        const float delta = float(speed - 100.f);
        const float scaled =
            delta < 0 ? delta * -0.014285714365541935f : delta * 0.009999999776482582f;
        state.pitch[0] = int(scaled * (delta < 0 ? -1024.f : 2048.f));
    }
}

struct SoundVolumePoint
{
    std::uint8_t end, value;
    std::int16_t slope;
};

struct SoundPitchPoint
{
    std::uint8_t end, unused;
    std::uint16_t value;
    std::int16_t slope;
};

static_assert(sizeof(SoundVolumePoint) == 4 && sizeof(SoundPitchPoint) == 6);

// DTPK control ranges include both endpoints; each following segment starts at end + 1.
template <class Point>
int sound_curve(const std::vector<Point>& points, unsigned low, unsigned input, int fallback)
{
    for (const auto& point : points)
    {
        if (input >= low && input <= point.end)
            return point.value + ((int(point.slope) * int(input - low)) >> 8);
        low = point.end + 1;
    }

    return fallback;
}

inline int sound_volume(const std::vector<SoundVolumePoint>& points, unsigned low, unsigned input)
{
    return points.empty() ? 127 : sound_curve(points, low, input, -1);
}

inline int sound_pitch(const std::vector<SoundPitchPoint>& points, unsigned low, unsigned input)
{
    const int value = sound_curve(points, low, input, 3072);
    return std::clamp(int(float(value - 3072) * .0026041667442768812f * 4096.f), -32767, 8191);
}
} // namespace sgt::host
