// T5.3: the audio thread's half of a session, driven end to end against
// two real PeerRuntimes over SimTransport - no ENet, no audio device, no
// JUCE, so these carry `fast` like the rest of the module. T6.1 added the
// local-input cases at the end, which need no session and pass a null
// runtime.
//
// Every TEST_CASE name here contains "audio_runtime", not only the tag.
// `ctest -R` matches test names and never tags, and exits 0 on an empty
// selection. The accept command is:
//
//     ctest --preset core-only -R 'audio_runtime'   -> 24 tests
//
// 24 under `linux-ninja` too, checked rather than assumed: everything here
// is `fast`, and `fast` must hold the same list under both presets. A count
// that differed between them would mean a case had picked up a JUCE-linking
// dependency, not that the number needed a footnote.
//
// No `[!shouldfail]` case remains here, or anywhere under `modules/`. The
// last one pinned the leave-and-rejoin bug at the end of this file and came
// off with the fix, which is the only correct fate for an inverted test.
//
// **Any assertion about observed transit, or about the gap between a note
// arriving and being drained, needs the two sides interleaved.** The
// RunUntil-then-BlocksUntil shape most cases here use runs the net side to
// completion and only then replays the audio blocks from an earlier
// steadyNs, which collapses that gap to nothing: the transit comes out at
// ~1ms however slow the link is. Cases that only care about a note arriving
// at all are fine with it; one that measures timing is measuring the
// harness. See the recycled-link-id case for the interleaved shape. This is
// the third distinct way a sim test here can pass while proving nothing -
// the other two are the missing block period, noted at the "first remote
// note" case below, and the `ctest -R` name/tag rule above.
//
// What these cannot cover is the last hop: turning a returned Note into
// sound needs jamn_dsp, which this module has no edge to on purpose. That
// hop is a for-loop in jamn_app and is the maintainer's to verify at a
// real device.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <vector>

#include "jamn_core/realtime_scope.h"
#include "jamn_engine/audio_runtime.h"
#include "jamn_engine/jitter_buffer.h"
#include "jamn_engine/peer_runtime.h"
#include "jamn_net/sim_transport.h"
#include "jamn_proto/note_event.h"

using jamn::engine::AudioRuntime;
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
// One block at the rate above, in the units each consumer wants it.
constexpr std::int64_t kBlockNs = 2'666'667;

// Two peers on a clean link, with `b` deliberately running on a clock
// offset from `a` - which is what makes "convert out of the sender's
// timebase" a real operation here rather than a subtraction of zero.
struct TwoNodes {
    explicit TwoNodes(std::uint64_t seed, std::int64_t clockOffsetUs = 0)
        : net(seed),
          ta(net.CreateNode(0)),
          tb(net.CreateNode(1)),
          a(ta),
          b(tb, clockOffsetUs),
          offsetUs(clockOffsetUs) {
        LinkConfig cfg;
        cfg.delayUs = kLinkDelayUs;
        net.SetLinkConfig(0, 1, cfg);
        net.SetLinkConfig(1, 0, cfg);
        net.Connect(0, 1);
    }

    void RunUntil(std::int64_t untilUs) {
        for (; nowUs <= untilUs; nowUs += kStepUs) {
            a.Service(nowUs);
            b.Service(nowUs + offsetUs);
            net.Advance(kStepUs);
        }
    }

    SimNetwork net;
    SimTransport& ta;
    SimTransport& tb;
    PeerRuntime a;
    PeerRuntime b;
    std::int64_t offsetUs = 0;
    std::int64_t nowUs = 0;
};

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

// Drives one audio block against `runtime`, appending whatever came due.
// steadyNs advances by exactly one block, the way a device's callbacks do.
struct AudioSide {
    AudioSide() { audio.Prepare(kSampleRate, kBlockFrames); }

    std::size_t Block(PeerRuntime& runtime, std::vector<AudioRuntime::Note>& into) {
        std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
        const std::size_t count = audio.Service(&runtime, frames, steadyNs, buffer.data(), buffer.size());
        for (std::size_t index = 0; index < count; ++index) into.push_back(buffer[index]);
        frames += kBlockFrames;
        steadyNs += kBlockNs;
        return count;
    }

    // Runs blocks until `untilNs`, so the audio side can be advanced to
    // wherever the net side has already reached.
    void BlocksUntil(PeerRuntime& runtime, std::int64_t untilNs, std::vector<AudioRuntime::Note>& into) {
        while (steadyNs <= untilNs) Block(runtime, into);
    }

    AudioRuntime audio;
    std::int64_t frames = 0;
    std::int64_t steadyNs = 0;
};

std::size_t CountOfKind(const std::vector<AudioRuntime::Note>& notes, NoteEventKind kind) {
    std::size_t count = 0;
    for (const AudioRuntime::Note& note : notes) {
        if (note.event.kind == kind) ++count;
    }
    return count;
}

}  // namespace

TEST_CASE("audio_runtime delivers a remote note played on the other peer", "[audio_runtime]") {
    TwoNodes nodes(1);
    AudioSide side;

    nodes.RunUntil(200'000);
    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(64), nodes.nowUs + nodes.offsetUs));
    nodes.RunUntil(400'000);

    std::vector<AudioRuntime::Note> delivered;
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, delivered);

    REQUIRE(CountOfKind(delivered, NoteEventKind::kNoteOn) == 1);
    for (const AudioRuntime::Note& note : delivered) {
        if (note.event.kind != NoteEventKind::kNoteOn) continue;
        REQUIRE(note.event.a == 64);
        REQUIRE(note.peer != PeerRuntime::kNoPeer);
        // Block granularity is the current contract, so this is 0 by
        // design rather than by omission.
        REQUIRE(note.sampleOffset == 0);
    }
    REQUIRE(side.audio.stats().notesScheduled >= 1);
    REQUIRE(side.audio.stats().notesDelivered >= 1);
}

TEST_CASE("audio_runtime converts a note out of the sender's timebase", "[audio_runtime]") {
    // The peers' clocks are a quarter second apart. Taking the sender's
    // timestamp at face value would put every note a quarter second wrong,
    // which at this size means either dropped as late or stuck a long way
    // in the future - so arriving at all is the assertion.
    constexpr std::int64_t kOffsetUs = 250'000;
    TwoNodes nodes(2, kOffsetUs);
    AudioSide side;

    // Long enough for ClockSync to lock, so the published offset is real
    // rather than the "never locked, reads zero" default.
    nodes.RunUntil(3'000'000);
    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);
    REQUIRE(nodes.a.OffsetIsLocked(slot));

    std::vector<AudioRuntime::Note> warmup;
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, warmup);

    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(70), nodes.nowUs + nodes.offsetUs));
    nodes.RunUntil(3'400'000);

    std::vector<AudioRuntime::Note> delivered;
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, delivered);

    REQUIRE(CountOfKind(delivered, NoteEventKind::kNoteOn) == 1);
    REQUIRE(side.audio.stats().notesRejectedByScheduler == 0);
}

TEST_CASE("audio_runtime drives Clock 2 from the block pair it is given", "[audio_runtime]") {
    TwoNodes nodes(3);
    AudioSide side;
    std::vector<AudioRuntime::Note> ignored;

    REQUIRE_FALSE(side.audio.clock().IsLocked());
    for (int block = 0; block < 4000; ++block) side.Block(nodes.a, ignored);

    REQUIRE(side.audio.clock().IsLocked());
    REQUIRE(side.audio.clock().UpdateCount() == 4000);
    // The synthetic stream is exactly nominal, so the measured rate should
    // land on it - this is the wiring being right, not an accuracy claim.
    REQUIRE(std::fabs(side.audio.clock().DriftPpm()) < 500.0);
}

