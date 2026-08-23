#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "jamn_core/byte_reader.h"
#include "jamn_core/byte_writer.h"
#include "jamn_core/session_limits.h"
#include "jamn_net/sim_transport.h"
#include "jamn_proto/hello.h"
#include "jamn_proto/leave.h"
#include "jamn_proto/message_type.h"
#include "jamn_proto/packet_header.h"
#include "jamn_proto/peer_joined.h"
#include "jamn_proto/session_config.h"
#include "jamn_proto/tlv.h"
#include "jamn_session/session_host.h"

using namespace jamn::net;
using namespace jamn::proto;
using namespace jamn::session;
using jamn::core::ByteReader;
using jamn::core::ByteWriter;

namespace {

std::array<std::uint8_t, Hello::kSessionTokenBytes> MakeToken(std::uint8_t seed) {
    std::array<std::uint8_t, Hello::kSessionTokenBytes> token{};
    std::iota(token.begin(), token.end(), seed);
    return token;
}

// One packet: header plus a single TLV. protoMajor/protoMinor are
// parameters because the refusal path is precisely about a header a
// mismatched peer would send.
std::vector<std::uint8_t> BuildPacket(MessageType type, const std::vector<std::uint8_t>& value,
                                       std::uint16_t peerId = 0,
                                       std::uint8_t protoMajor = kCurrentProtoMajor,
                                       std::uint8_t protoMinor = kCurrentProtoMinor) {
    std::vector<std::uint8_t> buf(512);
    ByteWriter w(buf.data(), buf.size());

    PacketHeader header;
    header.protoMajor = protoMajor;
    header.protoMinor = protoMinor;
    header.peerId = peerId;
    header.bodyLen = static_cast<std::uint16_t>(4 + value.size());
    REQUIRE(EncodePacketHeader(header, w));
    REQUIRE(WriteTlvHeader(w, static_cast<std::uint16_t>(type), static_cast<std::uint16_t>(value.size())));
    REQUIRE(w.WriteBytes(value.data(), value.size()));

    buf.resize(w.Position());
    return buf;
}

std::vector<std::uint8_t> EncodeHelloValue(const std::array<std::uint8_t, Hello::kSessionTokenBytes>& token) {
    Hello hello;
    hello.sessionToken = token;
    std::vector<std::uint8_t> value(Hello::kEncodedSize);
    ByteWriter w(value.data(), value.size());
    REQUIRE(EncodeHello(hello, w));
    value.resize(w.Position());
    return value;
}

// Every packet a transport delivered, oldest first.
//
// A log, not a single buffer, and the distinction is load-bearing: more
// than one control packet reaches a joiner inside one Advance/Poll pair -
// its SessionConfig, then a PeerJoined for the host, then one per peer
// already present. A buffer that resized and overwrote per delivery would
// keep only the last, so a test looking for the first would fail reporting
// that the message never arrived, rather than that it was overwritten.
struct PacketLog {
    std::vector<std::vector<std::uint8_t>> packets;

    void Attach(SimTransport& transport) {
        transport.SetReceiveCallback([this](PeerId, Channel, ByteReader& body) {
            std::vector<std::uint8_t> packet(body.Remaining());
            if (!packet.empty()) REQUIRE(body.ReadBytes(packet.data(), packet.size()));
            packets.push_back(std::move(packet));
        });
    }
};

// Hands the value of every TLV of `type` across the whole log to `fn`, and
// returns how many there were. A count rather than a first-match lookup:
// "the joiner was told about the host exactly once" and "a second joiner
// hears about two peers" are both assertions about the number of these.
template <typename Fn>
std::size_t ForEachMessage(const PacketLog& log, MessageType type, Fn&& fn) {
    std::size_t found = 0;
    for (const std::vector<std::uint8_t>& packet : log.packets) {
        ByteReader reader(packet.data(), packet.size());
        PacketHeader header;
        REQUIRE(DecodePacketHeader(reader, header));
        ByteReader body(nullptr, 0);
        REQUIRE(reader.ReadSlice(body, header.bodyLen));
        REQUIRE(ForEachTlv(body, [&](std::uint16_t tlvType, ByteReader& value) {
            if (static_cast<MessageType>(tlvType) != type) return;
            ++found;
            fn(header, value);
        }));
    }
    return found;
}

// A host bound to a SimTransport, with the correct passphrase configured.
// kClientLink exists as a real node in the sim, not just as a number, so a
// Send to it fails only when the link was genuinely torn down - a
// nonexistent node would fail for "no route" and prove nothing.
constexpr PeerId kClientLink = 1;

struct HostFixture {
    SimNetwork net{/*seed=*/1};
    SimTransport& hostTransport = net.CreateNode(0);
    SimTransport& clientTransport = net.CreateNode(kClientLink);
    SessionHost host{hostTransport};
    std::array<std::uint8_t, Hello::kSessionTokenBytes> token = MakeToken(7);
    std::vector<std::pair<PeerId, std::string>> refusals;

