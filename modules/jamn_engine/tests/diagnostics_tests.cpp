// T6.3a: the diagnostics snapshot the audio thread pushes to a panel, and
// the two read-only accessors that made it possible. No JUCE, no device, no
// display - the whole crossing is exercised here, and only the rendering is
// left for the maintainer at a machine.
//
// Every TEST_CASE name here contains "diagnostics", not only the tag.
// `ctest -R` matches test names and never tags, and exits 0 on an empty
// selection. The accept command is:
//
//     ctest --preset core-only -R 'diagnostics'   -> 8 tests
//
// The load-bearing case is the speculative-allocation one, and its comment
// explains why the obvious version of that test passes for the bug too.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "jamn_core/realtime_scope.h"
#include "jamn_engine/audio_runtime.h"
#include "jamn_engine/event_scheduler.h"
#include "jamn_engine/jitter_buffer.h"
#include "jamn_engine/peer_runtime.h"
#include "jamn_net/sim_transport.h"
#include "jamn_proto/note_event.h"

using jamn::engine::AudioRuntime;
using jamn::engine::EventScheduler;
using jamn::engine::JitterBuffer;
using jamn::engine::PeerRuntime;
using jamn::net::LinkConfig;
using jamn::net::PeerId;
using jamn::net::SimNetwork;
using jamn::net::SimTransport;
using jamn::proto::NoteEvent;
using jamn::proto::NoteEventKind;

namespace {

constexpr std::int64_t kStepUs = 1000;
constexpr std::int64_t kLinkDelayUs = 5000;
constexpr double kSampleRate = 48'000.0;
constexpr int kBlockFrames = 128;
constexpr std::int64_t kBlockNs = 2'666'667;
// 100ms of publish interval against a 2.667ms block.
constexpr std::size_t kBlocksPerPublish = 38;

NoteEvent NoteOn(std::uint8_t pitch) {
    NoteEvent event;
    event.kind = NoteEventKind::kNoteOn;
    event.a = pitch;
    return event;
}

NoteEvent NoteOff(std::uint8_t pitch) {
    NoteEvent event;
    event.kind = NoteEventKind::kNoteOff;
    event.a = pitch;
    return event;
}

// A node that never connects to anything, so every slot reads kNoPeer. What
// the speculative-allocation case needs: a full table of empty slots for the
// publish to walk.
struct LoneNode {
    LoneNode() : net(1), transport(net.CreateNode(0)), runtime(transport) {}

    SimNetwork net;
    SimTransport& transport;
    PeerRuntime runtime;
};

struct TwoNodes {
    explicit TwoNodes(std::uint64_t seed)
        : net(seed), ta(net.CreateNode(0)), tb(net.CreateNode(1)), a(ta), b(tb) {
        LinkConfig cfg;
        cfg.delayUs = kLinkDelayUs;
        net.SetLinkConfig(0, 1, cfg);
        net.SetLinkConfig(1, 0, cfg);
        net.Connect(0, 1);
    }

    void RunUntil(std::int64_t untilUs) {
        for (; nowUs <= untilUs; nowUs += kStepUs) {
            a.Service(nowUs);
            b.Service(nowUs);
            net.Advance(kStepUs);
        }
    }

    SimNetwork net;
    SimTransport& ta;
    SimTransport& tb;
    PeerRuntime a;
    PeerRuntime b;
    std::int64_t nowUs = 0;
};

struct AudioSide {
    AudioSide() { audio.Prepare(kSampleRate, kBlockFrames); }

    std::size_t Block(PeerRuntime* runtime) {
        std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
        const std::size_t count = audio.Service(runtime, frames, steadyNs, buffer.data(), buffer.size());
        frames += kBlockFrames;
        steadyNs += kBlockNs;
        return count;
    }

    void BlocksUntil(PeerRuntime& runtime, std::int64_t untilNs) {
        while (steadyNs <= untilNs) Block(&runtime);
    }

