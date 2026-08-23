#pragma once

#include <cstddef>
#include <cstdint>

namespace jamn::core {

// How many peers can be live at once - the bound every fixed-capacity
// per-peer array in this project is sized against: jamn_engine's scheduler
// and dedupe rings, jamn_session's roster, jamn_dsp's per-peer strips.
//
// It lives in jamn_core because that is the only module all of those
// already depend on. Putting it anywhere else would mean either a new
// module edge (jamn_dsp -> jamn_net, say, for nothing but a number) or a
// second copy of the same 8, which is exactly the drift this constant
// exists to prevent - each of those types static_asserts its own constant
// against this one, so a change here is a compile error there rather than
// a silently mismatched capacity.
//
// 8, not 6: AGENTS.md's "2-6 friends" is the design target, and the two
// spare slots absorb a peer that is still handshaking or still leaving
// while six are already playing.
inline constexpr std::size_t kMaxPeers = 8;

// The protocol peer_id the host always has, and never assigns to a client.
// Here for the same reason kMaxPeers is: jamn_session assigns it, jamn_app
// stamps it on the host's own packets, and jamn_core is the only module
// both already depend on.
//
// 1, not 0: 0 is PacketHeader's "unassigned" default, is rejected outright
// by SessionClient::AddPeer, and is the fallback subject of a Leave for an
// entry with no identity - so taking it would make that Leave read as "the
// host left". Not 0xFFFF either: that is numerically PeerRuntime::kNoPeer,
// a different number space but the same two-sentinels-one-value shape that
// caused a real bug here before.
//
// The carve-out is correctness, not tidiness: a joined link may only speak
// as the peer_id it was assigned (SessionHost::HandleControlPacket), so if
// NextPeerId could ever hand a client this value, that client could speak
// as the host.
inline constexpr std::uint16_t kHostPeerId = 1;

}  // namespace jamn::core
