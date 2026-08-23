#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <vector>

#include "jamn_core/byte_reader.h"
#include "jamn_core/byte_writer.h"
#include "jamn_core/session_limits.h"
#include "jamn_net/sim_transport.h"
#include "jamn_proto/leave.h"
#include "jamn_proto/message_type.h"
#include "jamn_proto/packet_header.h"
#include "jamn_proto/peer_joined.h"
#include "jamn_proto/session_config.h"
#include "jamn_proto/tlv.h"
#include "jamn_session/session_client.h"
#include "jamn_session/session_host.h"

using namespace jamn::net;
using namespace jamn::proto;
using namespace jamn::session;
using jamn::core::ByteReader;
using jamn::core::ByteWriter;

namespace {

constexpr PeerId kHostLink = 1;
constexpr PeerId kClientLink = 0;

// A whole control packet as the host would put it on the wire. protoMajor is
// a parameter because a mismatched host is precisely what several of these
// cases are about.
std::vector<std::uint8_t> BuildPacket(MessageType type, const std::vector<std::uint8_t>& value,
                                      std::uint16_t peerId = 0,
                                      std::uint8_t protoMajor = kCurrentProtoMajor,
                                      std::uint8_t protoMinor = kCurrentProtoMinor) {
    std::vector<std::uint8_t> out(512);
    ByteWriter w(out.data(), out.size());
    PacketHeader header;
    header.protoMajor = protoMajor;
    header.protoMinor = protoMinor;
    header.peerId = peerId;
    header.bodyLen = static_cast<std::uint16_t>(4 + value.size());
    REQUIRE(EncodePacketHeader(header, w));
    REQUIRE(WriteTlvHeader(w, static_cast<std::uint16_t>(type), static_cast<std::uint16_t>(value.size())));
    REQUIRE(w.WriteBytes(value.data(), value.size()));
    out.resize(w.Position());
    return out;
}

std::vector<std::uint8_t> SessionConfigValue(std::uint16_t peerId, std::uint8_t minor) {
    SessionConfig config;
    config.peerId = peerId;
    config.negotiatedMinor = minor;
    std::vector<std::uint8_t> value(SessionConfig::kEncodedSize);
    ByteWriter w(value.data(), value.size());
    REQUIRE(EncodeSessionConfig(config, w));
    value.resize(w.Position());
    return value;
}

std::vector<std::uint8_t> PeerJoinedValue(std::uint16_t peerId, std::uint8_t minor) {
    PeerJoined joined;
    joined.peerId = peerId;
    joined.negotiatedMinor = minor;
    std::vector<std::uint8_t> value(PeerJoined::kEncodedSize);
    ByteWriter w(value.data(), value.size());
    REQUIRE(EncodePeerJoined(joined, w));
    value.resize(w.Position());
    return value;
}

std::vector<std::uint8_t> LeaveValue(std::uint16_t peerId = 0) {
    Leave leave;
    leave.peerId = peerId;
    leave.reason = LeaveReason::kKicked;
    std::vector<std::uint8_t> value(Leave::kEncodedSize);
    ByteWriter w(value.data(), value.size());
    REQUIRE(EncodeLeave(leave, w));
    value.resize(w.Position());
    return value;
}

struct ClientFixture {
    SimNetwork net{/*seed=*/1};
    SimTransport& clientTransport = net.CreateNode(kClientLink);
    SimTransport& hostTransport = net.CreateNode(kHostLink);
    SessionClient client{clientTransport};
    std::vector<JoinStatus> updates;

    ClientFixture() {
        client.SetStatusCallback([this](const JoinStatus& status) { updates.push_back(status); });
    }

    // Feeds a packet the way the poll-loop owner would, bypassing delivery -
    // the same shape session_host_tests.cpp uses, and for the same reason:
    // what is under test is the decode and the decision, not the transport.
    bool Feed(const std::vector<std::uint8_t>& packet) {
        ByteReader reader(packet.data(), packet.size());
        return client.HandleControlPacket(kHostLink, reader);
    }

    void Connect() { client.HandlePeerEvent(kHostLink, PeerEvent::kConnected); }
};

}  // namespace