    AudioRuntime audio;
    std::int64_t frames = 0;
    std::int64_t steadyNs = 0;
};

// Empties the ring, returning how many snapshots were waiting and keeping
// the newest - which is what a panel does, since a reader wants the current
// state and has no use for the ones it missed.
std::size_t Drain(AudioRuntime& audio, AudioRuntime::DiagnosticsSnapshot* newest = nullptr) {
    AudioRuntime::DiagnosticsSnapshot snapshot;
    std::size_t count = 0;
    while (audio.PopDiagnostics(snapshot)) {
        ++count;
        if (newest != nullptr) *newest = snapshot;
    }
    return count;
}

std::size_t OccupiedSlot(const PeerRuntime& runtime) {
    for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
        if (runtime.PeerAt(index) != PeerRuntime::kNoPeer) return index;
    }
    return PeerRuntime::kMaxPeers;
}

}  // namespace

TEST_CASE("diagnostics publishes at its own cadence, not once per block", "[diagnostics]") {
    LoneNode node;
    AudioSide side;

    // One second of blocks. Draining every block so the ring's depth cannot
    // be what limits the count - this is measuring the producer.
    constexpr std::size_t kBlocks = 375;
    std::size_t published = 0;
    for (std::size_t block = 0; block < kBlocks; ++block) {
        side.Block(&node.runtime);
        published += Drain(side.audio);
    }

    // ~11: one on the first block, then one per 100ms. The point of the
    // assertion is the order of magnitude, not the exact figure - a publish
    // per block would read 375, and flooding a 4-deep ring in three blocks
    // is precisely what the rate cap exists to prevent.
    REQUIRE(published >= 8);
    REQUIRE(published <= 14);
    REQUIRE(published < kBlocks / 10);
}

TEST_CASE("diagnostics reports a peer's transit, playout target and offset", "[diagnostics]") {
    TwoNodes nodes(1);
    AudioSide side;

    nodes.RunUntil(200'000);
    const std::size_t slot = OccupiedSlot(nodes.a);
    REQUIRE(slot < PeerRuntime::kMaxPeers);

    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(64), nodes.nowUs));
    nodes.RunUntil(400'000);
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000);

    AudioRuntime::DiagnosticsSnapshot snapshot;
    REQUIRE(Drain(side.audio, &snapshot) > 0);

    const AudioRuntime::PeerDiagnostics& row = snapshot.peers[slot];
    REQUIRE(row.peer == nodes.a.PeerAt(slot));
    REQUIRE(row.peer != PeerRuntime::kNoPeer);
    // A note went through this peer's jitter buffer, so it has a target. The
    // block-period floor alone guarantees it is above zero.
    //
    // **Do not lengthen the RunUntil above past ~1.8s.** This sim ends short
    // of the peer's first clock lock, and that lock discards the peer's
    // transit history - CurrentTargetUs reads the reset field raw, so this
    // would flip to 0 and fail. Safe by where the sim stops, not by anything
    // structural.
    REQUIRE(row.playoutTargetUs > 0);
    REQUIRE(row.p99TransitUs >= 0);
    REQUIRE(row.lateDrops == 0);
    REQUIRE(snapshot.nowUs > 0);
}

TEST_CASE("diagnostics clears a departed peer's row rather than reporting stale numbers", "[diagnostics]") {
    TwoNodes nodes(7);
    AudioSide side;

    nodes.RunUntil(200'000);
    const std::size_t slot = OccupiedSlot(nodes.a);
    REQUIRE(slot < PeerRuntime::kMaxPeers);

    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(64), nodes.nowUs));
    nodes.RunUntil(400'000);
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000);

    AudioRuntime::DiagnosticsSnapshot occupied;
    REQUIRE(Drain(side.audio, &occupied) > 0);
    REQUIRE(occupied.peers[slot].peer != PeerRuntime::kNoPeer);
    // Same first-lock hazard as the case above: this reading is only nonzero
    // because the sim stops short of ~1.8s, and lengthening the RunUntil
    // above would zero it.
    REQUIRE(occupied.peers[slot].playoutTargetUs > 0);

    const PeerId departing = nodes.a.PeerAt(slot);
    nodes.ta.Disconnect(departing);
    nodes.RunUntil(nodes.nowUs + 100'000);
    REQUIRE(nodes.a.PeerAt(slot) == PeerRuntime::kNoPeer);

    // Past the publish interval, so at least one snapshot is taken after the
    // departure rather than before it.
    for (std::size_t block = 0; block <= kBlocksPerPublish + 1; ++block) side.Block(&nodes.a);

    AudioRuntime::DiagnosticsSnapshot afterLeaving;
    REQUIRE(Drain(side.audio, &afterLeaving) > 0);
    REQUIRE(afterLeaving.peers[slot].peer == PeerRuntime::kNoPeer);
    // Not merely a changed id: every number that described the departed peer
    // has to go with it, or the panel keeps rendering a peer who left.
    REQUIRE(afterLeaving.peers[slot].playoutTargetUs == 0);
    REQUIRE(afterLeaving.peers[slot].p99TransitUs == 0);
    REQUIRE(afterLeaving.peers[slot].lateDrops == 0);
}

