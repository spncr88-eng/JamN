#include "jamn_engine/jitter_buffer.h"

#include <algorithm>

namespace jamn::engine {

std::int64_t JitterBuffer::ComputeClampedTargetUs(std::int64_t nowUs) const {
    const std::int64_t p99 = histogram_.P99(nowUs);
    std::int64_t v = p99 + kSafetyMarginUs;
    v = std::max<std::int64_t>(v, minTargetUs_);
    v = std::max<std::int64_t>(v, 0);
    v = std::min<std::int64_t>(v, kMaxPlayoutUs);
    return v;
}

void JitterBuffer::Reset() {
    // Assigning a fresh Histogram64 rather than zeroing its arrays: its
    // constructor fills slotStartUs_ with kNoSlot, which a memset would not,
    // and the whole thing is fixed-size, so this allocates nothing. Same
    // idiom and same reasoning as EventScheduler's PeerState reset.
    histogram_ = jamn::core::Histogram64{};
    targetUs_ = 0;
    lateEventGraceOwed_ = 0;
    lastEvalUs_ = 0;
    haveLastEval_ = false;
    // minTargetUs_ deliberately survives - see the declaration.
}

void JitterBuffer::ReportLateEvent(std::int64_t nowUs) {
    ++lateEventGraceOwed_;
    const std::int64_t computed = ComputeClampedTargetUs(nowUs);
    if (computed > targetUs_) targetUs_ = computed;
}

std::int64_t JitterBuffer::PlayoutTargetUs(std::int64_t nowUs) {
    const std::int64_t computed = ComputeClampedTargetUs(nowUs);
    if (computed > targetUs_) targetUs_ = computed;

    if (!haveLastEval_) {
        lastEvalUs_ = nowUs;
        haveLastEval_ = true;
        return targetUs_;
    }

    if (nowUs - lastEvalUs_ < kShrinkIntervalUs) return targetUs_;
    lastEvalUs_ = nowUs;

    if (lateEventGraceOwed_ > 0) {
        --lateEventGraceOwed_;
        return targetUs_;
    }

    targetUs_ = std::max(computed, targetUs_ - kShrinkStepUs);
    return targetUs_;
}

void JitterBuffer::AdvanceShrinkClock(std::int64_t nowUs) {
    if (!haveLastEval_) {
        lastEvalUs_ = nowUs;
        haveLastEval_ = true;
        return;
    }

    if (nowUs - lastEvalUs_ < kShrinkIntervalUs) return;
    lastEvalUs_ = nowUs;

    if (lateEventGraceOwed_ > 0) {
        --lateEventGraceOwed_;
        return;
    }

    // min-wrapped, unlike PlayoutTargetUs's identical-looking line: that one
    // is preceded by an unconditional growth step (above) that already
    // guarantees targetUs_ >= computed by the time it runs, so max() alone
    // can only shrink there. This method has no growth step at all, so
    // without the min() a quiet peer whose P99 rose since the last look -
    // ageing buckets can raise as well as lower it - would grow its target
    // right here, which is exactly what this method promises never to do.
    const std::int64_t computed = ComputeClampedTargetUs(nowUs);
    targetUs_ = std::min(targetUs_, std::max(computed, targetUs_ - kShrinkStepUs));
}

}  // namespace jamn::engine
