#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "jamn_core/session_limits.h"
#include "jamn_engine/deadline_resolver.h"
#include "jamn_engine/jitter_buffer.h"
#include "jamn_net/transport.h"
#include "jamn_proto/note_event.h"

namespace jamn::engine {

// One fixed-capacity min-heap keyed on deadline, plus a small fixed-
// capacity "held for state_rev" side list. Runs on the audio thread at
// block start (docs/CLOCK.md) - every operation here is allocation-free by
// construction: fixed arrays throughout, never a std::map or std::vector
// that could grow.
class EventScheduler {
public:
    static constexpr std::size_t kMaxScheduledEvents = 256;
    static constexpr std::size_t kMaxHeldEvents = 32;
    static constexpr std::size_t kMaxPeers = jamn::core::kMaxPeers;
    static constexpr std::int64_t kLateDropThresholdUs = 5000;
    static constexpr std::int64_t kStateRevHoldUs = 100'000;

    // How far ahead of `now` a deadline may legitimately land. Past this the
    // offset it was computed through is not trustworthy, and ResolveAndPush
    // schedules the event at `now` instead of at a deadline that will never
    // arrive - see its own comment for the case that costs.
    //
    // One second, and the value is derived from two bounds rather than picked.
    // Under LiveResolver, deadline - now is
    // `playoutDelay - transit + (offsetTrue - offsetPublished)`: playoutDelay
    // is capped at JitterBuffer::kMaxPlayoutUs (200ms), transit is
    // non-negative, and a locked offset cannot be wrong by more than
    // ClockSync::kReLockThresholdUs (250ms) without a re-lock firing. So the
    // worst legitimate value is about 450ms and this carries better than
    // twice that. The second bound is what rules out a larger one: at a
    // player's ~100 events/s, a full horizon's worth of legitimately queued
    // entries is 100 against kMaxScheduledEvents, and two seconds would put
    // one peer alone within reach of filling the heap.
    //
    // **A musical resolver must revisit this.** A bar boundary can be
    // legitimately seconds out, and both bounds above are LiveResolver's.
    // MusicalResolver reports itself unimplemented and SetResolver refuses to
    // install it, so today the constant is provably safe rather than merely
    // untested.
    static constexpr std::int64_t kMaxScheduleHorizonUs = 1'000'000;

    // Reserved peer_id for locally-originated input (this device's own
    // keyboard/mouse input) - never a real value a remote peer negotiates,
    // and used only to tag Delivery entries so a caller can tell local
    // input apart from a remote one after it comes out of PopReady.
    //
    // Distinct from PeerRuntime::kNoPeer (0xFFFF) - the two shared that
    // value until 2026-08-17, on the reasoning that neither is ever a real
    // link. The reasoning was correct and the collision still cost three
    // separate explicit guards anyway (a peer-to-slot reverse scan, panic's
    // all-notes-off ordering, a dispatch order in jamn_app), each one only
    // as safe as remembering the other value meant the same thing. A fourth
    // comparison that forgot to would have failed silently: a local note
    // matching an empty slot and landing on whatever instrument sits there,
    // audible to that strip's mute and solo.
    static constexpr jamn::net::PeerId kLocalPeerId = 0xFFFE;

    struct Delivery {
        jamn::net::PeerId peer = 0;
        jamn::proto::NoteEvent event;
    };

    EventScheduler() : resolver_(&defaultLiveResolver_) {}

    // Rejects (returns false, leaves the current resolver installed) any
    // resolver whose implemented() is false - the whole point of the
    // seam: the actual resolve path is provably unreachable, not merely
    // untested, for a resolver like MusicalResolver that has no TempoMap
    // to resolve against yet.
    bool SetResolver(IDeadlineResolver* resolver);

    void SetLocalRev(jamn::net::PeerId peer, std::uint16_t rev) { PeerSlot(peer).localRev = rev; }

    // Always scheduled at zero added delay, in either resolver mode - a
    // player's own local input is never delayed to align with anyone
    // else's timing (docs/CLOCK.md's "One scheduler, two resolvers", the
    // paragraph marked non-negotiable). Cited by section rather than by
    // line: the two line-numbered citations this file and jamn_app once
    // carried were both stale within days.
    bool ScheduleLocalEvent(const jamn::proto::NoteEvent& event, std::int64_t nowUs);

    // Applies the resolver + per-peer jitter-buffer deadline computation,
    // the late-event drop policy, the beyond-horizon clamp, and the
    // state_rev hold. Returns false only when the event was dropped
    // outright (late and not a protected kind) - note-offs and
    // all-notes-off are never dropped, in any mode, under any lateness, and
    // a clamped event is accepted rather than dropped, so it returns true.
    bool ScheduleRemoteEvent(jamn::net::PeerId peer, const jamn::proto::NoteEvent& event,
                              std::int64_t eventSessionTimeUs, std::int64_t nowUs);

    // Releases any held events whose wait is over, then pops and returns
    // the single earliest-deadline event whose deadline <= nowUs, if any.
    bool PopReady(std::int64_t nowUs, Delivery& out);

