#include "jamn_session/session_host.h"

#include <array>
#include <cstddef>

#include "control_packet.h"
#include "jamn_core/byte_writer.h"
#include "jamn_proto/join_auth.h"
#include "jamn_proto/message_type.h"
#include "jamn_proto/negotiation.h"
#include "jamn_proto/packet.h"
#include "jamn_proto/peer_joined.h"
#include "jamn_proto/session_config.h"
#include "jamn_proto/tlv.h"

namespace jamn::session {
namespace {

using namespace jamn::proto;

}  // namespace

std::uint16_t SessionHost::NextPeerId() {
    const std::uint16_t assigned = nextPeerId_;
    // Wrap past both reserved values rather than to 0 or to the host's own,
    // for the reasons the header gives.
    nextPeerId_ = (nextPeerId_ == 0xFFFF) ? static_cast<std::uint16_t>(jamn::core::kHostPeerId + 1)
                                          : static_cast<std::uint16_t>(nextPeerId_ + 1);
    return assigned;
}

void SessionHost::HandlePeerEvent(jamn::net::PeerId link, jamn::net::PeerEvent event) {
    switch (event) {
        case jamn::net::PeerEvent::kConnected:
            if (!roster_.OnLinkUp(link)) {
                // Full. Refused before any Join is even read - the roster
                // never overflows, and the refusal is a capacity decision
                // rather than anything the joining peer did wrong.
                Refuse(link, "Session is full");
            }
            break;

        case jamn::net::PeerEvent::kDisconnected: {
            // The peer_id must be read before the slot is freed - afterwards
            // there is nothing left to name in the announcement.
            const RosterEntry* entry = roster_.Find(link);
            // kLeaving already announced itself when its Leave arrived, so
            // only kJoined still owes the session a departure. This is what
            // stops a peer that said goodbye being announced twice.
            const bool owesAnnouncement = entry != nullptr && entry->state == PeerState::kJoined;
            const std::uint16_t departingPeerId = entry != nullptr ? entry->peerId : 0;

            // Frees the slot whatever state it held, including
            // mid-handshake: no half-joined entry survives a dropped link.
            roster_.OnLinkDown(link);

            // After the slot is freed, so the walk cannot reach the peer
            // that just left. A link that drops without a Leave is the
            // timed-out case, not a voluntary one.
            if (owesAnnouncement) {
                AnnounceDeparture(link, departingPeerId, LeaveReason::kTimedOut);
            }
            break;
        }
    }
}

JoinOutcome SessionHost::EvaluateJoin(const PacketHeader& header, const Hello& hello) const {
    JoinOutcome outcome;

    const NegotiationResult negotiation = NegotiateVersion(header.protoMajor, header.protoMinor);
    if (!negotiation.accepted) {
        outcome.reason = negotiation.reason;
        return outcome;
    }

    // Constant time, so how many leading bytes matched never leaks through
    // how long this took.
    if (!ConstantTimeEquals(hello.sessionToken.data(), sessionToken_.data(), sessionToken_.size())) {
        outcome.reason = "Wrong session passphrase";
        return outcome;
    }

    outcome.accepted = true;
    outcome.negotiatedMinor = negotiation.negotiatedMinor;
    return outcome;
}

void SessionHost::SendLeave(jamn::net::PeerId link, std::uint16_t peerId, LeaveReason reason) {
    Leave leave;
    leave.peerId = peerId;
    leave.reason = reason;

    std::array<std::uint8_t, Leave::kEncodedSize> value{};
    jamn::core::ByteWriter valueWriter(value.data(), value.size());
    if (!EncodeLeave(leave, valueWriter)) return;

    std::array<std::uint8_t, kControlPacketBufferBytes> packet{};
    jamn::core::ByteWriter packetWriter(packet.data(), packet.size());
    if (!WriteOneTlvPacket(packetWriter, peerId, MessageType::kLeave, value.data(),
                            static_cast<std::uint16_t>(valueWriter.Position()))) {
        return;
    }
    transport_.Send(link, jamn::net::Channel::kControl, packet.data(), packetWriter.Position());
}

void SessionHost::SendSessionConfig(jamn::net::PeerId link, std::uint16_t peerId,
                                    std::uint8_t negotiatedMinor) {
    SessionConfig config;
    config.peerId = peerId;
    config.negotiatedMinor = negotiatedMinor;
    // syncMode stays 0 - reserved and inert, per session_config.h.

    std::array<std::uint8_t, SessionConfig::kEncodedSize> value{};
    jamn::core::ByteWriter valueWriter(value.data(), value.size());
    if (!EncodeSessionConfig(config, valueWriter)) return;

    // 4 value + 8 header + 4 TLV = 16, well inside kControlPacketBufferBytes.
    std::array<std::uint8_t, kControlPacketBufferBytes> packet{};
    jamn::core::ByteWriter packetWriter(packet.data(), packet.size());
    // The header names the peer this message is *about*, the same reading
    // SendLeave uses - here that is the joiner being told its own id.
    if (!WriteOneTlvPacket(packetWriter, peerId, MessageType::kSessionConfig, value.data(),
                            static_cast<std::uint16_t>(valueWriter.Position()))) {
        return;
    }
    transport_.Send(link, jamn::net::Channel::kControl, packet.data(), packetWriter.Position());
}

void SessionHost::SendPeerJoined(jamn::net::PeerId link, std::uint16_t peerId,
                                 std::uint8_t negotiatedMinor) {
    // Only what this host assigned. Nothing from the joiner's Hello may ever
    // appear here - it carries the session passphrase (peer_joined.h).
    PeerJoined joined;
    joined.peerId = peerId;
    joined.negotiatedMinor = negotiatedMinor;

    std::array<std::uint8_t, PeerJoined::kEncodedSize> value{};
    jamn::core::ByteWriter valueWriter(value.data(), value.size());
    if (!EncodePeerJoined(joined, valueWriter)) return;

    std::array<std::uint8_t, kControlPacketBufferBytes> packet{};
    jamn::core::ByteWriter packetWriter(packet.data(), packet.size());
    // The header names the peer this message is *about*, not the one it is
    // addressed to - the same reading SendSessionConfig and SendLeave use.
    // Stated because the two differ here and nowhere else: a catch-up
    // announcement goes to `link` while carrying somebody else's peer_id.
    // Only a *joined* peer's own traffic is identity-checked against the
    // header (HandleControlPacket below), and that is inbound, so this
    // never collides with it.
    if (!WriteOneTlvPacket(packetWriter, peerId, MessageType::kPeerJoined, value.data(),
                            static_cast<std::uint16_t>(valueWriter.Position()))) {
        return;
    }
    transport_.Send(link, jamn::net::Channel::kControl, packet.data(), packetWriter.Position());
}

void SessionHost::AnnounceArrival(jamn::net::PeerId link, std::uint16_t peerId,
                                  std::uint8_t negotiatedMinor) {
    // The host has no roster entry of its own - the roster is keyed by
    // transport link, and a host has no link to itself - so its own arrival
    // is the one announcement the loop below can never make. Above the loop
    // rather than inside it because the loop body does not execute at all
    // for the first joiner, which is precisely the case that would
    // otherwise leave a client unable to name the host it is joined to.
    //
    // negotiatedMinor, not this host's own minor: it is what this host and
    // *this* client agreed on, so the row a client draws reports a version
    // it actually speaks.
    SendPeerJoined(link, jamn::core::kHostPeerId, negotiatedMinor);

    for (const RosterEntry& entry : roster_.entries()) {
        if (entry.state != PeerState::kJoined) continue;
        if (entry.link == link) continue;  // Never tell a peer about itself.
        SendPeerJoined(entry.link, peerId, negotiatedMinor);
        SendPeerJoined(link, entry.peerId, entry.negotiatedMinor);
    }
}

void SessionHost::AnnounceDeparture(jamn::net::PeerId link, std::uint16_t peerId,
                                    LeaveReason reason) {
    for (const RosterEntry& entry : roster_.entries()) {
        if (entry.state != PeerState::kJoined) continue;
        if (entry.link == link) continue;
        SendLeave(entry.link, peerId, reason);
    }
}

void SessionHost::Refuse(jamn::net::PeerId link, const std::string& reason) {
    if (refusalCallback_) refusalCallback_(link, reason);

    // Best-effort: tells the peer it was refused rather than leaving it to
    // infer a refusal from a link that simply went quiet. The reason *text*
    // does not travel - no message type carries a string today, and
    // inventing one is a protocol decision, not this task's. A peer whose
    // proto_major we just rejected may not parse this at all; the header
    // framing is fixed by rule 4, so it costs nothing to try.
    const RosterEntry* entry = roster_.Find(link);
    SendLeave(link, entry != nullptr ? entry->peerId : 0, LeaveReason::kKicked);

    roster_.OnLinkDown(link);
    transport_.Disconnect(link);
}

bool SessionHost::HandleControlPacket(jamn::net::PeerId link, jamn::core::ByteReader& packet) {
    PacketHeader header;
    const RosterEntry* entry = nullptr;
    bool joined = false;

    // DecodePacketAuthenticated runs this the instant the header decodes and
    // before the body is sliced off, so nothing below it can see a packet
    // this rejects - the ordering docs/PROTOCOL.md's join-authentication
    // section describes. It is more than the parameter name "is this peer
    // known" suggests, which is why it is named and hoisted rather than
    // written inline: it also carries the magic check, because a framing
    // check has to precede the slice too and the header is not in hand any
    // earlier.
    const auto acceptHeader = [&](std::uint16_t peerId) {
        if (header.magic != kMagic) return false;

        entry = roster_.Find(link);
        if (entry == nullptr) return false;  // No link state at all - nothing to act on.

        joined = entry->state == PeerState::kJoined || entry->state == PeerState::kLeaving;
        // A joined link may only speak as the peer_id it was assigned. A
        // handshaking one may speak as any id, because it has not been
        // assigned one yet - a flat "is this id known" would reject every
        // Join and nobody could ever join. Dropped, never disconnected -
        // rule 1 is about unknown *types*, but the same reasoning applies: a
        // stale packet in flight across a rejoin is not misbehaviour worth
        // tearing a link down for.
        return !joined || peerId == entry->peerId;
    };

    // Refusals are decided inside the visitor but acted on afterward:
    // Refuse() frees the roster slot and disconnects, and doing that while
    // ForEachTlv is still walking the body would leave the loop reading
    // against state it had already invalidated.
    bool refuse = false;
    std::string refusalReason;
    bool joinAccepted = false;
    std::uint16_t assignedPeerId = 0;
    std::uint8_t negotiatedMinor = 0;
    bool leaveSeen = false;
    std::uint16_t leavingPeerId = 0;

    const bool wellFormed = DecodePacketAuthenticated(
        packet, header, acceptHeader, [&](std::uint16_t type, jamn::core::ByteReader& value) {
            switch (static_cast<MessageType>(type)) {
                case MessageType::kJoin: {
                    if (entry->state != PeerState::kHandshaking) return;  // Replayed Join - ignore.
                    Hello hello;
                    if (!DecodeHello(value, hello)) {
                        refuse = true;
                        refusalReason = "Malformed join message";
                        return;
                    }
                    const JoinOutcome outcome = EvaluateJoin(header, hello);
                    if (!outcome.accepted) {
                        refuse = true;
                        refusalReason = outcome.reason;
                        return;
                    }
                    joinAccepted = true;
                    assignedPeerId = NextPeerId();
                    negotiatedMinor = outcome.negotiatedMinor;
                    break;
                }

                case MessageType::kLeave: {
                    if (!joined) return;
                    Leave leave;
                    if (!DecodeLeave(value, leave)) return;
                    roster_.MarkLeaving(link);
                    // Announced after the loop, like the refusal above: the
                    // walk it does must not run while this one is still in
                    // progress.
                    leaveSeen = true;
                    leavingPeerId = entry->peerId;
                    break;
                }

                default:
                    // Rule 1: an unknown message type is skipped and the peer
                    // stays connected. ForEachTlv has already advanced past
                    // the value, so doing nothing here *is* the skip. This is
                    // the one branch that must never grow a disconnect.
                    break;
            }
        });

    if (refuse) {
        Refuse(link, refusalReason);
        return true;  // Acted on, even though the peer is now gone.
    }

    if (leaveSeen) {
        // Announced here rather than waiting for the link to drop: the point
        // of an explicit Leave is that the session learns immediately
        // instead of seconds later via transport detection (leave.h).
        AnnounceDeparture(link, leavingPeerId, LeaveReason::kVoluntary);
    }

    if (joinAccepted) {
        roster_.MarkJoined(link, assignedPeerId, negotiatedMinor);
        // Before the callback, not after: this reply is what makes the peer
        // able to speak on the control channel at all, so it must not queue
        // behind whatever the callback decides to send.
        SendSessionConfig(link, assignedPeerId, negotiatedMinor);
        // After MarkJoined and after the reply: the newcomer must already be
        // in the roster to be skipped by link, and must know its own id
        // before it is told anyone else's.
        AnnounceArrival(link, assignedPeerId, negotiatedMinor);
        if (joinCallback_) joinCallback_(link, assignedPeerId);
    }

    return wellFormed;
}

}  // namespace jamn::session
