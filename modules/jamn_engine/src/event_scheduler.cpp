#include "jamn_engine/event_scheduler.h"

#include <algorithm>

namespace jamn::engine {

// Find-existing then find-free, both over the whole array, mirroring
// PeerRuntime::FindSlot/AddPeer and the sibling DedupeRing fix. A monotonic
// count instead of the inUse flag is what would make ReleasePeer a no-op:
// with allocation only ever appending at that count, a released hole stayed
// unusable and every later lookup fell through to the fallback.
EventScheduler::PeerState& EventScheduler::PeerSlot(jamn::net::PeerId peer) {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (peers_[i].inUse && peers_[i].peer == peer) return peers_[i];
    }
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (peers_[i].inUse) continue;
        // Whole-struct value-init first, so "a free slot is a clean slot" is
        // true by construction rather than by argument - the fallback below
        // does not leave one clean.
        peers_[i] = PeerState{};
        peers_[i].peer = peer;
        peers_[i].inUse = true;
        peers_[i].jitterBuffer.SetMinTargetUs(blockPeriodUs_);
        return peers_[i];
    }
    // Over capacity. With ReleasePeer in place this needs nine peers holding
    // slots at once against eight slots, and EnetTransport bounds link ids to
    // 0..kMaxPeers-1, so it is unreachable rather than merely untested -
    // counted instead of left silent, because that is the assumption to hear
    // about if it ever stops holding.
    ++peersExhausted_;
    PeerState& slot = peers_[kMaxPeers - 1];
    slot.peer = peer;
    return slot;
}

const JitterBuffer* EventScheduler::JitterBufferIfPresent(jamn::net::PeerId peer) const {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (peers_[i].inUse && peers_[i].peer == peer) return &peers_[i].jitterBuffer;
    }
    return nullptr;
}

std::uint64_t EventScheduler::LateDropsFor(jamn::net::PeerId peer) const {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (peers_[i].inUse && peers_[i].peer == peer) return peers_[i].lateDrops;
    }
    return 0;
}

std::uint64_t EventScheduler::HorizonClampsFor(jamn::net::PeerId peer) const {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (peers_[i].inUse && peers_[i].peer == peer) return peers_[i].horizonClamps;
    }
    return 0;
}

void EventScheduler::ReleasePeer(jamn::net::PeerId peer) {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        // Whole-struct assignment, not a field-by-field clear: inUse, peer,
        // localRev and the jitter buffer all have to go together, and partial
        // clearing is exactly what this bug was - FlushPeer clearing only the
        // queues is precisely it.
        //
        // RT-safe, and this one runs on the audio thread. Value-initialising a
        // PeerState copies about 1.3KB with no allocation, lock or syscall,
        // bounded, once per departure. Histogram64's constructor filling its
        // slot starts with kNoSlot is what makes assignment a correct reset
        // rather than a memset.
        if (peers_[i].inUse && peers_[i].peer == peer) peers_[i] = PeerState{};
    }
}

void EventScheduler::ResetTransitHistory(jamn::net::PeerId peer) {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        // Only the jitter buffer, which is the whole difference from
        // ReleasePeer above: inUse, peer, localRev and lateDrops all belong to
        // a peer that has not gone anywhere. Reset keeps the floor, so nothing
        // has to be re-applied here.
        if (peers_[i].inUse && peers_[i].peer == peer) peers_[i].jitterBuffer.Reset();
    }
}

void EventScheduler::SetBlockPeriodUs(std::int64_t blockPeriodUs) {
    blockPeriodUs_ = blockPeriodUs;
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (peers_[i].inUse) peers_[i].jitterBuffer.SetMinTargetUs(blockPeriodUs);
    }
}

void EventScheduler::AdvanceShrinkClocks(std::int64_t nowUs) {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (peers_[i].inUse) peers_[i].jitterBuffer.AdvanceShrinkClock(nowUs);
    }
}

bool EventScheduler::SetResolver(IDeadlineResolver* resolver) {
    if (resolver == nullptr || !resolver->implemented()) return false;
    resolver_ = resolver;
    return true;
}