    HostFixture() {
        host.SetSessionToken(token);
        host.SetRefusalCallback(
            [this](PeerId link, const std::string& reason) { refusals.emplace_back(link, reason); });
    }

    bool Feed(PeerId link, const std::vector<std::uint8_t>& packet) {
        ByteReader reader(packet.data(), packet.size());
        return host.HandleControlPacket(link, reader);
    }
};

}  // namespace

TEST_CASE("An accepted Join is answered with a SessionConfig carrying the assigned peer_id",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    PacketLog log;
    log.Attach(fixture.clientTransport);

    fixture.host.HandlePeerEvent(kClientLink, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(kClientLink, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));

    fixture.net.Advance(1);
    fixture.clientTransport.Poll(0);
    REQUIRE_FALSE(log.packets.empty());

    const std::uint16_t assigned = fixture.host.roster().Find(kClientLink)->peerId;
    REQUIRE(assigned != 0);

    SessionConfig config;
    const std::size_t configs = ForEachMessage(log, MessageType::kSessionConfig,
                                               [&](const PacketHeader&, ByteReader& value) {
                                                   REQUIRE(DecodeSessionConfig(value, config));
                                               });
    REQUIRE(configs == 1);

    // The value, not merely the arrival. A reply that turned up carrying
    // peer_id 0 would leave the client exactly as broken as sending nothing,
    // which is the whole defect this message exists to close.
    REQUIRE(config.peerId == assigned);
}

TEST_CASE("A correct Join is accepted and assigned a nonzero protocol peer_id",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(1, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));

    REQUIRE(fixture.host.roster().IsJoined(1));
    const RosterEntry* entry = fixture.host.roster().Find(1);
    REQUIRE(entry != nullptr);
    REQUIRE(entry->peerId != 0);
    REQUIRE(fixture.refusals.empty());
}

TEST_CASE("A mismatched proto_major yields a non-empty reason string and no roster slot",
          "[session][host_authority][refuse][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);

    const auto packet = BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token), /*peerId=*/0,
                                     static_cast<std::uint8_t>(kCurrentProtoMajor + 1));
    REQUIRE(fixture.Feed(1, packet));

    REQUIRE(fixture.refusals.size() == 1);
    REQUIRE(fixture.refusals[0].first == 1);
    REQUIRE_FALSE(fixture.refusals[0].second.empty());

    REQUIRE_FALSE(fixture.host.roster().IsJoined(1));
    REQUIRE(fixture.host.roster().Find(1) == nullptr);
    REQUIRE(fixture.host.roster().OccupiedCount() == 0);

    // The link really was dropped, not just forgotten - the contrast case
    // for the unknown-message-type test, where the same Send must succeed.
    const std::uint8_t payload[] = {1};
    REQUIRE_FALSE(fixture.hostTransport.Send(kClientLink, Channel::kControl, payload, sizeof(payload)));
}

TEST_CASE("A wrong session passphrase is refused with a reason and no roster slot",
          "[session][host_authority][refuse][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(1, BuildPacket(MessageType::kJoin, EncodeHelloValue(MakeToken(99)))));

    REQUIRE(fixture.refusals.size() == 1);
    REQUIRE_FALSE(fixture.refusals[0].second.empty());
    REQUIRE(fixture.host.roster().Find(1) == nullptr);
}

