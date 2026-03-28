#include <array>
#include <cstddef>
#include <iostream>
#include <vector>

#include "driver/AsioBridgeDriver.h"

int main()
{
    constexpr std::size_t kFrames = 256;
    constexpr std::size_t kChannels = wab::BridgeConfig::kChannelCount;

    wab::AsioBridgeDriver driver;
    if (!driver.initialize(48000, kFrames) || !driver.start())
    {
        std::cerr << "Driver init failed\n";
        return 1;
    }

    std::vector<std::vector<float>> output(kChannels, std::vector<float>(kFrames, 0.0f));
    std::vector<std::vector<float>> input(kChannels, std::vector<float>(kFrames, 0.0f));
    std::vector<const float*> outPtrs;
    std::vector<float*> inPtrs;
    outPtrs.reserve(kChannels);
    inPtrs.reserve(kChannels);

    for (std::size_t ch = 0; ch < kChannels; ++ch)
    {
        output[ch][0] = static_cast<float>(ch);
        outPtrs.push_back(output[ch].data());
        inPtrs.push_back(input[ch].data());
    }

    driver.processHostOutputs(outPtrs, kFrames);
    driver.fetchHostInputs(inPtrs, kFrames);
    driver.stop();

    std::cout << "Pass-through sample check:\n";
    for (std::size_t ch = 0; ch < 4; ++ch)
    {
        std::cout << "  ch" << ch << ": " << input[ch][0] << "\n";
    }

    return 0;
}
