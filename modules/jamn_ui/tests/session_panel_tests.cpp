// T6.2b: the session panel's two decisions - where a roster row is drawn,
// and what a failed join is called. Both are free functions over ints and
// strings for the same reason PitchAtPoint is (note_keyboard_tests.cpp):
// no Component is constructed here and no display is touched.
//
// Labelled `app`, not `fast`, with the rest of jamn_ui_tests: this module
// links juce_gui_basics, and `ctest -L fast` must hold the same list under
// core-only and the full build (AGENTS.md, Fast path).
//
// What this cannot cover: that the panel paints these bounds, that the
// dialog is raised with this text, or that any of it is legible. Those are
// the maintainer's, at a real desktop.
//
// Every TEST_CASE name here contains "session_panel", not only the tag.
// `ctest -R` matches test names and never tags, and exits 0 on an empty
// selection. The accept command is:
//
//     ctest --preset linux-ninja -R 'session_panel'   -> 13 tests

#include <catch2/catch_test_macros.hpp>

#include <string>

#include "jamn_ui/session_panel.h"

using jamn::ui::JoinOutcome;
using jamn::ui::RefusalMessage;
using jamn::ui::RosterRow;
using jamn::ui::RosterRowBounds;
using jamn::ui::RosterRowText;
using jamn::ui::SessionSnapshot;
using jamn::ui::StatusText;

namespace {

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

}  // namespace

TEST_CASE("session_panel names both versions in a mismatch message", "[session_panel]") {
    // The one case where we were actually told the cause, so the numbers
    // are the host's answer rather than our guess - both of them, because
    // "your version is wrong" without saying which way is not actionable.
    const std::string message = RefusalMessage(JoinOutcome::kVersionMismatch, 2, 1);

    REQUIRE(Contains(message, "v2"));
    REQUIRE(Contains(message, "v1"));
}

TEST_CASE("session_panel never claims a version mismatch it was not told", "[session_panel]") {
    // The regression this function exists to prevent. kReasonUnknown covers
    // a full roster and a wrong passphrase as well as a version difference,
    // so printing version numbers here would be confidently wrong.
    const std::string message = RefusalMessage(JoinOutcome::kReasonUnknown, 2, 1);

    REQUIRE_FALSE(message.empty());
    REQUIRE_FALSE(Contains(message, "protocol v"));
    REQUIRE_FALSE(Contains(message, "v2"));
    REQUIRE_FALSE(Contains(message, "v1"));

    // Nothing to say when nothing went wrong - the dialog trigger reads
    // this emptiness rather than keeping its own second opinion.
    REQUIRE(RefusalMessage(JoinOutcome::kNone, 2, 1).empty());
}

TEST_CASE("session_panel tiles roster rows with no gap and no overlap", "[session_panel]") {
    // 100 does not divide by 8, which is the whole point: a single
    // `height / rowCount` would leave four pixels unclaimed at the bottom
    // and the check below would not notice on a height that happened to
    // divide evenly.
    constexpr int kWidth = 240;
    constexpr int kHeight = 100;
    constexpr int kRows = 8;

    int expectedTop = 0;
    for (int index = 0; index < kRows; ++index) {
        const auto row = RosterRowBounds(kWidth, kHeight, index, kRows);
        REQUIRE(row.x == 0);
        REQUIRE(row.width == kWidth);
        REQUIRE(row.height > 0);
        REQUIRE(row.y == expectedTop);
        expectedTop = row.y + row.height;
    }
    REQUIRE(expectedTop == kHeight);
}

TEST_CASE("session_panel puts roster row 0 at the top", "[session_panel]") {
    // Arrival order, oldest first. A roster that grows upward would move
    // every existing name each time somebody joins.
    const auto first = RosterRowBounds(240, 100, 0, 4);
    const auto second = RosterRowBounds(240, 100, 1, 4);

    REQUIRE(first.y == 0);
    REQUIRE(second.y > first.y);
}

TEST_CASE("session_panel reports nothing to draw for a row that is not there", "[session_panel]") {
    // An empty roster is the ordinary case before anyone joins, not an
    // error, and it must not resolve to a full-width band of nothing.
    REQUIRE(RosterRowBounds(240, 100, 0, 0).height == 0);
    REQUIRE(RosterRowBounds(240, 100, 4, 4).height == 0);
    REQUIRE(RosterRowBounds(240, 100, -1, 4).height == 0);
    REQUIRE(RosterRowBounds(0, 100, 0, 4).width == 0);
    REQUIRE(RosterRowBounds(240, 0, 0, 4).height == 0);
}