TEST_CASE("audio_runtime flushes a peer's queue and silences it on a clock re-lock", "[audio_runtime]") {
    // Driven through EventScheduler directly, to isolate the policy from
    // whatever it takes to provoke a re-lock. This used to say a clean sim
    // link will not produce one on demand; it will, by moving the far end's
    // clock past the threshold mid-run, and the last case in this file now
    // does exactly that with a real PeerRuntime. Both are worth having: that
    // one proves the branch runs end to end, this one pins what it does.
    jamn::engine::EventScheduler scheduler;
    constexpr PeerId kPeer = 7;

    REQUIRE(scheduler.ScheduleRemoteEvent(kPeer, NoteOn(60), 100'000, 100'000));
    REQUIRE(scheduler.ScheduleRemoteEvent(kPeer, NoteOn(64), 150'000, 100'000));
    REQUIRE(scheduler.ScheduleRemoteEvent(kPeer + 1, NoteOn(67), 150'000, 100'000));
    const std::size_t before = scheduler.ScheduledCount();
    REQUIRE(before == 3);

    const std::size_t discarded = scheduler.FlushPeer(kPeer);
    REQUIRE(discarded == 2);

    // The flushed peer is gone from the queue entirely, and the other peer
    // is untouched. Silencing what the flushed peer had sounding is not
    // this class's job - see FlushPeer's contract, and the departure test
    // below for who does it.
    std::size_t flushedPeerEvents = 0;
    std::size_t otherPeerEvents = 0;
    jamn::engine::EventScheduler::Delivery delivery;
    while (scheduler.PopReady(400'000, delivery)) {
        if (delivery.peer == kPeer) {
            ++flushedPeerEvents;
        } else {
            ++otherPeerEvents;
        }
    }
    REQUIRE(flushedPeerEvents == 0);
    REQUIRE(otherPeerEvents == 1);
}

TEST_CASE("audio_runtime shrinks a quiet peer's playout target from being serviced alone, with no new events",
          "[audio_runtime]") {
    // Grown directly through the scheduler, the same shape as the re-lock
    // case above - a full net simulation is not needed to prove Service's
    // own maintenance call does the rest. kPeer holds no PeerRuntime slot,
    // so a null runtime is deliberate: only AdvanceShrinkClocks's per-block
    // sweep is under test, not identity or occupancy tracking.
    AudioSide side;
    constexpr PeerId kPeer = 5;

    REQUIRE_FALSE(
        side.audio.scheduler().ScheduleRemoteEvent(kPeer, NoteOn(60), /*eventSessionTimeUs=*/0, /*nowUs=*/40'000));
    const std::int64_t grown = side.audio.scheduler().JitterBufferFor(kPeer).PlayoutTargetUs(40'000);
    REQUIRE(grown > 30'000);

    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    // Services blocks until steadyNs has gone strictly past targetNs, then
    // one further block so a serviced call's own nowUs is past it too - the
    // loop's exit test alone only guarantees steadyNs > targetNs, not that
    // anything was serviced there.
    auto serviceUntilPast = [&](std::int64_t targetNs) {
        while (side.steadyNs <= targetNs) {
            side.audio.Service(nullptr, side.frames, side.steadyNs, buffer.data(), buffer.size());
            side.frames += kBlockFrames;
            side.steadyNs += kBlockNs;
        }
        side.audio.Service(nullptr, side.frames, side.steadyNs, buffer.data(), buffer.size());
        side.frames += kBlockFrames;
        side.steadyNs += kBlockNs;
    };

    // First interval burns the late event's owed grace - no shrink yet,
    // same as a direct PlayoutTargetUs caller (jitter_buffer_tests.cpp's
    // "does not shrink while grace is owed" case).
    std::int64_t targetUs = 40'000 + JitterBuffer::kShrinkIntervalUs;
    serviceUntilPast(targetUs * 1000);
    REQUIRE(side.audio.scheduler().JitterBufferIfPresent(kPeer)->CurrentTargetUs() == grown);

    // N further intervals, N shrink steps - the accept criterion in
    // end-to-end form, and deliberately bounded rather than run to full
    // decay: lengthening this toward the floor would make a pass depend on
    // simulating minutes of sim time, the same hazard the leave-and-rejoin
    // case above warns against for its own target assertion.
    constexpr int kSteps = 4;
    std::int64_t previous = grown;
    for (int step = 0; step < kSteps; ++step) {
        targetUs += JitterBuffer::kShrinkIntervalUs;
        serviceUntilPast(targetUs * 1000);
        const std::int64_t current = side.audio.scheduler().JitterBufferIfPresent(kPeer)->CurrentTargetUs();
        REQUIRE(current <= previous);
        REQUIRE(previous - current <= JitterBuffer::kShrinkStepUs);
        previous = current;
    }
    REQUIRE(previous < grown - 2 * JitterBuffer::kShrinkStepUs);
}

TEST_CASE("audio_runtime silences a peer that leaves, on the slot it left", "[audio_runtime]") {
    // The case that matters more than a re-lock and is easier to miss: a
    // peer disconnects, so everything it had scheduled - including the
    // note-offs for whatever it is still sounding - becomes meaningless.
    // Without a silence its instrument rings forever.
    //
    // The silence has to name the *slot*, not just the peer: by the time
    // it is emitted the peer is no longer in any slot, so a caller looking
    // the peer up would find nothing and drop it.
    TwoNodes nodes(7);
    AudioSide side;
    nodes.RunUntil(200'000);

    std::vector<AudioRuntime::Note> warmup;
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, warmup);

    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);

    const PeerId departing = nodes.a.PeerAt(slot);
    nodes.ta.Disconnect(departing);
    nodes.RunUntil(nodes.nowUs + 100'000);
    REQUIRE(nodes.a.PeerAt(slot) == PeerRuntime::kNoPeer);

    std::vector<AudioRuntime::Note> afterLeaving;
    side.Block(nodes.a, afterLeaving);

    REQUIRE(side.audio.stats().peersDeparted == 1);
    REQUIRE(CountOfKind(afterLeaving, NoteEventKind::kAllNotesOff) == 1);
    for (const AudioRuntime::Note& note : afterLeaving) {
        if (note.event.kind != NoteEventKind::kAllNotesOff) continue;
        REQUIRE(note.slot == slot);
    }

    // Once only - a slot that stays empty must not keep announcing it.
    std::vector<AudioRuntime::Note> later;
    side.Block(nodes.a, later);
    side.Block(nodes.a, later);
    REQUIRE(later.empty());
    REQUIRE(side.audio.stats().peersDeparted == 1);
}

TEST_CASE("audio_runtime hands a recycled link id a fresh playout target, not the last occupant's",
          "[audio_runtime]") {
    // A transport recycles link ids - ENet derives one from the peer's slot
    // index in the host's array and re-claims the slot on reconnect - so the
    // second connection to touch any slot presents an id the scheduler has
    // seen before. FlushPeer discards that peer's queue but keeps its learned
    // transit statistics, so without a release the next occupant plays against
    // whatever playout target the last one left behind. Asymmetric and both
    // ways bad: inherit a large target and the new peer is needlessly late,
    // inherit a small one and its genuinely slower first notes are late-dropped.
    //
    // SimTransport ids are node ids, so a reconnect here recycles the same id
    // by construction - which is the production case, not a contrivance.
    TwoNodes nodes(10);
    AudioSide side;

    // Widened before any note is played, and in both directions on purpose: a
    // one-way widening biases ClockSync's offset estimate by half the
    // asymmetry, which would shrink the transit `a` observes and quietly
    // weaken the assertion below.
    LinkConfig slow;
    slow.delayUs = 40'000;
    nodes.net.SetLinkConfig(0, 1, slow);
    nodes.net.SetLinkConfig(1, 0, slow);

    std::vector<AudioRuntime::Note> notes;

    // Both sides stepped together, rather than RunUntil-then-BlocksUntil.
    // That order runs the net side to completion and only then replays the
    // audio blocks from an earlier steadyNs, which collapses a note's
    // arrival-to-drain gap to nothing - the observed transit comes out at
    // ~1ms however slow the link is, and every assertion below about a
    // grown target would be measuring the harness. Interleaved, a note
    // submitted at T is drained by the block at ~T+delay, as on a device.
    auto runBoth = [&](std::int64_t untilUs) {
        for (; nodes.nowUs <= untilUs; nodes.nowUs += kStepUs) {
            nodes.a.Service(nodes.nowUs);
            nodes.b.Service(nodes.nowUs + nodes.offsetUs);
            nodes.net.Advance(kStepUs);
            side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);
        }
    };

    runBoth(300'000);
    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);
    const PeerId departing = nodes.a.PeerAt(slot);

    // A few notes across the slow link. The first is late-dropped, and a late
    // event is what makes the target jump - the same mechanism the "note-on
    // 10ms late" case above pins.
    for (int index = 0; index < 4; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index)),
                                         nodes.nowUs + nodes.offsetUs));
        runBoth(nodes.nowUs + 100'000);
    }

    const std::int64_t staleTarget = side.audio.scheduler().JitterBufferFor(departing).PlayoutTargetUs(nodes.nowUs);
    INFO("playout target before the departure: " << staleTarget);
    REQUIRE(staleTarget > 30'000);

    nodes.ta.Disconnect(departing);
    // Load-bearing, not tidiness: the release is driven by AudioRuntime's
    // polled lastPeer_ diff, so blocks have to be serviced while the slot
    // reads kNoPeer or the departure is never observed at all. runBoth
    // services them throughout, so this covers it.
    runBoth(nodes.nowUs + 200'000);
    REQUIRE(nodes.a.PeerAt(slot) == PeerRuntime::kNoPeer);
    REQUIRE(side.audio.stats().peersDeparted == 1);

    // The slot itself is gone, not merely emptied of queued events. Asked
    // with the non-allocating accessor on purpose: JitterBufferFor here
    // would claim a fresh slot for the departed id and mask the very thing
    // being checked.
    REQUIRE(side.audio.scheduler().JitterBufferIfPresent(departing) == nullptr);

    LinkConfig fast;
    fast.delayUs = 1000;
    nodes.net.SetLinkConfig(0, 1, fast);
    nodes.net.SetLinkConfig(1, 0, fast);
    nodes.net.Connect(0, 1);
    runBoth(nodes.nowUs + 300'000);
    REQUIRE(nodes.a.PeerAt(slot) == departing);

    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(72), nodes.nowUs + nodes.offsetUs));
    runBoth(nodes.nowUs + 100'000);

    // The assertion a reader would not think of, and the one most likely to
    // catch a wrong implementation: a value-initialised PeerState zeroes
    // minTargetUs_, and jitter_buffer.h documents at length that a missing
    // block-period floor drops the first remote note of every session. A
    // release that clears state without the re-allocation path re-applying
    // the floor resurrects that fixed bug, and the target assertion below
    // would not see it. 2666 is what Prepare pushes down: 1e6 * 128 / 48000,
    // truncated.
    REQUIRE(side.audio.scheduler().JitterBufferFor(departing).MinTargetUs() == 2666);

    // The bug itself. Shrink is capped at kShrinkStepUs (1ms) per
    // kShrinkIntervalUs (2s), so a stale ~43ms target needs tens of seconds
    // of sim time to decay on its own and this test spans well under one -
    // a pass cannot come from decay. Keep it that way: lengthening the
    // RunUntil calls between the departure and here moves this toward
    // passing on unfixed code.
    const std::int64_t freshTarget = side.audio.scheduler().JitterBufferFor(departing).PlayoutTargetUs(nodes.nowUs);
    INFO("playout target after the rejoin: " << freshTarget);
    REQUIRE(freshTarget < 10'000);
}

TEST_CASE("audio_runtime never returns more notes than the block has room for", "[audio_runtime]") {
    TwoNodes nodes(4);
    AudioSide side;

    nodes.RunUntil(200'000);

    // Catch the audio clock up to the net side *before* the burst is
    // played: steadyNs and the sim's nowUs are one timebase here (nowUs ==
    // steadyNs / 1000), and this loop uses the full per-block ceiling, so
    // anything already due would drain here and never reach the capped
    // loop below - which is what has to be exercised.
    std::vector<AudioRuntime::Note> caughtUp;
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, caughtUp);
    REQUIRE(caughtUp.empty());

    // More than one block's ceiling, all stamped the same instant so they
    // all fall due together and the cap is genuinely reached.
    constexpr int kNotes = 40;
    for (int index = 0; index < kNotes; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(40 + index)), nodes.nowUs + nodes.offsetUs));
    }
    nodes.RunUntil(600'000);

    constexpr std::size_t kSmallCapacity = 8;
    std::array<AudioRuntime::Note, kSmallCapacity> small;
    std::size_t total = 0;
    std::size_t maxInOneBlock = 0;
    for (int block = 0; block < 200; ++block) {
        const std::size_t count = side.audio.Service(&nodes.a, side.frames, side.steadyNs, small.data(), small.size());
        REQUIRE(count <= kSmallCapacity);
        maxInOneBlock = std::max(maxInOneBlock, count);
        total += count;
        side.frames += kBlockFrames;
        side.steadyNs += kBlockNs;
    }

    // The point of the test: the cap was actually reached, and hitting it
    // deferred notes to later blocks rather than discarding them - all 40
    // arrive, none is dropped for having been over the ceiling.
    REQUIRE(maxInOneBlock == kSmallCapacity);
    REQUIRE(side.audio.stats().blocksAtNoteCapacity >= 1);
    REQUIRE(total == kNotes);
    REQUIRE(side.audio.stats().notesDelivered == total);
}

TEST_CASE("audio_runtime discards a note whose slot was re-claimed by another link", "[audio_runtime]") {
    // A lane's tail can outlive the link that filled it. Attributing that
    // tail to whoever holds the slot now would play one peer's notes as
    // another's; RemoteNote carries its own peer id so it need not be.
    TwoNodes nodes(5);
    AudioSide side;
    nodes.RunUntil(200'000);

    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);

    jamn::engine::NoteCrossing::RemoteNote stale;
    stale.peer = static_cast<PeerId>(nodes.a.PeerAt(slot) + 100);  // Nobody.
    stale.remoteSessionTimeUs = nodes.nowUs;
    stale.event = NoteOn(60);
    REQUIRE(nodes.a.crossing().Publish(slot, stale));

    std::vector<AudioRuntime::Note> delivered;
    side.Block(nodes.a, delivered);

    REQUIRE(side.audio.stats().notesFromStaleSlot == 1);
    REQUIRE(CountOfKind(delivered, NoteEventKind::kNoteOn) == 0);
}

TEST_CASE("audio_runtime does not drop the first remote note of a session", "[audio_runtime]") {
    // Found on hardware. The audio thread checks deadlines once per block,
    // so a deadline can already be stale by the time anything looks at it.
    // With a playout target of only the 3ms safety margin and an 11.6ms
    // block (512 frames at 44.1kHz - what the dev box's PipeWire chose
    // unasked), the first remote note of a session is late on arrival
    // through no fault of the network and is dropped by the >5ms
    // late-event policy. Every later note survives, because the jitter
    // buffer grows the instant it sees one late event - so the symptom in
    // the field was exactly one lost note per session.
    //
    // Asserted against EventScheduler directly rather than through a
    // simulated session. An earlier version of this test drove the sim and
    // passed with the fix reverted, which makes it no test at all: the sim
    // imposes no block period, so the arrival-to-drain gap that causes
    // this never occurs there.
    constexpr PeerId kPeer = 4;
    constexpr std::int64_t kEventTimeUs = 0;
    // 8ms of transit, which is 5ms past a 3ms deadline - just over the
    // threshold, and exactly the shape a first note has.
    constexpr std::int64_t kNowUs = 9000;
    constexpr std::int64_t kBlockPeriodUs = 11'610;

    SECTION("without a block-period floor it is dropped") {
        jamn::engine::EventScheduler scheduler;
        REQUIRE_FALSE(scheduler.ScheduleRemoteEvent(kPeer, NoteOn(60), kEventTimeUs, kNowUs));
        REQUIRE(scheduler.ScheduledCount() == 0);
    }

    SECTION("with one it survives, and is not merely delayed") {
        jamn::engine::EventScheduler scheduler;
        scheduler.SetBlockPeriodUs(kBlockPeriodUs);
        REQUIRE(scheduler.ScheduleRemoteEvent(kPeer, NoteOn(60), kEventTimeUs, kNowUs));
        REQUIRE(scheduler.ScheduledCount() == 1);

        jamn::engine::EventScheduler::Delivery delivery;
        REQUIRE(scheduler.PopReady(kEventTimeUs + kBlockPeriodUs, delivery));
        REQUIRE(delivery.event.a == 60);
    }

    SECTION("the floor reaches a peer that joins after it is set, and one already known") {
        jamn::engine::EventScheduler scheduler;
        // Known first: this call creates the peer's slot as a side effect.
        (void)scheduler.JitterBufferFor(kPeer);
        scheduler.SetBlockPeriodUs(kBlockPeriodUs);
        REQUIRE(scheduler.JitterBufferFor(kPeer).MinTargetUs() == kBlockPeriodUs);
        // And one that appears only afterwards.
        REQUIRE(scheduler.JitterBufferFor(kPeer + 1).MinTargetUs() == kBlockPeriodUs);
    }

    SECTION("a healthy P99 is not inflated by the floor") {
        // The floor is a floor, not an addition - a peer whose transit
        // already justifies a larger target keeps it, because adding a
        // block period on top would cost real latency in a budget measured
        // in low tens of milliseconds.
        jamn::engine::JitterBuffer buffer;
        buffer.SetMinTargetUs(kBlockPeriodUs);
        for (int index = 0; index < 200; ++index) buffer.RecordTransit(40'000, 1000);
        REQUIRE(buffer.PlayoutTargetUs(1000) > kBlockPeriodUs);
    }
}

TEST_CASE("audio_runtime is safe to service from a realtime scope", "[audio_runtime]") {
    TwoNodes nodes(6);
    AudioSide side;

    nodes.RunUntil(200'000);
    nodes.b.SubmitLocalEvent(NoteOn(60), nodes.nowUs + nodes.offsetUs);
    nodes.b.SubmitLocalEvent(NoteOff(60), nodes.nowUs + nodes.offsetUs + 10'000);
    nodes.RunUntil(600'000);

    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    {
        // Prepare is the device-start moment and stays outside; Service is
        // the per-block path and is what has to hold under the trap.
        //
        // 900 blocks, not 200: at kBlockNs each that is ~2.4s of steadyNs,
        // comfortably past one JitterBuffer::kShrinkIntervalUs (2s) from the
        // note above's jitter buffer being created near block 0.
        // AdvanceShrinkClocks's interval-elapsed branch - the one that calls
        // ComputeClampedTargetUs and so is the only allocation-relevant path
        // in the new maintenance sweep - never fires below that, and 200
        // blocks (~533ms) never reached it at all.
        jamn::core::RealtimeScope scope;
        for (int block = 0; block < 900; ++block) {
            side.audio.Service(&nodes.a, side.frames, side.steadyNs, buffer.data(), buffer.size());
            side.frames += kBlockFrames;
            side.steadyNs += kBlockNs;
        }
    }
    REQUIRE(side.audio.clock().UpdateCount() == 900);
}

// --- T6.1: local input. The accept criterion the plan states is
// "the maintainer plays and confirms local notes sound immediately",
// which no test can run - but the mechanism under the word "immediately"
// is testable exactly, and is the part that could silently regress into
// a block of added latency later.

TEST_CASE("audio_runtime plays a local note in the same block it services", "[audio_runtime]") {
    TwoNodes nodes(7);
    AudioSide side;

    REQUIRE(side.audio.SubmitLocalNote(NoteOn(60)));

    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    // One block. Not "eventually", not "the next one" - the whole content
    // of "never delayed" is that this count is nonzero right here.
    const std::size_t count = side.audio.Service(&nodes.a, side.frames, side.steadyNs, buffer.data(), buffer.size());

    REQUIRE(count == 1);
    REQUIRE(buffer[0].event.kind == NoteEventKind::kNoteOn);
    REQUIRE(buffer[0].event.a == 60);
    REQUIRE(buffer[0].peer == jamn::engine::EventScheduler::kLocalPeerId);
    REQUIRE(side.audio.stats().localNotesScheduled == 1);
    REQUIRE(side.audio.stats().localNotesRejectedByScheduler == 0);
    REQUIRE(side.audio.LocalNotesDropped() == 0);
}

TEST_CASE("audio_runtime monitors local input with no session at all", "[audio_runtime]") {
    // The solo path: a player who has not joined or hosted anything has no
    // PeerRuntime, and nothing else in this suite passes null. Before
    // T6.1 the caller returned early here and a solo player was silent.
    AudioSide side;

    REQUIRE(side.audio.SubmitLocalNote(NoteOn(64)));
    REQUIRE(side.audio.SubmitLocalNote(NoteOff(64)));

    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    const std::size_t count = side.audio.Service(nullptr, side.frames, side.steadyNs, buffer.data(), buffer.size());

    REQUIRE(count == 2);
    REQUIRE(buffer[0].event.kind == NoteEventKind::kNoteOn);
    REQUIRE(buffer[1].event.kind == NoteEventKind::kNoteOff);
    // Clock 2 is still driven with no session: it measures this device's
    // sample clock, which owes nothing to anyone being connected.
    REQUIRE(side.audio.clock().UpdateCount() == 1);
}

TEST_CASE("audio_runtime never hands a local note a peer's slot", "[audio_runtime]") {
    // The regression this guards: EventScheduler::kLocalPeerId and
    // PeerRuntime::kNoPeer shared one value (0xFFFF) until 2026-08-17, so a
    // reverse lookup by peer id matched the first *empty* slot - which
    // routed the player's own note to whatever instrument sat on that
    // strip, and made it mutable by that strip's mute and solo. The values
    // are distinct now, but this stays: it needs a runtime with at least
    // one empty slot to be able to fire at all, and is cheap insurance
    // against the two ever being made equal again by accident.
    TwoNodes nodes(8);
    AudioSide side;
    nodes.RunUntil(200'000);

    std::size_t emptySlots = 0;
    for (std::size_t slot = 0; slot < PeerRuntime::kMaxPeers; ++slot) {
        if (nodes.a.PeerAt(slot) == PeerRuntime::kNoPeer) ++emptySlots;
    }
    REQUIRE(emptySlots > 0);

    REQUIRE(side.audio.SubmitLocalNote(NoteOn(72)));

    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    const std::size_t count = side.audio.Service(&nodes.a, side.frames, side.steadyNs, buffer.data(), buffer.size());

    REQUIRE(count == 1);
    REQUIRE(buffer[0].peer == jamn::engine::EventScheduler::kLocalPeerId);
    REQUIRE(buffer[0].slot == AudioRuntime::kMaxPeers);
}

TEST_CASE("audio_runtime drops local input rather than blocking when the ring is full", "[audio_runtime]") {
    AudioSide side;

    // Nothing services in between, so the ring fills and the next push is
    // refused. A refusal is the designed failure: backpressure toward the
    // audio thread is not an option, so a bounded drop is what is left.
    for (std::size_t index = 0; index < AudioRuntime::kLocalMonitorCapacity; ++index) {
        REQUIRE(side.audio.SubmitLocalNote(NoteOn(60)));
    }
    REQUIRE_FALSE(side.audio.SubmitLocalNote(NoteOn(60)));
    REQUIRE(side.audio.LocalNotesDropped() == 1);

    // And the backlog drains over blocks rather than in one - bounded work
    // per block is the other half of the same rule.
    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    const std::size_t first = side.audio.Service(nullptr, side.frames, side.steadyNs, buffer.data(), buffer.size());
    REQUIRE(first == AudioRuntime::kMaxLocalDrainPerBlock);
}

TEST_CASE("audio_runtime services local input from a realtime scope", "[audio_runtime]") {
    // Submitting is the message thread's and stays outside the trap; the
    // drain and the schedule are the audio thread's and are what has to
    // hold under it.
    AudioSide side;
    for (int index = 0; index < 8; ++index) {
        side.audio.SubmitLocalNote(NoteOn(static_cast<std::uint8_t>(60 + index)));
    }

    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    {
        jamn::core::RealtimeScope scope;
        for (int block = 0; block < 32; ++block) {
            side.audio.Service(nullptr, side.frames, side.steadyNs, buffer.data(), buffer.size());
            side.frames += kBlockFrames;
            side.steadyNs += kBlockNs;
        }
    }
    REQUIRE(side.audio.stats().localNotesScheduled == 8);
}

TEST_CASE("audio_runtime keeps a local note's on and off in the order they were played", "[audio_runtime]") {
    // The dragged-mouse bug, reported at the machine 2026-08-16: holding
    // the button and sweeping fast across the on-screen piano left notes
    // sounding forever. A sweep puts several keys' on/off pairs inside
    // one audio block, and every local event in a block is scheduled
    // against that block's single `now` - so they all carry the same
    // deadline, and a heap ordered on deadline alone is free to hand
    // them back in any order. An off delivered before its own on is a
    // note that never ends.
    AudioSide side;

    constexpr std::uint8_t kSweep[] = {60, 61, 62, 63, 64};
    for (std::uint8_t pitch : kSweep) {
        REQUIRE(side.audio.SubmitLocalNote(NoteOn(pitch)));
        REQUIRE(side.audio.SubmitLocalNote(NoteOff(pitch)));
    }

    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    const std::size_t count = side.audio.Service(nullptr, side.frames, side.steadyNs, buffer.data(), buffer.size());
    REQUIRE(count == 2 * (sizeof(kSweep) / sizeof(kSweep[0])));

    // Every pitch must be off by the end, and must never have been
    // turned off before it was turned on.
    std::array<int, 128> sounding{};
    for (std::size_t index = 0; index < count; ++index) {
        const AudioRuntime::Note& note = buffer[index];
        if (note.event.kind == NoteEventKind::kNoteOn) {
            ++sounding[note.event.a];
        } else if (note.event.kind == NoteEventKind::kNoteOff) {
            INFO("note-off for pitch " << static_cast<int>(note.event.a) << " arrived before its note-on");
            REQUIRE(sounding[note.event.a] > 0);
            --sounding[note.event.a];
        }
    }
    for (std::size_t pitch = 0; pitch < sounding.size(); ++pitch) {
        INFO("pitch " << pitch << " left sounding");
        REQUIRE(sounding[pitch] == 0);
    }
}

TEST_CASE("audio_runtime silences every instrument on a panic", "[audio_runtime]") {
    // The escape hatch for a stuck note. Every slot gets an
    // all-notes-off, occupied or not - an instrument on a slot whose peer
    // left can still be ringing, which is exactly the sound being reached
    // for - and so does the local monitor, which owns no slot.
    TwoNodes nodes(9);
    AudioSide side;
    nodes.RunUntil(200'000);

    REQUIRE(side.audio.SubmitLocalNote(NoteOn(60)));
    side.audio.RequestPanic();

    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    const std::size_t count = side.audio.Service(&nodes.a, side.frames, side.steadyNs, buffer.data(), buffer.size());

    std::size_t silencedSlots = 0;
    bool silencedLocal = false;
    for (std::size_t index = 0; index < count; ++index) {
        if (buffer[index].event.kind != NoteEventKind::kAllNotesOff) continue;
        if (buffer[index].slot < AudioRuntime::kMaxPeers) {
            ++silencedSlots;
        } else if (buffer[index].peer == jamn::engine::EventScheduler::kLocalPeerId) {
            silencedLocal = true;
        }
    }
    REQUIRE(silencedSlots == AudioRuntime::kMaxPeers);
    REQUIRE(silencedLocal);
    REQUIRE(side.audio.stats().panicsServiced == 1);

    // And the note submitted just before it does not sound afterwards:
    // panic runs after the drain, so an event that arrived in the same
    // block is flushed with everything else rather than surviving by
    // microseconds.
    std::size_t noteOnsAfterPanic = 0;
    for (std::size_t index = 0; index < count; ++index) {
        if (buffer[index].event.kind == NoteEventKind::kNoteOn) ++noteOnsAfterPanic;
    }
    REQUIRE(noteOnsAfterPanic == 0);

    // One panic, not a mute: the next note plays normally.
    REQUIRE(side.frames == 0);
    side.frames += kBlockFrames;
    side.steadyNs += kBlockNs;
    REQUIRE(side.audio.SubmitLocalNote(NoteOn(62)));
    const std::size_t after = side.audio.Service(&nodes.a, side.frames, side.steadyNs, buffer.data(), buffer.size());
    REQUIRE(after == 1);
    REQUIRE(buffer[0].event.kind == NoteEventKind::kNoteOn);
    REQUIRE(side.audio.stats().panicsServiced == 1);
}

// This case was `[!shouldfail]` from 2026-08-20 until the fix landed later
// the same day, pinning the bug before there was anything to pin it against.
// It asserts a guarantee now, and the tag is gone: PeerRuntime publishes a
// per-slot occupancy generation, and AudioRuntime diffs it alongside the id.
TEST_CASE("audio_runtime sees a peer that leaves and rejoins one slot between two blocks",
          "[audio_runtime]") {
    // The departure branch is a polled diff, not an event: Service compares
    // this block's PeerAt(slot) against lastPeer_[slot] from the previous
    // block (audio_runtime.cpp:122). A link that leaves and returns to the
    // same slot between two blocks therefore presents an unchanged id, so
    // the branch never runs and the flush, the peer release and the
    // all-notes-off silence are all skipped for a peer that genuinely left.
    //
    // The inverse of the recycled-link-id case above, and deliberately so:
    // that one services blocks throughout the empty window, which is what
    // lets the diff observe the departure at all, and its comment records
    // that as a precondition. This case is the same sequence with the
    // blocks withheld, which turns the precondition into the thing tested.
    TwoNodes nodes(11);
    AudioSide side;

    std::vector<AudioRuntime::Note> notes;
    nodes.RunUntil(300'000);
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);

    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);
    const PeerId departing = nodes.a.PeerAt(slot);

    // Something sounding across the departure, so the silence that goes
    // missing has a held note to be missing for.
    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(64), nodes.nowUs + nodes.offsetUs));
    nodes.RunUntil(nodes.nowUs + 100'000);
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);
    REQUIRE(CountOfKind(notes, NoteEventKind::kNoteOn) == 1);

    // Three more notes published and left in the lane: no block is serviced
    // between here and the rejoin, so they are still queued when the slot is
    // retired. That undrained tail is the drain half of the bug.
    for (int index = 0; index < 3; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(70 + index)),
                                         nodes.nowUs + nodes.offsetUs));
    }
    nodes.RunUntil(nodes.nowUs + 20'000);

    // Asserted rather than assumed, because kLinkDelayUs is 5000 and notes
    // that had not crossed yet would leave the lane empty - which would make
    // every assertion below pass while testing nothing.
    REQUIRE(nodes.a.crossing().DepthApprox(slot) == 3);

    const std::size_t departuresBefore = side.audio.stats().peersDeparted;
    const std::uint64_t staleBefore = side.audio.stats().notesFromStaleSlot;

    // The whole point: leave and rejoin with no block serviced in between.
    // RunUntil drives only the net side, so PeerRuntime processes both the
    // kDisconnected and the kConnected while AudioRuntime sees neither.
    nodes.ta.Disconnect(departing);
    nodes.RunUntil(nodes.nowUs + 50'000);
    nodes.net.Connect(0, 1);
    nodes.RunUntil(nodes.nowUs + 300'000);

    // The id really is unchanged across the rejoin - SimTransport ids are
    // node ids, so the rejoin recycles the same one by construction. Stated
    // as an assertion because it is the precondition that makes this case
    // test anything: were the id to change, the plain id diff would catch
    // the departure and the occupancy counter would never be exercised.
    REQUIRE(nodes.a.PeerAt(slot) == departing);
    REQUIRE(side.audio.stats().peersDeparted == departuresBefore);

    // The peer did leave: its queue is flushed, its scheduler slot released,
    // and note-offs emitted for what it still had sounding. Before the fix
    // this expanded to 0 == 1.
    std::vector<AudioRuntime::Note> afterRejoin;
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, afterRejoin);
    REQUIRE(side.audio.stats().peersDeparted == departuresBefore + 1);

    // The silence the held note at the top was staged for, on the slot that
    // lost its peer. Asserted here because the vector was collected and never
    // inspected until now.
    REQUIRE(CountOfKind(afterRejoin, NoteEventKind::kAllNotesOff) == 1);

    // The drain: the departed occupancy's three queued notes are discarded,
    // not replayed as the newcomer's. Both halves, because the count alone
    // would pass if they vanished for some unrelated reason and the stat
    // alone would pass if they were counted stale *and* delivered.
    REQUIRE(CountOfKind(afterRejoin, NoteEventKind::kNoteOn) == 0);
    REQUIRE(side.audio.stats().notesFromStaleSlot == staleBefore + 3);

    // And the rejoined peer is still audible. Without this, "discard every
    // note whose generation differs, forever" satisfies everything above -
    // which is the mirror-image bug, not a fix.
    std::vector<AudioRuntime::Note> newOccupancy;
    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(80), nodes.nowUs + nodes.offsetUs));
    nodes.RunUntil(nodes.nowUs + 100'000);
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, newOccupancy);
    REQUIRE(CountOfKind(newOccupancy, NoteEventKind::kNoteOn) == 1);
}

TEST_CASE("audio_runtime reports no departure for a slot that stays occupied",
          "[audio_runtime]") {
    // The inverse oracle for the case above, and the reason it exists: an
    // occupancy counter diffed every block is one careless edit away from
    // firing on every block, and "always report a departure" would satisfy
    // the rejoin case perfectly. Nothing else in this file covers it - the
    // nearest case asserts that a slot which stays *empty* announces itself
    // once, which is the other inverse.
    //
    // The cost of a false positive is not a stray counter: a departure
    // flushes the peer's queue, releases its scheduler slot and emits
    // all-notes-off, so a spurious one cuts off a peer who never left.
    TwoNodes nodes(12);
    AudioSide side;

    std::vector<AudioRuntime::Note> notes;
    nodes.RunUntil(300'000);
    side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);

    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);
    REQUIRE(side.audio.stats().peersDeparted == 0);

    // Many blocks, with notes flowing throughout, so a per-block diff that
    // fired spuriously would have ample opportunity to show it.
    for (int index = 0; index < 8; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index)),
                                         nodes.nowUs + nodes.offsetUs));
        nodes.RunUntil(nodes.nowUs + 50'000);
        side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);
    }

    REQUIRE(nodes.a.PeerAt(slot) != PeerRuntime::kNoPeer);
    REQUIRE(side.audio.stats().peersDeparted == 0);
    REQUIRE(side.audio.stats().notesFlushedOnPeerLoss == 0);
    // The notes actually arrived, so the run above was not vacuous: a case
    // that delivered nothing would report no departures just as happily.
    REQUIRE(CountOfKind(notes, NoteEventKind::kNoteOn) == 8);
}