TEST_CASE("session_client completes a real handshake against a real SessionHost",
          "[session][client][fast]") {
    SimNetwork net{/*seed=*/1};
    SimTransport& clientTransport = net.CreateNode(kClientLink);
    SimTransport& hostTransport = net.CreateNode(kHostLink);

    SessionHost host{hostTransport};
    SessionClient client{clientTransport};

    // Every other case here feeds hand-built bytes straight to
    // HandleControlPacket, which proves each side correct against a
    // fixture's idea of the other. Only this one puts both halves on a
    // transport and lets them decode what the other actually wrote - so it
    // is the one that would catch the two drifting apart.
    hostTransport.SetReceiveCallback(
        [&](PeerId from, Channel, ByteReader& packet) { host.HandleControlPacket(from, packet); });
    clientTransport.SetReceiveCallback(
        [&](PeerId from, Channel, ByteReader& packet) { client.HandleControlPacket(from, packet); });

    host.HandlePeerEvent(kClientLink, PeerEvent::kConnected);
    client.HandlePeerEvent(kHostLink, PeerEvent::kConnected);

    // Join out, SessionConfig back: two deliveries, so a couple of pumps is
    // plenty. Advance moves packets out of flight; Poll is what fires the
    // callbacks (sim_transport.h).
    for (int i = 0; i < 8; ++i) {
        net.Advance(1);
        hostTransport.Poll(0);
        clientTransport.Poll(0);
    }

    REQUIRE(client.status().joined);
    REQUIRE(client.status().peerId != 0);
    // The two agree on which id was handed out - the property that makes
    // every later control packet from this client survive the host's
    // identity check.
    const RosterEntry* entry = host.roster().Find(kClientLink);
    REQUIRE(entry != nullptr);
    REQUIRE(client.status().peerId == entry->peerId);

    // The host row, asserted here rather than only against hand-built
    // bytes: this is the one case where a real SessionHost chooses the
    // value and a real SessionClient derives the flag from it, so it is
    // the only one that would notice the two picking different ids.
    REQUIRE(client.PeerCount() == 1);
    REQUIRE(client.peers()[0].peerId == jamn::core::kHostPeerId);
    REQUIRE(client.peers()[0].isHost);
}

TEST_CASE("session_client sends its Join on connect without being asked", "[session][client][fast]") {
    ClientFixture fixture;
    std::vector<std::uint8_t> seen;
    fixture.hostTransport.SetReceiveCallback([&](PeerId, Channel, ByteReader& body) {
        seen.resize(body.Remaining());
        if (!seen.empty()) REQUIRE(body.ReadBytes(seen.data(), seen.size()));
    });

    fixture.Connect();
    fixture.net.Advance(1);
    fixture.hostTransport.Poll(0);

    REQUIRE_FALSE(seen.empty());

    // It really is a Join, not merely bytes: decode it the way a host would.
    ByteReader reader(seen.data(), seen.size());
    PacketHeader header;
    REQUIRE(DecodePacketHeader(reader, header));
    REQUIRE(header.magic == kMagic);
    // Nothing has been assigned yet, and 0 is what PacketHeader means by that.
    REQUIRE(header.peerId == 0);
    ByteReader body(nullptr, 0);
    REQUIRE(reader.ReadSlice(body, header.bodyLen));
    bool sawJoin = false;
    REQUIRE(ForEachTlv(body, [&](std::uint16_t type, ByteReader&) {
        if (static_cast<MessageType>(type) == MessageType::kJoin) sawJoin = true;
    }));
    REQUIRE(sawJoin);
}

TEST_CASE("session_client adopts the peer_id the host assigned", "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));

    REQUIRE(fixture.client.status().joined);
    // Nonzero is the whole point: 0 is PeerRuntime's default, and a client
    // that kept it would have every control packet dropped by the host.
    REQUIRE(fixture.client.status().peerId == 7);
    REQUIRE(fixture.client.status().negotiatedMinor == 3);
    REQUIRE(fixture.client.status().failure == JoinFailure::kNone);
    REQUIRE(fixture.updates.size() == 1);
}

TEST_CASE("session_client reports a mismatched host's proto_major",
          "[session][client][fast][refuse]") {
    ClientFixture fixture;
    fixture.Connect();

    // Rule 4 fixes the header across majors, which is the only reason this
    // is readable at all - the reason string never travels.
    const std::uint8_t hostMajor = static_cast<std::uint8_t>(kCurrentProtoMajor + 1);
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kLeave, LeaveValue(), 0, hostMajor)));

    REQUIRE_FALSE(fixture.client.status().joined);
    REQUIRE(fixture.client.status().failure == JoinFailure::kVersionMismatch);
    REQUIRE(fixture.client.status().hostProtoMajor == hostMajor);
}