    // Discards everything queued or held for one peer, and returns how
    // many entries that was.
    //
    // Two things cost this: a ClockSync re-lock, after which every
    // deadline this peer has scheduled is wrong by however far the offset
    // moved; and the peer leaving, after which they mean nothing at all.
    //
    // **Discarding is only half of what either case needs.** Among the
    // discarded are the note-offs that would have ended whatever this peer
    // already has sounding, so a caller that stops here leaves those notes
    // ringing forever - and docs/CLOCK.md is explicit that a stuck note is
    // worse than a dropped one. Silencing is deliberately not done here:
    // this class knows a peer id, and the caller is the one that knows
    // which strip that peer's sound is coming out of. AudioRuntime pairs
    // the two.
    std::size_t FlushPeer(jamn::net::PeerId peer);

    // Everything queued or held, for every peer including the local one,
    // and returns how many entries that was. The panic path: a player
    // reaching for it wants silence now, and a queue that survives would
    // start sounding again on the next block. Silencing what is already
    // sounding is the caller's, exactly as it is for FlushPeer.
    std::size_t FlushAll();

    // The other half of a departure, and the one FlushPeer deliberately does
    // not do: that discards what the peer had queued, this returns the slot
    // itself - jitter buffer, local_rev and all.
    //
    // A caller that flushes but never releases leaves the next occupant of a
    // recycled transport link id playing against the departed peer's playout
    // target. Link ids *are* recycled: ENet derives one from the peer's slot
    // index in the host's array and re-claims the slot on reconnect, so this
    // is the ordinary second connection to touch any slot, not a ninth peer.
    //
    // Not folded into FlushPeer, which is also called on a ClockSync re-lock.
    // A re-lock does need that peer's transit history discarded, which is
    // ResetTransitHistory below - but not its slot: local_rev is protocol
    // state that survives a clock discontinuity, lateDrops is a session-long
    // tally, and the block-period floor would have to be re-applied on the way
    // back in. Releasing on a re-lock would clear three things to fix a fourth.
    //
    // The sentence that used to sit here said the transit history was still
    // the peer's own across a re-lock. It is not, and that was a real bug: the
    // history was measured against the offset the re-lock just moved.
    void ReleasePeer(jamn::net::PeerId peer);

    // Discards one peer's measured transit history and the playout target
    // standing on it, keeping everything else about the slot. A no-op for a
    // peer that holds none, which is the ordinary case for a link that is up
    // but has sent nothing.
    //
    // A ClockSync re-lock is what costs this, and the reason is a composition
    // across two files rather than a line: audio_runtime.cpp forms
    // `localUs = remoteSessionTimeUs - offsetUs`, and ResolveAndPush below
    // then records `transit = nowUs - localUs`. So every recorded sample is
    // `trueTransit + (offsetPublished - offsetTrue)`, and an offset that moves
    // makes each one wrong by the delta - not noisy, wrong.
    //
    // **Restarting from the floor, rather than decaying from the wrong value,
    // and that is a structural answer rather than a preference.** The audio
    // thread sees a re-lock as a generation bump, not as a number, so decaying
    // by the right amount would mean publishing an unbounded correction across
    // the thread boundary that the reader cannot check. And it would not work
    // even then: Histogram64 bins into log-spaced buckets with no per-sample
    // provenance, so a shift correcting the poisoned samples corrupts the
    // honest ones by the same amount. Growth is instant, so a genuinely slow
    // link re-earns its target on the first late event; the floor's whole cost
    // is the notes until then, and ProtectedFromDrop keeps note-offs out of
    // that set.
    void ResetTransitHistory(jamn::net::PeerId peer);

    std::size_t ScheduledCount() const { return heapSize_; }
    std::size_t HeldCount() const { return heldCount_; }

    // **Allocates a slot as a side effect** for a peer that holds none, so it
    // must not be called speculatively - a loop over every slot index reading
    // out diagnostics would claim all kMaxPeers of them on ids that never
    // existed, and nothing would release them. Use JitterBufferIfPresent for
    // a read-only look.
    JitterBuffer& JitterBufferFor(jamn::net::PeerId peer) { return PeerSlot(peer).jitterBuffer; }

    // Lookup only - null when that peer holds no slot, and allocation-free
    // either way.
    const JitterBuffer* JitterBufferIfPresent(jamn::net::PeerId peer) const;

    // How many events the late-drop policy has cost this peer. Zero for a
    // peer holding no slot, which is the same answer as a peer that has lost
    // nothing - callers pair this with JitterBufferIfPresent and read it only
    // for a slot that came back non-null, so the two never need telling
    // apart. Lookup only, like the above.
    std::uint64_t LateDropsFor(jamn::net::PeerId peer) const;

    // How many of this peer's events landed beyond kMaxScheduleHorizonUs and
    // were scheduled at `now` instead. Not a drop count: every one of these
    // sounded. A session where it stays at zero is one where every offset this
    // peer published was usable; one where it climbs is one where the clock
    // never came up. Same lookup-only contract as LateDropsFor.
    std::uint64_t HorizonClampsFor(jamn::net::PeerId peer) const;