bool EventScheduler::PushHeap(std::int64_t deadlineUs, jamn::net::PeerId peer, const jamn::proto::NoteEvent& event) {
    if (heapSize_ >= kMaxScheduledEvents) return false;
    heap_[heapSize_] = HeapEntry{deadlineUs, nextSequence_++, peer, event};
    ++heapSize_;
    std::push_heap(heap_.begin(), heap_.begin() + heapSize_, HeapCompare);
    return true;
}

bool EventScheduler::ScheduleLocalEvent(const jamn::proto::NoteEvent& event, std::int64_t nowUs) {
    return PushHeap(nowUs, kLocalPeerId, event);
}

bool EventScheduler::ResolveAndPush(jamn::net::PeerId peer, const jamn::proto::NoteEvent& event,
                                     std::int64_t eventSessionTimeUs, std::int64_t nowUs) {
    PeerState& ps = PeerSlot(peer);
    // Playout delay is computed from history that predates this event -
    // its own transit time is recorded afterward, below, so it feeds
    // future decisions rather than retroactively excusing its own
    // lateness.
    const std::int64_t playoutDelay = ps.jitterBuffer.PlayoutTargetUs(nowUs);
    const std::int64_t deadline = resolver_->ComputeDeadline(eventSessionTimeUs, playoutDelay);

    // A deadline further ahead than kMaxScheduleHorizonUs cannot have come
    // from an offset worth converting through, so the event is played now
    // rather than parked at a time that will never arrive.
    //
    // **This is what a pre-lock note from a peer whose clock is ahead looks
    // like, and it is the whole reason the branch exists.** Until that peer's
    // first pong folds, PublishedOffsetUs reads exactly 0, and on two real
    // machines the true offset is a difference in uptime - hours to days,
    // sign a coin flip. Converting through 0 puts the event that far in the
    // future, where nothing but a departure or a panic ever takes it out
    // again, and 256 of them end the session for everyone: the heap is shared
    // with every other peer *and* with the local player, whose own notes stop
    // sounding. Measured, not argued - a bursty pong blackout across one 1Hz
    // ping cadence fills it completely.
    //
    // Played rather than dropped, which is the same answer the latenessUs > 0
    // branch below already gives: the sender played this note approximately
    // now and only the offset is wrong, so `now` is where it belongs. That is
    // also what makes this repair audio_runtime.h's deliberate
    // "schedule anyway before the clock locks" policy rather than override it
    // - today those notes are scheduled and then never sound at all.
    //
    // No RecordTransit on this path, unlike every other one below. The
    // observed transit is `nowUs - eventSessionTimeUs`, derived from the very
    // offset this branch has just declared untrustworthy, so feeding it to
    // the histogram would be knowingly poisoning it. The first-lock
    // ResetTransitHistory still covers the other direction, where the error
    // inflates rather than deflates.
    if (deadline - nowUs > kMaxScheduleHorizonUs) {
        ++ps.horizonClamps;
        return PushHeap(nowUs, peer, event);
    }

    const std::int64_t latenessUs = nowUs - deadline;
    const std::int64_t observedTransitUs = nowUs - eventSessionTimeUs;
    const bool protectedEvent = ProtectedFromDrop(event);

    if (latenessUs >= kLateDropThresholdUs) {
        ps.jitterBuffer.RecordTransit(observedTransitUs, nowUs);
        ps.jitterBuffer.ReportLateEvent(nowUs);
        if (!protectedEvent) {
            ++ps.lateDrops;
            return false;  // Dropped.
        }
        // Note-offs and all-notes-off are never dropped, however late.
        return PushHeap(nowUs, peer, event);
    }

    ps.jitterBuffer.RecordTransit(observedTransitUs, nowUs);

    if (latenessUs > 0) {
        // Late but under the drop threshold - plays at sample 0 of the
        // current block rather than at a deadline already in the past.
        return PushHeap(nowUs, peer, event);
    }

    return PushHeap(deadline, peer, event);
}