TEST_CASE("session_client reports a matching host's refusal as cause-unknown, not as a mismatch",
          "[session][client][fast][refuse]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kLeave, LeaveValue())));

    REQUIRE_FALSE(fixture.client.status().joined);
    // A full roster and a wrong passphrase arrive identically. Claiming a
    // version mismatch here would be confidently wrong.
    REQUIRE(fixture.client.status().failure == JoinFailure::kReasonUnknown);
}

TEST_CASE("session_client treats a link dropped before any reply as refused-with-no-reason",
          "[session][client][fast][refuse]") {
    ClientFixture fixture;
    fixture.Connect();
    fixture.client.HandlePeerEvent(kHostLink, PeerEvent::kDisconnected);

    REQUIRE_FALSE(fixture.client.status().joined);
    REQUIRE(fixture.client.status().failure == JoinFailure::kReasonUnknown);
    REQUIRE(fixture.updates.size() == 1);
}

TEST_CASE("session_client keeps the refusal reason it learned when the link then drops",
          "[session][client][fast][refuse]") {
    ClientFixture fixture;
    fixture.Connect();
    const std::uint8_t hostMajor = static_cast<std::uint8_t>(kCurrentProtoMajor + 1);
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kLeave, LeaveValue(), 0, hostMajor)));
    // The host disconnects immediately after refusing, so this always
    // follows - and must not flatten the reason back to unknown.
    fixture.client.HandlePeerEvent(kHostLink, PeerEvent::kDisconnected);

    REQUIRE(fixture.client.status().failure == JoinFailure::kVersionMismatch);
    REQUIRE(fixture.client.status().hostProtoMajor == hostMajor);
}

TEST_CASE("session_client reports the host quitting after a join as the session ending",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.client.status().joined);

    fixture.client.HandlePeerEvent(kHostLink, PeerEvent::kDisconnected);

    // kNone here is what the defect looked like: a caller reading only this
    // field could not tell a host that quit from a session still running,
    // and had to keep a joined-once latch of its own to work it out.
    REQUIRE_FALSE(fixture.client.status().joined);
    REQUIRE(fixture.client.status().failure == JoinFailure::kSessionEnded);

    // Distinct from both refusals, because the two render differently: a
    // refusal warns, an ended session is an ordinary status line.
    REQUIRE(fixture.client.status().failure != JoinFailure::kReasonUnknown);
    REQUIRE(fixture.client.status().failure != JoinFailure::kVersionMismatch);

    // One update for the join, one for the ending - the caller is told,
    // rather than left to notice on its next poll.
    REQUIRE(fixture.updates.size() == 2);
    REQUIRE(fixture.updates.back().failure == JoinFailure::kSessionEnded);
}

TEST_CASE("session_client still reports a drop before any reply as refused, not as an ending",
          "[session][client][fast][refuse]") {
    ClientFixture fixture;
    fixture.Connect();
    // The contrast case for the one above, and the reason kSessionEnded
    // hangs off status_.joined rather than off the disconnect alone: never
    // having joined is a refusal with no cause, not a session that ended.
    fixture.client.HandlePeerEvent(kHostLink, PeerEvent::kDisconnected);

    REQUIRE(fixture.client.status().failure == JoinFailure::kReasonUnknown);
}

TEST_CASE("session_client leaves peer_id unassigned when SessionConfig is too short",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    // What a host built before those fields existed sends: syncMode alone.
    // Rule 2 covers a reader tolerating a larger body and says nothing about
    // a smaller one, so this is the case the decoder handles deliberately.
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, {0})));

    REQUIRE(fixture.client.status().joined);
    REQUIRE(fixture.client.status().peerId == 0);
}

TEST_CASE("session_client skips an unknown message type without refusing or disconnecting",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(static_cast<MessageType>(0xBEEF), {1, 2, 3, 4, 5})));

    // Rule 1: skipped, and nothing about membership changed.
    REQUIRE_FALSE(fixture.client.status().joined);
    REQUIRE(fixture.client.status().failure == JoinFailure::kNone);
    REQUIRE(fixture.updates.empty());
}