TEST_CASE("session_panel names the host row rather than numbering it", "[session_panel]") {
    RosterRow host;
    host.peerId = 1;
    host.negotiatedMinor = 3;
    host.present = true;
    host.isHost = true;

    // "Host", not "Peer 1": the id is an implementation detail the player
    // never typed, and the flag is the only thing this module can go on -
    // jamn_ui has no jamn_core edge to compare the reserved value against.
    REQUIRE(RosterRowText(host) == "Host   minor 3");

    RosterRow peer;
    peer.peerId = 2;
    peer.negotiatedMinor = 3;
    peer.present = true;

    REQUIRE(RosterRowText(peer) == "Peer 2   minor 3");
}

// One case per SessionSnapshot::State, matching the switch StatusText
// itself is built from - so a new State that reaches the default `return {}`
// unnoticed shows up here as an empty string, not as silence.

TEST_CASE("session_panel status for kSolo says nothing about the network", "[session_panel]") {
    SessionSnapshot snapshot;
    snapshot.state = SessionSnapshot::State::kSolo;

    REQUIRE(StatusText(snapshot, /*address=*/"", /*peerCount=*/0) == "Not in a session. Playing to yourself.");
}

TEST_CASE("session_panel status for kHosting counts peers and pluralizes", "[session_panel]") {
    SessionSnapshot snapshot;
    snapshot.state = SessionSnapshot::State::kHosting;

    REQUIRE(StatusText(snapshot, "", 0) == "Hosting. Waiting for peers to join.");
    REQUIRE(StatusText(snapshot, "", 1) == "Hosting 1 peer.");
    REQUIRE(StatusText(snapshot, "", 2) == "Hosting 2 peers.");
}

TEST_CASE("session_panel status for kConnecting names the address when it has one", "[session_panel]") {
    SessionSnapshot snapshot;
    snapshot.state = SessionSnapshot::State::kConnecting;

    REQUIRE(StatusText(snapshot, "", 0) == "Connecting...");
    REQUIRE(StatusText(snapshot, "10.0.0.5:7777", 0) == "Connecting to 10.0.0.5:7777...");
}

TEST_CASE("session_panel status for kJoined names our own peer id", "[session_panel]") {
    SessionSnapshot snapshot;
    snapshot.state = SessionSnapshot::State::kJoined;
    snapshot.ownPeerId = 3;

    REQUIRE(StatusText(snapshot, "", 0) == "In session as peer 3.");
}

TEST_CASE("session_panel status for kRefused folds in RefusalMessage and tells the player to restart",
          "[session_panel]") {
    // kReasonUnknown, not kVersionMismatch: the two-argument message
    // RefusalMessage builds is already covered above, so this only has to
    // show StatusText appends its own "restart" sentence rather than
    // replacing RefusalMessage's.
    SessionSnapshot snapshot;
    snapshot.state = SessionSnapshot::State::kRefused;
    snapshot.outcome = jamn::ui::JoinOutcome::kReasonUnknown;

    REQUIRE(Contains(StatusText(snapshot, "", 0), "Restart JamN to try again."));
}

TEST_CASE("session_panel status for kNoAnswer names the address when it has one", "[session_panel]") {
    SessionSnapshot snapshot;
    snapshot.state = SessionSnapshot::State::kNoAnswer;

    REQUIRE(StatusText(snapshot, "", 0) == "No answer. Restart JamN to try a different address.");
    REQUIRE(StatusText(snapshot, "10.0.0.5:7777", 0) ==
            "No answer from 10.0.0.5:7777. Restart JamN to try a different address.");
}

TEST_CASE("session_panel status for kSessionEnded is an ordinary ending, never a refusal",
          "[session_panel]") {
    // The regression this State exists to prevent (SessionSnapshot.h's own
    // comment): a host quitting after a successful join must read as an
    // ending, not get folded into kRefused/kNoAnswer's wording.
    SessionSnapshot snapshot;
    snapshot.state = SessionSnapshot::State::kSessionEnded;

    REQUIRE(StatusText(snapshot, "", 0) == "The session ended.");
}
