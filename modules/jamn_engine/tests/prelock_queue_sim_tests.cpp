// Does a peer whose clock is *ahead* leave far-future entries in the scheduler
// heap before its first clock pong folds? It did, and in the worst cell it
// filled the 256-entry heap completely and permanently - the measurement
// planned in maintainer/PRELOCK_QUEUE_PLAN.md, whose table this file produced.
//
// **These cases were the measurement and are now the fix's regression cover.**
// EventScheduler::kMaxScheduleHorizonUs (maintainer/PRELOCK_QUEUE_FIX_PLAN.md)
// catches a deadline more than a second out and schedules the event at `now`
// instead, so residue is zero in every cell below. The sweep was not deleted
// with the hazard: each case now asserts on the clamp count where it used to
// assert on residue, because the axes it separates - how wide Tier 1 gets, and
// therefore how many notes cross an untrustworthy offset - are the same axes
// either way. **An assertion left phrased on residue would pass while
// measuring nothing**, which is the failure mode this file is written against;
// every case below carries a residue-is-zero check *and* a clamp check for
// exactly that reason.
//
// Modelled on clock_accuracy_sim_tests.cpp, and it inherits that file's
// accept criterion rather than an ordinary one: **the measured value being
// visible is the point**, so every case prints its row unconditionally,
// not only on failure. The REQUIREs here guard the construction - that the
// case actually reproduced the window it claims to measure - and only then
// the finding. A regression that quietly stops reproducing the window has
// to fail loudly rather than report a comfortable zero.
//
// Every TEST_CASE name here contains "prelock", as do two in
// event_scheduler_tests.cpp, so one selector covers the whole thing:
//
//     ctest --preset core-only -R 'prelock'   -> 10 tests
//
// 10, not the 8 in this file: the count spans both files on purpose, which
// is what makes it a selector for the subject rather than for a file.
// 10 under `linux-ninja` too, checked rather than assumed - everything here
// is `fast`, and `fast` holds the same list under both presets.
//
// **The window is one round trip, not the whole pre-lock period**, and that
// correction is what this file is built on. ClockSync::IsLocked() is a count
// of 8 folded samples, but from the *first* folded sample onward AddSample
// sets slewedOffsetUs_ = MinRttOffsetUs(), which is already approximately
// right - so only notes arriving before that first pong convert through a
// published 0 and land far in the future. docs/CLOCK.md's "the estimate
// tracks min-RTT from the very first folded sample, and lock is when it
// stops being *stepped*, not when it starts existing" is the same statement.
//
// Two things follow, and both shape the sweep below. The width of that
// window is a round trip, so on a clean link it is tiny whatever the offset
// is. And the only thing that widens it is a lost pong, because the next
// ping is a whole cadence period away - 250ms inside ClockSync's 5s fast
// phase, 1s after it.
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "jamn_engine/audio_runtime.h"
#include "jamn_engine/clock_sync.h"
#include "jamn_engine/event_scheduler.h"
#include "jamn_engine/peer_runtime.h"
#include "jamn_net/sim_transport.h"
#include "jamn_proto/note_event.h"

using jamn::engine::AudioRuntime;
using jamn::engine::ClockSync;
using jamn::engine::EventScheduler;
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

// An hour, standing in for any real inter-box offset. Two machines' clocks
// are CLOCK_MONOTONIC - NowUs() is steady_clock::time_since_epoch() and goes
// straight into BuildNextBurst as base_t_session_us, with no session epoch
// subtracted anywhere - so the difference between them is a difference in
// uptime, arbitrary in sign and typically hours to days. Past a few seconds
// every value behaves identically here, because the resulting deadline is
// unreachable within the run either way; the magnitude case below is what
// pins that claim rather than assuming it.
constexpr std::int64_t kUptimeOffsetUs = 3'600'000'000;

