#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "jamn_core/byte_reader.h"
#include "jamn_core/session_limits.h"
#include "jamn_net/transport.h"
#include "jamn_proto/hello.h"

namespace jamn::session {

// Why this client is not in the session. Two distinctions matter here.
// kVersionMismatch against kReasonUnknown: one was told to us, the other was
// only inferred. And kSessionEnded against both of them: it is not a failure
// to join at all, and rendering it as one would warn about an ordinary
// ending.
enum class JoinFailure : std::uint8_t {
    kNone = 0,

    // The host's proto_major differs from ours. Read off the packet header
    // of whatever it sent, never from a reason string - no message type
    // carries one, and docs/PROTOCOL.md rule 4 fixes the header's layout
    // across majors precisely so it stays readable when nothing else is.
    kVersionMismatch = 1,

    // Refused or dropped with no cause reaching us. A full roster, a wrong
    // passphrase, and a Leave that never arrived at all are
    // indistinguishable here - so this must never be reported as if it were
    // a version mismatch. Saying "the host refused, and did not say why" is
    // worse to read and better than being confidently wrong.
    kReasonUnknown = 2,

    // We were in, and now we are not: the host's link dropped after a
    // successful join. Not a refusal - the join worked, the session is over.
    // Callers must render it as an ordinary status line, never as the
    // refusal dialog kVersionMismatch and kReasonUnknown earn, and anything
    // reporting on a run must not call this a handshake that never
    // completed. Kept in this enum rather than as a separate flag so that
    // "why are we not in the session" has exactly one answer to read.
    kSessionEnded = 3,
};

// What this client knows about its own membership.
struct JoinStatus {
    bool joined = false;

    // Assigned by the host; 0 until it is, which is also PacketHeader's own
    // default for "no id". **This is the value that must reach
    // PeerRuntime::SetLocalPeerId.** Every PacketHeader this peer sends
    // afterwards carries it, and the host drops control packets whose
    // header peer_id does not match what it assigned.
    std::uint16_t peerId = 0;
    std::uint8_t negotiatedMinor = 0;

    JoinFailure failure = JoinFailure::kNone;
    // Only meaningful when failure is kVersionMismatch.
    std::uint8_t hostProtoMajor = 0;
};

// One other peer in the session, as this client knows it. Learned only from
// PeerJoined - the host never forwards a Hello, so nothing here is drawn
// from what the peer itself claimed.
struct RemotePeer {
    std::uint16_t peerId = 0;
    std::uint8_t negotiatedMinor = 0;
    bool present = false;
    // Derived here rather than plumbed down from the app, so jamn_ui and
    // jamn_app never need to know the reserved number - the flag is the
    // only way jamn_ui, which has no jamn_core edge, can ever label the row.
    bool isHost = false;
};

// Client-side half of the join handshake, and the mirror of SessionHost:
// JUCE-free, transport-agnostic, acting on an ITransport it never
// constructs, so the same object is driven by SimTransport in tests and
// EnetTransport in a real session.
//
// Like SessionHost, this does **not** install itself as the transport's
// callback. It exposes HandlePeerEvent/HandleControlPacket for whoever owns
// the poll loop to call, so the peer runtime stays the single owner of the
// transport's callbacks rather than fighting this class for them.
//
// Threading: same thread as the poll loop, per ITransport::Poll's contract.
class SessionClient {
public:
    explicit SessionClient(jamn::net::ITransport& transport) : transport_(transport) {}

    // The passphrase sent in Hello::sessionToken. Left all-zero, it matches
    // only a host that is itself unconfigured - see SessionHost's own note
    // that an unconfigured host is not an open one.
    void SetSessionToken(const std::array<std::uint8_t, jamn::proto::Hello::kSessionTokenBytes>& token) {
        sessionToken_ = token;
    }

    // Fired whenever membership changes: joined, refused, or dropped. Off
    // the audio thread, on the poll-loop thread.
    using StatusCallback = std::function<void(const JoinStatus& status)>;
    void SetStatusCallback(StatusCallback callback) { statusCallback_ = std::move(callback); }

    // Feed these from the transport's callbacks.
    void HandlePeerEvent(jamn::net::PeerId link, jamn::net::PeerEvent event);

    // Decodes one control-channel packet and acts on the messages in it.
    // Same contract as SessionHost's: a false return means a packet this
    // client would not act on at all, and is **never** grounds for
    // disconnecting - protocol rule 1 forbids that, and an unknown message
    // type does not even produce one.
    bool HandleControlPacket(jamn::net::PeerId link, jamn::core::ByteReader& packet);

    const JoinStatus& status() const { return status_; }

    // The other peers, by slot. Fixed capacity and allocation-free, the same
    // discipline Roster holds - this is what T6.2b's roster widget renders.
    // Excludes this client itself: its own id is status().peerId.
    const std::array<RemotePeer, jamn::core::kMaxPeers>& peers() const { return peers_; }
    std::size_t PeerCount() const;

private:
    void SendJoin(jamn::net::PeerId link);
    void Fail(JoinFailure failure, std::uint8_t hostProtoMajor);
    void AddPeer(std::uint16_t peerId, std::uint8_t negotiatedMinor);
    void RemovePeer(std::uint16_t peerId);
    void ForgetPeers();

    jamn::net::ITransport& transport_;
    std::array<std::uint8_t, jamn::proto::Hello::kSessionTokenBytes> sessionToken_{};
    JoinStatus status_;
    std::array<RemotePeer, jamn::core::kMaxPeers> peers_{};
    StatusCallback statusCallback_;
    jamn::net::PeerId hostLink_ = 0;
    bool haveHostLink_ = false;
};

}  // namespace jamn::session