bool EventScheduler::ScheduleRemoteEvent(jamn::net::PeerId peer, const jamn::proto::NoteEvent& event,
                                          std::int64_t eventSessionTimeUs, std::int64_t nowUs) {
    PeerState& ps = PeerSlot(peer);
    if (event.stateRev > ps.localRev) {
        // A note can arrive before the parameters it was played under
        // (channels 0 and 1 have no ordering relative to each other) -
        // hold up to kStateRevHoldUs rather than stalling forever.
        for (auto& h : held_) {
            if (!h.inUse) {
                h.inUse = true;
                h.peer = peer;
                h.event = event;
                h.eventSessionTimeUs = eventSessionTimeUs;
                h.holdUntilUs = nowUs + kStateRevHoldUs;
                ++heldCount_;
                return true;  // Accepted (held), not dropped.
            }
        }
        // Held list is full - schedule immediately rather than silently
        // discarding a real event; a full held-list is a documented
        // capacity limit, not a reason to drop.
    }
    return ResolveAndPush(peer, event, eventSessionTimeUs, nowUs);
}

void EventScheduler::ReleaseDueHeldEvents(std::int64_t nowUs) {
    for (auto& h : held_) {
        if (!h.inUse) continue;
        PeerState& ps = PeerSlot(h.peer);
        const bool revReady = h.event.stateRev <= ps.localRev;
        const bool timedOut = nowUs >= h.holdUntilUs;
        if (!revReady && !timedOut) continue;

        h.inUse = false;
        --heldCount_;
        // Either way, play it now rather than re-running the late-drop
        // policy: the state_rev hold is a deliberate, protocol-driven
        // delay we imposed, not network jitter, so re-evaluating
        // "lateness" against the original arrival time here would punish
        // an event for exactly the wait this mechanism exists to grant it
        // - up to and including dropping a plain note-on that timed out,
        // which would defeat "plays it anyway rather than stalling
        // forever."
        //
        // No RecordTransit either, and that is the same reasoning applied
        // to the jitter buffer instead of the drop policy: a held event's
        // observed transit includes however long it sat in held_, which is
        // this hold's own delay, not the network's. Feeding it into the
        // histogram would inflate the peer's playout target for a reason
        // that has nothing to do with the link. Decided, not merely
        // unaddressed - see maintainer/TODO.md's 2026-08-22 entry.
        PushHeap(nowUs, h.peer, h.event);
    }
}

std::size_t EventScheduler::FlushAll() {
    std::size_t discarded = heapSize_ + heldCount_;
    heapSize_ = 0;
    for (auto& h : held_) h.inUse = false;
    heldCount_ = 0;
    // nextSequence_ deliberately not reset - see its declaration.
    return discarded;
}

std::size_t EventScheduler::FlushPeer(jamn::net::PeerId peer) {
    std::size_t discarded = 0;

    // Compact the heap's backing array in place, then re-heapify once.
    // Popping matching entries one at a time would be O(n log n) restores
    // for what is a single bulk removal, and this runs on the audio thread.
    std::size_t kept = 0;
    for (std::size_t index = 0; index < heapSize_; ++index) {
        if (heap_[index].peer == peer) {
            ++discarded;
            continue;
        }
        heap_[kept] = heap_[index];
        ++kept;
    }
    if (kept != heapSize_) {
        heapSize_ = kept;
        std::make_heap(heap_.begin(), heap_.begin() + heapSize_, HeapCompare);
    }

    for (auto& h : held_) {
        if (!h.inUse || h.peer != peer) continue;
        h.inUse = false;
        --heldCount_;
        ++discarded;
    }

    return discarded;
}

bool EventScheduler::PopReady(std::int64_t nowUs, Delivery& out) {
    ReleaseDueHeldEvents(nowUs);
    if (heapSize_ == 0) return false;
    if (heap_[0].deadlineUs > nowUs) return false;

    out.peer = heap_[0].peer;
    out.event = heap_[0].event;
    std::pop_heap(heap_.begin(), heap_.begin() + heapSize_, HeapCompare);
    --heapSize_;
    return true;
}

}  // namespace jamn::engine