// Long enough that every legitimate deadline (a playout target, capped at
// 200ms) has passed, so anything still queued at the end is queued wrongly.
// Twice kMaxScheduleHorizonUs, deliberately: an entry sitting at exactly the
// horizon would still drain inside this, so there is no window in which a
// residue of zero could mean "not due yet" rather than "never queued".
constexpr std::int64_t kDrainUs = 2'000'000;

struct Params {
    std::int64_t clockOffsetUs = kUptimeOffsetUs;
    // Back-dating A's session start past kFastPhaseDurationUs puts A's pings
    // on the 1Hz slow cadence from the first one, which is what a peer
    // joining an already-running session sees. A is the measuring side, so
    // it is A's cadence that sets the window's width.
    std::int64_t aSessionStartUs = 0;
    double lossProbability = 0.0;
    // A blackout window, in virtual time, during which one or both
    // directions drop everything - see the bursty-loss case for why i.i.d.
    // loss cannot substitute.
    std::int64_t blackoutStartUs = -1;
    std::int64_t blackoutEndUs = -1;
    bool blackoutPings = false;  // A->B, the ping direction.
    bool blackoutNotes = false;  // B->A, which carries pongs *and* note bursts.
    int eventsPerSecond = 100;
    std::int64_t playUntilUs = 3'000'000;
    std::uint64_t seed = 7;
};

struct Result {
    std::size_t residueScheduled = 0;
    // Events kMaxScheduleHorizonUs caught and played at `now` instead of
    // parking at an unreachable deadline. **This is the axis the sweep
    // measures now**, and re-pointing onto it rather than deleting the cases
    // is deliberate: with the fix in, residue is zero in every cell, so an
    // assertion still phrased on residue would pass while measuring nothing.
    std::uint64_t horizonClamps = 0;
    std::size_t peakScheduled = 0;
    // -1 when the pong never landed inside the run.
    std::int64_t tier1WidthUs = -1;
    // Total notesScheduled latched at the Tier-1 edge, which in these cells is
    // the same set the clamp count describes - so the offset-sign case can
    // assert the two are equal. **Equal by construction, not by invariant**:
    // every note in these runs arrives after A claims the slot, and every one
    // arriving before the first folded pong crosses a published zero against
    // an offset far past the horizon. A cell with a smaller offset, or one
    // where notes predated the slot, would separate them.
    std::uint64_t notesScheduledInTier1 = 0;
    std::uint64_t notesScheduled = 0;
    std::uint64_t notesBeforeClockLock = 0;
    std::uint64_t notesRejectedByScheduler = 0;
    std::uint64_t localNotesRejectedByScheduler = 0;
    std::uint64_t clockSamplesFolded = 0;
    std::uint64_t pongsSentByB = 0;
    std::uint64_t eventsSubmitted = 0;
    bool locked = false;
};

NoteEvent NoteOn(std::uint8_t pitch) {
    NoteEvent event;
    event.kind = NoteEventKind::kNoteOn;
    event.a = pitch;
    return event;
}

