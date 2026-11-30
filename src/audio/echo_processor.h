#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace sgt::host
{
// Authored DSP effect3 consumes mono bin11 and adds its delayed output to the
// private center bus. Controller gain changes affect feedback, not input gain.
class EchoProcessor
{
    std::array<std::int32_t, 4096> history_{};
    unsigned position_ = 0;

    static std::int32_t saturate(std::int64_t value)
    {
        return std::int32_t(std::clamp(value, std::int64_t(-8388608), std::int64_t(8388607)));
    }

public:
    using Block = std::array<std::int32_t, 32>;

    void reset()
    {
        history_.fill(0);
        position_ = 0;
    }

    void accumulate(const Block& mono, Block& center, std::int32_t feedback)
    {
        for (unsigned frame = 0; frame < mono.size(); ++frame)
        {
            const auto delayed = history_[position_];
            center[frame] = saturate(std::int64_t(center[frame]) + delayed);
            history_[position_] = saturate(std::int64_t(mono[frame])
                + ((std::int64_t(delayed) * feedback) >> 23));
            position_ = (position_ + 1) % history_.size();
        }
    }
};
} // namespace sgt::host
