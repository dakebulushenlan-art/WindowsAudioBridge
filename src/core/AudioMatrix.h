#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace wab
{
struct BridgeConfig
{
    static constexpr std::size_t kChannelCount = 130;
    static constexpr std::size_t kDefaultBlockSize = 1024;
};

class AudioMatrix
{
public:
    AudioMatrix(std::size_t channels, std::size_t blockSize);

    std::size_t channels() const noexcept;
    std::size_t blockSize() const noexcept;

    void writeOutputChannel(std::size_t channel, const float* input, std::size_t frames);
    void readInputChannel(std::size_t channel, float* output, std::size_t frames) const;

    void clear();

private:
    std::size_t m_channels;
    std::size_t m_blockSize;
    std::vector<float> m_interleaved;
};
} // namespace wab