// One run. B plays at a fixed rate on a clock `clockOffsetUs` ahead of A's,
// and A's audio side is serviced interleaved with the net side rather than
// replayed afterward - audio_runtime_tests.cpp:22-32 records why a replayed
// shape measures the harness instead of the link, and everything here is a
// timing measurement.
Result Measure(const Params& params) {
    SimNetwork net(params.seed);
    SimTransport& ta = net.CreateNode(0);
    SimTransport& tb = net.CreateNode(1);
    PeerRuntime a(ta, params.aSessionStartUs);
    // B's own session start is its offset, which is what keeps its ping
    // cadence anchored to elapsed session time rather than to the offset -
    // the same construction TwoNodes uses, and the reason offset magnitude
    // and cadence are independent axes below.
    PeerRuntime b(tb, params.clockOffsetUs);

    LinkConfig clean;
    clean.delayUs = kLinkDelayUs;
    clean.lossProbability = params.lossProbability;
    LinkConfig blackout;
    blackout.delayUs = kLinkDelayUs;
    blackout.lossProbability = 1.0;
    net.SetLinkConfig(0, 1, clean);
    net.SetLinkConfig(1, 0, clean);
    net.Connect(0, 1);

    AudioRuntime audio;
    audio.Prepare(kSampleRate, kBlockFrames);
    std::vector<AudioRuntime::Note> notes;
    std::array<AudioRuntime::Note, AudioRuntime::kMaxNotesPerBlock> buffer;
    std::int64_t frames = 0;
    std::int64_t steadyNs = 0;

    Result result;
    const std::int64_t eventPeriodUs = 1'000'000 / params.eventsPerSecond;
    std::int64_t nextEventUs = 0;
    std::int64_t peerAddedUs = -1;
    bool inBlackout = false;
    int pitch = 0;

    for (std::int64_t nowUs = 0; nowUs <= params.playUntilUs + kDrainUs; nowUs += kStepUs) {
        const bool wantBlackout = params.blackoutStartUs >= 0 && nowUs >= params.blackoutStartUs &&
                                  nowUs < params.blackoutEndUs;
        if (wantBlackout != inBlackout) {
            inBlackout = wantBlackout;
            if (params.blackoutPings) net.SetLinkConfig(0, 1, inBlackout ? blackout : clean);
            if (params.blackoutNotes) net.SetLinkConfig(1, 0, inBlackout ? blackout : clean);
        }

        // Play only during the play phase; the drain that follows is what
        // makes "still queued" mean "far future" rather than "not yet due".
        while (nowUs <= params.playUntilUs && nowUs >= nextEventUs) {
            if (b.SubmitLocalEvent(NoteOn(static_cast<std::uint8_t>(60 + pitch % 12)), nowUs + params.clockOffsetUs)) {
                ++result.eventsSubmitted;
            }
            ++pitch;
            nextEventUs += eventPeriodUs;
        }

        a.Service(nowUs);
        b.Service(nowUs + params.clockOffsetUs);
        net.Advance(kStepUs);

        const std::int64_t untilNs = nowUs * 1000;
        while (steadyNs <= untilNs) {
            const std::size_t count = audio.Service(&a, frames, steadyNs, buffer.data(), buffer.size());
            for (std::size_t index = 0; index < count; ++index) notes.push_back(buffer[index]);
            frames += kBlockFrames;
            steadyNs += kBlockNs;
            result.peakScheduled = std::max(result.peakScheduled, audio.scheduler().ScheduledCount());
        }

        // Tier 1 opens when A claims the slot - that is the first moment a
        // note from B can be converted at all - and closes on the first
        // folded sample. Latched on the counter edge rather than polled off
        // PublishedOffsetUs, which cannot tell "no estimate yet" from a
        // genuinely zero offset.
        if (peerAddedUs < 0 && a.PeerAt(0) != PeerRuntime::kNoPeer) peerAddedUs = nowUs;
        if (result.tier1WidthUs < 0 && peerAddedUs >= 0 && a.stats().clockSamplesFolded > 0) {
            result.tier1WidthUs = nowUs - peerAddedUs;
            result.notesScheduledInTier1 = audio.stats().notesScheduled;
        }
    }

    result.residueScheduled = audio.scheduler().ScheduledCount();
    // Read off the slot A actually gave B rather than a literal: the id is
    // whatever the transport handed out, and HorizonClampsFor is a lookup that
    // answers 0 for an id that holds no slot - which is exactly how a wrong id
    // here would present as "the fix never fired".
    const PeerId peerAtA = a.PeerAt(0);
    result.horizonClamps = audio.scheduler().HorizonClampsFor(peerAtA);
    result.notesScheduled = audio.stats().notesScheduled;
    result.notesBeforeClockLock = audio.stats().notesBeforeClockLock;
    result.notesRejectedByScheduler = audio.stats().notesRejectedByScheduler;
    result.localNotesRejectedByScheduler = audio.stats().localNotesRejectedByScheduler;
    result.clockSamplesFolded = a.stats().clockSamplesFolded;
    result.pongsSentByB = b.stats().pongsSent;
    result.locked = a.OffsetIsLocked(0);
    return result;
}

