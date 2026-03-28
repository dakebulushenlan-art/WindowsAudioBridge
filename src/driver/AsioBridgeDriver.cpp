#include "driver/AsioBridgeDriver.h"

#include <algorithm>

namespace wab
{
AsioBridgeDriver::AsioBridgeDriver()
    : m_matrix(BridgeConfig::kChannelCount, BridgeConfig::kDefaultBlockSize)
{
}

bool AsioBridgeDriver::initialize(const std::size_t sampleRate, const std::size_t blockSize)
{
    if (sampleRate == 0 || blockSize == 0)
    {
        return false;
    }

    m_sampleRate = sampleRate;
    m_matrix = AudioMatrix(BridgeConfig::kChannelCount, blockSize);
    m_initialized = true;
    m_running = false;
    return true;
}

bool AsioBridgeDriver::start()
{
    if (!m_initialized)
    {
        return false;
    }

    m_running = true;
    return true;
}

void AsioBridgeDriver::stop()
{
    m_running = false;
    m_matrix.clear();
}

std::size_t AsioBridgeDriver::inputChannels() const noexcept
{
    return BridgeConfig::kChannelCount;
}

std::size_t AsioBridgeDriver::outputChannels() const noexcept
{
    return BridgeConfig::kChannelCount;
}

void AsioBridgeDriver::processHostOutputs(const std::vector<const float*>& outputs, const std::size_t frames)
{
    if (!m_running)
    {
        return;
    }

    const std::size_t count = std::min(outputs.size(), BridgeConfig::kChannelCount);
    for (std::size_t ch = 0; ch < count; ++ch)
    {
        m_matrix.writeOutputChannel(ch, outputs[ch], frames);
    }
}

void AsioBridgeDriver::fetchHostInputs(const std::vector<float*>& inputs, const std::size_t frames) const
{
    if (!m_running)
    {
        return;
    }

    const std::size_t count = std::min(inputs.size(), BridgeConfig::kChannelCount);
    for (std::size_t ch = 0; ch < count; ++ch)
    {
        m_matrix.readInputChannel(ch, inputs[ch], frames);
    }
}
} // namespace wab