TEST_CASE("A proto_minor mismatch is negotiated down rather than refused",
          "[session][host_authority][fast]") {
    // Rule 3: minor mismatch operates at min(minor), only major refuses.
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);
    const auto packet = BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token), /*peerId=*/0,
                                     kCurrentProtoMajor, static_cast<std::uint8_t>(kCurrentProtoMinor + 5));
    REQUIRE(fixture.Feed(1, packet));

    REQUIRE(fixture.refusals.empty());
    REQUIRE(fixture.host.roster().IsJoined(1));
}

TEST_CASE("An unknown message type on a joined peer does not disconnect it",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(1, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    const std::uint16_t assigned = fixture.host.roster().Find(1)->peerId;

    // A type nothing in this build knows, with a body of its own. Protocol
    // rule 1: skip len bytes and continue - never disconnect.
    const auto unknown = BuildPacket(static_cast<MessageType>(0xBEEF), {1, 2, 3, 4, 5}, assigned);
    REQUIRE(fixture.Feed(1, unknown));

    REQUIRE(fixture.host.roster().IsJoined(1));
    REQUIRE(fixture.refusals.empty());
    // And the link is genuinely still usable, not merely still listed.
    const std::uint8_t payload[] = {1};
    REQUIRE(fixture.hostTransport.Send(1, Channel::kControl, payload, sizeof(payload)));
}

TEST_CASE("A Leave from a joined peer moves it to leaving and frees the slot when the link drops",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(1, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    const std::uint16_t assigned = fixture.host.roster().Find(1)->peerId;

    Leave leave;
    leave.peerId = assigned;
    leave.reason = LeaveReason::kVoluntary;
    std::vector<std::uint8_t> value(Leave::kEncodedSize);
    ByteWriter w(value.data(), value.size());
    REQUIRE(EncodeLeave(leave, w));
    value.resize(w.Position());

    REQUIRE(fixture.Feed(1, BuildPacket(MessageType::kLeave, value, assigned)));
    REQUIRE(fixture.host.roster().Find(1)->state == PeerState::kLeaving);

    fixture.host.HandlePeerEvent(1, PeerEvent::kDisconnected);
    REQUIRE(fixture.host.roster().Find(1) == nullptr);
}

TEST_CASE("A joined link speaking as someone else's peer_id is dropped, not disconnected",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(1, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    const std::uint16_t assigned = fixture.host.roster().Find(1)->peerId;

    const auto spoofed = BuildPacket(MessageType::kLeave, {0, 0, 0},
                                      static_cast<std::uint16_t>(assigned + 1));
    REQUIRE_FALSE(fixture.Feed(1, spoofed));  // Not acted on...
    REQUIRE(fixture.host.roster().IsJoined(1));  // ...and the peer is still here.
    REQUIRE(fixture.refusals.empty());
}

TEST_CASE("A handshaking link may send its Join under any peer_id",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);

    // The other half of the check above, and the reason it is a carve-out
    // rather than a flat "is this peer_id known": a joiner has not been
    // assigned an id yet, so whatever it puts in the header is arbitrary.
    // Reject those and no Join could ever arrive. 4242 rather than the
    // 0 every other Join here sends, so the clause is pinned by a value
    // that could not be mistaken for a known one.
    const auto joinAs = BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token),
                                     /*peerId=*/4242);
    REQUIRE(fixture.Feed(1, joinAs));

    REQUIRE(fixture.host.roster().IsJoined(1));
    REQUIRE(fixture.host.roster().Find(1)->peerId != 4242);  // The host assigns, not the joiner.
    REQUIRE(fixture.refusals.empty());
}

TEST_CASE("A joined link speaking as the host's reserved peer_id is dropped, not disconnected",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(1, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));

    // The reason the carve-out is correctness and not tidiness: a joined
    // link may only speak as the id it was assigned, so a client that could
    // be handed kHostPeerId could speak as the host.
    const auto spoofed = BuildPacket(MessageType::kLeave, {0, 0, 0}, jamn::core::kHostPeerId);
    REQUIRE_FALSE(fixture.Feed(1, spoofed));
    REQUIRE(fixture.host.roster().IsJoined(1));
    REQUIRE(fixture.refusals.empty());
}