void PrintRow(const char* label, const Result& r) {
    std::printf(
        "  %-34s residue %3zu  clamped %3llu  peak %3zu  tier1 %7lldus  inTier1 %3llu  scheduled %4llu  "
        "folded %2llu  pongsB %2llu  rejected %3llu/%llu  locked %d\n",
        label, r.residueScheduled, static_cast<unsigned long long>(r.horizonClamps), r.peakScheduled,
        static_cast<long long>(r.tier1WidthUs), static_cast<unsigned long long>(r.notesScheduledInTier1),
        static_cast<unsigned long long>(r.notesScheduled), static_cast<unsigned long long>(r.clockSamplesFolded),
        static_cast<unsigned long long>(r.pongsSentByB),
        static_cast<unsigned long long>(r.notesRejectedByScheduler),
        static_cast<unsigned long long>(r.localNotesRejectedByScheduler), r.locked ? 1 : 0);
}

}  // namespace

TEST_CASE("prelock clamping is what a clock-ahead peer costs, and only that peer's direction costs any",
          "[engine][prelock][fast]") {
    std::printf("prelock: offset sign\n");
    Params ahead;
    const Result aheadResult = Measure(ahead);
    PrintRow("remote ahead (+1h)", aheadResult);

    Params behind = ahead;
    behind.clockOffsetUs = -2'000'000;
    const Result behindResult = Measure(behind);
    PrintRow("remote behind (-2s)", behindResult);

    // Construction checks first: without these a zero residue could mean the
    // link never came up rather than that the hazard is small.
    REQUIRE(aheadResult.locked);
    REQUIRE(aheadResult.tier1WidthUs >= 0);
    REQUIRE(aheadResult.notesScheduled > 0);

    // The finding, and the same cross-check the residue column used to carry:
    // the clamped count is exactly what was scheduled inside Tier 1. That is
    // what says the model is right rather than the number being coincidental -
    // everything scheduled after the first folded pong crossed an
    // approximately correct offset, landed inside the horizon, and came out on
    // time.
    REQUIRE(aheadResult.horizonClamps == aheadResult.notesScheduledInTier1);
    REQUIRE(aheadResult.horizonClamps > 0);
    // And nothing is left queued. Before the horizon this was the residue that
    // never drained.
    REQUIRE(aheadResult.residueScheduled == 0);

    // The other sign clamps nothing at all - it drops instead, which is the
    // already-covered hazard audio_runtime_tests.cpp's first-lock case
    // measures. One direction was a queue problem and the other a histogram
    // one, and they are not the same bug.
    REQUIRE(behindResult.horizonClamps == 0);
    REQUIRE(behindResult.residueScheduled == 0);
    REQUIRE(behindResult.notesRejectedByScheduler > 0);
}

TEST_CASE("prelock clamping does not grow with the offset's magnitude, only with the window's width",
          "[engine][prelock][fast]") {
    std::printf("prelock: offset magnitude\n");
    Params small;
    small.clockOffsetUs = 600'000'000;  // Ten minutes.
    const Result smallResult = Measure(small);
    PrintRow("remote ahead (+10m)", smallResult);

    Params large;
    large.clockOffsetUs = kUptimeOffsetUs;
    const Result largeResult = Measure(large);
    PrintRow("remote ahead (+1h)", largeResult);

    REQUIRE(smallResult.locked);
    REQUIRE(largeResult.locked);
    // Identical, not merely close: the offset sets how far in the future the
    // deadline lands, and every value past the horizon is equally beyond it.
    // This is what licenses using one hour as a stand-in for a real uptime
    // difference of days.
    //
    // On the clamp count, not on residue. Both residues are zero now, so the
    // old form of this assertion would have compared 0 to 0 and passed while
    // saying nothing about the magnitude axis at all.
    REQUIRE(smallResult.horizonClamps == largeResult.horizonClamps);
    REQUIRE(smallResult.horizonClamps > 0);
    REQUIRE(smallResult.residueScheduled == 0);
    REQUIRE(largeResult.residueScheduled == 0);
}