TEST_CASE("diagnostics never allocates a scheduler slot for a peer that never played", "[diagnostics]") {
    // **The obvious version of this test passes for the bug.** A publish
    // written against JitterBufferFor reads PeerAt(slot) as kNoPeer (0xFFFF)
    // for every empty slot and asks for that id's buffer eight times;
    // find-existing succeeds after the first, so it claims exactly *one*
    // slot, for a peer id that cannot exist, and peersExhausted() stays 0.
    // Asserting only "peersExhausted() == 0 after publishing" therefore
    // proves nothing.
    //
    // Filling the table afterwards is what separates them: with a phantom
    // holding one of the eight, the eighth real peer falls through to the
    // over-capacity path and the counter moves.
    LoneNode node;
    AudioSide side;

    for (std::size_t block = 0; block < kBlocksPerPublish * 4; ++block) {
        side.Block(&node.runtime);
        Drain(side.audio);
    }
    REQUIRE(side.audio.scheduler().peersExhausted() == 0);

    for (PeerId peer = 0; peer < EventScheduler::kMaxPeers; ++peer) {
        side.audio.scheduler().JitterBufferFor(peer);
    }
    REQUIRE(side.audio.scheduler().peersExhausted() == 0);

    // And every one of them is genuinely present, rather than sharing the
    // fallback slot the counter would have reported.
    for (PeerId peer = 0; peer < EventScheduler::kMaxPeers; ++peer) {
        REQUIRE(side.audio.scheduler().JitterBufferIfPresent(peer) != nullptr);
    }
}

