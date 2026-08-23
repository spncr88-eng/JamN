#pragma once

#include <cstddef>
#include <cstdint>

#include "jamn_core/byte_reader.h"
#include "jamn_core/byte_writer.h"

namespace jamn::proto {

// SessionConfig (MessageType::kSessionConfig) is the host's reply to an
// accepted Join, and the only message that travels host-to-client at
// handshake time. It carries:
//
//   - syncMode: reserved and inert - shipped early so a later phase can
//     give it real meaning (live vs. bar-synced session default,
//     docs/CLOCK.md's "one scheduler, two resolvers") without a
//     proto_major bump. Always 0 today; nothing reads a nonzero value as
//     meaningful yet.
//   - peerId/negotiatedMinor: the outcome of the join. Appended under
//     rule 2 (bodies may grow), so adding them cost no proto_major bump.
//
// **peerId is load-bearing, not diagnostics.** It is the id the client
// must stamp into every PacketHeader it sends afterwards, and the host
// rejects any control packet whose header peer_id does not match what it
// assigned (session_host.cpp's HandleControlPacket). Before this reply
// existed, an accepted client kept the PeerRuntime default of 0 while the
// host had assigned from 2 upward, so every control packet it sent was
// dropped - while note bursts on channel 1 carried on regardless, which
// is what made the gap invisible in a smoke test.
//
// Field order is append-only: syncMode stays first, because rule 2 lets a
// body grow but forbids reordering or repurposing what is already there.
struct SessionConfig {
    std::uint8_t syncMode = 0;
    // 0 means "not assigned" - PacketHeader's own default, and never a
    // value the host hands out (SessionHost::NextPeerId starts above both
    // it and the host's own reserved id), so no second sentinel is needed
    // to say "this reply told me nothing".
    std::uint16_t peerId = 0;
    std::uint8_t negotiatedMinor = 0;

    static constexpr std::size_t kEncodedSize = 4;
};

bool EncodeSessionConfig(const SessionConfig& config, jamn::core::ByteWriter& out);

// Tolerates a body shorter than kEncodedSize, which rule 2 does *not*
// cover - it says a reader tolerates a *larger* body than it expects, and
// says nothing about a smaller one. A host built before peerId existed
// sends only syncMode, so the tail is decoded as optional and whatever is
// missing keeps its default. Only a body too short for syncMode itself
// fails outright.
bool DecodeSessionConfig(jamn::core::ByteReader& in, SessionConfig& out);

}  // namespace jamn::proto
