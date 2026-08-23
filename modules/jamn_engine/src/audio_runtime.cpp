#include "jamn_engine/audio_runtime.h"

#include <algorithm>

#include "jamn_core/time_types.h"

namespace jamn::engine {

void AudioRuntime::Prepare(double sampleRate, int blockFrames) {
    clock_.Prepare(sampleRate, blockFrames);

    // Service runs once per block, so a deadline can be a whole block
    // stale before anything looks at it. Telling the jitter buffers how
    // long a block is stops that being mistaken for network lateness -
    // without it the first remote note of every session is dropped.
    if (sampleRate > 0.0 && blockFrames > 0) {
        scheduler_.SetBlockPeriodUs(static_cast<std::int64_t>(1e6 * blockFrames / sampleRate));
    }
}

bool AudioRuntime::SubmitLocalNote(const jamn::proto::NoteEvent& event) {
    if (localMonitor_.Push(event)) return true;

    // Relaxed: this counter orders nothing and guards nothing, same as
    // NoteCrossing's.
    localNotesDropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void AudioRuntime::RequestPanic() {
    panicRequested_.store(true, std::memory_order_release);
}

void AudioRuntime::PublishDiagnostics(PeerRuntime* runtime, std::int64_t nowUs) {
    DiagnosticsSnapshot snapshot;
    snapshot.nowUs = nowUs;
    snapshot.scheduledCount = scheduler_.ScheduledCount();
    snapshot.heldCount = scheduler_.HeldCount();
    snapshot.notesRejectedByScheduler = stats_.notesRejectedByScheduler;
    snapshot.peersExhausted = scheduler_.peersExhausted();

    for (std::size_t slot = 0; runtime != nullptr && slot < kMaxPeers; ++slot) {
        const jamn::net::PeerId peer = runtime->PeerAt(slot);
        if (peer == PeerRuntime::kNoPeer) continue;

        // JitterBufferIfPresent, never JitterBufferFor: the latter allocates
        // a slot for any id it is handed, so a loop like this one asking it
        // about ids that never played would claim the table. Null here is
        // ordinary - a peer whose link is up but who has sent nothing holds
        // no scheduler slot yet.
        const JitterBuffer* jitter = scheduler_.JitterBufferIfPresent(peer);

        PeerDiagnostics& row = snapshot.peers[slot];
        row.peer = peer;
        row.p99TransitUs = jitter != nullptr ? jitter->P99TransitUs(nowUs) : 0;
        row.playoutTargetUs = jitter != nullptr ? jitter->CurrentTargetUs() : 0;
        row.publishedOffsetUs = runtime->PublishedOffsetUs(slot);
        row.offsetLocked = runtime->OffsetIsLocked(slot);
        row.inboundDepth = runtime->crossing().DepthApprox(slot);
        row.inboundDropped = runtime->crossing().DroppedCount(slot);
        row.lateDrops = scheduler_.LateDropsFor(peer);
    }

    // A refused push is the ring being full, which means the message thread
    // stopped draining. Dropping this snapshot is the correct answer -
    // diagnostics are the one thing that may be lost - so the result is
    // deliberately not checked and not counted.
    diagnostics_.Push(snapshot);
}

std::size_t AudioRuntime::Service(PeerRuntime* runtime, std::int64_t cumulativeSamples, std::int64_t steadyNs,
                                   Note* out, std::size_t capacity) {
    // One reading of "now" for the whole block. Taking it again partway
    // through would make two events in the same block resolve against
    // different presents, which is exactly the sort of thing that puts a
    // note on the wrong side of its deadline.
    const std::int64_t nowUs = steadyNs / 1000;

    clock_.Update(jamn::core::SampleTime(cumulativeSamples), steadyNs);

    // The shrink is otherwise driven only by arriving events, so a peer who
    // stops playing holds whatever target they last grew
    // (JitterBuffer::AdvanceShrinkClock). Before the remote-note drain
    // below, not after: if this block's shrink interval has elapsed, this
    // call is what advances each peer's shared shrink clock for the tick,
    // so a remote event landing later in the same block finds its own
    // PlayoutTargetUs gate already satisfied at zero elapsed time and
    // returns without re-evaluating - an active peer's target is therefore
    // exactly what it would have been without this call.
    scheduler_.AdvanceShrinkClocks(nowUs);

    // The player's own notes, before anything remote and with no
    // conversion, no jitter buffer and no deadline arithmetic between
    // them and the scheduler: they are due now, by definition
    // (docs/CLOCK.md's "One scheduler, two resolvers", non-negotiable).
    // The heap orders what actually comes out, so going first here costs a
    // remote note nothing.
    jamn::proto::NoteEvent localEvent;
    for (std::size_t drained = 0; drained < kMaxLocalDrainPerBlock; ++drained) {
        if (!localMonitor_.Pop(localEvent)) break;
        if (scheduler_.ScheduleLocalEvent(localEvent, nowUs)) {
            ++stats_.localNotesScheduled;
        } else {
            ++stats_.localNotesRejectedByScheduler;
        }
    }

    // Which slots need an all-notes-off emitted this block, and for whom.
    // Collected here and emitted below rather than pushed through the
    // scheduler, because the scheduler could only tag it with a peer id -
    // and in the case that needs it most, the peer is already gone from
    // its slot, so a peer-to-slot lookup would find nothing and the
    // silence would never reach an instrument.
    std::array<jamn::net::PeerId, kMaxPeers> silence{};
    std::array<bool, kMaxPeers> needsSilence{};

    // Skipped entirely with no session, rather than run against an empty
    // one: lastPeer_ and lastReLockGen_ would otherwise be advanced by
    // blocks that saw nothing, and the block where a session finally
    // starts would read as a departure on every slot.
    for (std::size_t slot = 0; runtime != nullptr && slot < kMaxPeers; ++slot) {
        // Identity first: PeerRuntime's contract is that an offset read
        // from a slot whose peer has since changed means nothing, and this
        // is what says whether it changed.
        const jamn::net::PeerId peer = runtime->PeerAt(slot);
        const std::uint32_t generation = runtime->ReLockGeneration(slot);
        const std::uint32_t occupancy = runtime->OccupancyGeneration(slot);

        // A peer leaving costs exactly what a re-lock costs, and happens
        // far more often. Everything it had scheduled is meaningless now,
        // and among the discarded are the note-offs that would have ended
        // whatever it still has sounding - so without this its instrument
        // rings until something unrelated happens to stop it.
        // Either half is a departure, and they are one branch rather than
        // two on purpose: on a slot's first sight the id goes kNoPeer -> P
        // *and* the occupancy counter goes 0 -> 1, so two branches would run
        // the body twice. The id half alone misses a leave-and-rejoin into
        // the same slot between two blocks, which presents an unchanged id;
        // the occupancy half is what sees it.
        if (lastPeer_[slot] != peer || lastOccupancyGen_[slot] != occupancy) {
            if (lastPeer_[slot] != PeerRuntime::kNoPeer) {
                stats_.notesFlushedOnPeerLoss += scheduler_.FlushPeer(lastPeer_[slot]);
                // After the flush, and the order is load-bearing rather than
                // stylistic: ReleaseDueHeldEvents looks a held event's peer
                // back up, so one surviving the release would re-allocate the
                // departed peer's slot on the next block and the release would
                // not stick. FlushPeer clearing that peer's held entries first
                // is what makes it stick.
                scheduler_.ReleasePeer(lastPeer_[slot]);
                ++stats_.peersDeparted;
                silence[slot] = lastPeer_[slot];
                needsSilence[slot] = true;
            }
            lastPeer_[slot] = peer;
            lastOccupancyGen_[slot] = occupancy;
            // Outside the guard above, unlike the flush: the semantics are
            // "the identity in this slot changed, so a latch about the old
            // occupant is void", which includes a slot's first sight.
            // RemovePeer fully resets the slot's ClockSync, so a rejoining
            // peer genuinely restarts its sample count and genuinely
            // deserves a fresh reset.
            sawFirstLock_[slot] = false;
        }

        if (!haveReLockGen_[slot]) {
            // First sight of this slot is not a re-lock, whatever the
            // counter reads.
            lastReLockGen_[slot] = generation;
            haveReLockGen_[slot] = true;
        } else if (generation != lastReLockGen_[slot]) {
            lastReLockGen_[slot] = generation;
            ++stats_.reLocksSeen;
            if (peer != PeerRuntime::kNoPeer) {
                stats_.notesFlushedOnReLock += scheduler_.FlushPeer(peer);
                // The flush discards deadlines computed against the old
                // offset; this discards the measurements those deadlines were
                // sized from, which the flush leaves behind and which outlive
                // it by minutes. Order is immaterial between the two, unlike
                // the departure branch above where it is load-bearing - and a
                // departure landing in the same block has already released the
                // slot, which makes this a no-op.
                scheduler_.ResetTransitHistory(peer);
                silence[slot] = peer;
                needsSilence[slot] = true;
            }
        }

        const std::int64_t offsetUs = runtime->PublishedOffsetUs(slot);
        const bool offsetLocked = runtime->OffsetIsLocked(slot);

        // Before the drain below, not after it: notes arriving this block
        // cross an offset that is already trustworthy, so recording them and
        // then throwing them away would be the wrong order.
        //
        // `peer` and `offsetLocked` are separate acquire loads, so the slot
        // could change between them. Benign: AddPeer and RemovePeer both
        // store the flag false, so a new occupant cannot present as already
        // locked, and the departure branch clears the latch next block
        // regardless.
        if (offsetLocked && !sawFirstLock_[slot] && peer != PeerRuntime::kNoPeer) {
            sawFirstLock_[slot] = true;
            // Everything measured before this point was converted through an
            // offset that was wrong by the whole clock difference for the
            // first round trip after the join. Stats::transitResetsOnFirstLock
            // says why the edge is the lock rather than that first pong.
            scheduler_.ResetTransitHistory(peer);
            ++stats_.transitResetsOnFirstLock;
        }

        // `occupancy` was read at the top of this iteration, two atomic loads
        // ago, so a note the net thread publishes between there and here
        // carries a newer generation and is dropped below. Dropping is the
        // right side to err on: the departure branch for that occupancy has
        // not run yet, so the previous occupant's scheduler state is still
        // live underneath it, and the next block sees the rejoin anyway.
        NoteCrossing::RemoteNote note;
        for (std::size_t drained = 0; drained < kMaxDrainPerPeerPerBlock; ++drained) {
            if (!runtime->crossing().Consume(slot, note)) break;

            if (peer == PeerRuntime::kNoPeer || note.peer != peer ||
                note.occupancyGen != occupancy) {
                // The lane's tail outlived the link that filled it. Drop
                // rather than attribute it to whoever holds the slot now.
                // The generation is the half that catches a rejoin onto the
                // same slot, where the id repeats and so says nothing; a full
                // stale lane clears in four blocks at the drain cap.
                ++stats_.notesFromStaleSlot;
                continue;
            }
            if (!offsetLocked) {
                ++stats_.notesBeforeClockLock;
            }

            // The one conversion this whole class exists around: the
            // sender's clock into ours. ClockSync publishes the offset as
            // remote-minus-local, so local time is the remote timestamp
            // less that offset. Every timestamp conversion happens here, on
            // the audio thread, and nowhere else (docs/CLOCK.md).
            const std::int64_t localUs = note.remoteSessionTimeUs - offsetUs;

            if (scheduler_.ScheduleRemoteEvent(peer, note.event, localUs, nowUs)) {
                ++stats_.notesScheduled;
            } else {
                ++stats_.notesRejectedByScheduler;
            }
        }
    }

    // Panic is handled after the drains, not before them: everything that
    // arrived this block is in the queue by now, so flushing here catches
    // it too. A note that outlived the panic by a few microseconds is the
    // one thing a player who just pressed it cannot explain.
    const bool panic = panicRequested_.exchange(false, std::memory_order_acquire);
    if (panic) {
        ++stats_.panicsServiced;
        stats_.notesFlushedOnPanic += scheduler_.FlushAll();

        // Anything the message thread pushed that this block did not get
        // to goes as well - bounded by the ring's own capacity, so this
        // cannot run long.
        jamn::proto::NoteEvent stale;
        while (localMonitor_.Pop(stale)) {
        }

        // Every slot, occupied or not. An instrument on a slot whose peer
        // left can still be ringing, and that is precisely the sound a
        // player is reaching for panic to stop.
        for (std::size_t slot = 0; slot < kMaxPeers; ++slot) {
            silence[slot] = runtime != nullptr ? runtime->PeerAt(slot) : PeerRuntime::kNoPeer;
            needsSilence[slot] = true;
        }
    }

    const std::size_t limit = std::min(capacity, kMaxNotesPerBlock);
    std::size_t count = 0;

    // Silences go out before any scheduled note, for two reasons. They must
    // not be crowded out by a full block - there are at most kMaxPeers of
    // them, so putting them first is what guarantees they fit - and a peer
    // that left and whose slot was re-claimed within one block would
    // otherwise silence the new occupant's first notes.
    for (std::size_t slot = 0; slot < kMaxPeers && count < limit; ++slot) {
        if (!needsSilence[slot]) continue;
        out[count].peer = silence[slot];
        out[count].slot = slot;
        out[count].event = jamn::proto::NoteEvent{};
        out[count].event.kind = jamn::proto::NoteEventKind::kAllNotesOff;
        out[count].sampleOffset = 0;
        ++count;
    }

    // The local monitor's own silence. It owns no slot, so it cannot ride
    // the loop above - and it is the one a player notices most, being the
    // sound their own hands are making.
    if (panic && count < limit) {
        out[count].peer = EventScheduler::kLocalPeerId;
        out[count].slot = kMaxPeers;
        out[count].event = jamn::proto::NoteEvent{};
        out[count].event.kind = jamn::proto::NoteEventKind::kAllNotesOff;
        out[count].sampleOffset = 0;
        ++count;
    }

    EventScheduler::Delivery delivery;
    // Bounded before the pop, never after: PopReady removes what it
    // returns, so discovering the array was full one note too late would
    // mean holding an event with nowhere to put it and no way back.
    while (count < limit && scheduler_.PopReady(nowUs, delivery)) {
        out[count].peer = delivery.peer;
        // PopReady hands back a PeerId, not a slot. kMaxPeers is 8 and a
        // block delivers a handful of notes, so a linear scan is cheaper
        // than the per-block reverse table it would take to avoid it -
        // and stays correct when a slot is re-claimed mid-block.
        //
        // **The local peer is skipped rather than scanned for.** Local
        // input owns no slot, and a caller tells it apart by its peer id,
        // not by this field. EventScheduler::kLocalPeerId and
        // PeerRuntime::kNoPeer are now distinct values, so the scan below
        // would find no match for a local note on its own - this guard is
        // kept anyway because it is cheap and it says in one place why
        // local input never claims a strip, rather than leaving that to be
        // inferred from the values never colliding.
        out[count].slot = kMaxPeers;
        if (runtime != nullptr && delivery.peer != EventScheduler::kLocalPeerId) {
            for (std::size_t slot = 0; slot < kMaxPeers; ++slot) {
                if (runtime->PeerAt(slot) == delivery.peer) {
                    out[count].slot = slot;
                    break;
                }
            }
        }
        out[count].event = delivery.event;
        // Block granularity, deliberately. AudioClock could place this to
        // the sample, but IInstrument::NoteOn has nowhere to receive one -
        // see this field's declaration.
        out[count].sampleOffset = 0;
        ++count;
    }
    if (count == limit && limit > 0) {
        ++stats_.blocksAtNoteCapacity;
    }
    stats_.notesDelivered += count;

    // Last, so the queue depths describe the block's end state rather than a
    // moment partway through it. Published with no session too: a solo player
    // still has counters worth showing, and a panel that goes blank the
    // moment nobody else is connected reads as broken.
    if (!haveDiagnosticsTime_ || nowUs - lastDiagnosticsUs_ >= kDiagnosticsIntervalUs) {
        lastDiagnosticsUs_ = nowUs;
        haveDiagnosticsTime_ = true;
        PublishDiagnostics(runtime, nowUs);
    }

    return count;
}

}  // namespace jamn::engine
