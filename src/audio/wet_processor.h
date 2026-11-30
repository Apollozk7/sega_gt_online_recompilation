#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

// Independent arithmetic model of the authored delay network. No instruction
// interpreter, address space, DMA emulator or original program is used here.
namespace sgt::host
{
struct WetParameters
{
    std::array<int, 19> taps{};
    std::array<int, 8> feedback_taps{};
    std::array<int, 8> reflection_matrix{};
    int feedback_gain = 0, additional_gain = 0;
    std::array<int, 6> wet_gains{};
    std::array<std::array<int, 2>, 10> damping{};
};

class WetProcessor
{
    using Vector = std::array<int, 16>;
    struct Ring
    {
        std::vector<int> samples;
        int write = 0;

        void read_block(int& cursor, Vector& block) const
        {
            const auto offset = size_t(cursor / 4);
            const auto count = std::min(block.size(), samples.size() - offset);
            std::copy_n(samples.data() + offset, count, block.data());
            std::copy_n(samples.data(), block.size() - count, block.data() + count);
            cursor = next_cursor(cursor);
        }

        void write_block(const Vector& block)
        {
            const auto offset = size_t(write / 4);
            const auto count = std::min(block.size(), samples.size() - offset);
            std::copy_n(block.data(), count, samples.data() + offset);
            std::copy_n(block.data() + count, block.size() - count, samples.data());
            write = next_cursor(write);
        }