TEST_CASE("session_client ignores a packet from a link that is not the host", "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();

    const auto packet = BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3));
    ByteReader reader(packet.data(), packet.size());
    REQUIRE_FALSE(fixture.client.HandleControlPacket(/*link=*/42, reader));

    REQUIRE_FALSE(fixture.client.status().joined);
}

TEST_CASE("session_client learns the peers already here and the ones that arrive later",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(8, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(9, 3))));

    REQUIRE(fixture.client.PeerCount() == 2);
}

TEST_CASE("session_client never lists itself among the other peers", "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    // The host skips the newcomer by link, but a replayed or crossed
    // announcement must not put us into our own roster either.
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(7, 3))));

    REQUIRE(fixture.client.PeerCount() == 0);
}

TEST_CASE("session_client counts a repeated announcement once", "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(8, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(8, 3))));

    // Otherwise a reconnect would eat slots until the roster looked full.
    REQUIRE(fixture.client.PeerCount() == 1);
}

TEST_CASE("session_client drops a departing peer without taking it as its own eviction",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(8, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kLeave, LeaveValue(8))));

    REQUIRE(fixture.client.PeerCount() == 0);
    // Still in. Somebody else leaving is not our eviction - the distinction
    // the departure broadcast made necessary, and the one that would
    // otherwise throw every client out whenever anyone else left.
    REQUIRE(fixture.client.status().joined);
    REQUIRE(fixture.client.status().failure == JoinFailure::kNone);
}

TEST_CASE("session_client takes a Leave naming its own peer_id as its own eviction",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kLeave, LeaveValue(7))));

    REQUIRE_FALSE(fixture.client.status().joined);
}

TEST_CASE("session_client forgets the roster when the link drops", "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(8, 3))));
    fixture.client.HandlePeerEvent(kHostLink, PeerEvent::kDisconnected);

    // Stale names left on screen after a disconnect would be worse than none.
    REQUIRE(fixture.client.PeerCount() == 0);
}

TEST_CASE("session_client marks the host row and only the host row",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined,
                                     PeerJoinedValue(jamn::core::kHostPeerId, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(8, 3))));

    const RemotePeer* host = nullptr;
    const RemotePeer* other = nullptr;
    for (const RemotePeer& peer : fixture.client.peers()) {
        if (!peer.present) continue;
        if (peer.peerId == jamn::core::kHostPeerId) host = &peer;
        if (peer.peerId == 8) other = &peer;
    }
    REQUIRE(host != nullptr);
    REQUIRE(other != nullptr);
    REQUIRE(host->isHost);
    REQUIRE_FALSE(other->isHost);

    // A repeated announcement takes AddPeer's update-in-place branch, which
    // is a separate assignment from the insert and could drop the flag on
    // its own.
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined,
                                     PeerJoinedValue(jamn::core::kHostPeerId, 4))));
    for (const RemotePeer& peer : fixture.client.peers()) {
        if (peer.present && peer.peerId == jamn::core::kHostPeerId) {
            REQUIRE(peer.isHost);
            REQUIRE(peer.negotiatedMinor == 4);
        }
    }
}

TEST_CASE("session_client keeps the host row when another peer leaves",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined,
                                     PeerJoinedValue(jamn::core::kHostPeerId, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(8, 3))));
    REQUIRE(fixture.client.PeerCount() == 2);

    REQUIRE(fixture.Feed(BuildPacket(MessageType::kLeave, LeaveValue(8))));
    REQUIRE(fixture.client.PeerCount() == 1);

    // Departures are broadcast by peer id, so a Leave naming somebody else
    // must leave the host exactly where it was.
    REQUIRE(fixture.client.peers()[0].present);
    REQUIRE(fixture.client.peers()[0].peerId == jamn::core::kHostPeerId);
}

TEST_CASE("session_client forgets the host row too when the link drops",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(7, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined,
                                     PeerJoinedValue(jamn::core::kHostPeerId, 3))));
    REQUIRE(fixture.client.PeerCount() == 1);

    fixture.client.HandlePeerEvent(kHostLink, PeerEvent::kDisconnected);

    // ForgetPeers clears the whole table, and the host is not exempt: a
    // Host row left on screen after the session ended is the same stale
    // name the existing case above rejects.
    REQUIRE(fixture.client.PeerCount() == 0);
}

