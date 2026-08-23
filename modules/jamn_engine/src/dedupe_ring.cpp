#include "jamn_engine/dedupe_ring.h"

#include "jamn_engine/serial_compare.h"

namespace jamn::engine {

// Find-existing then find-free, both over the whole array, mirroring
// PeerRuntime::FindSlot/AddPeer. A monotonic count instead of the inUse
// flag is what made Reset unable to reclaim anything: with allocation only
// ever appending at that count, a released hole stayed unusable and every
// later lookup fell through to the fallback.
DedupeRing::PeerRing* DedupeRing::RingFor(jamn::net::PeerId peer) {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (rings_[i].inUse && rings_[i].peer == peer) return &rings_[i];
    }
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        if (rings_[i].inUse) continue;
        rings_[i] = PeerRing{};
        rings_[i].peer = peer;
        rings_[i].inUse = true;
        return &rings_[i];
    }
    return nullptr;
}

void DedupeRing::Reset(jamn::net::PeerId peer) {
    for (std::size_t i = 0; i < kMaxPeers; ++i) {
        // Whole-struct assignment, not a field-by-field clear: slots,
        // highestSeq and haveHighest all have to go together, and partial
        // clearing is exactly what this bug was.
        if (rings_[i].inUse && rings_[i].peer == peer) rings_[i] = PeerRing{};
    }
}

bool DedupeRing::IsDuplicate(jamn::net::PeerId peer, std::uint16_t seq) {
    PeerRing* ringPtr = RingFor(peer);
    if (ringPtr == nullptr) {
        // Fail open. A false negative sounds a note twice; a false positive
        // silently loses one, and a lost note is the worse failure.
        ++ringsExhausted_;
        return false;
    }
    PeerRing& ring = *ringPtr;

    if (ring.haveHighest) {
        const auto distance = static_cast<std::int32_t>(static_cast<std::int16_t>(seq - ring.highestSeq));
        if (distance <= -static_cast<std::int32_t>(kRingSize)) {
            // More than a full ring behind the watermark - too old to
            // trust the ring's slot contents for; treat as a duplicate
            // without touching any state.
            return true;
        }
    }

    const std::size_t idx = seq % kRingSize;
    Slot& slot = ring.slots[idx];
    if (slot.valid && slot.seq == seq) {
        return true;  // Genuine repeat.
    }

    slot.valid = true;
    slot.seq = seq;
    if (!ring.haveHighest || IsNewerSerial(seq, ring.highestSeq)) {
        ring.highestSeq = seq;
        ring.haveHighest = true;
    }
    return false;
}

}  // namespace jamn::engine
