// T6.3b: the decisions inside the diagnostics panel, checked without a
// display. Constructs no Component - the panel's real work is four free
// functions over PODs, the same split session_panel_tests makes and for the
// same reason: a decision reachable only from paint() is a decision no
// session can check.
//
// Every TEST_CASE name here contains "diagnostics panel", not only the tag.
// `ctest -R` matches test names and never tags, and exits 0 on an empty
// selection. The accept command is:
//
//     ctest --preset linux-ninja -R 'diagnostics panel'   -> 6 tests
//
// "app", not "fast" - this module links JUCE, so these run only in the full
// build (jamn_ui/CMakeLists.txt).

#include <catch2/catch_test_macros.hpp>

#include <string>

#include "jamn_ui/diagnostics_panel.h"

using jamn::ui::DiagnosticsRow;
using jamn::ui::DiagnosticsRowText;
using jamn::ui::DiagnosticsSnapshot;
using jamn::ui::DiagnosticsStatusText;
using jamn::ui::FormatMicros;
using jamn::ui::FormatOffset;

namespace {

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

DiagnosticsRow LivePeer() {
    DiagnosticsRow row;
    row.present = true;
    row.peerId = 2;
    row.p99TransitUs = 12'400;
    row.playoutTargetUs = 15'400;
    row.publishedOffsetUs = 1200;
    row.offsetLocked = true;
    return row;
}

}  // namespace

TEST_CASE("diagnostics panel formats microseconds below a millisecond as microseconds", "[diagnostics_panel]") {
    REQUIRE(FormatMicros(0) == "0 us");
    REQUIRE(FormatMicros(850) == "850 us");
    REQUIRE(FormatMicros(999) == "999 us");
    REQUIRE(FormatMicros(1000) == "1.0 ms");
    REQUIRE(FormatMicros(12'400) == "12.4 ms");
    // Negatives keep their sign rather than wrapping or being clamped: a
    // peer whose clock runs behind ours is an ordinary reading.
    REQUIRE(FormatMicros(-850) == "-850 us");
    REQUIRE(FormatMicros(-12'400) == "-12.4 ms");
}

TEST_CASE("diagnostics panel never prints an unlocked offset as a number", "[diagnostics_panel]") {
    // The distinction the snapshot exists to carry: zero is a perfectly
    // legitimate estimate as well as the never-measured value, so an
    // unlocked clock rendered as "+0 us" would read as perfect sync.
    REQUIRE(FormatOffset(0, false) == "offset not locked");
    REQUIRE(FormatOffset(1200, false) == "offset not locked");
    REQUIRE_FALSE(Contains(FormatOffset(0, false), "0"));

    REQUIRE(FormatOffset(0, true) == "offset +0 us");
    REQUIRE(FormatOffset(1200, true) == "offset +1.2 ms");
    REQUIRE(FormatOffset(-1200, true) == "offset -1.2 ms");
}

TEST_CASE("diagnostics panel marks an idle peer's playout target as held", "[diagnostics_panel]") {
    // The pair that is correct and looks broken: the target decays toward
    // the floor once per block even while a peer is silent, but its p99
    // ages out of the 5-second window well before that decay finishes, so a
    // stopped peer's p99 reads 0 well before its target does.
    DiagnosticsRow idle = LivePeer();
    idle.p99TransitUs = 0;

    const std::string text = DiagnosticsRowText(idle);
    REQUIRE(Contains(text, "p99 0 us"));
    REQUIRE(Contains(text, "target 15.4 ms"));
    REQUIRE(Contains(text, "(held)"));

    // A peer that is actually playing must not be labelled, or the mark
    // means nothing.
    REQUIRE_FALSE(Contains(DiagnosticsRowText(LivePeer()), "(held)"));

    // Nor a peer that has genuinely never measured anything - there is no
    // stale target to warn about when the target is zero too.
    DiagnosticsRow fresh;
    fresh.present = true;
    REQUIRE_FALSE(Contains(DiagnosticsRowText(fresh), "(held)"));
}

TEST_CASE("diagnostics panel row names its peer and its counters", "[diagnostics_panel]") {
    DiagnosticsRow row = LivePeer();
    row.inboundDepth = 3;
    row.lateDrops = 7;

    const std::string text = DiagnosticsRowText(row);
    REQUIRE(Contains(text, "Peer 2"));
    REQUIRE(Contains(text, "p99 12.4 ms"));
    REQUIRE(Contains(text, "offset +1.2 ms"));
    REQUIRE(Contains(text, "ring 3"));
    REQUIRE(Contains(text, "late 7"));
    // Lane drops are shown only once there are some - a permanent "(-0)" on
    // every row is noise that trains a reader to stop looking.
    REQUIRE_FALSE(Contains(text, "(-"));

    row.inboundDropped = 4;
    REQUIRE(Contains(DiagnosticsRowText(row), "(-4)"));
}

TEST_CASE("diagnostics panel says why it has no numbers rather than showing zeroes", "[diagnostics_panel]") {
    // The trap this exists for: Service runs only from the device callback,
    // so on a box with no working output nothing is ever published and an
    // unqualified table of zeroes reads as a bug in the timing.
    DiagnosticsSnapshot noDevice;
    noDevice.audioDeviceOpen = false;
    noDevice.haveData = false;
    REQUIRE(Contains(DiagnosticsStatusText(noDevice), "No audio device"));

    // A device that is running but has not delivered a block yet is a
    // different sentence, and must not claim there is no device.
    DiagnosticsSnapshot waiting;
    waiting.audioDeviceOpen = true;
    waiting.haveData = false;
    REQUIRE(Contains(DiagnosticsStatusText(waiting), "Waiting"));
    REQUIRE_FALSE(Contains(DiagnosticsStatusText(waiting), "No audio device"));

    // No device outranks having data: a stale snapshot from before the
    // device failed must not be presented as a live reading.
    DiagnosticsSnapshot lostDevice;
    lostDevice.audioDeviceOpen = false;
    lostDevice.haveData = true;
    REQUIRE(Contains(DiagnosticsStatusText(lostDevice), "No audio device"));
}

TEST_CASE("diagnostics panel status counts peers and surfaces exhaustion only when it happens",
          "[diagnostics_panel]") {
    DiagnosticsSnapshot snapshot;
    snapshot.audioDeviceOpen = true;
    snapshot.haveData = true;
    snapshot.scheduledCount = 5;
    snapshot.heldCount = 1;
    snapshot.notesRejectedByScheduler = 2;

    REQUIRE(Contains(DiagnosticsStatusText(snapshot), "No peers"));

    snapshot.rows[0] = LivePeer();
    REQUIRE(Contains(DiagnosticsStatusText(snapshot), "1 peer."));
    snapshot.rows[3] = LivePeer();
    const std::string two = DiagnosticsStatusText(snapshot);
    REQUIRE(Contains(two, "2 peers."));
    REQUIRE(Contains(two, "queued 5"));
    REQUIRE(Contains(two, "held 1"));
    REQUIRE(Contains(two, "rejected 2"));

    // Never on screen while it reads zero, so that seeing it at all means
    // something. It should be unreachable - more peers holding slots at once
    // than there are slots.
    REQUIRE_FALSE(Contains(two, "EXHAUSTED"));
    snapshot.peersExhausted = 1;
    REQUIRE(Contains(DiagnosticsStatusText(snapshot), "EXHAUSTED"));
}