TEST_CASE("The first assigned peer_id clears both reserved values",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(kClientLink, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(kClientLink, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));

    // The seed, not the wrap: reaching the wrap needs ~65k joins. Pinning
    // the seed is what stops a future edit reseeding at 1 and handing the
    // first client the host's own id.
    REQUIRE(fixture.host.roster().Find(kClientLink)->peerId == jamn::core::kHostPeerId + 1);
}

TEST_CASE("A first joiner is told about the host, which the roster walk cannot do",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    PacketLog log;
    log.Attach(fixture.clientTransport);

    fixture.host.HandlePeerEvent(kClientLink, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(kClientLink, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    fixture.net.Advance(1);
    fixture.clientTransport.Poll(0);

    // The roster is empty but for this joiner, so AnnounceArrival's loop
    // body never runs - the host's own announcement is the only PeerJoined
    // there is, and a self-announce written inside the loop would send none.
    PeerJoined announced;
    const std::size_t count = ForEachMessage(log, MessageType::kPeerJoined,
                                             [&](const PacketHeader&, ByteReader& value) {
                                                 REQUIRE(DecodePeerJoined(value, announced));
                                             });
    REQUIRE(count == 1);
    REQUIRE(announced.peerId == jamn::core::kHostPeerId);
}

TEST_CASE("A second joiner is told about the host and the peer already present",
          "[session][host_authority][fast]") {
    constexpr PeerId kSecondLink = 2;
    HostFixture fixture;
    SimTransport& secondTransport = fixture.net.CreateNode(kSecondLink);

    fixture.host.HandlePeerEvent(kClientLink, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(kClientLink, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    const std::uint16_t first = fixture.host.roster().Find(kClientLink)->peerId;

    PacketLog log;
    log.Attach(secondTransport);
    fixture.host.HandlePeerEvent(kSecondLink, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(kSecondLink, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    fixture.net.Advance(1);
    secondTransport.Poll(0);

    std::vector<std::uint16_t> announced;
    const std::size_t count = ForEachMessage(log, MessageType::kPeerJoined,
                                             [&](const PacketHeader&, ByteReader& value) {
                                                 PeerJoined joined;
                                                 REQUIRE(DecodePeerJoined(value, joined));
                                                 announced.push_back(joined.peerId);
                                             });
    REQUIRE(count == 2);
    REQUIRE(std::count(announced.begin(), announced.end(), jamn::core::kHostPeerId) == 1);
    REQUIRE(std::count(announced.begin(), announced.end(), first) == 1);
}

TEST_CASE("A connect beyond capacity is refused at the peer event, before any Join is read",
          "[session][host_authority][refuse][fast]") {
    HostFixture fixture;
    for (std::size_t i = 0; i < Roster::kMaxPeers; ++i) {
        fixture.host.HandlePeerEvent(static_cast<PeerId>(i + 1), PeerEvent::kConnected);
    }
    REQUIRE(fixture.host.roster().OccupiedCount() == Roster::kMaxPeers);

    fixture.host.HandlePeerEvent(99, PeerEvent::kConnected);
    REQUIRE(fixture.refusals.size() == 1);
    REQUIRE(fixture.refusals[0].first == 99);
    REQUIRE_FALSE(fixture.refusals[0].second.empty());
    REQUIRE(fixture.host.roster().OccupiedCount() == Roster::kMaxPeers);
}

TEST_CASE("A control packet from a link with no roster entry is dropped",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    REQUIRE_FALSE(fixture.Feed(7, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    REQUIRE(fixture.host.roster().Find(7) == nullptr);
    REQUIRE(fixture.refusals.empty());
}

TEST_CASE("A truncated or wrong-magic packet is dropped without refusing the peer",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    fixture.host.HandlePeerEvent(1, PeerEvent::kConnected);

    const std::vector<std::uint8_t> truncated = {0x4A};
    REQUIRE_FALSE(fixture.Feed(1, truncated));

    auto wrongMagic = BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token));
    wrongMagic[0] = 0x00;
    REQUIRE_FALSE(fixture.Feed(1, wrongMagic));

    REQUIRE(fixture.refusals.empty());
    REQUIRE(fixture.host.roster().Find(1) != nullptr);  // Still handshaking, not torn down.
}

TEST_CASE("EvaluateJoin decides without touching the roster", "[session][host_authority][fast]") {
    HostFixture fixture;

    PacketHeader good;
    Hello hello;
    hello.sessionToken = fixture.token;
    const JoinOutcome accepted = fixture.host.EvaluateJoin(good, hello);
    REQUIRE(accepted.accepted);
    REQUIRE(accepted.reason.empty());

    PacketHeader badMajor;
    badMajor.protoMajor = static_cast<std::uint8_t>(kCurrentProtoMajor + 1);
    const JoinOutcome refused = fixture.host.EvaluateJoin(badMajor, hello);
    REQUIRE_FALSE(refused.accepted);
    REQUIRE_FALSE(refused.reason.empty());

    REQUIRE(fixture.host.roster().OccupiedCount() == 0);
}

namespace {

// Counts the kLeave TLVs one peer actually receives. Departures are the one
// thing announced from two places - the explicit Leave and the link drop -
// so "exactly once" is a property that has to be counted, not inferred.
struct LeaveCounter {
    int count = 0;

    void Watch(SimTransport& transport) {
        transport.SetReceiveCallback([this](PeerId, Channel, ByteReader& body) {
            std::vector<std::uint8_t> bytes(body.Remaining());
            if (!bytes.empty()) REQUIRE(body.ReadBytes(bytes.data(), bytes.size()));
            ByteReader reader(bytes.data(), bytes.size());
            PacketHeader header;
            REQUIRE(DecodePacketHeader(reader, header));
            ByteReader inner(nullptr, 0);
            REQUIRE(reader.ReadSlice(inner, header.bodyLen));
            REQUIRE(ForEachTlv(inner, [this](std::uint16_t type, ByteReader&) {
                if (static_cast<MessageType>(type) == MessageType::kLeave) ++count;
            }));
        });
    }
};

constexpr PeerId kSurvivorLink = 2;

// Joins both peers and returns the first one's assigned id, with the
// survivor's counter zeroed so only the departure is measured.
std::uint16_t JoinTwo(HostFixture& fixture, SimTransport& survivor, LeaveCounter& counter) {
    fixture.host.HandlePeerEvent(kClientLink, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(kClientLink, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    fixture.host.HandlePeerEvent(kSurvivorLink, PeerEvent::kConnected);
    REQUIRE(fixture.Feed(kSurvivorLink, BuildPacket(MessageType::kJoin, EncodeHelloValue(fixture.token))));
    fixture.net.Advance(1);
    survivor.Poll(0);
    counter.count = 0;  // Anything from the join phase is not what this counts.
    return fixture.host.roster().Find(kClientLink)->peerId;
}

}  // namespace

TEST_CASE("A peer that says goodbye and then drops is announced exactly once",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    SimTransport& survivor = fixture.net.CreateNode(kSurvivorLink);
    LeaveCounter counter;
    counter.Watch(survivor);
    const std::uint16_t departing = JoinTwo(fixture, survivor, counter);

    Leave leave;
    leave.peerId = departing;
    leave.reason = LeaveReason::kVoluntary;
    std::vector<std::uint8_t> value(Leave::kEncodedSize);
    ByteWriter w(value.data(), value.size());
    REQUIRE(EncodeLeave(leave, w));
    value.resize(w.Position());

    REQUIRE(fixture.Feed(kClientLink, BuildPacket(MessageType::kLeave, value, departing)));
    // The link always drops afterwards. The kLeaving state is what stops
    // that second event announcing the same departure again.
    fixture.host.HandlePeerEvent(kClientLink, PeerEvent::kDisconnected);

    fixture.net.Advance(1);
    survivor.Poll(0);
    REQUIRE(counter.count == 1);
}

TEST_CASE("A peer that drops without saying goodbye is still announced exactly once",
          "[session][host_authority][fast]") {
    HostFixture fixture;
    SimTransport& survivor = fixture.net.CreateNode(kSurvivorLink);
    LeaveCounter counter;
    counter.Watch(survivor);
    JoinTwo(fixture, survivor, counter);

    fixture.host.HandlePeerEvent(kClientLink, PeerEvent::kDisconnected);

    fixture.net.Advance(1);
    survivor.Poll(0);
    // The other half of the pair above: skipping kJoined here would make a
    // silent drop invisible to everyone still in the room.
    REQUIRE(counter.count == 1);
}
