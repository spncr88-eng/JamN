// Track A of the machine-verifiable audio work: the channel bridging that
// sits between JUCE's output array and jamn::core::AudioCallback, pinned
// with no device, no ALSA and no JUCE type in sight.
//
// This exists because a real device cannot reach most of this logic. At
// Open(2, ...) ALSA hands over two non-null channels and nothing else, so
// the null-pointer compaction below is never exercised, and the zero-fill
// loop starts at min(numOutputChannels, denseCapacity) and so is
// unreachable below 32 channels. An end-to-end capture proves the samples
// arrive; only this file proves what happens to the awkward shapes.
//
// Labelled `app` with the rest of jamn_platform_tests: the binary links
// JUCE through the module even though this subject does not, and `ctest -L
// fast` must hold the same list under core-only and the full build
// (AGENTS.md, Fast path).
//
// Every TEST_CASE name here contains "output_channel_bridge", not only the
// tag. `ctest -R` matches test names and never tags, and exits 0 on an
// empty selection. The accept command is:
//
//     ctest --preset linux-ninja -R 'output_channel_bridge'   -> 6 tests

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <vector>

#include "jamn_platform/output_channel_bridge.h"

using jamn::platform::BridgeOutputChannels;

namespace {

// The capacity JuceAudioDevice passes, mirrored rather than shared: the
// constant is private to that class, and the bridge takes it as an
// argument precisely so this file can vary it.
constexpr int kDenseCapacity = 32;

constexpr int kFrames = 8;

// A value no correct run leaves behind, so a channel that should have been
// zero-filled and was not fails loudly rather than passing on a buffer
// that happened to start at zero.
constexpr float kGarbage = -7.5f;

// Owns the sample storage for `count` physical channels and hands out the
// pointer array JUCE would. A channel can be nulled to model an output the
// device did not enable.
class PhysicalChannels {
public:
    explicit PhysicalChannels(int count) : storage_(static_cast<std::size_t>(count)), pointers_(static_cast<std::size_t>(count)) {
        for (std::size_t channel = 0; channel < storage_.size(); ++channel) {
            storage_[channel].fill(kGarbage);
            pointers_[channel] = storage_[channel].data();
        }
    }

    void SetNull(int channel) { pointers_[static_cast<std::size_t>(channel)] = nullptr; }

    float* const* pointers() { return pointers_.data(); }
    const std::array<float, kFrames>& samples(int channel) const {
        return storage_[static_cast<std::size_t>(channel)];
    }
    bool IsUntouched(int channel) const {
        for (const float sample : storage_[static_cast<std::size_t>(channel)]) {
            if (sample != kGarbage) return false;
        }
        return true;
    }
    bool IsZeroed(int channel) const {
        for (const float sample : storage_[static_cast<std::size_t>(channel)]) {
            if (sample != 0.0f) return false;
        }
        return true;
    }

private:
    std::vector<std::array<float, kFrames>> storage_;
    std::vector<float*> pointers_;
};

}  // namespace

TEST_CASE("output_channel_bridge repacks two live channels unchanged", "[app][output_channel_bridge]") {
    PhysicalChannels physical(2);
    std::array<float*, kDenseCapacity> dense{};

    const int usable = BridgeOutputChannels(physical.pointers(), 2, kFrames, dense.data(), kDenseCapacity);

    // The identity case, and the only one a real 2-channel device reaches.
    REQUIRE(usable == 2);
    REQUIRE(dense[0] == physical.pointers()[0]);
    REQUIRE(dense[1] == physical.pointers()[1]);
}

TEST_CASE("output_channel_bridge compacts around a null channel", "[app][output_channel_bridge]") {
    PhysicalChannels physical(3);
    physical.SetNull(1);
    std::array<float*, kDenseCapacity> dense{};

    const int usable = BridgeOutputChannels(physical.pointers(), 3, kFrames, dense.data(), kDenseCapacity);

    // Pinning the existing behaviour, not asserting a preference. With
    // initialise(0, 2, ...) JUCE enables the first N outputs and nulls the
    // rest, so "write to the enabled channels in order" is the correct
    // mapping and the dense count drops rather than leaving a hole.
    REQUIRE(usable == 2);
    REQUIRE(dense[0] == physical.pointers()[0]);
    REQUIRE(dense[1] == physical.pointers()[2]);
}

