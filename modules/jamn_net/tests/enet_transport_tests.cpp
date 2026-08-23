// Real sockets, not a simulation: every case here binds a UDP port on
// 127.0.0.1 and runs ENet's actual handshake. That is why these carry the
// `net` label and not `fast` - the fast list must be identical under
// core-only (where ENet is never fetched) and the full build, and both gate
// scripts prove that by running -L fast twice.
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

#include "jamn_net/enet_transport.h"

using namespace jamn::net;

namespace {

struct Received {
    PeerId from;
    Channel channel;
    std::vector<std::uint8_t> body;
};

// Ports are per-case so two cases in one binary can never collide, and so a
// re-run does not depend on the previous run's socket having gone away.
constexpr std::uint16_t kPortExchange = 47901;
constexpr std::uint16_t kPortOversized = 47902;
constexpr std::uint16_t kPortDisconnect = 47903;
constexpr std::uint16_t kPortDisconnectDrains = 47904;
constexpr std::uint16_t kPortRecycle = 47905;
constexpr std::uint16_t kPortFlush = 47906;

// Polls both ends until predicate holds or the deadline passes. Wall-clock
// bounded rather than iteration-bounded: this is a real network, so "how
// many polls" is not a meaningful unit, and a hung handshake must fail the
// test rather than spin forever.
template <typename Predicate>
bool PumpUntil(EnetTransport& a, EnetTransport& b, Predicate predicate, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        a.Poll(0);
        b.Poll(0);
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// Polls a single transport until predicate holds or the deadline passes -
// PumpUntil's one-sided counterpart, needed to prove a packet is still
// sitting in the *sender's* outgoing queue rather than merely unobserved:
// polling the sender too would flush it via enet_host_service and hide
// exactly the asymmetry Flush() exists to close.
template <typename Predicate>
bool PumpOnlyUntil(EnetTransport& receiver, Predicate predicate, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        receiver.Poll(0);
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// A connected host/client pair on 127.0.0.1, with each side's PeerId for
// the other resolved from the kConnected peer event.
struct ConnectedPair {
    EnetTransport host;
    EnetTransport client;
    PeerId hostsIdForClient = 0;
    PeerId clientsIdForHost = 0;
    bool hostSawConnect = false;
    bool clientSawConnect = false;
};

bool EstablishPair(ConnectedPair& pair, std::uint16_t port) {
    if (!pair.host.Listen(port, /*maxPeers=*/4)) return false;

    pair.host.SetPeerEventCallback([&pair](PeerId peer, PeerEvent event) {
        if (event == PeerEvent::kConnected) {
            pair.hostsIdForClient = peer;
            pair.hostSawConnect = true;
        }
    });
    pair.client.SetPeerEventCallback([&pair](PeerId peer, PeerEvent event) {
        if (event == PeerEvent::kConnected) {
            pair.clientsIdForHost = peer;
            pair.clientSawConnect = true;
        }
    });

    if (!pair.client.Connect("127.0.0.1", port)) return false;
    return PumpUntil(pair.host, pair.client, [&pair] { return pair.hostSawConnect && pair.clientSawConnect; });
}

}  // namespace

TEST_CASE("Two EnetTransports on 127.0.0.1 exchange a packet on every channel", "[net][enet_transport]") {
    ConnectedPair pair;
    REQUIRE(EstablishPair(pair, kPortExchange));

    std::vector<Received> atHost;
    pair.host.SetReceiveCallback([&atHost](PeerId from, Channel channel, jamn::core::ByteReader& body) {
        std::vector<std::uint8_t> bytes(body.Remaining());
        body.ReadBytes(bytes.data(), bytes.size());
        atHost.push_back({from, channel, std::move(bytes)});
    });

    const std::uint8_t control[] = {0xC0, 0x01};
    const std::uint8_t realtime[] = {0x27, 0x02};

    const std::uint8_t bulk[] = {0xB0, 0x03};
    REQUIRE(pair.client.Send(pair.clientsIdForHost, Channel::kControl, control, sizeof(control)));
    REQUIRE(pair.client.Send(pair.clientsIdForHost, Channel::kRealtime, realtime, sizeof(realtime)));
    REQUIRE(pair.client.Send(pair.clientsIdForHost, Channel::kBulk, bulk, sizeof(bulk)));

    REQUIRE(PumpUntil(pair.host, pair.client, [&atHost] { return atHost.size() >= 3; }));

    bool sawControl = false;
    bool sawRealtime = false;
    bool sawBulk = false;
    for (const Received& packet : atHost) {
        REQUIRE(packet.from == pair.hostsIdForClient);
        if (packet.channel == Channel::kControl) {
            sawControl = true;
            REQUIRE(packet.body == std::vector<std::uint8_t>{control[0], control[1]});
        } else if (packet.channel == Channel::kRealtime) {
            sawRealtime = true;
        } else if (packet.channel == Channel::kBulk) {
            sawBulk = true;
            REQUIRE(packet.body == std::vector<std::uint8_t>{bulk[0], bulk[1]});
        }
    }
    REQUIRE(sawControl);
    REQUIRE(sawRealtime);
    REQUIRE(sawBulk);
}

TEST_CASE("Send only queues - a packet does not reach the wire until Flush", "[net][enet_transport]") {
    // The regression PeerRuntime::Service's transport_.Flush() call exists to
    // prevent: enet_peer_send appends to ENet's outgoing command list, and
    // enet_host_service only drains that list from inside Poll. Without an
    // explicit Flush, a packet sent this Service call does not leave until
    // the *next* one - a whole poll period late, and silently so, since
    // nothing here returns an error.
    ConnectedPair pair;
    REQUIRE(EstablishPair(pair, kPortFlush));

    std::vector<Received> atHost;
    pair.host.SetReceiveCallback([&atHost](PeerId from, Channel channel, jamn::core::ByteReader& body) {
        std::vector<std::uint8_t> bytes(body.Remaining());
        body.ReadBytes(bytes.data(), bytes.size());
        atHost.push_back({from, channel, std::move(bytes)});
    });

    const std::uint8_t payload[] = {0x42};
    // kRealtime specifically: kControl/kBulk are reliable and can retransmit
    // from inside the receiver's own Poll on a timer, which would confound
    // the negative assertion below with a path that has nothing to do with
    // Flush.
    REQUIRE(pair.client.Send(pair.clientsIdForHost, Channel::kRealtime, payload, sizeof(payload)));

    // Nothing runs on the client between Send and here, so the packet is
    // still sitting in ENet's outgoing queue - polling only the host proves
    // it never arrived unflushed. 150ms is generous for loopback UDP and far
    // below PumpUntil's 5s default; a negative assertion should not pay for
    // that.
    REQUIRE_FALSE(PumpOnlyUntil(pair.host, [&atHost] { return !atHost.empty(); }, 150));

    pair.client.Flush();
    REQUIRE(PumpOnlyUntil(pair.host, [&atHost] { return !atHost.empty(); }, 5000));
    REQUIRE(atHost.size() == 1);
    REQUIRE(atHost[0].body == std::vector<std::uint8_t>{payload[0]});
}

TEST_CASE("An oversized kRealtime Send is refused rather than handed to ENet", "[net][enet_transport]") {
    ConnectedPair pair;
    REQUIRE(EstablishPair(pair, kPortOversized));

    const std::size_t limit = pair.client.MaxRealtimePayloadFor(pair.clientsIdForHost);
    INFO("negotiated realtime payload limit: " << limit);
    REQUIRE(limit > 0);

    // Exactly at the limit is fine; one byte over is refused. If it were
    // handed to ENet instead, the UNSEQUENCED flag alone would not keep it
    // unreliable - it would be silently promoted to a reliable, ordered,
    // retransmitted fragmented send, with no error anywhere.
    std::vector<std::uint8_t> atLimit(limit, 0xAA);
    std::vector<std::uint8_t> overLimit(limit + 1, 0xAA);
    REQUIRE(pair.client.Send(pair.clientsIdForHost, Channel::kRealtime, atLimit.data(), atLimit.size()));
    REQUIRE_FALSE(pair.client.Send(pair.clientsIdForHost, Channel::kRealtime, overLimit.data(), overLimit.size()));

    // The same oversized payload on a reliable channel is accepted -
    // fragmenting is what kBulk is for, so the refusal above is specific to
    // the realtime channel's contract, not a blanket size cap.
    REQUIRE(pair.client.Send(pair.clientsIdForHost, Channel::kBulk, overLimit.data(), overLimit.size()));
}

TEST_CASE("Send and MaxRealtimePayloadFor refuse an unknown peer instead of crashing",
          "[net][enet_transport]") {
    EnetTransport transport;
    const std::uint8_t payload[] = {1};
    REQUIRE_FALSE(transport.Send(0, Channel::kControl, payload, sizeof(payload)));
    REQUIRE(transport.MaxRealtimePayloadFor(0) == 0);
    REQUIRE_FALSE(transport.IsOpen());
    transport.Disconnect(0);  // No-op, not a crash.
    transport.Poll(0);        // Likewise with no host.
}

TEST_CASE("A packet sent immediately before Disconnect still arrives", "[net][enet_transport]") {
    // The regression that matters most in this file, and the only place it
    // is visible. SessionHost::Refuse queues a Leave naming why a peer was
    // refused and then disconnects it on the very next line; ENet's plain
    // enet_peer_disconnect begins with enet_peer_reset_queues, which frees
    // that Leave before it is ever sent. The symptom was a version-mismatch
    // refusal arriving as "the host did not say why" - correct code at both
    // ends, one destroyed packet in between.
    //
    // Invisible to every `fast` test by construction: SimTransport has no
    // queue-reset semantics and delivers the packet, so the suite was green
    // the whole time. That is why this case has to bind a real socket.
    ConnectedPair pair;
    REQUIRE(EstablishPair(pair, kPortDisconnectDrains));

    std::vector<Received> atClient;
    pair.client.SetReceiveCallback([&atClient](PeerId from, Channel channel, jamn::core::ByteReader& body) {
        std::vector<std::uint8_t> bytes(body.Remaining());
        body.ReadBytes(bytes.data(), bytes.size());
        atClient.push_back({from, channel, std::move(bytes)});
    });

    bool clientSawDisconnect = false;
    pair.client.SetPeerEventCallback([&](PeerId peer, PeerEvent event) {
        if (event == PeerEvent::kDisconnected && peer == pair.clientsIdForHost) clientSawDisconnect = true;
    });

    // Send then hang up, with nothing in between - Refuse's exact shape.
    const std::uint8_t farewell[] = {0x1E, 0xAF};
    REQUIRE(pair.host.Send(pair.hostsIdForClient, Channel::kControl, farewell, sizeof(farewell)));
    pair.host.Disconnect(pair.hostsIdForClient);

    // Both, and in this order: the packet must arrive, and the link must
    // still go down afterwards rather than being held open by the drain.
    REQUIRE(PumpUntil(pair.host, pair.client, [&atClient] { return !atClient.empty(); }));
    REQUIRE(atClient.front().channel == Channel::kControl);
    REQUIRE(atClient.front().body == std::vector<std::uint8_t>{farewell[0], farewell[1]});
    REQUIRE(PumpUntil(pair.host, pair.client, [&] { return clientSawDisconnect; }));
}

TEST_CASE("Disconnect is reported to both ends as a kDisconnected peer event", "[net][enet_transport]") {
    ConnectedPair pair;
    REQUIRE(EstablishPair(pair, kPortDisconnect));

    bool hostSawDisconnect = false;
    bool clientSawDisconnect = false;
    pair.host.SetPeerEventCallback([&](PeerId peer, PeerEvent event) {
        if (event == PeerEvent::kDisconnected && peer == pair.hostsIdForClient) hostSawDisconnect = true;
    });
    pair.client.SetPeerEventCallback([&](PeerId peer, PeerEvent event) {
        if (event == PeerEvent::kDisconnected && peer == pair.clientsIdForHost) clientSawDisconnect = true;
    });

    pair.client.Disconnect(pair.clientsIdForHost);
    REQUIRE(PumpUntil(pair.host, pair.client, [&] { return hostSawDisconnect && clientSawDisconnect; }));

    const std::uint8_t payload[] = {1};
    REQUIRE_FALSE(pair.client.Send(pair.clientsIdForHost, Channel::kControl, payload, sizeof(payload)));
}

TEST_CASE("ENet hands a departed peer's link id to the next joiner", "[net][enet_transport]") {
    // A link id is not unique for a host's lifetime, and every receiver-side
    // per-link table has to be written knowing it. IdOf derives the id as the
    // peer's slot index in host->peers, and ENet re-claims a disconnected
    // slot, so the second joiner is handed the first one's id. Asserted over
    // a real handshake rather than read off IdOf, because it is the premise
    // the dedupe ring's release-on-disconnect rests on.
    EnetTransport host;
    REQUIRE(host.Listen(kPortRecycle, /*maxPeers=*/4));

    std::vector<std::pair<PeerId, PeerEvent>> atHost;
    host.SetPeerEventCallback([&atHost](PeerId peer, PeerEvent event) { atHost.push_back({peer, event}); });

    EnetTransport first;
    PeerId firstsIdForHost = 0;
    bool firstConnected = false;
    first.SetPeerEventCallback([&](PeerId peer, PeerEvent event) {
        if (event == PeerEvent::kConnected) {
            firstsIdForHost = peer;
            firstConnected = true;
        }
    });
    REQUIRE(first.Connect("127.0.0.1", kPortRecycle));
    REQUIRE(PumpUntil(host, first, [&] { return firstConnected && !atHost.empty(); }));
    const PeerId firstLinkId = atHost.front().first;

    first.Disconnect(firstsIdForHost);
    REQUIRE(PumpUntil(host, first, [&] {
        return atHost.size() >= 2 && atHost.back().second == PeerEvent::kDisconnected;
    }));
    REQUIRE(atHost.back().first == firstLinkId);

    // A genuinely different transport, so nothing but ENet's own slot reuse
    // can make the two ids match.
    EnetTransport second;
    REQUIRE(second.Connect("127.0.0.1", kPortRecycle));
    REQUIRE(PumpUntil(host, second, [&] {
        return atHost.size() >= 3 && atHost.back().second == PeerEvent::kConnected;
    }));

    REQUIRE(atHost.back().first == firstLinkId);
}
