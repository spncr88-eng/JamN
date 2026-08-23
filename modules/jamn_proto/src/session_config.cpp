#include "jamn_proto/session_config.h"

namespace jamn::proto {

bool EncodeSessionConfig(const SessionConfig& config, jamn::core::ByteWriter& out) {
    // syncMode first, and it stays first: rule 2 lets a body grow but
    // forbids reordering a field that already shipped.
    if (!out.WriteU8(config.syncMode)) return false;
    if (!out.WriteU16(config.peerId)) return false;
    return out.WriteU8(config.negotiatedMinor);
}

bool DecodeSessionConfig(jamn::core::ByteReader& in, SessionConfig& out) {
    SessionConfig config;
    if (!in.ReadU8(config.syncMode)) return false;

    // The tail is optional, for the reason session_config.h gives: rule 2
    // says a reader tolerates a body *larger* than it expects and says
    // nothing about a smaller one, so a host built before these fields
    // existed sends syncMode alone. ByteReader leaves its cursor unchanged
    // on a failed read, so a short body simply stops here with the
    // remaining fields at their defaults - peerId 0, i.e. "not assigned".
    if (in.ReadU16(config.peerId)) {
        static_cast<void>(in.ReadU8(config.negotiatedMinor));
    }

    out = config;
    return true;
}

}  // namespace jamn::proto
