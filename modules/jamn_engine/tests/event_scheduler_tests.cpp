#include <catch2/catch_test_macros.hpp>
#include <stdexcept>

#include "jamn_core/realtime_scope.h"
#include "jamn_engine/deadline_resolver.h"
#include "jamn_engine/event_scheduler.h"

using jamn::core::RealtimeScope;
using jamn::core::SetRealtimeViolationHandler;
using jamn::engine::EventScheduler;
using jamn::engine::IDeadlineResolver;
using jamn::engine::JitterBuffer;
using jamn::engine::LiveResolver;
using jamn::engine::MusicalResolver;
using jamn::net::PeerId;
using jamn::proto::NoteEvent;
using jamn::proto::NoteEventKind;

namespace {
NoteEvent MakeEvent(NoteEventKind kind, std::uint16_t stateRev = 0) {
    NoteEvent e;
    e.kind = kind;
    e.stateRev = stateRev;
    return e;
}
}  // namespace

TEST_CASE("EventScheduler refuses to install a resolver whose implemented() is false",
          "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    MusicalResolver musical;
    REQUIRE_FALSE(musical.implemented());
    REQUIRE_FALSE(scheduler.SetResolver(&musical));

    LiveResolver live;
    REQUIRE(live.implemented());
    REQUIRE(scheduler.SetResolver(&live));
}

TEST_CASE("EventScheduler comes with LiveResolver installed by default", "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    // No SetResolver call at all - scheduling a remote event must still
    // work, proving LiveResolver is live from the start (not requiring the
    // caller to install one first).
    const NoteEvent e = MakeEvent(NoteEventKind::kNoteOn);
    REQUIRE(scheduler.ScheduleRemoteEvent(/*peer=*/1, e, /*eventSessionTimeUs=*/1000, /*nowUs=*/1000));
}