TEST_CASE("audio_runtime flushes and silences a peer on a re-lock driven by a real PeerRuntime",
          "[audio_runtime]") {
    // The re-lock case near the top of this file drives EventScheduler
    // directly, on the stated grounds that a clean sim link will not produce
    // a re-lock on demand. It will, and peer_runtime_tests.cpp already shows
    // how: move the far end's clock past kReLockThresholdUs mid-run. This is
    // that mechanism with an AudioRuntime on the other end of it, which is
    // what was missing - until this case, `reLocksSeen` and
    // `notesFlushedOnReLock` were asserted by no test anywhere in the repo,
    // and the occupancy counter that copied this branch's design was better
    // covered than the branch it copied.
    constexpr std::int64_t kClockOffsetUs = 40'000;
    TwoNodes nodes(13, kClockOffsetUs);
    AudioSide side;
    std::vector<AudioRuntime::Note> notes;

    // Interleaved, not RunUntil-then-BlocksUntil: the audio side has to be
    // servicing blocks *while* the generation changes, or it never observes
    // the bump at all. Same shape as the recycled-link-id case above.
    auto runBoth = [&](std::int64_t untilUs) {
        for (; nodes.nowUs <= untilUs; nodes.nowUs += kStepUs) {
            nodes.a.Service(nodes.nowUs);
            nodes.b.Service(nodes.nowUs + nodes.offsetUs);
            nodes.net.Advance(kStepUs);
            side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);
        }
    };

    runBoth(2'000'000);

    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);
    // Preconditions, both load-bearing: an unlocked clock cannot re-lock, and
    // a counter that already moved would make the assertion below meaningless.
    REQUIRE(nodes.a.OffsetIsLocked(slot));
    REQUIRE(side.audio.stats().reLocksSeen == 0);

    // The discontinuity - the far end waking from sleep, or its host
    // restarting - well past kReLockThresholdUs.
    nodes.offsetUs += 1'000'000;

    // Notes throughout, so the flush has something to discard. Until the
    // re-lock lands these convert against the stale published offset and are
    // scheduled a second into the future, which is exactly the garbage the
    // branch exists to throw away rather than play late.
    for (int index = 0; index < 40; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index % 12)),
                                         nodes.nowUs + nodes.offsetUs));
        runBoth(nodes.nowUs + 50'000);
    }

    // Exact rather than `>= 1`, because the harness is deterministic - one
    // seeded SimNetwork, one fixed step - and a lower bound that has never
    // been pinned to a number is a weaker assertion than it looks. If the
    // flush count moves, the window in which a note is scheduled but not yet
    // delivered has moved with it: re-derive what the new number means rather
    // than loosening this to make it pass again.
    REQUIRE(side.audio.stats().reLocksSeen == 1);
    REQUIRE(side.audio.stats().notesFlushedOnReLock == 1);
    // The flush is half the policy; the silence is the other half, and
    // without it whatever the peer had sounding rings on under a clock that
    // just moved.
    REQUIRE(CountOfKind(notes, NoteEventKind::kAllNotesOff) == 1);
}