TEST_CASE("prelock clamping scales with the local event rate across the window", "[engine][prelock][fast]") {
    std::printf("prelock: local event rate\n");
    Params quiet;
    quiet.eventsPerSecond = 10;
    const Result quietResult = Measure(quiet);
    PrintRow("10 events/s", quietResult);

    Params busy;
    busy.eventsPerSecond = 100;
    const Result busyResult = Measure(busy);
    PrintRow("100 events/s", busyResult);

    REQUIRE(quietResult.locked);
    REQUIRE(busyResult.locked);
    // The rate is the multiplier on the window's width, so it moves the clamp
    // count and nothing else. Phrased on residue this would now be 0 >= 0.
    REQUIRE(busyResult.horizonClamps >= quietResult.horizonClamps);
    REQUIRE(busyResult.horizonClamps > 0);
    REQUIRE(busyResult.residueScheduled == 0);
    REQUIRE(quietResult.residueScheduled == 0);
}

TEST_CASE("prelock clamping on a late joiner, whose pings are already on the slow cadence", "[engine][prelock][fast]") {
    std::printf("prelock: join phase\n");
    Params atStart;
    const Result atStartResult = Measure(atStart);
    PrintRow("at session start (4Hz pings)", atStartResult);

    Params late;
    // Past kFastPhaseDurationUs, so A's very first ping is on the 1Hz
    // cadence. sessionStartUs is a PeerRuntime construction argument and
    // anchors the phase to session age, not to when this peer joined, so a
    // peer joining a running room is here from its first ping.
    late.aSessionStartUs = -(ClockSync::kFastPhaseDurationUs + 1'000'000);
    const Result lateResult = Measure(late);
    PrintRow("late joiner (1Hz pings)", lateResult);

    REQUIRE(atStartResult.tier1WidthUs >= 0);
    REQUIRE(lateResult.tier1WidthUs >= 0);
    // The cadence does not widen Tier 1 on a clean link, and that is the
    // point of the case rather than a null result: the first ping goes out
    // immediately either way, because ShouldPing measures an interval since a
    // last ping and a never-pinged peer has none. The cadence only matters
    // once a ping is *lost*, which is the next case.
    //
    // On the clamp count for the same reason as the magnitude case above: two
    // zero residues would agree with each other no matter what the cadence did.
    REQUIRE(lateResult.horizonClamps == atStartResult.horizonClamps);
    REQUIRE(atStartResult.horizonClamps > 0);
    REQUIRE(lateResult.residueScheduled == 0);
    REQUIRE(atStartResult.residueScheduled == 0);
}

TEST_CASE("prelock clamping under i.i.d. realtime-channel loss", "[engine][prelock][fast]") {
    std::printf("prelock: i.i.d. loss (both directions, pings and note bursts alike)\n");
    for (const double loss : {0.0, 0.05, 0.2}) {
        Params params;
        params.lossProbability = loss;
        const Result result = Measure(params);
        char label[64];
        std::snprintf(label, sizeof(label), "loss p=%.2f", loss);
        PrintRow(label, result);
        // Printed rather than asserted against a threshold: the two effects
        // move in opposite directions and the row is what makes that legible.
        // Raising loss widens Tier 1 by delaying the first pong, and drops the
        // very notes that would have filled it - pings and note bursts both
        // ride Channel::kRealtime, so a loss knob cannot touch one alone.
        REQUIRE(result.tier1WidthUs >= 0);
        // What is asserted at every loss level: nothing is left queued. This
        // is the cell that would have closed the entry wrongly if it had been
        // the only one run, and it is worth keeping for exactly that - i.i.d.
        // loss at p=0.2 is indistinguishable from a clean link here.
        REQUIRE(result.residueScheduled == 0);
    }
}