TEST_CASE("session_client holds every peer plus the host at full capacity",
          "[session][client][fast]") {
    ClientFixture fixture;
    fixture.Connect();
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kSessionConfig, SessionConfigValue(2, 3))));
    REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined,
                                     PeerJoinedValue(jamn::core::kHostPeerId, 3))));

    // Eight clients on the host means this one sees seven others plus the
    // host - exactly kMaxPeers, with nothing to spare. Announced after the
    // host so that a first-free-slot fill which had one slot too few would
    // drop a client, not silently reuse the host's.
    for (std::uint16_t id = 3; id <= 9; ++id) {
        REQUIRE(fixture.Feed(BuildPacket(MessageType::kPeerJoined, PeerJoinedValue(id, 3))));
    }

    REQUIRE(fixture.client.PeerCount() == jamn::core::kMaxPeers);

    // The host specifically survived the fill, rather than being the one
    // entry a future off-by-one squeezes out.
    bool sawHost = false;
    for (const RemotePeer& peer : fixture.client.peers()) {
        if (peer.present && peer.peerId == jamn::core::kHostPeerId) sawHost = peer.isHost;
    }
    REQUIRE(sawHost);
}

TEST_CASE("session_client sees a second client arrive and leave through a real SessionHost",
          "[session][client][fast]") {
    constexpr PeerId kSecondClientLink = 2;
    SimNetwork net{/*seed=*/1};
    SimTransport& firstTransport = net.CreateNode(kClientLink);
    SimTransport& hostTransport = net.CreateNode(kHostLink);
    SimTransport& secondTransport = net.CreateNode(kSecondClientLink);

    SessionHost host{hostTransport};
    SessionClient first{firstTransport};
    SessionClient second{secondTransport};

    hostTransport.SetReceiveCallback(
        [&](PeerId from, Channel, ByteReader& packet) { host.HandleControlPacket(from, packet); });
    firstTransport.SetReceiveCallback(
        [&](PeerId from, Channel, ByteReader& packet) { first.HandleControlPacket(from, packet); });
    secondTransport.SetReceiveCallback(
        [&](PeerId from, Channel, ByteReader& packet) { second.HandleControlPacket(from, packet); });

    const auto pump = [&] {
        for (int i = 0; i < 8; ++i) {
            net.Advance(1);
            hostTransport.Poll(0);
            firstTransport.Poll(0);
            secondTransport.Poll(0);
        }
    };

    // Searched by id rather than indexed: the host is announced before any
    // other peer, so slot 0 is no longer whichever client arrived first.
    const auto knows = [](const SessionClient& client, std::uint16_t peerId) {
        for (const RemotePeer& peer : client.peers()) {
            if (peer.present && peer.peerId == peerId) return true;
        }
        return false;
    };

    host.HandlePeerEvent(kClientLink, PeerEvent::kConnected);
    first.HandlePeerEvent(kHostLink, PeerEvent::kConnected);
    pump();
    REQUIRE(first.status().joined);
    // Alone but for the host, which announces itself - the roster walk on
    // the host side cannot, having no entry of its own to walk.
    REQUIRE(first.PeerCount() == 1);
    REQUIRE(knows(first, jamn::core::kHostPeerId));

    host.HandlePeerEvent(kSecondClientLink, PeerEvent::kConnected);
    second.HandlePeerEvent(kHostLink, PeerEvent::kConnected);
    pump();

    REQUIRE(second.status().joined);
    // Each way round, and this is the whole point of the broadcast: without
    // it the first client would never hear about the second at all.
    REQUIRE(first.PeerCount() == 2);
    REQUIRE(second.PeerCount() == 2);
    REQUIRE(knows(first, second.status().peerId));
    REQUIRE(knows(second, first.status().peerId));
    REQUIRE(knows(first, jamn::core::kHostPeerId));
    REQUIRE(knows(second, jamn::core::kHostPeerId));

    // And a departure travels the same way - taking the departing client
    // only. A peer leaving must not take the host row with it.
    host.HandlePeerEvent(kSecondClientLink, PeerEvent::kDisconnected);
    pump();
    REQUIRE(first.PeerCount() == 1);
    REQUIRE(knows(first, jamn::core::kHostPeerId));
    REQUIRE(first.status().joined);
}