TEST_CASE("Local input is always scheduled at zero added delay", "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    const NoteEvent e = MakeEvent(NoteEventKind::kNoteOn);
    REQUIRE(scheduler.ScheduleLocalEvent(e, /*nowUs=*/500'000));

    // Not ready one microsecond before now...
    EventScheduler::Delivery delivery;
    REQUIRE_FALSE(scheduler.PopReady(499'999, delivery));
    // ...but ready exactly at now - zero added delay, regardless of
    // whatever jitter-buffer playout delay a remote event would carry.
    REQUIRE(scheduler.PopReady(500'000, delivery));
    REQUIRE(delivery.peer == EventScheduler::kLocalPeerId);
}

TEST_CASE("A note-on 10ms late is dropped and the jitter target grows", "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    const PeerId peer = 1;
    const std::int64_t before = scheduler.JitterBufferFor(peer).PlayoutTargetUs(0);

    // eventSessionTimeUs=0, nowUs=10000: with no transit history yet, the
    // jitter buffer's playout delay is just its 3ms safety margin, so the
    // computed deadline is 3000 - processing this at nowUs=10000 makes it
    // 7ms late, at/above the 5ms drop threshold.
    const NoteEvent e = MakeEvent(NoteEventKind::kNoteOn);
    const bool accepted = scheduler.ScheduleRemoteEvent(peer, e, /*eventSessionTimeUs=*/0, /*nowUs=*/10'000);

    REQUIRE_FALSE(accepted);
    REQUIRE(scheduler.ScheduledCount() == 0);
    const std::int64_t after = scheduler.JitterBufferFor(peer).PlayoutTargetUs(10'000);
    REQUIRE(after > before);
}

TEST_CASE("A note-off 50ms late is still played", "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    const PeerId peer = 1;
    const NoteEvent e = MakeEvent(NoteEventKind::kNoteOff);
    const bool accepted = scheduler.ScheduleRemoteEvent(peer, e, /*eventSessionTimeUs=*/0, /*nowUs=*/50'000);

    REQUIRE(accepted);
    REQUIRE(scheduler.ScheduledCount() == 1);

    EventScheduler::Delivery delivery;
    REQUIRE(scheduler.PopReady(50'000, delivery));
    REQUIRE(delivery.event.kind == NoteEventKind::kNoteOff);
}

TEST_CASE("An all-notes-off event is never dropped, however late", "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    const NoteEvent e = MakeEvent(NoteEventKind::kAllNotesOff);
    REQUIRE(scheduler.ScheduleRemoteEvent(/*peer=*/1, e, /*eventSessionTimeUs=*/0, /*nowUs=*/1'000'000));
    REQUIRE(scheduler.ScheduledCount() == 1);
}

TEST_CASE("A remote event less than 5ms late still plays, at sample 0 rather than in the past",
          "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    const NoteEvent e = MakeEvent(NoteEventKind::kNoteOn);
    // Deadline is eventSessionTimeUs(0) + the default 3ms playout margin =
    // 3000; processing at nowUs=6000 makes it 3ms late - under the 5ms
    // drop threshold.
    REQUIRE(scheduler.ScheduleRemoteEvent(/*peer=*/1, e, /*eventSessionTimeUs=*/0, /*nowUs=*/6'000));

    EventScheduler::Delivery delivery;
    REQUIRE(scheduler.PopReady(6'000, delivery));
}

TEST_CASE("PopReady delivers events in deadline order regardless of scheduling order",
          "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    // Three local events scheduled out of deadline order.
    NoteEvent a = MakeEvent(NoteEventKind::kNoteOn);
    a.eventSeq = 1;
    NoteEvent b = MakeEvent(NoteEventKind::kNoteOn);
    b.eventSeq = 2;
    NoteEvent c = MakeEvent(NoteEventKind::kNoteOn);
    c.eventSeq = 3;

    REQUIRE(scheduler.ScheduleLocalEvent(b, 2000));
    REQUIRE(scheduler.ScheduleLocalEvent(c, 3000));
    REQUIRE(scheduler.ScheduleLocalEvent(a, 1000));

    EventScheduler::Delivery delivery;
    REQUIRE(scheduler.PopReady(3000, delivery));
    REQUIRE(delivery.event.eventSeq == 1);
    REQUIRE(scheduler.PopReady(3000, delivery));
    REQUIRE(delivery.event.eventSeq == 2);
    REQUIRE(scheduler.PopReady(3000, delivery));
    REQUIRE(delivery.event.eventSeq == 3);
    REQUIRE_FALSE(scheduler.PopReady(3000, delivery));
}

TEST_CASE("PopReady delivers events that tie on deadline in the order they arrived",
          "[engine][event_scheduler][fast]") {
    // The companion to the case above, and the one a real bug came from:
    // every local event scheduled in one audio block carries that block's
    // single `now`, so ties are the normal case for local input, not an
    // edge one. std::push_heap/pop_heap are not stable, so without an
    // explicit tie-break a note's off could be delivered before its own
    // on - which sounds forever, because nothing switches it off again.
    // Found by dragging the mouse fast across the on-screen piano.
    EventScheduler scheduler;

    constexpr std::uint16_t kCount = 12;
    for (std::uint16_t index = 0; index < kCount; ++index) {
        NoteEvent event = MakeEvent(index % 2 == 0 ? NoteEventKind::kNoteOn : NoteEventKind::kNoteOff);
        event.eventSeq = index;
        REQUIRE(scheduler.ScheduleLocalEvent(event, 5000));
    }

    // Twelve, not two: a two-element heap happens to come out in order
    // whatever the comparator does, so a smaller case would pass against
    // the very bug this pins.
    EventScheduler::Delivery delivery;
    for (std::uint16_t index = 0; index < kCount; ++index) {
        REQUIRE(scheduler.PopReady(5000, delivery));
        REQUIRE(delivery.event.eventSeq == index);
    }
    REQUIRE_FALSE(scheduler.PopReady(5000, delivery));
}

TEST_CASE("An event whose state_rev is ahead of local_rev is held, not dropped or played early",
          "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    const PeerId peer = 1;
    const NoteEvent e = MakeEvent(NoteEventKind::kNoteOn, /*stateRev=*/5);

    REQUIRE(scheduler.ScheduleRemoteEvent(peer, e, /*eventSessionTimeUs=*/0, /*nowUs=*/0));
    REQUIRE(scheduler.HeldCount() == 1);
    REQUIRE(scheduler.ScheduledCount() == 0);

    EventScheduler::Delivery delivery;
    REQUIRE_FALSE(scheduler.PopReady(0, delivery));

    // Advancing local_rev to catch up releases it on the next PopReady -
    // polled generously past the default 3ms playout margin so the
    // now-released event (which still goes through the normal deadline
    // computation) is actually due.
    scheduler.SetLocalRev(peer, 5);
    REQUIRE(scheduler.PopReady(10'000, delivery));
    REQUIRE(scheduler.HeldCount() == 0);
}

TEST_CASE("A held event plays anyway after the 100ms hold timeout even if local_rev never catches up",
          "[engine][event_scheduler][fast]") {
    EventScheduler scheduler;
    const PeerId peer = 1;
    const NoteEvent e = MakeEvent(NoteEventKind::kNoteOn, /*stateRev=*/99);

    REQUIRE(scheduler.ScheduleRemoteEvent(peer, e, /*eventSessionTimeUs=*/0, /*nowUs=*/0));
    REQUIRE(scheduler.HeldCount() == 1);

    EventScheduler::Delivery delivery;
    // Still held just before the timeout.
    REQUIRE_FALSE(scheduler.PopReady(EventScheduler::kStateRevHoldUs - 1, delivery));
    REQUIRE(scheduler.HeldCount() == 1);

    // At/after the timeout, it releases and plays regardless of local_rev.
    REQUIRE(scheduler.PopReady(EventScheduler::kStateRevHoldUs, delivery));
    REQUIRE(scheduler.HeldCount() == 0);
}

TEST_CASE("EventScheduler's real-time guard is actually armed in this binary", "[engine][event_scheduler][fast]") {
    SetRealtimeViolationHandler([](const char*) { throw std::runtime_error("rt violation"); });

    bool reported = false;
    volatile int sink = 0;
    try {
        RealtimeScope scope;
        int* value = new int(5);
        sink = *value;
        delete value;
    } catch (const std::runtime_error&) {
        reported = true;
    }
    (void)sink;

    SetRealtimeViolationHandler(nullptr);
    REQUIRE(reported);
}

TEST_CASE("FlushAll discards every queued and held event, for every peer",
          "[engine][event_scheduler][fast]") {
    // What panic needs and FlushPeer cannot express: a player reaching
    // for it has no peer in mind.
    EventScheduler scheduler;
    const PeerId peer = 7;
    scheduler.SetLocalRev(peer, 0);

    REQUIRE(scheduler.ScheduleLocalEvent(MakeEvent(NoteEventKind::kNoteOn), 1000));
    REQUIRE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), 1000, 1000));
    // One held for a state_rev it has not seen, so both stores are
    // non-empty when the flush lands.
    REQUIRE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn, /*stateRev=*/5), 1000, 1000));
    REQUIRE(scheduler.ScheduledCount() == 2);
    REQUIRE(scheduler.HeldCount() == 1);

    REQUIRE(scheduler.FlushAll() == 3);
    REQUIRE(scheduler.ScheduledCount() == 0);
    REQUIRE(scheduler.HeldCount() == 0);

    EventScheduler::Delivery delivery;
    REQUIRE_FALSE(scheduler.PopReady(200'000, delivery));

    // Still usable afterwards - panic is not a teardown.
    REQUIRE(scheduler.ScheduleLocalEvent(MakeEvent(NoteEventKind::kNoteOn), 2000));
    REQUIRE(scheduler.PopReady(2000, delivery));
}

TEST_CASE("EventScheduler returns a departed peer's slot, so a recycled link id starts clean",
          "[engine][event_scheduler][fast]") {
    // FlushPeer discards a peer's queue and deliberately stops there, which
    // leaves its learned transit statistics and local_rev behind. Transport
    // link ids are recycled on reconnect, so without this the next occupant
    // of an id inherits both.
    constexpr std::int64_t kBlockPeriodUs = 2666;
    EventScheduler scheduler;
    const PeerId peer = 1;
    scheduler.SetBlockPeriodUs(kBlockPeriodUs);

    // One 40ms-late event grows the target well past the floor. Only the
    // first is late: the target it grows to then covers the same transit, so
    // a second event at these timings arrives early and is simply scheduled.
    REQUIRE_FALSE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), 0, 40'000));
    // A local_rev of 7 means anything below it is scheduled outright rather
    // than held, which is what the behavioural check at the end inverts.
    scheduler.SetLocalRev(peer, 7);
    REQUIRE(scheduler.JitterBufferFor(peer).PlayoutTargetUs(40'000) > 30'000);

    {
        // The cheapest possible proof the release allocates nothing on the
        // audio thread, which is where it runs. The guard is armed in this
        // binary - the case above proves that separately.
        RealtimeScope scope;
        scheduler.ReleasePeer(peer);
    }

    REQUIRE(scheduler.JitterBufferIfPresent(peer) == nullptr);
    // The floor is re-applied when the id next claims a slot. A released
    // PeerState zeroes minTargetUs_, and jitter_buffer.h documents that a
    // missing floor drops the first remote note of a session - so a release
    // that skipped this would trade one bug for another.
    REQUIRE(scheduler.JitterBufferFor(peer).MinTargetUs() == kBlockPeriodUs);

    // local_rev went with it, asserted behaviourally rather than by a
    // getter: at the old local_rev of 7 this event would have been scheduled
    // outright, and from a cleared 0 it is held instead.
    REQUIRE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn, /*stateRev=*/1), 0, 0));
    REQUIRE(scheduler.HeldCount() == 1);
    REQUIRE(scheduler.ScheduledCount() == 0);
    REQUIRE(scheduler.peersExhausted() == 0);
}

TEST_CASE("EventScheduler resets a re-locked peer's transit history without releasing its slot",
          "[engine][event_scheduler][fast]") {
    // The deliberate mirror of the release case above. A ClockSync re-lock
    // invalidates what a peer's transit samples measured, because the offset
    // they were taken against has moved - but the peer has not left, so
    // local_rev, its late-drop tally and its slot all stay.
    constexpr std::int64_t kBlockPeriodUs = 2666;
    EventScheduler scheduler;
    const PeerId peer = 1;
    scheduler.SetBlockPeriodUs(kBlockPeriodUs);

    REQUIRE_FALSE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), 0, 40'000));
    scheduler.SetLocalRev(peer, 7);
    REQUIRE(scheduler.JitterBufferFor(peer).PlayoutTargetUs(40'000) > 30'000);
    REQUIRE(scheduler.LateDropsFor(peer) == 1);

    {
        // Same proof as the release case: this runs on the audio thread, from
        // the re-lock branch, and allocates nothing.
        RealtimeScope scope;
        scheduler.ResetTransitHistory(peer);
    }

    // Reset, not release - the slot is still the peer's, which is what the
    // release case asserts the opposite of.
    REQUIRE(scheduler.JitterBufferIfPresent(peer) != nullptr);
    REQUIRE(scheduler.JitterBufferIfPresent(peer)->MinTargetUs() == kBlockPeriodUs);
    REQUIRE(scheduler.JitterBufferFor(peer).PlayoutTargetUs(40'000) < 5'000);
    // A session-long tally, not a measurement of the moved clock.
    REQUIRE(scheduler.LateDropsFor(peer) == 1);

    // local_rev survived, asserted behaviourally and inverting the release
    // case: at the still-standing local_rev of 7 this event is scheduled
    // outright, where a cleared 0 would have held it. This is what fails if
    // anyone later "simplifies" the reset into a ReleasePeer call.
    REQUIRE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn, /*stateRev=*/1), 0, 0));
    REQUIRE(scheduler.ScheduledCount() == 1);
    REQUIRE(scheduler.HeldCount() == 0);
}

TEST_CASE("EventScheduler's transit-history reset claims no slot for a peer that holds none",
          "[engine][event_scheduler][fast]") {
    // The re-lock branch calls this for whichever peer holds the slot, and a
    // link that is up but has never sent a note holds no scheduler slot. A
    // reset that allocated one would claim all kMaxPeers of them on ids that
    // never existed, which is the hazard JitterBufferFor's own comment warns
    // about.
    EventScheduler scheduler;
    scheduler.ResetTransitHistory(1);
    REQUIRE(scheduler.JitterBufferIfPresent(1) == nullptr);
    REQUIRE(scheduler.peersExhausted() == 0);
}

TEST_CASE("EventScheduler's shrink-clock advance shrinks a quiet peer's target and claims no slot for one that "
          "holds none",
          "[engine][event_scheduler][fast]") {
    // AudioRuntime::Service calls this once per block, unconditionally over
    // every slot - so the no-allocation half is exactly as load-bearing as
    // it is for ResetTransitHistory above: a link that is up but has sent
    // nothing must not claim a slot just because a maintenance pass swept
    // past it.
    constexpr std::int64_t kBlockPeriodUs = 2666;
    EventScheduler scheduler;
    const PeerId peer = 1;
    scheduler.SetBlockPeriodUs(kBlockPeriodUs);

    REQUIRE_FALSE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), 0, 40'000));
    const std::int64_t grown = scheduler.JitterBufferFor(peer).PlayoutTargetUs(40'000);
    REQUIRE(grown > 30'000);

    // No further events for this peer - it has gone quiet. Advancing the
    // shrink clock is the only thing touching it from here. The first
    // interval burns the late event's owed grace, same as a direct
    // PlayoutTargetUs caller would - see JitterBuffer's own "does not
    // shrink while grace is owed" case - and the computed target does not
    // move again until the one recorded sample ages out of the 5-second
    // histogram window, so this advances well past both before checking.
    std::int64_t nowUs = 40'000;
    for (int interval = 0; interval < 5; ++interval) {
        nowUs += JitterBuffer::kShrinkIntervalUs;
        scheduler.AdvanceShrinkClocks(nowUs);
    }
    const std::int64_t afterShrink = scheduler.JitterBufferIfPresent(peer)->CurrentTargetUs();
    REQUIRE(afterShrink < grown);

    // A peer that never sent anything must not gain a slot from this sweep.
    REQUIRE(scheduler.JitterBufferIfPresent(2) == nullptr);
    REQUIRE(scheduler.peersExhausted() == 0);
}

// The two cases carrying "prelock" below are the unit half of one selector
// spanning this file and prelock_queue_sim_tests.cpp:
//
//     ctest --preset core-only -R 'prelock'
//
// They cover kMaxScheduleHorizonUs, the fix planned in
// maintainer/PRELOCK_QUEUE_FIX_PLAN.md. The capacity case immediately below
// carries no such tag on purpose: what a full heap costs is a property of the
// heap, not of the pre-lock path that used to be the only way to fill it.
TEST_CASE("EventScheduler refuses every later push once its heap is full, the local player's own notes included",
          "[engine][event_scheduler][fast]") {
    // The refusal branch, which had no coverage anywhere in the repo before
    // the pre-lock measurement went looking for it - kMaxScheduledEvents
    // appeared exactly once, at its own declaration, and the largest scheduled
    // count in any other case is 3.
    //
    // Built from ordinary near-term entries rather than far-future ones - each
    // lands one playout target ahead of now, a few milliseconds. Before
    // kMaxScheduleHorizonUs the natural way to fill this heap was 256 pre-lock
    // notes from a peer whose clock was ahead, which no longer reaches the
    // same place, and pinning capacity on that route would have made this case
    // a hostage to the fix rather than a statement about the heap.
    constexpr std::int64_t kNowUs = 1'000'000;
    EventScheduler scheduler;
    const PeerId peer = 1;

    for (std::size_t index = 0; index < EventScheduler::kMaxScheduledEvents; ++index) {
        REQUIRE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), kNowUs, kNowUs));
    }
    REQUIRE(scheduler.ScheduledCount() == EventScheduler::kMaxScheduledEvents);
    // Not the held path, asserted rather than assumed: MakeEvent's state_rev
    // defaults to 0 and a fresh peer's local_rev is 0, so nothing above was
    // held. A regression that redirected these into held_ would leave this
    // case filling a 32-entry list while still claiming to test a 256-entry
    // one.
    REQUIRE(scheduler.HeldCount() == 0);
    // Nor the horizon path: these are due, not clamped. Without this the case
    // could not tell "the heap filled" from "the horizon caught every one".
    REQUIRE(scheduler.HorizonClampsFor(peer) == 0);

    REQUIRE_FALSE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), kNowUs, kNowUs));
    // **The finding, not a corollary.** A full heap costs the player their own
    // notes: ScheduleLocalEvent takes no deadline decision and can only ever
    // be refused for a full heap.
    REQUIRE_FALSE(scheduler.ScheduleLocalEvent(MakeEvent(NoteEventKind::kNoteOn), kNowUs));

    {
        // Runs on the audio thread, so the same allocation proof the release
        // and reset cases take.
        RealtimeScope scope;
        REQUIRE(scheduler.FlushPeer(peer) == EventScheduler::kMaxScheduledEvents);
    }
    REQUIRE(scheduler.ScheduledCount() == 0);
    REQUIRE(scheduler.ScheduleLocalEvent(MakeEvent(NoteEventKind::kNoteOn), kNowUs));
    EventScheduler::Delivery delivery;
    REQUIRE(scheduler.PopReady(kNowUs, delivery));
}

TEST_CASE("EventScheduler plays a prelock far-future event at now, and leaves a deadline inside the horizon alone",
          "[engine][event_scheduler][prelock][fast]") {
    // Before a peer's first clock pong folds, its published offset is 0, so
    // AudioRuntime converts a note from a sender whose clock is *ahead* into a
    // local time far in the future. Reproduced here without a clock at all: an
    // eventSessionTimeUs an hour past nowUs is exactly what that conversion
    // produces, and it keeps the case a scheduler unit rather than a session
    // sim.
    constexpr std::int64_t kNowUs = 1'000'000;
    constexpr std::int64_t kFarFutureUs = 3'600'000'000;
    EventScheduler scheduler;
    const PeerId peer = 1;

    EventScheduler::Delivery delivery;
    {
        RealtimeScope scope;
        REQUIRE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), kNowUs + kFarFutureUs, kNowUs));
    }
    // Accepted, not dropped, and counted as clamped rather than as a late
    // drop - the two are different things and share no counter.
    REQUIRE(scheduler.HorizonClampsFor(peer) == 1);
    REQUIRE(scheduler.LateDropsFor(peer) == 0);
    REQUIRE(scheduler.HeldCount() == 0);
    // **The fix, in one line: it sounds, in this very block.** Before the
    // horizon this same push waited an hour, which is to say never.
    REQUIRE(scheduler.PopReady(kNowUs, delivery));
    REQUIRE(delivery.peer == peer);
    REQUIRE(scheduler.ScheduledCount() == 0);

    // And the other half, without which this case cannot tell a horizon from a
    // blanket schedule-at-now: a deadline comfortably inside the horizon is
    // untouched and still waits for its own time. 500ms is above the 200ms
    // playout cap and well under the 1s bound, so it can only be legitimate.
    constexpr std::int64_t kInsideHorizonUs = 500'000;
    REQUIRE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), kNowUs + kInsideHorizonUs, kNowUs));
    REQUIRE(scheduler.HorizonClampsFor(peer) == 1);
    REQUIRE_FALSE(scheduler.PopReady(kNowUs, delivery));
    // Past the event's own time *plus* a playout target, since the deadline is
    // the sum of the two - popping at exactly kInsideHorizonUs would miss it
    // by the few milliseconds the jitter buffer adds.
    REQUIRE(scheduler.PopReady(kNowUs + kInsideHorizonUs + JitterBuffer::kMaxPlayoutUs, delivery));
}