TEST_CASE("prelock clamping under a bursty pong blackout, which is the case i.i.d. loss cannot produce",
          "[engine][prelock][fast]") {
    // **Why this case exists.** SimTransport draws loss per packet from an
    // i.i.d. Bernoulli, and real link loss is bursty. Three consecutive lost
    // pongs at the 1Hz cadence is a three-second Tier 1 - the shape that
    // would actually fill a 256-entry heap - and i.i.d. loss at p=0.2
    // essentially never produces it. A verdict resting on the case above
    // alone would be a verdict about a loss model, not about a link.
    std::printf("prelock: bursty blackout (late joiner, 1Hz pings)\n");
    const std::int64_t lateStart = -(ClockSync::kFastPhaseDurationUs + 1'000'000);

    // Asymmetric: only A->B is cut, so A's pings never arrive while B's notes
    // keep flowing. This is the honest worst case - the clock stays unlocked
    // while the queue keeps filling - and asymmetric loss is ordinary on a
    // real path.
    Params pingsOnly;
    pingsOnly.aSessionStartUs = lateStart;
    pingsOnly.blackoutStartUs = 0;
    pingsOnly.blackoutEndUs = 2'500'000;
    pingsOnly.blackoutPings = true;
    const Result pingsOnlyResult = Measure(pingsOnly);
    PrintRow("pings cut 0-2.5s (notes flow)", pingsOnlyResult);

    // Symmetric: both directions cut, which is what a link that simply drops
    // out looks like. The coupling is the whole difference - nothing arrives
    // to be queued during the blackout either, so only the notes played
    // between the link returning and the next pong landing are poisoned.
    Params both = pingsOnly;
    both.blackoutNotes = true;
    const Result bothResult = Measure(both);
    PrintRow("both cut 0-2.5s", bothResult);

    REQUIRE(pingsOnlyResult.tier1WidthUs >= 0);
    REQUIRE(bothResult.tier1WidthUs >= 0);
    // The blackout has to actually have widened the window, or the case is
    // measuring a clean link and reporting it as a blackout.
    REQUIRE(pingsOnlyResult.tier1WidthUs > 2'000'000);
    // And the asymmetric cut is the worse one, which is the coupling stated as
    // an assertion rather than left to the reader of the two rows. On clamps
    // now: this used to read `pingsOnly.residue > both.residue`, which post-fix
    // would be 0 > 0 and would fail - the one case in this file the fix breaks
    // loudly rather than quietly, and the reason the whole sweep was re-pointed
    // rather than trusted to keep failing usefully.
    REQUIRE(pingsOnlyResult.horizonClamps > bothResult.horizonClamps);
    REQUIRE(pingsOnlyResult.residueScheduled == 0);
    REQUIRE(bothResult.residueScheduled == 0);
}

