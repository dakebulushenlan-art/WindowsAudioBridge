#pragma once

#include <cstddef>
#include <vector>

#include "core/AudioMatrix.h"

namespace wab
{
class AsioBridgeDriver
{
public:
    AsioBridgeDriver();

    bool initialize(std::size_t sampleRate, std::size_t blockSize);
    bool start();
    void stop();

    std::size_t inputChannels() const noexcept;
    std::size_t outputChannels() const noexcept;

    void processHostOutputs(const std::vector<const float*>& outputs, std::size_t frames);
    void fetchHostInputs(const std::vector<float*>& inputs, std::size_t frames) const;

private:
    bool m_initialized{false};
    bool m_running{false};
    std::size_t m_sampleRate{48000};
    AudioMatrix m_matrix;
};
} // namespace wab