TEST_CASE("audio_runtime resets a re-locked peer's playout target rather than decaying it for minutes",
          "[audio_runtime]") {
    // The case above steps the far clock *forward*, which is the harmless
    // direction and why it never caught this. Transit is recorded as
    // `trueTransit + (offsetPublished - offsetTrue)`, so a forward step makes
    // it hugely negative - bucket 0 of the histogram, no effect on P99. A
    // clock falling *behind* inflates it by the whole delta instead, one
    // sample of which pins the playout target at the 200ms clamp. It comes
    // down at 1ms per 2s, and only when events arrive, so a peer who re-locks
    // and then stops playing holds it indefinitely.
    constexpr std::int64_t kClockOffsetUs = 40'000;
    TwoNodes nodes(17, kClockOffsetUs);
    AudioSide side;
    std::vector<AudioRuntime::Note> notes;

    auto runBoth = [&](std::int64_t untilUs) {
        for (; nodes.nowUs <= untilUs; nodes.nowUs += kStepUs) {
            nodes.a.Service(nodes.nowUs);
            nodes.b.Service(nodes.nowUs + nodes.offsetUs);
            nodes.net.Advance(kStepUs);
            side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);
        }
    };

    // Past ClockSync::kFastPhaseDurationUs, so pings are on the 1Hz cadence
    // rather than 4Hz. That is what makes the window between the
    // discontinuity and the re-lock wide enough to hold poisoned notes.
    runBoth(6'000'000);

    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);
    const PeerId peer = nodes.a.PeerAt(slot);
    REQUIRE(nodes.a.OffsetIsLocked(slot));
    REQUIRE(side.audio.stats().reLocksSeen == 0);

    // A second of ordinary playing establishes what this link's transit
    // actually looks like, which is what the target has to come back to.
    for (int index = 0; index < 20; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index % 12)),
                                         nodes.nowUs + nodes.offsetUs));
        runBoth(nodes.nowUs + 50'000);
    }

    const jamn::engine::JitterBuffer* buffer = side.audio.scheduler().JitterBufferIfPresent(peer);
    REQUIRE(buffer != nullptr);
    // CurrentTargetUs, never PlayoutTargetUs: the latter runs the shrink state
    // machine, so a test polling it would drive the thing it is watching.
    const std::int64_t baseline = buffer->CurrentTargetUs();
    REQUIRE(baseline > 0);
    REQUIRE(baseline < 20'000);

    // Step the clock just after `a` folds a clock sample, which buys most of a
    // ping period before the next one can re-lock it. Waiting for a ping to be
    // *sent* is the wrong edge and was the first draft's mistake: that ping's
    // pong returns one link delay later carrying the far end's new clock, so
    // the re-lock lands ~5ms after the step and there is no poisoned window at
    // all.
    bool sawSample = false;
    for (int step = 0; step < 2000 && !sawSample; ++step) {
        const std::uint64_t before = nodes.a.stats().clockSamplesFolded;
        runBoth(nodes.nowUs + kStepUs);
        sawSample = nodes.a.stats().clockSamplesFolded != before;
    }
    REQUIRE(sawSample);

    // Backward, and by less than one ping period on purpose - a larger step
    // would stall `b` past the re-lock and leave the poisoned window empty.
    nodes.offsetUs -= 400'000;

    // `b` now sends nothing for 400ms, because SendDueBurst compares
    // `serviceNowUs_ - lastBurstUs_` against the burst period and a backward
    // jump makes that negative. Wait the stall out before playing again: a
    // note submitted into it leaves at the far end of it and arrives
    // *genuinely* 400ms late, which re-grows the target for a real reason and
    // would prove nothing about the reset. This bit the first draft of this
    // case, which is why it is spelled out rather than left as a magic wait.
    runBoth(nodes.nowUs + 500'000);

    const std::uint64_t rejectedBefore = side.audio.stats().notesRejectedByScheduler;

    // Half a second of poison, then the re-lock lands mid-loop and the rest of
    // the notes cross a clock that agrees again.
    std::int64_t atReLock = -1;
    for (int index = 0; index < 30; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index % 12)),
                                         nodes.nowUs + nodes.offsetUs));
        runBoth(nodes.nowUs + 50'000);
        if (atReLock < 0 && side.audio.stats().reLocksSeen == 1) {
            atReLock = side.audio.scheduler().JitterBufferIfPresent(peer)->CurrentTargetUs();
        }
    }

    REQUIRE(side.audio.stats().reLocksSeen == 1);
    // Read at the block the re-lock landed on, before anything could have
    // shrunk: the target is back at the floor immediately, which is the
    // distinction between this and any decay.
    INFO("target at the re-lock block " << atReLock << "us");
    REQUIRE(atReLock >= 0);
    REQUIRE(atReLock < 20'000);
    // The poison actually happened. Without this the case could pass by having
    // no biased note to record at all, which is a silent pass rather than a
    // loud failure - the notes crossing the window convert against the stale
    // offset, come out 400ms late, and are dropped by the late-event policy on
    // the way into the histogram.
    REQUIRE(side.audio.stats().notesRejectedByScheduler > rejectedBefore);

    // Reset, not release: the peer never left, so it still holds its slot.
    const jamn::engine::JitterBuffer* after = side.audio.scheduler().JitterBufferIfPresent(peer);
    REQUIRE(after != nullptr);
    INFO("baseline " << baseline << "us, after the re-lock " << after->CurrentTargetUs() << "us");
    // An absolute band rather than `<= baseline`: Histogram64's buckets are
    // log-spaced about 25% apart and the post-re-lock offset comes from a
    // single min-RTT sample, so one bucket of wobble is expected. Both
    // readings sitting in the same band is what "back to its pre-re-lock
    // baseline" means here, against the 200ms this pins without the reset.
    //
    // Taken about a second of sim time after the re-lock, and it must stay
    // that way: shrinking from the clamp needs ~197 two-second intervals, so
    // lengthening this span is how a pass stops meaning anything.
    REQUIRE(after->CurrentTargetUs() < 20'000);
    REQUIRE(after->P99TransitUs(side.steadyNs / 1000) < 20'000);
}

TEST_CASE(
    "audio_runtime discards a peer's transit history when its clock first locks, rather than carrying pre-lock "
    "poison for minutes",
    "[audio_runtime]") {
    // The case above is the same mechanism on its other trigger. Here the
    // offset has never been right at all: until the first pong folds,
    // PublishedOffsetUs reads 0 and a note converts through it, so its
    // recorded transit is wrong by the entire inter-machine clock
    // difference. On two real boxes that is a difference in uptime -
    // arbitrary in sign and size - and one sample of it in the inflating
    // direction pins the playout target at the 200ms clamp for the six and
    // a half minutes it takes to shrink back.
    //
    // Negative, so the error inflates. A *positive* offset - which is what
    // every other case here uses - deflates pre-lock transit into bucket 0
    // and is harmless, and that plus the narrowness of the window is why no
    // existing case has ever seen this.
    constexpr std::int64_t kClockOffsetUs = -2'000'000;
    TwoNodes nodes(23, kClockOffsetUs);
    AudioSide side;
    std::vector<AudioRuntime::Note> notes;

    // Interleaved, not RunUntil-then-BlocksUntil: this measures observed
    // transit, and the replayed shape collapses it to ~1ms whatever the link
    // does. No clock step happens here, so neither of the re-lock case's
    // traps - the wrong-edge collapse and the SendDueBurst stall - applies,
    // and neither its clockSamplesFolded spin nor its post-step pause is
    // copied down.
    auto runBoth = [&](std::int64_t untilUs) {
        for (; nodes.nowUs <= untilUs; nodes.nowUs += kStepUs) {
            nodes.a.Service(nodes.nowUs);
            nodes.b.Service(nodes.nowUs + nodes.offsetUs);
            nodes.net.Advance(kStepUs);
            side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);
        }
    };

    // One note, at t=0, which is the whole construction: the poisoned window
    // is the single round trip before the first pong lands, about 10ms at
    // this link's 5ms each way, and one saturating sample is all the bug
    // needs. A player joining and immediately playing is the ordinary thing
    // to do, so the test's story is exactly the bug's.
    REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(64), nodes.nowUs + nodes.offsetUs));
    runBoth(20'000);

    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);
    const PeerId peer = nodes.a.PeerAt(slot);

    // --- Anti-vacuity, and it is the check that matters. A case that skips
    // it passes with an empty histogram, which is the failure mode that cost
    // the re-lock fix its first draft - and the narrow window here makes it
    // likelier, not less. ---

    // Still 8 samples from locking, so nothing has been reset yet and the
    // reading below is the poison itself.
    REQUIRE(!nodes.a.OffsetIsLocked(slot));
    REQUIRE(side.audio.stats().transitResetsOnFirstLock == 0);
    // Converted against an offset of 0, the note came out 2 seconds late and
    // the late-event policy dropped it - on its way into the histogram,
    // which is the half that outlives it.
    REQUIRE(side.audio.stats().notesRejectedByScheduler > 0);
    // Also the precondition for the fix doing anything at all:
    // ResetTransitHistory scans for an in-use scheduler slot, so a peer that
    // has never had a note resolved holds none and the reset is a silent
    // no-op. This poisoned note is what allocated it.
    const jamn::engine::JitterBuffer* buffer = side.audio.scheduler().JitterBufferIfPresent(peer);
    REQUIRE(buffer != nullptr);
    // CurrentTargetUs throughout, never PlayoutTargetUs: the latter runs the
    // shrink state machine rather than reporting it.
    INFO("target while still poisoned " << buffer->CurrentTargetUs() << "us");
    REQUIRE(buffer->CurrentTargetUs() >= 100'000);

    // Nothing arrives between here and the lock, so the shrink - 1ms per 2s,
    // and only when events arrive - cannot be what brings it down.
    std::int64_t atFirstLock = -1;
    for (int step = 0; step < 4000 && atFirstLock < 0; ++step) {
        runBoth(nodes.nowUs + kStepUs);
        if (side.audio.stats().transitResetsOnFirstLock == 1) {
            atFirstLock = side.audio.scheduler().JitterBufferIfPresent(peer)->CurrentTargetUs();
        }
    }

    REQUIRE(nodes.a.OffsetIsLocked(slot));
    REQUIRE(side.audio.stats().transitResetsOnFirstLock == 1);
    // Read in the block the reset landed on, hung off the counter rather
    // than polled from OffsetIsLocked so it cannot be a block late. Reset()
    // sets targetUs_ to 0 outright and CurrentTargetUs reads that field raw,
    // so this is 0 rather than the minTargetUs_ floor - the floor is only
    // re-applied on the next clamp.
    INFO("target at the first-lock block " << atFirstLock << "us");
    REQUIRE(atFirstLock >= 0);
    REQUIRE(atFirstLock < 20'000);
    // Nothing here is a re-lock, and it cannot be: ClockSync gates its
    // threshold check on IsLocked(), so an offset that is large from session
    // start can never fire the re-lock callback. This case exercises the
    // first-lock branch and not the shipped one.
    REQUIRE(side.audio.stats().reLocksSeen == 0);
    // Reset, not release - the peer never left, so it still holds its slot.
    REQUIRE(side.audio.scheduler().JitterBufferIfPresent(peer) != nullptr);

    // A second of ordinary playing, now that the offset is trustworthy. The
    // target has to re-earn itself from what this link actually does, which
    // is what makes the low readings below a measurement rather than an
    // artifact of an empty histogram.
    for (int index = 0; index < 20; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index % 12)),
                                         nodes.nowUs + nodes.offsetUs));
        runBoth(nodes.nowUs + 50'000);
    }

    const jamn::engine::JitterBuffer* after = side.audio.scheduler().JitterBufferIfPresent(peer);
    REQUIRE(after != nullptr);
    INFO("target after an honest second " << after->CurrentTargetUs() << "us, P99 "
                                          << after->P99TransitUs(side.steadyNs / 1000) << "us");
    REQUIRE(after->CurrentTargetUs() < 20'000);
    REQUIRE(after->P99TransitUs(side.steadyNs / 1000) < 20'000);
    REQUIRE(side.audio.stats().transitResetsOnFirstLock == 1);
}

TEST_CASE(
    "audio_runtime resets a peer's transit history only on its first clock lock, never again when a re-lock "
    "re-earns one",
    "[audio_runtime]") {
    // The negative half of the case above, and the only thing that pins the
    // latch's scoping. A re-lock zeroes ClockSync's sample count and
    // IsLocked() is computed live from it, so the published lock flag reads
    // false again for 8 samples after every re-lock - about 8 seconds at the
    // 1Hz cadence. A latch keyed on that flag's edges rather than on the
    // slot's occupancy fires a second time there and throws away 8 seconds
    // of history the peer legitimately re-earned. The case above passes
    // against either shape, because nothing in it ever re-locks.
    //
    // Small offset on purpose: the first-lock reset should land on an empty
    // history so this case is about the counter and nothing else. Starting
    // at -2'000'000 would mix both mechanisms for no gain.
    constexpr std::int64_t kClockOffsetUs = 40'000;
    TwoNodes nodes(29, kClockOffsetUs);
    AudioSide side;
    std::vector<AudioRuntime::Note> notes;

    auto runBoth = [&](std::int64_t untilUs) {
        for (; nodes.nowUs <= untilUs; nodes.nowUs += kStepUs) {
            nodes.a.Service(nodes.nowUs);
            nodes.b.Service(nodes.nowUs + nodes.offsetUs);
            nodes.net.Advance(kStepUs);
            side.BlocksUntil(nodes.a, nodes.nowUs * 1000, notes);
        }
    };

    // Past kFastPhaseDurationUs, so the re-lock below lands on the 1Hz
    // cadence and a naive refire would be ~8s out rather than ~2s - which is
    // the gap the tail of this case has to outlast.
    runBoth(6'000'000);

    const std::size_t slot = [&] {
        for (std::size_t index = 0; index < PeerRuntime::kMaxPeers; ++index) {
            if (nodes.a.PeerAt(index) != PeerRuntime::kNoPeer) return index;
        }
        return PeerRuntime::kMaxPeers;
    }();
    REQUIRE(slot < PeerRuntime::kMaxPeers);
    const PeerId peer = nodes.a.PeerAt(slot);
    REQUIRE(nodes.a.OffsetIsLocked(slot));
    // Already fired, on an empty history: no note has been played, so
    // ResetTransitHistory found no scheduler slot to clear. The counter
    // still moves, which is what makes it readable here.
    REQUIRE(side.audio.stats().transitResetsOnFirstLock == 1);
    REQUIRE(side.audio.stats().reLocksSeen == 0);

    // A second of ordinary playing, so there is a real target to lose.
    for (int index = 0; index < 20; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index % 12)),
                                         nodes.nowUs + nodes.offsetUs));
        runBoth(nodes.nowUs + 50'000);
    }
    REQUIRE(side.audio.scheduler().JitterBufferIfPresent(peer) != nullptr);

    // Both of the re-lock harness traps apply here, unlike the case above:
    // they are properties of a clock step, and this case takes one. Step
    // just after a sample folds, so most of a ping period passes before the
    // next one can re-lock.
    bool sawSample = false;
    for (int step = 0; step < 2000 && !sawSample; ++step) {
        const std::uint64_t before = nodes.a.stats().clockSamplesFolded;
        runBoth(nodes.nowUs + kStepUs);
        sawSample = nodes.a.stats().clockSamplesFolded != before;
    }
    REQUIRE(sawSample);

    nodes.offsetUs -= 400'000;
    // The other trap: a backward step stalls SendDueBurst for its own
    // length, so a note submitted into it arrives genuinely late when it
    // clears. Wait the stall out rather than measuring it.
    runBoth(nodes.nowUs + 500'000);

    for (int index = 0; index < 30 && side.audio.stats().reLocksSeen == 0; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index % 12)),
                                         nodes.nowUs + nodes.offsetUs));
        runBoth(nodes.nowUs + 50'000);
    }
    REQUIRE(side.audio.stats().reLocksSeen == 1);
    REQUIRE(side.audio.stats().transitResetsOnFirstLock == 1);

    // Twelve seconds of honest playing past the re-lock, which is the whole
    // point of the case: the published lock flag comes back partway through
    // it, and that recovery is the edge a naive latch would fire on.
    for (int index = 0; index < 240; ++index) {
        REQUIRE(nodes.b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + index % 12)),
                                         nodes.nowUs + nodes.offsetUs));
        runBoth(nodes.nowUs + 50'000);
    }
    REQUIRE(nodes.a.OffsetIsLocked(slot));

    // The load-bearing assertion. A second reset is not a wrong number in a
    // stat - it is 8 seconds of measurement discarded, and the counter is
    // the only thing that sees it: the peer keeps playing afterwards, so a
    // target flattened by a refire simply re-grows and the readings below
    // would look the same either way.
    INFO("resets " << side.audio.stats().transitResetsOnFirstLock << ", re-locks "
                   << side.audio.stats().reLocksSeen);
    REQUIRE(side.audio.stats().transitResetsOnFirstLock == 1);
    REQUIRE(side.audio.stats().reLocksSeen == 1);

    // And the target the peer re-earned after the re-lock is standing on
    // measurements rather than on an empty histogram.
    const jamn::engine::JitterBuffer* buffer = side.audio.scheduler().JitterBufferIfPresent(peer);
    REQUIRE(buffer != nullptr);
    INFO("re-earned target " << buffer->CurrentTargetUs() << "us");
    REQUIRE(buffer->CurrentTargetUs() > 0);
    REQUIRE(buffer->CurrentTargetUs() < 20'000);
}
