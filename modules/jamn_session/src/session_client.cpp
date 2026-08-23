#include "jamn_session/session_client.h"

#include <array>
#include <cstddef>

#include "control_packet.h"
#include "jamn_core/byte_writer.h"
#include "jamn_proto/leave.h"
#include "jamn_proto/message_type.h"
#include "jamn_proto/packet_header.h"
#include "jamn_proto/peer_joined.h"
#include "jamn_proto/session_config.h"
#include "jamn_proto/tlv.h"

namespace jamn::session {
namespace {

using namespace jamn::proto;

}  // namespace

void SessionClient::HandlePeerEvent(jamn::net::PeerId link, jamn::net::PeerEvent event) {
    switch (event) {
        case jamn::net::PeerEvent::kConnected:
            // A client talks to exactly one host. Remembering which link
            // that is means a stray packet from anywhere else cannot be
            // mistaken for the host's reply.
            hostLink_ = link;
            haveHostLink_ = true;
            status_ = JoinStatus{};
            SendJoin(link);
            break;

        case jamn::net::PeerEvent::kDisconnected:
            if (!haveHostLink_ || link != hostLink_) break;
            haveHostLink_ = false;

            if (status_.joined) {
                // Was in, now out: the session ended. Reported through the
                // same field as a refusal because a caller asking "why are we
                // not in the session" should not have to re-derive this from
                // a joined-once latch of its own - kSessionEnded's own note
                // covers why it must not then be rendered as a refusal. The
                // host's major is carried through rather than zeroed: it is
                // still the major we were speaking when the session ended.
                Fail(JoinFailure::kSessionEnded, status_.hostProtoMajor);
            } else if (status_.failure == JoinFailure::kNone) {
                // Dropped before any reply arrived. Do not overwrite a
                // reason already learned: a refused peer is disconnected
                // immediately after its Leave, so this event always follows
                // the one that named the cause.
                Fail(JoinFailure::kReasonUnknown, 0);
            }
            break;
    }
}

void SessionClient::SendJoin(jamn::net::PeerId link) {
    Hello hello;
    hello.sessionToken = sessionToken_;
    // buildHash stays zero: diagnostics only, never compatibility (hello.h).

    std::array<std::uint8_t, Hello::kEncodedSize> value{};
    jamn::core::ByteWriter valueWriter(value.data(), value.size());
    if (!EncodeHello(hello, valueWriter)) return;

    std::array<std::uint8_t, kControlPacketBufferBytes> packet{};
    jamn::core::ByteWriter packetWriter(packet.data(), packet.size());
    // peer_id 0, and it has to be: we have not been assigned one yet, and 0
    // is what PacketHeader means by that. The host identifies a joining peer
    // by its link, not by anything it claims in this header.
    if (!WriteOneTlvPacket(packetWriter, 0, MessageType::kJoin, value.data(),
                           static_cast<std::uint16_t>(valueWriter.Position()))) {
        return;
    }
    transport_.Send(link, jamn::net::Channel::kControl, packet.data(), packetWriter.Position());
}

void SessionClient::Fail(JoinFailure failure, std::uint8_t hostProtoMajor) {
    status_.joined = false;
    status_.failure = failure;
    status_.hostProtoMajor = hostProtoMajor;
    // Out of the session means the roster is gone too - leaving stale names
    // on screen after a disconnect would be worse than showing none.
    ForgetPeers();
    if (statusCallback_) statusCallback_(status_);
}

void SessionClient::AddPeer(std::uint16_t peerId, std::uint8_t negotiatedMinor) {
    // Never ourselves, and never a duplicate: the host sends one PeerJoined
    // per existing peer when we join and one per arrival afterwards, so a
    // reconnect or a replayed announcement must not consume a second slot.
    if (peerId == 0 || peerId == status_.peerId) return;
    const bool isHost = peerId == jamn::core::kHostPeerId;
    for (RemotePeer& peer : peers_) {
        if (peer.present && peer.peerId == peerId) {
            peer.negotiatedMinor = negotiatedMinor;
            // Set here too, not only on first insert: a repeated
            // announcement takes this branch, and leaving the flag alone
            // here would be correct only by accident of it never changing.
            peer.isHost = isHost;
            return;
        }
    }
    for (RemotePeer& peer : peers_) {
        if (peer.present) continue;
        peer = RemotePeer{peerId, negotiatedMinor, true, isHost};
        return;
    }
    // Full. Dropped rather than grown: kMaxPeers is the session limit the
    // host enforces too, so this cannot happen without the host being wrong.
}

void SessionClient::RemovePeer(std::uint16_t peerId) {
    for (RemotePeer& peer : peers_) {
        if (peer.present && peer.peerId == peerId) peer = RemotePeer{};
    }
}

void SessionClient::ForgetPeers() {
    for (RemotePeer& peer : peers_) peer = RemotePeer{};
}

std::size_t SessionClient::PeerCount() const {
    std::size_t count = 0;
    for (const RemotePeer& peer : peers_) {
        if (peer.present) ++count;
    }
    return count;
}

bool SessionClient::HandleControlPacket(jamn::net::PeerId link, jamn::core::ByteReader& packet) {
    PacketHeader header;
    jamn::core::ByteReader body(nullptr, 0);
    if (!DecodePacketHeader(packet, header)) return false;
    if (header.magic != kMagic) return false;
    if (!packet.ReadSlice(body, header.bodyLen)) return false;
    if (haveHostLink_ && link != hostLink_) return false;

    // **protoMajor is deliberately not checked here.** A mismatched host is
    // exactly the case this class has to report, and rule 4 guarantees the
    // header is still readable when it happens - rejecting the packet on
    // that field would throw away the only evidence of why we were refused.

    // Decided in the visitor, acted on after it returns - the same deferral
    // SessionHost uses, and for the same reason: reporting upward runs a
    // caller's callback, which must not happen while the TLV loop is still
    // walking the body.
    bool accepted = false;
    std::uint16_t assignedPeerId = 0;
    std::uint8_t assignedMinor = 0;
    bool refused = false;

    const bool wellFormed = ForEachTlv(body, [&](std::uint16_t type, jamn::core::ByteReader& value) {
        switch (static_cast<MessageType>(type)) {
            case MessageType::kSessionConfig: {
                SessionConfig config;
                if (!DecodeSessionConfig(value, config)) return;
                accepted = true;
                assignedPeerId = config.peerId;
                assignedMinor = config.negotiatedMinor;
                break;
            }

            case MessageType::kLeave: {
                Leave leave;
                if (!DecodeLeave(value, leave)) return;
                // A Leave means two entirely different things depending on
                // who it names, and getting this wrong would make somebody
                // else's departure look like our own eviction. Once joined,
                // only our own id is about us; the host broadcasts everyone
                // else's departures on this same message.
                if (status_.joined && leave.peerId != status_.peerId) {
                    RemovePeer(leave.peerId);
                    return;
                }
                refused = true;
                break;
            }

            case MessageType::kPeerJoined: {
                PeerJoined joined;
                if (!DecodePeerJoined(value, joined)) return;
                AddPeer(joined.peerId, joined.negotiatedMinor);
                break;
            }

            default:
                // Rule 1: an unknown message type is skipped and the link
                // stays up. ForEachTlv has already advanced past the value,
                // so doing nothing here *is* the skip. This is the one
                // branch that must never grow a disconnect.
                break;
        }
    });

    if (refused) {
        // The reason text never travels - no message type carries a string -
        // so the header is the only thing that can say why. A differing
        // major is the one cause nameable from it; everything else is
        // indistinguishable and must be reported as such.
        Fail(header.protoMajor != kCurrentProtoMajor ? JoinFailure::kVersionMismatch
                                                     : JoinFailure::kReasonUnknown,
             header.protoMajor);
        return true;
    }

    if (accepted) {
        status_.joined = true;
        status_.peerId = assignedPeerId;
        status_.negotiatedMinor = assignedMinor;
        status_.failure = JoinFailure::kNone;
        status_.hostProtoMajor = header.protoMajor;
        if (statusCallback_) statusCallback_(status_);
    }

    return wellFormed;
}

}  // namespace jamn::session
