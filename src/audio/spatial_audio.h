#pragma once
#include "audio/sound_curve.h"
#include <cstring>
#include <xmmintrin.h>

namespace sgt::host
{
struct SoundSpatialAngles
{
    float azimuth = 0, elevation = 0;
};

inline bool xbox_sound_stereo_policy(std::uint32_t configuration)
{
    return (configuration & 0xffffu) == 2 || (configuration & 0x10000u) != 0;
}

inline bool xbox_sound_front_rear_policy(std::uint32_t configuration)
{
    return xbox_sound_stereo_policy(configuration) && !(configuration & 0x80000000u);
}

// 0x2262cd uses an octant approximation in degrees, rather than atan2.
inline SoundSpatialAngles xbox_sound_angles(unsigned mode, std::array<float, 3> forward,
                                            std::array<float, 3> up, std::array<float, 3> right,
                                            const SoundRelativePosition& position)
{
    if (mode == 1)
    {
        forward = {0, 0, 1};
        up = {0, 1, 0};
        right = {1, 0, 0};
    }
    const auto dot = [&](const std::array<float, 3>& basis)
    {
        return (double(basis[2]) * position.direction[2] + double(basis[1]) * position.direction[1]) +
               double(basis[0]) * position.direction[0];
    };
    const float front = float(dot(forward));
    const double side = dot(right), vertical = dot(up);
    SoundSpatialAngles result;
    if (position.distance != 0)
    {
        const double horizontal = std::sqrt(double(front) * front + side * side);
        const double height = std::abs(vertical);
        result.elevation = float(horizontal <= height ? 90 - horizontal / height * 45
                                                      : height / horizontal * 45);
        if (vertical < 0)
            result.elevation = -result.elevation;
        const double a = std::abs(double(front)), b = std::abs(side);
        result.azimuth = float(b < a ? b / a * 45 : b != 0 ? 90 - a / b * 45 : 0);
    }
    if (front < 0)
        result.azimuth = 180.f - result.azimuth;
    if (side < 0)
        result.azimuth = -result.azimuth;
    return result;
}

inline int xbox_sound_power_db(float power)
{
    if (power <= 0)
        return -10000;
    if (power >= 1)
        return 0;
    return xbox_sound_integer(float(std::log10(double(power)) * 1000.0));
}

// 0x2266b2 returns front/rear power gains. Its fifth argument is policy,
// not distance; headphone and surround policies retain only the front pair.
inline std::array<int, 2> xbox_sound_front_rear(float distance_factor, float distance,
                                              SoundSpatialAngles angles, bool enabled)
{
    if (!enabled)
        return {0, -10000};
    constexpr double degrees = double(0.011111111380159855f);
    float rear = float((std::abs(double(angles.azimuth)) * degrees - 1) *
                          (1 - std::abs(double(angles.elevation)) * degrees) +
                      .5);
    rear = std::clamp(rear, 0.f, 1.f);
    const double range = double(distance_factor) * distance;
    if (range < .5)
        rear = float(((double(rear) - .5) * range + 1) * .5);
    return {xbox_sound_power_db(1.f - rear), xbox_sound_power_db(rear)};
}

struct SoundHrtfTables
{
    std::array<std::uint16_t, 61 * 31> lookup{};
    std::vector<std::array<std::uint8_t, 32>> filters;
    std::array<std::uint8_t, 32> disabled{};
    std::array<float, 45> center_side{}, center{};
};

template<class Tables>
inline std::array<int, 2> xbox_sound_center(SoundSpatialAngles angles, bool enabled,
                                           const Tables& tables)
{
    if (!enabled)
        return {0, 0};
    const int azimuth = int(std::abs(angles.azimuth)), elevation = int(std::abs(angles.elevation));
    if (azimuth >= 45 || elevation >= 45)
        return {0, -10000};
    const float center = float(double(tables.center[azimuth]) * tables.center[elevation]);
    const float sides = float(1 - double(tables.center_side[azimuth]) * tables.center_side[elevation]);
    return {xbox_sound_amplitude_db(sides), xbox_sound_amplitude_db(center)};
}

// 0x223b2e writes this pair. Mode bit 1 clear stores 0, 0 and does not call 0x226781.
inline std::array<int, 2> xbox_voice_center(float azimuth, float elevation, bool enabled,
                                           const SoundHrtfTables& tables)
{
    if (!enabled)
        return {0, 0};
    return xbox_sound_center(SoundSpatialAngles{azimuth, elevation}, true, tables);
}

// 0x22439d with no mix-bin list and flag 0x10 or 0x200000 writes 0x22dd14.
// Five slots are bins 6, 8, 7, 9 and 10, each 0 hundredths of a dB.
// The fifth id is 10, so flag 0x10 clears spatial mode bit 1.
struct FiveChannelWrite
{
    unsigned count = 5;
    std::array<unsigned, 5> bins{6u, 8u, 7u, 9u, 10u};
    int volume = 0;
    unsigned center_mode = 0;
    unsigned dirty_or = 0;
};

inline FiveChannelWrite xbox_five_channel_write(unsigned center_mode, unsigned flags)
{
    FiveChannelWrite write;
    write.center_mode = center_mode;
    if ((flags & 0x10u) != 0 && (center_mode & 2u) != 0)
    {
        write.center_mode = center_mode & ~2u;
        write.dirty_or = 4u;
    }
    return write;
}

// 0x22689c supplies paired authored records. The low 31 bytes of each record
// are signed taps; the last byte participates in the hardware delay register.
inline unsigned xbox_hrir_cell(SoundSpatialAngles angles, std::uint32_t configuration)
{
    const int elevation = int(angles.elevation < 0 ? angles.elevation - 3.f : angles.elevation + 3.f) / 6 * 6;
    const int height = std::abs(elevation);
    const int interval = height == 90 ? 0 : height > 60 ? 12 : height > 30 ? 6 : 3;
    const int azimuth = interval ? int(std::abs(angles.azimuth) + float(interval) * .5f) / interval * interval : 0;
    int column = (xbox_sound_stereo_policy(configuration) && azimuth > 90 ? 180 - azimuth : azimuth) / 3;
    int row = (elevation + 90) / 6;
    if (unsigned(column) >= 61)
        column = 0;
    if (unsigned(row) >= 31)
        row = 0;
    return unsigned(column) * 31 + unsigned(row);
}

inline std::array<std::array<std::uint8_t, 32>, 2>
xbox_sound_hrir(SoundSpatialAngles angles, std::uint32_t configuration, bool disabled,
                const SoundHrtfTables& tables)
{
    if (disabled)
        return {tables.disabled, tables.disabled};
    const unsigned first = tables.lookup[xbox_hrir_cell(angles, configuration)];
    if (first + 1 >= tables.filters.size())
        throw std::runtime_error("Invalid authored HRIR table");
    if (angles.azimuth < 0)
        return {tables.filters[first + 1], tables.filters[first]};
    return {tables.filters[first], tables.filters[first + 1]};
}

// 0x2299a5 packs the actual MCPX tap and signed-delay register payloads.
inline std::array<std::uint32_t, 16>
xbox_sound_hrir_registers(const std::array<std::array<std::uint8_t, 32>, 2>& pair, float azimuth,
                          bool disabled)
{
    std::array<std::uint32_t, 16> result{};
    for (unsigned i = 0; i < 15; ++i)
        result[i] = std::uint32_t(pair[0][2 * i]) | (std::uint32_t(pair[1][2 * i]) << 8) |
                    (std::uint32_t(pair[0][2 * i + 1]) << 16) |
                    (std::uint32_t(pair[1][2 * i + 1]) << 24);
    const std::uint32_t delay = disabled ? 0u : azimuth < 0 ? 0u - pair[1][31] : pair[0][31];
    result[15] = std::uint32_t(pair[0][30]) | (std::uint32_t(pair[1][30]) << 8) | (delay << 25);
    return result;
}

// 0x226247: listener right = up cross forward, unnormalized.
inline std::array<float, 3> xbox_listener_right(const std::array<float, 3>& forward,
                                                const std::array<float, 3>& up)
{
    return {float(double(up[1]) * forward[2] - double(up[2]) * forward[1]),
            float(double(forward[0]) * up[2] - double(up[0]) * forward[2]),
            float(double(up[0]) * forward[1] - double(forward[0]) * up[1])};
}

// Original startup 0xaab00 selects full HRTF. Profile 2 is the stereo-speaker
// flag read by 0x224580: front/rear allocation stays enabled and 0x22689c folds
// rear azimuth. The PC device is stereo, so that profile is the audible path.
inline constexpr std::uint32_t xbox_stereo_speaker_configuration = 2;

const SoundHrtfTables& xbox_hrtf_tables();

inline float xbox_db_to_amplitude(int db)
{
    return std::pow(10.f, float(db) / 2000.f);
}

// Broadband energy of the 31 signed taps. The delay byte is not a coefficient.
inline float xbox_hrir_energy(const std::array<std::uint8_t, 32>& record)
{
    double sum = 0;
    for (unsigned i = 0; i < 31; ++i)
    {
        const int tap = record[i] < 128 ? int(record[i]) : int(record[i]) - 256;
        sum += double(tap) * tap;
    }
    return float(std::sqrt(sum));
}

// MCPX stores each HRIR byte as a signed Q7 coefficient (tap/128).
// Startup 0x227a10 writes HRTF headroom 0, so the FIR has no further shift.
inline int xbox_signed_coefficient(std::uint8_t byte)
{
    return byte < 128 ? int(byte) : int(byte) - 256;
}

// 0x22925c adds the spatial terms with 32-bit wrap, then clamps to -10000..0.
inline int xbox_spatial_sum(std::initializer_list<int> terms)
{
    std::uint32_t value = 0;
    for (int term : terms)
        value += std::uint32_t(term);
    return std::clamp(std::int32_t(value), -10000, 0);
}

// Hardware bin amplitude: ((-dB) << 6) / 100, saturated at 0xfff, then 10^(-q/1280).
inline float xbox_quantized_amplitude(int db)
{
    const std::uint32_t attenuation = 0u - std::uint32_t(db);
    const std::uint32_t quantized = std::min((attenuation << 6) / 100u, 0xfffu);
    if (quantized == 0xfff)
        return 0.f;
    return std::pow(10.f, float(quantized) / -1280.f);
}

inline float xbox_float_bits(std::uint32_t bits)
{
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline int xbox_trunc_float(float value)
{
    if (!(double(value) >= -2147483648.0 && double(value) < 2147483648.0))
        return std::numeric_limits<std::int32_t>::min();
    return int(value);
}

// 0x22b591: 10^(millibels/2000) with the original log2(10) and 0.0005 constants.
inline float xbox_i3dl2_amplitude(int millibels)
{
    const float x = float(float(millibels) * xbox_float_bits(0x3a03126fu));
    const double scaled = double(xbox_float_bits(0x40549a78u)) * double(x);
    const double rounded = std::nearbyint(scaled);
    return float(std::pow(2.0, scaled - rounded) * std::pow(2.0, rounded));
}

// 0x22b91d. A zero millibel input is a bypass. The coefficient is Q16.
inline std::uint32_t xbox_i3dl2_filter(int millibels, float reference, float rate = 48000.f)
{
    if (millibels == 0)
        return 0;
    const float gain = xbox_i3dl2_amplitude(millibels * 2);
    const double cosine = std::cos((double(reference) / double(rate)) * double(xbox_float_bits(0x40c90fdbu)));
    const double span = 2.0 * (1.0 - cosine) * double(gain) - (1.0 - cosine * cosine) * double(gain) * double(gain);
    const double coefficient =
        ((1.0 - cosine * double(gain)) - std::sqrt(span < 0.0 ? 0.0 : span)) / (1.0 - double(gain));
    if (!(coefficient < 1.0))
        return 0xffffu;
    return std::uint32_t(xbox_trunc_float(float(coefficient * 65536.0)));
}

// 0x22bab5. direct is added to the dry front/rear/center groups. reverb is the
// bin-10 send. The two filters are the I3DL2 shelf coefficients, not the HRIR.
struct I3dl2VoiceGains
{
    int direct = 0, reverb = 0;
    std::uint32_t direct_filter = 0, reverb_filter = 0;
};

inline I3dl2VoiceGains xbox_i3dl2_voice(float distance, float rolloff, float reference, int direct_add,
                                        int shelf_add, int reverb_add, float factor, int low_millibels,
                                        float low_ratio, int high_millibels, float high_ratio)
{
    const auto clamp_db = [](int value)
    {
        if (value < -10000)
            return -10000;
        if (value > 0)
            return 0;
        return value;
    };
    const float product = float(double(distance) * double(factor) * double(rolloff));
    const float high_term = float(double(high_millibels) * double(high_ratio));
    const float low_term = float(double(low_millibels) * double(low_ratio));
    const float alternate_high = float((1.0 - double(high_ratio)) * double(high_millibels));
    const float alternate_low = float((1.0 - double(low_ratio)) * double(low_millibels));
    I3dl2VoiceGains result;
    result.direct = xbox_trunc_float(float(double(high_term) + double(low_term))) + direct_add;
    const int shelf = clamp_db(xbox_trunc_float(float(double(alternate_high) + double(alternate_low))) + shelf_add);
    float reverb_base = high_term;
    if (product > 1.f)
    {
        const int extra = product > xbox_float_bits(0x3727c5acu)
                              ? xbox_trunc_float(float(std::log10(double(product)) * 2000.0))
                              : -10000;
        reverb_base = float(double(extra) + double(high_term));
    }
    result.reverb = xbox_trunc_float(reverb_base) + reverb_add;
    const int tail = clamp_db(xbox_trunc_float(alternate_high) + reverb_add);
    result.direct_filter = xbox_i3dl2_filter(shelf, reference);
    result.reverb_filter = xbox_i3dl2_filter(tail, reference);
    return result;
}

// 0x22dbd0, written by 0x1552e0 through 0x225a81 when full HRTF is selected.
// Room, reflections and reverb are each -10000, so both wet sums are -20000.
inline float xbox_hrtf_i3dl2_wet()
{
    return xbox_i3dl2_amplitude(-20000);
}

struct SpatialFir
{
    std::array<std::array<float, 31>, 2> coeff{};
    int delay[2] = {};
    int itd = 0;
    float front = 0, rear = 0, center = 0, lfe = 0, scale = 0;
};

// 0x22dce4 routes a 3D voice to bins 6, 8, 7, 9 and 10. Bins 6/8 are the left
// ear and 7/9 the right ear. Bin 10 is the 0x22bab5 reverb send, not a dry ear.
// Speaker profile selects the HRIR fold (0x2299a5) and front/rear allocation
// (0x224580 / 0x223055). i3dl2_direct is added to the dry groups.
inline SpatialFir xbox_spatial_fir(const SoundListenerState& listener, const std::array<float, 3>& source,
                                   bool center_routed = false,
                                   std::uint32_t configuration = xbox_stereo_speaker_configuration,
                                   int i3dl2_direct = 0, int i3dl2_reverb = 0)
{
    const auto position = xbox_sound_position(0, listener.position, source);
    const auto right = xbox_listener_right(listener.forward, listener.up);
    const auto angles = xbox_sound_angles(0, listener.forward, listener.up, right, position);
    const auto front_rear = xbox_sound_front_rear(
        1.f, position.distance, angles, xbox_sound_front_rear_policy(configuration));
    const auto records = xbox_sound_hrir(angles, configuration, false, xbox_hrtf_tables());
    int side_db = 0, center_db = 0;
    if (center_routed)
    {
        const auto center = xbox_sound_center(angles, true, xbox_hrtf_tables());
        side_db = center[0];
        center_db = center[1];
    }
    SpatialFir fir;
    // 0x2299a5: non-negative azimuth delays the left ear by the left record's
    // last byte; negative azimuth delays the right ear by the right record's byte.
    fir.itd = angles.azimuth < 0 ? -int(records[1][31]) : int(records[0][31]);
    fir.delay[0] = fir.itd > 0 ? fir.itd : 0;
    fir.delay[1] = fir.itd < 0 ? -fir.itd : 0;
    for (unsigned ear = 0; ear < 2; ++ear)
        for (unsigned tap = 0; tap < 31; ++tap)
            fir.coeff[ear][tap] = float(xbox_signed_coefficient(records[ear][tap])) / 128.f;
    fir.front = xbox_quantized_amplitude(xbox_spatial_sum({side_db, front_rear[0], i3dl2_direct}));
    fir.rear = xbox_quantized_amplitude(xbox_spatial_sum({front_rear[1], i3dl2_direct}));
    fir.center = center_routed ? xbox_quantized_amplitude(xbox_spatial_sum({center_db, front_rear[0], i3dl2_direct})) : 0.f;
    fir.lfe = xbox_quantized_amplitude(xbox_spatial_sum({i3dl2_reverb}));
    fir.scale = fir.front + fir.rear + fir.center;
    return fir;
}

// One mono history feeds both ears. Length covers the 31 taps plus the
// largest authored delay byte (32).
struct SpatialPlayback
{
    std::array<std::array<float, 31>, 2> coeff{};
    int delay[2] = {};
    float scale = 1;
    // Duplicate the ring so the 31 taps are contiguous even across a wrap.
    std::array<float, 256> history{};
    unsigned silent_samples = 128;
    int pos = 0;
    bool enabled = false;

    // 0x2299a5 submits one target packet: SET_CURRENT_HRTF_ENTRY, the 31 taps
    // and ITD, SET_CURRENT_VOICE, then SET_VOICE_TAR_HRTF. voice+0x66 only
    // chooses the inactive entry. Azimuth, elevation and the speaker-policy
    // fold replace that target. The wait on 0xfe820010 is FIFO space for this
    // packet (0x4c bytes), not a ramp length. 0x223b2e stores the new angles
    // in one assignment and 0x22a0eb stores one volume target. This host FIR
    // replaces its coefficients in that same step. The APU's move from the
    // current HRIR page to this target is not recoverable from those writes.
    void apply(const SpatialFir& fir)
    {
        coeff = fir.coeff;
        // The signed HRIR bytes are filter shape, not an additional voice gain.
        // Match the reference emulator's L1-normalized filter targets. Keep the
        // recovered raw coefficients in SpatialFir for register comparisons.
        for (auto& ear : coeff)
        {
            float norm = 0;
            for (float tap : ear)
                norm += std::abs(tap);
            if (norm > 0)
                for (float& tap : ear)
                    tap /= norm;
        }
        delay[0] = fir.delay[0];
        delay[1] = fir.delay[1];
        scale = fir.scale;
        enabled = true;
    }

    std::array<float, 2> process(float sample)
    {
        const unsigned current = unsigned(pos);
        pos = (pos + 1) & 127;
        if (sample == 0.f)
        {
            if (silent_samples == 128) return {};
            ++silent_samples;
        }
        else silent_samples = 0;
        history[current] = history[current + 128] = sample;
        std::array<float, 2> out{};
        for (unsigned ear = 0; ear < 2; ++ear)
        {
            float acc = 0.f;
            const float* newest = history.data() + 128 + ((current - unsigned(delay[ear])) & 127);
            for (int tap = 0; tap < 31; ++tap)
                acc += coeff[ear][unsigned(tap)] * newest[-tap];
            out[ear] = acc * scale;
        }
        return out;
    }

    std::array<std::array<float, 32>, 2> process_block(const std::array<float, 32>& samples)
    {
        std::array<std::array<float, 32>, 2> out{};
        if (unsigned(delay[0]) + 30u > 128 - samples.size() || unsigned(delay[1]) + 30u > 128 - samples.size())
        {
            // A longer guest delay can still need a ring entry overwritten by this block.
            for (unsigned i = 0; i < samples.size(); ++i)
            {
                const auto ears = process(samples[i]);
                out[0][i] = ears[0];
                out[1][i] = ears[1];
            }
            return out;
        }
        const unsigned first = unsigned(pos);
        pos = (pos + 32) & 127;
        if (silent_samples == 128 && std::all_of(samples.begin(), samples.end(), [](float x) { return x == 0; }))
            return out;

        // The 32 new samples and the oldest delayed tap (32 + 30 samples
        // back) fit together in the 128-sample ring.
        for (unsigned i = 0; i < samples.size(); ++i)
        {
            const auto index = (first + i) & 127;
            history[index] = history[index + 128] = samples[i];
            silent_samples = samples[i] == 0 ? (std::min)(128u, silent_samples + 1) : 0;
        }
        for (unsigned ear = 0; ear < 2; ++ear)
        {
            // Accumulate consecutive output samples in parallel, preserving the
            // original addition order across the 31 taps in every lane.
            __m128 sums[8]{};
            for (unsigned tap = 0; tap < coeff[ear].size(); ++tap)
            {
                const auto* input = history.data() + ((first - unsigned(delay[ear]) - tap) & 127);
                const auto gain = _mm_set1_ps(coeff[ear][tap]);
                for (unsigned i = 0; i < 8; ++i)
                    sums[i] = _mm_add_ps(sums[i], _mm_mul_ps(_mm_loadu_ps(input + 4 * i), gain));
            }
            const auto volume = _mm_set1_ps(scale);
            for (unsigned i = 0; i < 8; ++i)
                _mm_storeu_ps(out[ear].data() + 4 * i, _mm_mul_ps(sums[i], volume));
        }
        return out;
    }
};

inline constexpr unsigned xbox_fir_span = 80;

inline std::array<std::array<float, xbox_fir_span>, 2> xbox_spatial_impulse(const SpatialFir& fir)
{
    SpatialPlayback playback;
    playback.apply(fir);
    std::array<std::array<float, xbox_fir_span>, 2> impulse{};
    for (unsigned n = 0; n < xbox_fir_span; ++n)
    {
        const auto ears = playback.process(n == 0 ? 1.f : 0.f);
        impulse[0][n] = ears[0];
        impulse[1][n] = ears[1];
    }
    return impulse;
}

struct SpatialStereoGain
{
    float distance = 0, azimuth = 0, elevation = 0;
    int front_db = 0, rear_db = -10000;
    float left = 1, right = 1;
};

// Stereo result of 0x2262cd, 0x2266b2 and 0x22689c for one rival voice.
// Broadband ear ratio of the selected HRIR. The audible path convolves the
// taps instead of using this ratio; it remains for the long-sample energy check.
inline SpatialStereoGain xbox_spatial_stereo(const SoundListenerState& listener,
                                            const std::array<float, 3>& source,
                                            std::uint32_t configuration = xbox_stereo_speaker_configuration)
{
    const auto position = xbox_sound_position(0, listener.position, source);
    const auto right = xbox_listener_right(listener.forward, listener.up);
    const auto angles = xbox_sound_angles(0, listener.forward, listener.up, right, position);
    const auto front_rear = xbox_sound_front_rear(
        1.f, position.distance, angles, xbox_sound_front_rear_policy(configuration));
    const auto records = xbox_sound_hrir(angles, configuration, false, xbox_hrtf_tables());
    const float base = xbox_db_to_amplitude(front_rear[0]) + xbox_db_to_amplitude(front_rear[1]);
    const float left_energy = xbox_hrir_energy(records[0]);
    const float right_energy = xbox_hrir_energy(records[1]);
    SpatialStereoGain gain;
    gain.distance = position.distance;
    gain.azimuth = angles.azimuth;
    gain.elevation = angles.elevation;
    gain.front_db = front_rear[0];
    gain.rear_db = front_rear[1];
    const float mean = std::sqrt(left_energy * right_energy);
    if (mean > 0)
    {
        gain.left = base * left_energy / mean;
        gain.right = base * right_energy / mean;
    }
    else if (left_energy == 0 && right_energy == 0)
    {
        gain.left = base;
        gain.right = base;
    }
    else if (left_energy == 0)
    {
        gain.left = 0;
        gain.right = base;
    }
    else
    {
        gain.left = base;
        gain.right = 0;
    }
    return gain;
}
}