        int next_cursor(int cursor) const
        {
            const int end = int(samples.size() * 4);
            cursor += int(sizeof(Vector));
            return cursor >= end ? cursor - end : cursor;
        }
    };
    inline static constexpr std::array<int, 14> capacities{24000, 24000, 24000, 24000, 2720, 2448,  2560,
                                                           2880,  5568,  6736,  8176,  9904, 96000, 96000};
    inline static constexpr std::array<int, 31> sources{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0, 1,
                                                        1, 2, 2, 3, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
    inline static constexpr std::array<int, 19> changing_taps{0,  1,  2,  3,  4,  5,  6,  7,  8, 9,
                                                              10, 11, 12, 21, 22, 23, 24, 29, 30};
    inline static constexpr std::array<int, 14> written_vectors{0, 14, 16, 18, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    std::array<Ring, 14> rings_{};
    std::array<int, 31> positions_{};
    std::array<Vector, 31> buffers_{};
    std::array<int, 10> filtered_{};
    std::array<int, 6> gains_{};
    WetParameters parameters_{};
    unsigned tap_ = 0, fade_frame_ = 0, smooth_frame_ = 0;
    bool retargeting_ = true, smoothing_ = true;
    int fade_gain_ = 0x7f0000, fade_increment_ = -0x10000;

    static int clamp(std::int64_t value)
    {
        return int(std::clamp(value, std::int64_t(-8388608), std::int64_t(8388607)));
    }
    static int floor(std::int64_t value)
    {
        return clamp(value >> 23);
    }
    static std::int64_t rounded(std::int64_t value)
    {
        // Q23 products fit in 48 bits. Bias a tie upward only for an odd quotient.
        return (value + 0x3fffff + ((value >> 23) & 1)) >> 23;
    }
    static int aligned(int value)
    {
        return value & ~15;
    }
    static WetParameters coefficients(WetParameters value)
    {
        // Original parameter DWORDs enter signed24 DSP coefficient storage.
        // In particular the silent preset's raw0x800000 means negative unity.
        const auto signed24 = [](int coefficient)
        {
            const unsigned bits = unsigned(coefficient) & 0xffffff;
            return bits & 0x800000 ? int(bits) - 16777216 : int(bits);
        };
        for (auto& coefficient : value.reflection_matrix)
            coefficient = signed24(coefficient);
        value.feedback_gain = signed24(value.feedback_gain);
        value.additional_gain = signed24(value.additional_gain);
        for (auto& coefficient : value.wet_gains)
            coefficient = signed24(coefficient);
        for (auto& pair : value.damping)
            for (auto& coefficient : pair)
                coefficient = signed24(coefficient);
        return value;
    }
    int position(unsigned ring, int delay) const
    {
        int value = aligned(rings_[ring].write - delay);
        value %= capacities[ring];
        if (value < 0)
            value += capacities[ring];
        return value;
    }
    void static_positions()
    {
        for (unsigned i = 0; i < 8; ++i)
            positions_[13 + i] = position(i / 2, parameters_.feedback_taps[i]);
        for (unsigned i = 0; i < 4; ++i)
            positions_[25 + i] = position(8 + i, capacities[8 + i]);
    }
    void damp(Vector &samples, unsigned filter)
    {
        for (auto &sample : samples)
        {
            filtered_[filter] = floor(std::int64_t(filtered_[filter]) * parameters_.damping[filter][0] +
                                      std::int64_t(sample) * parameters_.damping[filter][1]);
            sample = filtered_[filter];
        }
    }
    static void add(Vector &destination, const Vector &source)
    {
        for (unsigned i = 0; i < 16; ++i)
            destination[i] = clamp(std::int64_t(destination[i]) + source[i]);
    }
    static void multiply(Vector &values, int gain)
    {
        for (auto &value : values)
            value = floor(std::int64_t(value) * gain);
    }
    static void add_scaled(Vector &destination, const Vector &source, int gain)
    {
        for (unsigned i = 0; i < 16; ++i)
            destination[i] =
                clamp(rounded(std::int64_t(destination[i]) * 8388608 + std::int64_t(source[i]) * gain));
    }

  public:
    using Input = std::array<int, 32>;
    using Output = std::array<std::array<int, 32>, 4>;
    explicit WetProcessor(const WetParameters &parameters)
        : parameters_(coefficients(parameters))
    {
        gains_ = parameters_.wet_gains;
        for (unsigned i = 0; i < 14; ++i)
            rings_[i].samples.resize(capacities[i] / 4);
        for (unsigned i = 0; i < 19; ++i)
        {
            const auto reader = changing_taps[i];
            positions_[reader] = position(sources[reader], parameters_.taps[i]);
        }
        static_positions();
    }
    void parameters(const WetParameters &value)
    {
        parameters_ = coefficients(value);
        filtered_ = {};
        static_positions();
        tap_ = fade_frame_ = smooth_frame_ = 0;
        retargeting_ = smoothing_ = true;
        fade_gain_ = 0x7f0000;
        fade_increment_ = -0x10000;
    }
    Output process(const Input &input, const Output &direct = {})
    {
        for (unsigned reader = 0; reader < 31; ++reader)
        {
            auto &ring = rings_[sources[reader]];
            ring.read_block(positions_[reader], buffers_[reader]);
        }
        Vector incoming{};
        for (unsigned frame = 0; frame < 32; ++frame)
        {
            // Original input headroom precedes its damping/half-rate selection.
            const int sample = floor(std::int64_t(input[frame]) * 0x400000);
            filtered_[0] = floor(std::int64_t(filtered_[0]) * parameters_.damping[0][0] +
                                 std::int64_t(sample) * parameters_.damping[0][1]);
            if (!(frame & 1))
                incoming[frame / 2] = filtered_[0];
        }
        if (smoothing_)
        {
            if (smooth_frame_ == 336)
            {
                gains_ = parameters_.wet_gains;
                smoothing_ = false;
            }
            else
            {
                for (unsigned i = 0; i < 6; ++i)
                    gains_[i] = floor(std::int64_t(gains_[i] - parameters_.wet_gains[i]) * 0x7c49ba +
                                      std::int64_t(parameters_.wet_gains[i]) * 8388608);
                ++smooth_frame_;
            }
        }
        if (retargeting_)
        {
            // Original tap-chain termination also stops gain convergence.
            if (tap_ == 19)
            {
                retargeting_ = false;
                smoothing_ = false;
            }
            else if (fade_frame_ == 256)
            {
                ++tap_;
                fade_frame_ = 0;
                fade_gain_ = 0x7f0000;
                fade_increment_ = -0x10000;
            }
            else
            {
                const auto reader = changing_taps[tap_];
                if (fade_frame_ == 128)
                {
                    positions_[reader] = position(sources[reader], std::max(parameters_.taps[tap_] - 64, 0));
                    fade_increment_ = 0x10000;
                }
                for (auto &value : buffers_[reader])
                {
                    value = floor(std::int64_t(value) * fade_gain_);
                    fade_gain_ += fade_increment_;
                }
                fade_frame_ += 16;
            }
        }
        for (unsigned i = 1; i <= 4; ++i)
            add(buffers_[i], buffers_[0]);
        constexpr std::array<int, 4> early_scale{-3355443, 3355443, -3355443, -3355443};
        for (unsigned i = 0; i < 4; ++i)
            add_scaled(buffers_[1 + i], buffers_[21 + i], early_scale[i]);
        for (unsigned lane = 0; lane < 4; ++lane)
            for (unsigned tap = 0; tap < 2; ++tap)
                add_scaled(buffers_[25 + lane], buffers_[5 + lane * 2 + tap],
                           parameters_.reflection_matrix[lane * 2 + tap]);
        for (unsigned i = 0; i < 16; ++i)
        {
            buffers_[9][i] = clamp(std::int64_t(buffers_[14][i]) + buffers_[15][i]);
            buffers_[10][i] = clamp(std::int64_t(buffers_[13][i]) + buffers_[16][i]);
        }
        add(buffers_[9], buffers_[17]);
        add(buffers_[10], buffers_[18]);
        add(buffers_[9], buffers_[20]);
        add(buffers_[10], buffers_[19]);
        for (unsigned i = 0; i < 16; ++i)
            buffers_[11][i] = clamp(std::int64_t(buffers_[9][i]) + buffers_[10][i]);
        multiply(buffers_[11], parameters_.additional_gain);
        multiply(buffers_[9], parameters_.feedback_gain);
        multiply(buffers_[10], parameters_.feedback_gain);
        add(buffers_[9], buffers_[29]);
        add(buffers_[10], buffers_[30]);
        buffers_[29] = buffers_[9];
        buffers_[30] = buffers_[10];
        damp(buffers_[9], 8);
        damp(buffers_[10], 9);
        for (unsigned i = 0; i < 3; ++i)
            damp(buffers_[14 + i * 2], 1 + i);
        // The four coefficients are +1/2 on the diagonal and -1/2 elsewhere.
        // Each multiply-accumulate rounds to nearest even before the next tap.
        for (unsigned lane = 0; lane < 4; ++lane)
            for (unsigned frame = 0; frame < 16; ++frame)
            {
                int value = 0;
                for (unsigned source = 0; source < 4; ++source)
                {
                    const auto sample = buffers_[25 + source][frame];
                    const auto twice = 2 * value + (source == lane ? sample : -sample);
                    const auto whole = twice >> 1;
                    value = whole + (twice & whole & 1);
                }
                buffers_[5 + lane][frame] = clamp(value);
            }
        for (unsigned i = 0; i < 4; ++i)
        {
            add(buffers_[5 + i], buffers_[11]);
            damp(buffers_[5 + i], 4 + i);
        }
        buffers_[0] = incoming;
        Output output{};
        for (unsigned pair = 0; pair < 2; ++pair)
            for (unsigned frame = 0; frame < 16; ++frame)
                for (unsigned side = 0; side < 2; ++side)
                {
                    auto value = std::int64_t(buffers_[1 + pair * 2 + side][frame]) * gains_[pair * 2 + side];
                    value = rounded(value + std::int64_t(buffers_[25 + pair * 2 + side][frame]) * gains_[4]) *
                            8388608;
                    value = rounded(value + std::int64_t(buffers_[29 + pair][frame]) * (gains_[5] >> 1));
                    const unsigned channel = pair * 2 + side;
                    // Authored output bins already contain direct 3D voices.
                    for (unsigned sample = frame * 2; sample < frame * 2 + 2; ++sample)
                        output[channel][sample] = clamp(value * 128 + direct[channel][sample]);
                }
        for (unsigned ring = 0; ring < 14; ++ring)
        {
            rings_[ring].write_block(buffers_[written_vectors[ring]]);
        }
        return output;
    }
};
} // namespace sgt::host
