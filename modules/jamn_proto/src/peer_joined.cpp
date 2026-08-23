#include "jamn_proto/peer_joined.h"

namespace jamn::proto {

bool EncodePeerJoined(const PeerJoined& joined, jamn::core::ByteWriter& out) {
    return out.WriteU16(joined.peerId) && out.WriteU8(joined.negotiatedMinor);
}

bool DecodePeerJoined(jamn::core::ByteReader& in, PeerJoined& out) {
    PeerJoined joined;
    if (!in.ReadU16(joined.peerId)) return false;
    if (!in.ReadU8(joined.negotiatedMinor)) return false;
    out = joined;
    return true;
}

}  // namespace jamn::proto