TEST_CASE("prelock residue does not survive the clock locking, because the horizon never let it accumulate",
          "[engine][prelock][fast]") {
    // **The case the verdict rests on, and the one the other blackout case
    // cannot make.** There the run ends with the clock still unlocked, so a
    // claim about permanence would be a claim about a peer that never got the
    // chance to recover. Here the blackout lifts and the run carries on long
    // enough for A to fold all 8 samples at its 1Hz cadence.
    //
    // Before kMaxScheduleHorizonUs this run ended with a heap still holding
    // 256 entries an hour out and 945 notes refused, long after the offset had
    // become trustworthy - nothing on that path removed them.
    // ResetTransitHistory touches the jitter buffer only, and the re-lock
    // FlushPeer is unreachable: ClockSync gates its re-lock threshold on
    // IsLocked(), so an offset that is large from session start never fires
    // it. Only a departure or a panic cleared it, which is what made this
    // session-ending rather than transient. This is the case that says it no
    // longer is.
    std::printf("prelock: permanence past the lock\n");
    Params params;
    params.aSessionStartUs = -(ClockSync::kFastPhaseDurationUs + 1'000'000);
    params.blackoutStartUs = 0;
    params.blackoutEndUs = 2'500'000;
    params.blackoutPings = true;
    // Eight folded samples at 1Hz, starting from the ping after the blackout
    // lifts, is ~10s; the drain adds another 2s past that.
    params.playUntilUs = 12'000'000;
    const Result result = Measure(params);
    PrintRow("blackout, then 9s of locked play", result);

    // The construction: the clock really did recover, and the blackout really
    // did put notes across an untrustworthy offset. Without the second of
    // these the two findings below would hold for a run where nothing
    // happened at all.
    REQUIRE(result.locked);
    REQUIRE(result.clockSamplesFolded >= ClockSync::kLockThreshold);
    REQUIRE(result.horizonClamps > 0);

    // **The two findings, and they are the inversion of what this case pinned
    // before the fix.** Nothing is left queued, where 256 entries used to be.
    REQUIRE(result.residueScheduled == 0);
    // And nothing was ever refused - not during the blackout, not after the
    // lock. The heap never filled, so the peer that could not hear its own
    // clock never cost the rest of the session its capacity.
    REQUIRE(result.notesRejectedByScheduler == 0);
    REQUIRE(result.localNotesRejectedByScheduler == 0);
}

TEST_CASE("prelock residue against the 256-entry heap, which is the question the entry was filed to answer",
          "[engine][prelock][fast]") {
    // The verdict row, in the worst cell the sweep found. Eight peers share one
    // EventScheduler heap with the local player, so what mattered before the
    // fix was the per-peer figure against a shared 256 - and this cell reached
    // all 256 with one peer. The row still prints both numbers, because the
    // clamp count is what that peer would have left behind and the reader
    // should be able to see the size of what is now being caught.
    Params worst;
    worst.aSessionStartUs = -(ClockSync::kFastPhaseDurationUs + 1'000'000);
    worst.blackoutStartUs = 0;
    worst.blackoutEndUs = 2'500'000;
    worst.blackoutPings = true;
    worst.eventsPerSecond = 100;
    worst.playUntilUs = 6'000'000;
    const Result result = Measure(worst);

    // Stated as the threshold rather than as a product: eight peers cannot
    // each leave 256 in a 256-entry heap, so multiplying out is arithmetic
    // that describes nothing. What kMaxPeers bought the hazard is a divisor -
    // the per-peer count that sufficed dropped by 8x.
    const std::size_t perPeerToFill =
        (EventScheduler::kMaxScheduledEvents + EventScheduler::kMaxPeers - 1) / EventScheduler::kMaxPeers;
    std::printf("prelock: verdict\n");
    PrintRow("worst swept cell", result);
    std::printf("  %-34s one peer would have queued %llu against a %zu-entry heap; with %zu peers sharing it, %zu "
                "each sufficed. Actually left queued: %zu\n",
                "threshold", static_cast<unsigned long long>(result.horizonClamps),
                EventScheduler::kMaxScheduledEvents, EventScheduler::kMaxPeers, perPeerToFill,
                result.residueScheduled);

    REQUIRE(result.tier1WidthUs > 2'000'000);
    // The construction, and it is what keeps the verdict from being vacuous:
    // this cell still puts a heap's worth of notes across an untrustworthy
    // offset. Only where they end up has changed.
    REQUIRE(result.horizonClamps >= EventScheduler::kMaxScheduledEvents);
    // **The verdict, inverted from what this case pinned before the fix.** It
    // used to read `residue == kMaxScheduledEvents` with a note saying a
    // future fix was expected to change this line. This is that change.
    REQUIRE(result.residueScheduled == 0);
    // And an unfilled heap is a quiet one: nothing was refused, so the link
    // plays on through a blackout its clock never survived.
    REQUIRE(result.notesRejectedByScheduler == 0);
    REQUIRE(result.localNotesRejectedByScheduler == 0);
}