TEST_CASE("output_channel_bridge returns zero when every channel is null", "[app][output_channel_bridge]") {
    PhysicalChannels physical(2);
    physical.SetNull(0);
    physical.SetNull(1);
    std::array<float*, kDenseCapacity> dense{};

    const int usable = BridgeOutputChannels(physical.pointers(), 2, kFrames, dense.data(), kDenseCapacity);

    // The callback still gets a valid array, just an empty one - it is
    // dense.data() either way, and never a null pointer.
    REQUIRE(usable == 0);
    REQUIRE(dense.data() != nullptr);
}

TEST_CASE("output_channel_bridge zero-fills channels beyond the dense capacity", "[app][output_channel_bridge]") {
    constexpr int kPhysical = 40;
    PhysicalChannels physical(kPhysical);
    std::array<float*, kDenseCapacity> dense{};

    const int usable =
        BridgeOutputChannels(physical.pointers(), kPhysical, kFrames, dense.data(), kDenseCapacity);

    // The only case that reaches the zero-fill loop at all.
    REQUIRE(usable == kDenseCapacity);
    for (int channel = 0; channel < kDenseCapacity; ++channel) {
        REQUIRE(dense[channel] == physical.pointers()[channel]);
        // Packed, not written: the callback has not run yet, so a mapped
        // channel must still hold what it held before.
        REQUIRE(physical.IsUntouched(channel));
    }
    for (int channel = kDenseCapacity; channel < kPhysical; ++channel) {
        REQUIRE(physical.IsZeroed(channel));
    }
}

TEST_CASE("output_channel_bridge zero-fills past the capacity while compacting below it",
          "[app][output_channel_bridge]") {
    constexpr int kPhysical = 40;
    PhysicalChannels physical(kPhysical);
    physical.SetNull(5);
    physical.SetNull(37);
    std::array<float*, kDenseCapacity> dense{};

    const int usable =
        BridgeOutputChannels(physical.pointers(), kPhysical, kFrames, dense.data(), kDenseCapacity);

    // One null below the capacity drops the dense count by one; a null
    // above it is skipped by the fill rather than dereferenced.
    REQUIRE(usable == kDenseCapacity - 1);
    REQUIRE(dense[4] == physical.pointers()[4]);
    REQUIRE(dense[5] == physical.pointers()[6]);
    for (int channel = kDenseCapacity; channel < kPhysical; ++channel) {
        if (channel == 37) continue;
        REQUIRE(physical.IsZeroed(channel));
    }
}

TEST_CASE("output_channel_bridge maps dense writes onto the physical channels it selected",
          "[app][output_channel_bridge]") {
    PhysicalChannels physical(4);
    physical.SetNull(1);
    std::array<float*, kDenseCapacity> dense{};

    const int usable = BridgeOutputChannels(physical.pointers(), 4, kFrames, dense.data(), kDenseCapacity);
    REQUIRE(usable == 3);

    // The positive control. Everything above checks pointers; this checks
    // that samples written through the dense array actually land on the
    // physical channels the bridge chose, which is the property the
    // callback depends on.
    for (int channel = 0; channel < usable; ++channel) {
        for (int frame = 0; frame < kFrames; ++frame) {
            dense[channel][frame] = static_cast<float>(channel * kFrames + frame);
        }
    }

    for (int frame = 0; frame < kFrames; ++frame) {
        REQUIRE(physical.samples(0)[frame] == static_cast<float>(frame));
        REQUIRE(physical.samples(2)[frame] == static_cast<float>(kFrames + frame));
        REQUIRE(physical.samples(3)[frame] == static_cast<float>(2 * kFrames + frame));
    }
    // The skipped channel is null, so nothing was written through it - and
    // the ramp must not have run off the end of channel 0 into it either.
    REQUIRE(physical.pointers()[1] == nullptr);
}
