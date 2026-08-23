#pragma once

#include <cstddef>
#include <cstdint>

#include "jamn_core/byte_writer.h"
#include "jamn_proto/message_type.h"
#include "jamn_proto/packet_header.h"
#include "jamn_proto/tlv.h"

// Internal to jamn_session - deliberately under src/ rather than include/,
// because nothing outside this module frames its own control packets.
namespace jamn::session {

// Control-channel messages are small and fixed. A stack buffer keeps the
// send path allocation-free even though nothing here runs on the audio
// thread; it costs nothing and means these classes never need revisiting if
// that ever changes.
//
// The largest thing either side writes is a Join: Hello::kEncodedSize is 72,
// plus an 8-byte packet header and a 4-byte TLV header, so 84. The margin to
// 128 is what a new field on Hello would eat into - check this arithmetic
// rather than the constant if one is ever added.
inline constexpr std::size_t kControlPacketBufferBytes = 128;

// One TLV in one packet, which is the shape every control message on this
// channel has. Shared by SessionHost and SessionClient so the two halves of
// the handshake cannot drift into framing a packet two different ways - the
// kind of divergence the golden vectors would only catch once it was already
// on the wire.
inline bool WriteOneTlvPacket(jamn::core::ByteWriter& out, std::uint16_t peerId,
                              jamn::proto::MessageType type, const std::uint8_t* value,
                              std::uint16_t valueLen) {
    jamn::proto::PacketHeader header;
    header.peerId = peerId;
    header.bodyLen = static_cast<std::uint16_t>(4 + valueLen);  // TLV header + value.
    if (!jamn::proto::EncodePacketHeader(header, out)) return false;
    if (!jamn::proto::WriteTlvHeader(out, static_cast<std::uint16_t>(type), valueLen)) return false;
    return out.WriteBytes(value, valueLen);
}

}  // namespace jamn::session
