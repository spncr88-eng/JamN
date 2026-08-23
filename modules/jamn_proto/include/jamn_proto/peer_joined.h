#pragma once

#include <cstddef>
#include <cstdint>

#include "jamn_core/byte_reader.h"
#include "jamn_core/byte_writer.h"

namespace jamn::proto {

// PeerJoined (MessageType::kPeerJoined, channel 0 Control) tells the peers
// already in a session that someone has arrived. It is also how a joiner
// learns who was here before it: the host sends one per existing peer right
// after that joiner's SessionConfig, so the same message covers "catch up"
// and "keep up" rather than needing a separate roster-dump type.
//
// Departures need no equivalent - Leave already carries a peerId and is
// simply sent to everyone rather than only to the peer departing.
//
// **Nothing in this message comes from the joiner's Hello, and nothing ever
// may.** Hello carries sessionToken - the session passphrase - and buildHash.
// Forwarding any part of it would hand every peer in the room the credential
// for the room. What travels here is only what the host itself assigned.
struct PeerJoined {
    std::uint16_t peerId = 0;
    std::uint8_t negotiatedMinor = 0;

    static constexpr std::size_t kEncodedSize = 3;
};

bool EncodePeerJoined(const PeerJoined& joined, jamn::core::ByteWriter& out);
bool DecodePeerJoined(jamn::core::ByteReader& in, PeerJoined& out);

}  // namespace jamn::proto
