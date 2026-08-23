#include "jamn_platform/output_channel_bridge.h"

#include <algorithm>

namespace jamn::platform {

int BridgeOutputChannels(float* const* outputChannelData,
                         int numOutputChannels,
                         int numSamples,
                         float** dense,
                         int denseCapacity) noexcept {
    const int usable = std::min(numOutputChannels, denseCapacity);
    int usableChannels = 0;
    for (int channel = 0; channel < usable; ++channel) {
        if (outputChannelData[channel] != nullptr) {
            dense[usableChannels++] = outputChannelData[channel];
        }
    }

    // Any channel beyond denseCapacity still holds undefined data and
    // would play back as noise if left untouched - JUCE's own header warns
    // that unopened/unfiltered channels are not pre-zeroed.
    for (int channel = usable; channel < numOutputChannels; ++channel) {
        if (outputChannelData[channel] != nullptr) {
            std::fill_n(outputChannelData[channel], numSamples, 0.0f);
        }
    }

    return usableChannels;
}

}  // namespace jamn::platform
