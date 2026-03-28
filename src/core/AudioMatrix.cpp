#include "core/AudioMatrix.h"

#include <algorithm>
#include <stdexcept>

namespace wab
{
AudioMatrix::AudioMatrix(const std::size_t channels, const std::size_t blockSize)
    : m_channels(channels),
      m_blockSize(blockSize),
      m_interleaved(channels * blockSize, 0.0f)
{
    if (channels == 0 || blockSize == 0)
    {
        throw std::invalid_argument("channels and blockSize must be positive");
    }
}

std::size_t AudioMatrix::channels() const noexcept
{
    return m_channels;
}

std::size_t AudioMatrix::blockSize() const noexcept
{
    return m_blockSize;
}

void AudioMatrix::writeOutputChannel(const std::size_t channel, const float* input, const std::size_t frames)
{
    if (channel >= m_channels || input == nullptr)
    {
        return;
    }

    const std::size_t copyFrames = std::min(frames, m_blockSize);
    const std::size_t base = channel * m_blockSize;
    std::copy_n(input, copyFrames, m_interleaved.begin() + static_cast<std::ptrdiff_t>(base));
}

void AudioMatrix::readInputChannel(const std::size_t channel, float* output, const std::size_t frames) const
{
    if (channel >= m_channels || output == nullptr)
    {
        return;
    }

    const std::size_t copyFrames = std::min(frames, m_blockSize);
    const std::size_t base = channel * m_blockSize;
    std::copy_n(m_interleaved.begin() + static_cast<std::ptrdiff_t>(base), copyFrames, output);
}

void AudioMatrix::clear()
{
    std::fill(m_interleaved.begin(), m_interleaved.end(), 0.0f);
}
} // namespace wab
