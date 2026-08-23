#include <catch2/catch_test_macros.hpp>

#include "jamn_engine/jitter_buffer.h"

using jamn::engine::JitterBuffer;

TEST_CASE("JitterBuffer with no samples targets just the safety margin", "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    REQUIRE(jb.PlayoutTargetUs(0) == JitterBuffer::kSafetyMarginUs);
}

TEST_CASE("JitterBuffer's target tracks P99(transit) + 3ms", "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    for (int i = 0; i < 100; ++i) {
        jb.RecordTransit(10'000, 0);  // 10ms transit, tightly clustered.
    }
    const std::int64_t target = jb.PlayoutTargetUs(0);
    REQUIRE(target > 10'000);
    REQUIRE(target < 15'000);
}

TEST_CASE("JitterBuffer clamps its target to 200ms", "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    for (int i = 0; i < 100; ++i) {
        jb.RecordTransit(1'000'000, 0);  // Absurdly large transit time.
    }
    REQUIRE(jb.PlayoutTargetUs(0) == JitterBuffer::kMaxPlayoutUs);
}

TEST_CASE("A single late event raises the playout target immediately", "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    REQUIRE(jb.PlayoutTargetUs(0) == JitterBuffer::kSafetyMarginUs);

    for (int i = 0; i < 20; ++i) {
        jb.RecordTransit(50'000, 0);  // A late arrival implies a bigger transit time than seen before.
    }
    // No call to PlayoutTargetUs() in between - ReportLateEvent itself must
    // apply the jump, not wait for the next poll.
    jb.ReportLateEvent(0);
    REQUIRE(jb.PlayoutTargetUs(0) > JitterBuffer::kSafetyMarginUs);
    REQUIRE(jb.PlayoutTargetUs(0) >= 50'000);
}

TEST_CASE("The target does not shrink at the next evaluation while a late event's grace is still owed",
          "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    // Establish a high target via a late event.
    for (int i = 0; i < 20; ++i) jb.RecordTransit(50'000, 0);
    jb.ReportLateEvent(0);
    const std::int64_t highTarget = jb.PlayoutTargetUs(0);
    REQUIRE(jb.LateEventGraceOwed() == 1);

    // One elapsed shrink interval later, with the underlying transit
    // distribution now low (so the *computed* target alone would be much
    // lower): grace is still owed for exactly this one evaluation, so the
    // target must not move yet, and the owed grace is consumed by it.
    jb.RecordTransit(0, JitterBuffer::kShrinkIntervalUs);
    const std::int64_t target = jb.PlayoutTargetUs(JitterBuffer::kShrinkIntervalUs);
    REQUIRE(target == highTarget);
    REQUIRE(jb.LateEventGraceOwed() == 0);
}

TEST_CASE("JitterBuffer shrinks by at most 1ms per elapsed 2-second interval once grace is exhausted",
          "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    for (int i = 0; i < 20; ++i) jb.RecordTransit(50'000, 0);
    jb.ReportLateEvent(0);
    const std::int64_t highTarget = jb.PlayoutTargetUs(0);
    REQUIRE(jb.LateEventGraceOwed() == 1);

    // Burn off the one owed grace interval first (still no shrink here).
    std::int64_t t = JitterBuffer::kShrinkIntervalUs;
    jb.RecordTransit(0, t);
    REQUIRE(jb.PlayoutTargetUs(t) == highTarget);
    REQUIRE(jb.LateEventGraceOwed() == 0);

    // From here, keep feeding low transit samples every interval. The
    // target must never increase, and must never drop by more than
    // kShrinkStepUs in a single evaluation, regardless of how the
    // underlying P99 computation moves as the histogram window evolves.
    std::int64_t previous = highTarget;
    for (int i = 0; i < 6; ++i) {
        t += JitterBuffer::kShrinkIntervalUs;
        jb.RecordTransit(0, t);
        const std::int64_t current = jb.PlayoutTargetUs(t);
        REQUIRE(current <= previous);
        REQUIRE(previous - current <= JitterBuffer::kShrinkStepUs);
        previous = current;
    }
    // After the original high-transit samples have long aged out of the
    // 5-second window (6 * 2s = 12s of low-transit-only samples), the
    // target should have shrunk meaningfully from where it started.
    REQUIRE(previous < highTarget - 3 * JitterBuffer::kShrinkStepUs);
}

TEST_CASE("Reset drops a saturated target to the floor at once, where shrinking would take ~197 intervals",
          "[engine][jitter_buffer][fast]") {
    constexpr std::int64_t kBlockPeriodUs = 2666;  // 128 frames at 48kHz, the sim's block.
    JitterBuffer jb;
    jb.SetMinTargetUs(kBlockPeriodUs);

    // The state a ClockSync re-lock leaves behind: transits inflated by the
    // offset delta, so the target is pinned at the 200ms clamp with grace
    // owed on top of it.
    for (int i = 0; i < 100; ++i) jb.RecordTransit(1'000'000, 0);
    jb.ReportLateEvent(0);
    jb.ReportLateEvent(0);
    REQUIRE(jb.PlayoutTargetUs(0) == JitterBuffer::kMaxPlayoutUs);
    REQUIRE(jb.LateEventGraceOwed() == 2);

    jb.Reset();

    // The floor is configuration, not history, so it survives. This is the
    // assertion that fails if Reset is ever rewritten as `*this =
    // JitterBuffer{}`, which would take the target to kSafetyMarginUs and
    // bring back the first-note-drop the floor exists to prevent.
    REQUIRE(jb.MinTargetUs() == kBlockPeriodUs);
    REQUIRE(jb.LateEventGraceOwed() == 0);
    REQUIRE(jb.P99TransitUs(0) == 0);

    // Back where a freshly joined peer starts. CurrentTargetUs observes it as
    // Reset left it, at zero; the first poll grows it to the computed
    // clamp(P99 + 3ms), which with an empty histogram is the 3ms safety
    // margin - above this block's 2666us floor, so the margin is what decides
    // the number rather than the floor.
    REQUIRE(jb.CurrentTargetUs() == 0);
    REQUIRE(jb.PlayoutTargetUs(0) == JitterBuffer::kSafetyMarginUs);

    // The accept criterion in unit form. One elapsed interval later the
    // target is still down here, where shrinking from the 200ms clamp would
    // have needed ~197 of them.
    REQUIRE(jb.PlayoutTargetUs(JitterBuffer::kShrinkIntervalUs) == JitterBuffer::kSafetyMarginUs);
}

TEST_CASE("JitterBuffer does not shrink before a full interval has elapsed", "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    for (int i = 0; i < 20; ++i) jb.RecordTransit(50'000, 0);
    jb.ReportLateEvent(0);
    const std::int64_t highTarget = jb.PlayoutTargetUs(0);

    // Burn the owed grace at t = one interval.
    std::int64_t t = JitterBuffer::kShrinkIntervalUs;
    jb.RecordTransit(0, t);
    jb.PlayoutTargetUs(t);
    REQUIRE(jb.LateEventGraceOwed() == 0);

    // Less than a full interval later - must not have shrunk yet.
    jb.RecordTransit(0, t + 100);
    REQUIRE(jb.PlayoutTargetUs(t + 100) == highTarget);
}

TEST_CASE("AdvanceShrinkClock shrinks a quiet target with no transit samples and no PlayoutTargetUs call",
          "[engine][jitter_buffer][fast]") {
    constexpr std::int64_t kBlockPeriodUs = 2666;  // 128 frames at 48kHz, the sim's block.
    JitterBuffer jb;
    jb.SetMinTargetUs(kBlockPeriodUs);

    // Grow the target via a late event, then never call RecordTransit or
    // PlayoutTargetUs again - the peer has gone quiet.
    for (int i = 0; i < 20; ++i) jb.RecordTransit(50'000, 0);
    jb.ReportLateEvent(0);
    const std::int64_t highTarget = jb.PlayoutTargetUs(0);
    REQUIRE(jb.LateEventGraceOwed() == 1);

    // First interval burns the owed grace, same as PlayoutTargetUs would.
    jb.AdvanceShrinkClock(JitterBuffer::kShrinkIntervalUs);
    REQUIRE(jb.LateEventGraceOwed() == 0);
    REQUIRE(jb.CurrentTargetUs() == highTarget);

    // From here every elapsed interval takes one kShrinkStepUs step, with an
    // aged-out histogram computing down to the floor rather than 0.
    std::int64_t t = JitterBuffer::kShrinkIntervalUs;
    std::int64_t previous = highTarget;
    for (int i = 0; i < 6; ++i) {
        t += JitterBuffer::kShrinkIntervalUs;
        jb.AdvanceShrinkClock(t);
        const std::int64_t current = jb.CurrentTargetUs();
        REQUIRE(current <= previous);
        REQUIRE(previous - current <= JitterBuffer::kShrinkStepUs);
        previous = current;
    }
    REQUIRE(previous < highTarget - 3 * JitterBuffer::kShrinkStepUs);

    // Stops at the computed clamp rather than continuing toward 0. Once the
    // high-transit samples have aged out, an empty histogram's P99 is 0, so
    // ComputeClampedTargetUs clamps to max(kSafetyMarginUs, kBlockPeriodUs) -
    // the safety margin here, since 3000 > kBlockPeriodUs's 2666, the same
    // ordering the "Reset" test above notes for the same two constants.
    for (int i = 0; i < 300; ++i) {
        t += JitterBuffer::kShrinkIntervalUs;
        jb.AdvanceShrinkClock(t);
    }
    REQUIRE(jb.CurrentTargetUs() == JitterBuffer::kSafetyMarginUs);
}

TEST_CASE("AdvanceShrinkClock never grows the target, whatever the underlying transit distribution",
          "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    REQUIRE(jb.CurrentTargetUs() == 0);

    // A high transit distribution exists, but nothing has grown the target
    // yet - CurrentTargetUs is still at its post-construction 0.
    for (int i = 0; i < 100; ++i) jb.RecordTransit(1'000'000, 0);
    jb.AdvanceShrinkClock(0);
    REQUIRE(jb.CurrentTargetUs() == 0);
    jb.AdvanceShrinkClock(JitterBuffer::kShrinkIntervalUs);
    REQUIRE(jb.CurrentTargetUs() == 0);
}

TEST_CASE("A second caller advancing the shrink clock alongside PlayoutTargetUs consumes grace only once per "
          "interval",
          "[engine][jitter_buffer][fast]") {
    JitterBuffer jb;
    for (int i = 0; i < 20; ++i) jb.RecordTransit(50'000, 0);
    jb.ReportLateEvent(0);
    const std::int64_t highTarget = jb.PlayoutTargetUs(0);
    REQUIRE(jb.LateEventGraceOwed() == 1);

    // Both callers land inside the same interval - AdvanceShrinkClock first,
    // as an audio-block maintenance pass would run ahead of the event that
    // triggers ResolveAndPush's own PlayoutTargetUs call this block.
    jb.AdvanceShrinkClock(100);
    REQUIRE(jb.LateEventGraceOwed() == 1);
    REQUIRE(jb.CurrentTargetUs() == highTarget);
    REQUIRE(jb.PlayoutTargetUs(100) == highTarget);
    REQUIRE(jb.LateEventGraceOwed() == 1);

    // Only once the interval elapses does either caller's call consume the
    // one owed unit - accept criterion: a second caller does not change what
    // one late event's grace is worth.
    jb.AdvanceShrinkClock(JitterBuffer::kShrinkIntervalUs);
    REQUIRE(jb.LateEventGraceOwed() == 0);
    REQUIRE(jb.CurrentTargetUs() == highTarget);
}