    // Should never move. Counts the times a peer needed a slot and none was
    // free, which cannot happen while callers release departed peers and no
    // more than kMaxPeers hold slots at once.
    std::uint64_t peersExhausted() const { return peersExhausted_; }

    // The audio block period, pushed down to every peer's jitter buffer as
    // a floor under its playout target - see JitterBuffer::SetMinTargetUs
    // for why a block-quantised consumer needs one. Applies to peers
    // already known and to any that appear later, so it does not matter
    // whether this is called before or after a peer joins.
    void SetBlockPeriodUs(std::int64_t blockPeriodUs);

    // Advances every in-use peer's jitter-buffer shrink clock. Meant to be
    // called once per audio block, from AudioRuntime::Service, which is what
    // lets a quiet peer's playout target come down at all - see
    // JitterBuffer::AdvanceShrinkClock. Walks peers_ directly rather than
    // going through PeerSlot, so a peer with no slot costs one bool check
    // and never gets allocated one - the same hazard JitterBufferFor's own
    // comment and PublishDiagnostics's use of JitterBufferIfPresent already
    // guard against.
    void AdvanceShrinkClocks(std::int64_t nowUs);

private:
    struct HeapEntry {
        std::int64_t deadlineUs = 0;
        // Ties on deadline are broken by arrival order, and that is a
        // correctness requirement rather than tidiness - see HeapCompare.
        // 64 bits at a player's ~100 events/s is longer than the universe
        // has been running, so wrapping is not a case that needs handling.
        std::uint64_t sequence = 0;
        jamn::net::PeerId peer = 0;
        jamn::proto::NoteEvent event;
    };
    struct HeldEntry {
        jamn::net::PeerId peer = 0;
        jamn::proto::NoteEvent event;
        std::int64_t eventSessionTimeUs = 0;
        std::int64_t holdUntilUs = 0;
        bool inUse = false;
    };
    struct PeerState {
        jamn::net::PeerId peer = 0;
        JitterBuffer jitterBuffer;
        std::uint16_t localRev = 0;
        // Events this peer lost to the late-drop policy. Counts the drop
        // itself, not the lateness: a note-off arriving just as late is
        // protected and gets scheduled, so counting where ReportLateEvent
        // fires would report drops that never happened.
        std::uint64_t lateDrops = 0;
        // Events scheduled at `now` because their deadline was beyond
        // kMaxScheduleHorizonUs. Alongside lateDrops rather than folded into
        // it: that counts events this peer lost, and this counts events it
        // kept but could not place.
        std::uint64_t horizonClamps = 0;
        bool inUse = false;
    };

    static bool ProtectedFromDrop(const jamn::proto::NoteEvent& event) {
        return event.kind == jamn::proto::NoteEventKind::kNoteOff ||
               event.kind == jamn::proto::NoteEventKind::kAllNotesOff;
    }

    PeerState& PeerSlot(jamn::net::PeerId peer);

    // Computes the deadline/lateness policy and either pushes the event onto
    // the heap or drops it. Not a released held event's path: those go
    // straight to PushHeap from ReleaseDueHeldEvents, deliberately skipping
    // this and the RecordTransit call inside it - see that method's own
    // comment for why.
    bool ResolveAndPush(jamn::net::PeerId peer, const jamn::proto::NoteEvent& event, std::int64_t eventSessionTimeUs,
                         std::int64_t nowUs);

    bool PushHeap(std::int64_t deadlineUs, jamn::net::PeerId peer, const jamn::proto::NoteEvent& event);
    void ReleaseDueHeldEvents(std::int64_t nowUs);
    // Min-heap on deadline, then on arrival order. **The tie-break is not
    // cosmetic.** Every local event scheduled in one block carries that
    // block's single `now` as its deadline, so a fast run across the
    // keys - mouse or, later, keyboard - puts a note's on and its own off
    // in the heap with identical deadlines. std::push_heap/pop_heap are
    // not stable, so ordering on deadline alone let an off be handed back
    // before its on, and a note that is switched off before it starts
    // sounds forever. Reported from a real drag, 2026-08-16.
    static bool HeapCompare(const HeapEntry& a, const HeapEntry& b) {
        if (a.deadlineUs != b.deadlineUs) return a.deadlineUs > b.deadlineUs;
        return a.sequence > b.sequence;
    }

    IDeadlineResolver* resolver_;
    LiveResolver defaultLiveResolver_;

    std::array<HeapEntry, kMaxScheduledEvents> heap_{};
    std::size_t heapSize_ = 0;
    // Never reset, including by FlushPeer: it orders entries against each
    // other, and restarting it while entries are still queued would make
    // a new arrival sort ahead of one already waiting.
    std::uint64_t nextSequence_ = 0;

    std::array<HeldEntry, kMaxHeldEvents> held_{};
    std::size_t heldCount_ = 0;

    std::array<PeerState, kMaxPeers> peers_{};
    std::uint64_t peersExhausted_ = 0;
    std::int64_t blockPeriodUs_ = 0;
};

}  // namespace jamn::engine
