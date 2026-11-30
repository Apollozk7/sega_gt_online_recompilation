#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace sgt::host
{
// Authored effect11 routes four direct-plus-wet channels to dry speaker pairs.
// The cross-channel feedback has eleven frames of history at48000Hz. This
// consumes genuine GP bins6..9; it does not derive input from dry stereo.
class WetHrtf
{
    struct Pair
    {
        std::array<std::array<std::int32_t, 11>, 2> history{};
        std::array<std::int32_t, 2> filtered{};
        unsigned position = 0;
    };
    std::array<Pair, 2> pairs_{};

    static std::int32_t quantize(std::int64_t value)
    {
        return std::int32_t(std::clamp(value >> 23,
                                      std::int64_t(-8388608), std::int64_t(8388607)));
    }

public:
    using WetBlock = std::array<std::array<std::int32_t, 32>, 4>;
    using SpeakerBlock = std::array<std::array<std::int32_t, 32>, 6>;

    void reset() { pairs_ = {}; }

    void accumulate(const WetBlock& wet, SpeakerBlock& speakers)
    {
        constexpr std::int32_t decay = 0x7645a1, feedback = -0x77ced;
        constexpr std::array<unsigned, 2> speaker_pairs{0, 4};
        for (unsigned pair = 0; pair < pairs_.size(); ++pair)
        {
            auto& state = pairs_[pair];
            const unsigned base = pair * 2;
            for (unsigned frame = 0; frame < 32; ++frame)
            {
                const auto left = std::int64_t(state.filtered[0]) * decay
                    + std::int64_t(state.history[0][state.position]) * feedback;
                const auto right = std::int64_t(state.filtered[1]) * decay
                    + std::int64_t(state.history[1][state.position]) * feedback;
                state.filtered = {quantize(left), quantize(right)};
                const auto output_left = right + std::int64_t(wet[base][frame]) * 8388608;
                const auto output_right = left + std::int64_t(wet[base + 1][frame]) * 8388608;
                state.history[0][state.position] = quantize(output_left);
                state.history[1][state.position] = quantize(output_right);
                const unsigned channel = speaker_pairs[pair];
                speakers[channel][frame] = quantize(output_left
                    + std::int64_t(speakers[channel][frame]) * 8388608);
                speakers[channel + 1][frame] = quantize(output_right
                    + std::int64_t(speakers[channel + 1][frame]) * 8388608);
                state.position = (state.position + 1) % 11;
            }
        }
    }
};
} // namespace sgt::host
