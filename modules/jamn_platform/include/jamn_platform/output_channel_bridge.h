#pragma once

namespace jamn::platform {

// Repacks JUCE's output channel array into the dense array
// jamn::core::AudioCallback expects, and zeroes any channel the callback
// will not reach. Returns the dense channel count. No JUCE types, so the
// behaviour is testable without a device - see KeyNoteInput for the same
// "lives in jamn_platform, includes no JUCE" shape.
//
// Real-time code: it runs inside the audio callback's RealtimeScope, so it
// allocates nothing and takes no lock.
int BridgeOutputChannels(float* const* outputChannelData,
                         int numOutputChannels,
                         int numSamples,
                         float** dense,
                         int denseCapacity) noexcept;

}  // namespace jamn::platform