TEST_CASE("EventScheduler drains a whole prelock burst rather than letting it occupy the heap for the session",
          "[engine][event_scheduler][prelock][fast]") {
    // The capacity half, and the one that says why the horizon is the fix
    // rather than a tidy-up. A pre-lock burst can still fill the heap - 256
    // events is 256 events, whatever deadline they carry - but now every one
    // of them is *due*, so one PopReady sweep returns the capacity. Before,
    // the same 256 entries sat an hour out and nothing but a departure or a
    // panic ever took them back: the peer, and the local player sharing the
    // heap with it, were finished for the session.
    constexpr std::int64_t kNowUs = 1'000'000;
    constexpr std::int64_t kFarFutureUs = 3'600'000'000;
    EventScheduler scheduler;
    const PeerId peer = 1;

    for (std::size_t index = 0; index < EventScheduler::kMaxScheduledEvents; ++index) {
        REQUIRE(scheduler.ScheduleRemoteEvent(peer, MakeEvent(NoteEventKind::kNoteOn), kNowUs + kFarFutureUs, kNowUs));
    }
    REQUIRE(scheduler.ScheduledCount() == EventScheduler::kMaxScheduledEvents);
    REQUIRE(scheduler.HorizonClampsFor(peer) == EventScheduler::kMaxScheduledEvents);
    // Full is still full, and honesty about that is the point: the horizon
    // bounds how long a burst occupies the heap, not how much of it a burst
    // can occupy.
    REQUIRE_FALSE(scheduler.ScheduleLocalEvent(MakeEvent(NoteEventKind::kNoteOn), kNowUs));

    EventScheduler::Delivery delivery;
    std::size_t delivered = 0;
    while (scheduler.PopReady(kNowUs, delivery)) ++delivered;
    REQUIRE(delivered == EventScheduler::kMaxScheduledEvents);
    REQUIRE(scheduler.ScheduledCount() == 0);
    // The player has their own notes back, in the same block, with no flush
    // and no departure and no panic.
    REQUIRE(scheduler.ScheduleLocalEvent(MakeEvent(NoteEventKind::kNoteOn), kNowUs));
}

TEST_CASE("EventScheduler reclaims released slots, so join/leave churn never exhausts the table",
          "[engine][event_scheduler][fast]") {
    // What pins the removal of the monotonic peer count: with allocation only
    // ever appending at it, a released slot was never reusable, and after
    // kMaxPeers joins and leaves every lookup fell through to the aliasing
    // fallback. Twenty distinct ids through eight slots is only survivable
    // because each release returns one.
    constexpr std::int64_t kBlockPeriodUs = 2666;
    EventScheduler scheduler;
    // Before the loop, not after: without it the closing MinTargetUs check
    // would compare zero against zero and pass for the wrong reason.
    scheduler.SetBlockPeriodUs(kBlockPeriodUs);

    for (std::uint16_t peer = 1; peer <= 20; ++peer) {
        REQUIRE(scheduler.JitterBufferFor(peer).MinTargetUs() == kBlockPeriodUs);
        scheduler.ReleasePeer(peer);
        REQUIRE(scheduler.JitterBufferIfPresent(peer) == nullptr);
    }

    // A real slot with the floor applied, not the last one aliased.
    REQUIRE(scheduler.JitterBufferFor(99).MinTargetUs() == kBlockPeriodUs);
    REQUIRE(scheduler.peersExhausted() == 0);
}
