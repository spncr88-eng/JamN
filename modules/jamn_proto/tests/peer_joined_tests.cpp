#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>

#include "jamn_core/byte_reader.h"
#include "jamn_core/byte_writer.h"
#include "jamn_proto/peer_joined.h"

using jamn::core::ByteReader;
using jamn::core::ByteWriter;
using jamn::proto::DecodePeerJoined;
using jamn::proto::EncodePeerJoined;
using jamn::proto::PeerJoined;

TEST_CASE("PeerJoined round-trips its peer_id and negotiated minor", "[proto][peer_joined][fast]") {
    PeerJoined in;
    in.peerId = 0x0102;
    in.negotiatedMinor = 3;

    std::array<std::uint8_t, PeerJoined::kEncodedSize> buf{};
    ByteWriter w(buf.data(), buf.size());
    REQUIRE(EncodePeerJoined(in, w));
    REQUIRE(w.Position() == PeerJoined::kEncodedSize);

    ByteReader r(buf.data(), w.Position());
    PeerJoined out;
    REQUIRE(DecodePeerJoined(r, out));
    REQUIRE(out.peerId == in.peerId);
    REQUIRE(out.negotiatedMinor == in.negotiatedMinor);
}

TEST_CASE("PeerJoined defaults to an unassigned peer_id", "[proto][peer_joined][fast]") {
    REQUIRE(PeerJoined().peerId == 0);
}

TEST_CASE("PeerJoined decode fails cleanly on a truncated buffer", "[proto][peer_joined][fast]") {
    // Two bytes is enough for the peer_id and not for the minor. Unlike
    // SessionConfig, no field here is optional - this message is either
    // whole or it is not one.
    const std::array<std::uint8_t, 2> truncated{1, 2};
    ByteReader r(truncated.data(), truncated.size());
    PeerJoined out;
    REQUIRE_FALSE(DecodePeerJoined(r, out));
}