TEST_CASE("diagnostics reads a playout target without advancing the shrink schedule", "[diagnostics]") {
    // CurrentTargetUs must observe what PlayoutTargetUs left behind, not
    // evaluate it: PlayoutTargetUs grows the target, advances its own clock
    // and consumes one interval of a late event's owed grace, so a panel
    // polling it at 10Hz would drive the shrink rather than watch it.
    JitterBuffer watched;
    JitterBuffer control;
    watched.SetMinTargetUs(2666);
    control.SetMinTargetUs(2666);

    // Long enough to get past the grace the late events owe and into real
    // shrinking: each ReportLateEvent buys one kShrinkIntervalUs of grace,
    // and shrinking only starts once that is spent.
    constexpr std::int64_t kSpanUs = 60'000'000;
    constexpr std::int64_t kLateUntilUs = 2'000'000;
    constexpr std::int64_t kStep = 250'000;
    std::int64_t peakUs = 0;

    for (std::int64_t nowUs = 0; nowUs < kSpanUs; nowUs += kStep) {
        if (nowUs < kLateUntilUs) {
            watched.RecordTransit(40'000, nowUs);
            control.RecordTransit(40'000, nowUs);
            watched.ReportLateEvent(nowUs);
            control.ReportLateEvent(nowUs);
        }

        // The reader, at a far higher rate than the shrink interval - which
        // is exactly the shape that would corrupt it.
        for (int poll = 0; poll < 10; ++poll) {
            watched.CurrentTargetUs();
            watched.P99TransitUs(nowUs);
        }

        REQUIRE(watched.PlayoutTargetUs(nowUs) == control.PlayoutTargetUs(nowUs));
        REQUIRE(watched.LateEventGraceOwed() == control.LateEventGraceOwed());
        peakUs = std::max(peakUs, watched.CurrentTargetUs());
    }

    // The run has to actually exercise growth *and* shrink, or it proves
    // nothing: a target that never moved would compare equal whatever the
    // reader did, and the polling above would be watching a constant.
    REQUIRE(peakUs > 40'000);
    REQUIRE(watched.CurrentTargetUs() < peakUs);
    REQUIRE(watched.CurrentTargetUs() == control.CurrentTargetUs());
}

TEST_CASE("diagnostics counts a late drop but not a late note-off", "[diagnostics]") {
    EventScheduler scheduler;
    constexpr PeerId kPeer = 3;
    // Far past kLateDropThresholdUs however the playout target lands.
    constexpr std::int64_t kEventUs = 0;
    constexpr std::int64_t kNowUs = 1'000'000;

    REQUIRE(scheduler.LateDropsFor(kPeer) == 0);

    REQUIRE_FALSE(scheduler.ScheduleRemoteEvent(kPeer, NoteOn(60), kEventUs, kNowUs));
    REQUIRE(scheduler.LateDropsFor(kPeer) == 1);

    // Protected from the drop policy, so it is scheduled rather than lost -
    // and must not be counted. ReportLateEvent fires for this one too, which
    // is why counting there instead would report a drop that never happened.
    REQUIRE(scheduler.ScheduleRemoteEvent(kPeer, NoteOff(60), kEventUs, kNowUs));
    REQUIRE(scheduler.LateDropsFor(kPeer) == 1);

    REQUIRE_FALSE(scheduler.ScheduleRemoteEvent(kPeer, NoteOn(61), kEventUs, kNowUs));
    REQUIRE(scheduler.LateDropsFor(kPeer) == 2);

    // A peer with no slot is not a peer with no drops, but both read 0 -
    // callers pair this with JitterBufferIfPresent, so the two never need
    // telling apart.
    REQUIRE(scheduler.LateDropsFor(kPeer + 1) == 0);

    // The count belongs to the slot, so it goes when the slot does.
    scheduler.ReleasePeer(kPeer);
    REQUIRE(scheduler.LateDropsFor(kPeer) == 0);
}

TEST_CASE("diagnostics tolerates a reader that never drains the ring", "[diagnostics]") {
    LoneNode node;
    AudioSide side;

    // Many times the ring's depth, with nothing consuming. Push refuses when
    // full rather than overwriting, so this must neither grow nor fail.
    for (std::size_t block = 0; block < kBlocksPerPublish * 40; ++block) {
        side.Block(&node.runtime);
    }

    AudioRuntime::DiagnosticsSnapshot snapshot;
    std::vector<std::int64_t> times;
    while (side.audio.PopDiagnostics(snapshot)) times.push_back(snapshot.nowUs);

    REQUIRE(times.size() == AudioRuntime::kDiagnosticsCapacity);
    // **These are the oldest four, not the newest.** A full ring keeps
    // refusing, so a reader that stops draining and later resumes gets the
    // moment it stopped - which is why the panel's drain must run whether or
    // not it is on screen.
    REQUIRE(times.front() == 0);
    REQUIRE(times.back() < 1'000'000);
}

TEST_CASE("diagnostics publishes from inside a realtime scope without allocating", "[diagnostics]") {
    // The guard is armed in this binary - event_scheduler_tests proves that
    // separately, so this case only has to exercise the path. Prepare is the
    // device-start moment and stays outside; Service, which is where the
    // publish happens, is what has to hold under the trap.
    TwoNodes nodes(11);
    AudioSide side;

    nodes.RunUntil(200'000);
    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(64), nodes.nowUs));
    nodes.RunUntil(400'000);

    {
        jamn::core::RealtimeScope scope;
        std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
        // Well past the ring's depth, so the refusal branch is inside the
        // scope too - a Push that fails must not be a Push that allocates.
        for (std::size_t block = 0; block < kBlocksPerPublish * 10; ++block) {
            side.audio.Service(&nodes.a, side.frames, side.steadyNs, buffer.data(), buffer.size());
            side.frames += kBlockFrames;
            side.steadyNs += kBlockNs;
        }
    }

    REQUIRE(Drain(side.audio) == AudioRuntime::kDiagnosticsCapacity);
}
