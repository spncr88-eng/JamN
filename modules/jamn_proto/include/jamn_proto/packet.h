#pragma once

#include <utility>

#include "jamn_core/byte_reader.h"
#include "jamn_proto/packet_header.h"
#include "jamn_proto/tlv.h"

namespace jamn::proto {

// Decodes a full wire packet (PacketHeader followed by TLVs, per
// docs/PROTOCOL.md's "Packet shape") and visits each successfully-framed
// TLV via visit(type, valueReader), exactly as ForEachTlv does. Returns
// false, without calling visit at all, on framing-level malformity a
// header decode alone can't catch: a truncated header (DecodePacketHeader
// already handles that), or a body_len claiming more bytes than actually
// follow it in the buffer.
//
// This is the entry point tests/fuzz_corpus's replay test drives every
// corpus blob through - by construction (every read underneath is
// ByteReader's bounds-checked primitives) it never reads out of bounds and
// always terminates, regardless of what header/TLV fields claim.
template <typename Visitor>
bool DecodePacket(jamn::core::ByteReader& reader, PacketHeader& outHeader, Visitor&& visit) {
    if (!DecodePacketHeader(reader, outHeader)) return false;
    jamn::core::ByteReader body(nullptr, 0);
    if (!reader.ReadSlice(body, outHeader.bodyLen)) return false;
    return ForEachTlv(body, std::forward<Visitor>(visit));
}

// As DecodePacket, but a packet isPeerKnown rejects is dropped immediately
// after the header decodes - before the body is even sliced off, let alone
// before ForEachTlv looks at a single TLV. The visitor is therefore
// provably unreachable for a rejected packet, not merely untested for one,
// the same pattern EventScheduler's resolver seam (Wave 4) will later use
// for "unimplemented cannot mean runs anyway".
//
// isPeerKnown is the caller's whole admission policy, not an id lookup, and
// the parameter name undersells it: SessionHost::HandleControlPacket, the
// reference caller, rejects a wrong magic and a link with no roster state
// as well, and its peer_id clause is "a *joined* link may only speak as the
// id it was assigned" rather than "is this id known" - a handshaking link
// has not been assigned one, so a flat known-id test would refuse every
// Join. See docs/PROTOCOL.md's "Join authentication". Nothing about this is
// the realtime path, which never reads peer_id at all.
template <typename PeerKnownPredicate, typename Visitor>
bool DecodePacketAuthenticated(jamn::core::ByteReader& reader, PacketHeader& outHeader,
                                PeerKnownPredicate&& isPeerKnown, Visitor&& visit) {
    if (!DecodePacketHeader(reader, outHeader)) return false;
    if (!isPeerKnown(outHeader.peerId)) return false;
    jamn::core::ByteReader body(nullptr, 0);
    if (!reader.ReadSlice(body, outHeader.bodyLen)) return false;
    return ForEachTlv(body, std::forward<Visitor>(visit));
}

}  // namespace jamn::proto
