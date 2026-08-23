#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "jamn_core/session_limits.h"
#include "jamn_net/transport.h"

namespace jamn::engine {

// Receiver-side dedupe on (transport link id, event_seq) in a 1024-entry
// ring per link - the caller passes the link the datagram arrived on, never
// the protocol header's peer_id. Feeds the EventScheduler directly, so it
// lives in jamn_engine rather than one layer down in jamn_proto (the
// wire-format module).
//
// Each ring slot stores the actual event_seq last recorded there (not just
// a bit), so a genuine repeat of that exact seq is caught by value
// equality regardless of the u16 wrap - the wrap only ever changes which
// *other* seq values alias onto the same slot, and those are distinguished
// by their stored value. A per-peer "highest seen" watermark, maintained
// with serial-number arithmetic (serial_compare.h) rather than a naive
// comparison, additionally rejects anything more than kRingSize behind the
// watermark outright - without that, a duplicate old enough that its slot
// has since been overwritten by something newer would be wrongly treated
// as fresh.
class DedupeRing {
public:
    static constexpr std::size_t kRingSize = 1024;
    static constexpr std::size_t kMaxPeers = jamn::core::kMaxPeers;

    // Returns true if (peer, seq) is a duplicate (already seen, or too far
    // behind the current watermark to trust) and should be discarded.
    // Returns false and marks it seen if this is genuinely new.
    bool IsDuplicate(jamn::net::PeerId peer, std::uint16_t seq);

    // Releases that link's ring, if it holds one; a no-op otherwise. The
    // caller must invoke this when a link goes down, because a transport
    // recycles link ids: ENet derives a link's id from its slot index in
    // the host's peer array, so the *next* occupant of a released slot
    // presents the same id here. Without this, that occupant's first
    // events collide with the departed peer's ring slots and are discarded
    // as repeats - a note that simply never sounds.
    void Reset(jamn::net::PeerId peer);

    // Should never move. Counts the times a link needed a ring and none was
    // free, which cannot happen while the caller releases links properly
    // and no more than kMaxPeers hold slots at once.
    std::uint64_t ringsExhausted() const { return ringsExhausted_; }

private:
    struct Slot {
        std::uint16_t seq = 0;
        bool valid = false;
    };
    struct PeerRing {
        jamn::net::PeerId peer = 0;
        bool inUse = false;
        bool haveHighest = false;
        std::uint16_t highestSeq = 0;
        std::array<Slot, kRingSize> slots{};
    };

    // Null when every ring is taken. Deliberately nullable rather than
    // aliasing onto a neighbour's state: handing back someone else's ring
    // is what the recycled-id bug was made of, so exhaustion is reported
    // instead of hidden.
    PeerRing* RingFor(jamn::net::PeerId peer);

    std::array<PeerRing, kMaxPeers> rings_{};
    std::uint64_t ringsExhausted_ = 0;
};

}  // namespace jamn::engine
