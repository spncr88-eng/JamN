#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include <juce_gui_basics/juce_gui_basics.h>

namespace jamn::ui {

// T6.3b: what the window shows about the timing underneath a session - per
// peer, the transit it is seeing and the playout delay it is paying for it.
//
// **The snapshot type is defined here, in jamn_ui**, on exactly the reasoning
// session_panel.h states for its own: jamn_ui's only link edge is
// juce::juce_gui_basics, so this is a plain POD that jamn_app fills from
// jamn_engine's AudioRuntime::DiagnosticsSnapshot. jamn_app maps one to the
// other and is the only place that sees both.

// One peer's numbers, as of the moment the audio thread took them.
struct DiagnosticsRow {
    // A flag rather than a reserved peer id, for the same reason
    // RosterRow::isHost is one: jamn_ui cannot see PeerRuntime::kNoPeer to
    // compare against. jamn_app decides and copies the answer across.
    bool present = false;
    std::uint16_t peerId = 0;
    // 0 when this peer has sent nothing for the histogram's 5-second window.
    // Not the same as "fast" - see playoutTargetUs.
    std::int64_t p99TransitUs = 0;
    // As the jitter buffer last evaluated it. The shrink advances once per
    // audio block now, not only on arriving events, so a peer who stops
    // playing decays toward the floor rather than holding - but its p99 ages
    // out to 0 well before the target finishes decaying, so the pair still
    // reads as broken for a while even though both are moving. That window is
    // why DiagnosticsRowText marks it held.
    std::int64_t playoutTargetUs = 0;
    std::int64_t publishedOffsetUs = 0;
    // Read with publishedOffsetUs and never without it: zero is a legitimate
    // estimate as well as the never-locked value.
    bool offsetLocked = false;
    std::size_t inboundDepth = 0;
    std::uint64_t inboundDropped = 0;
    std::uint64_t lateDrops = 0;
};

struct DiagnosticsSnapshot {
    // Sized on jamn::core::kMaxPeers, static_assert'd against it in
    // jamn_app - the only module that may include jamn_core.
    static constexpr std::size_t kMaxRows = 8;

    // False when the audio device would not open. **The panel has to say so
    // rather than show an empty table.** AudioRuntime::Service runs only from
    // the device callback, so on a machine with no working output nothing is
    // ever published and every number here would be a permanent zero - which
    // looks exactly like a bug in the timing rather than a missing sound
    // card.
    bool audioDeviceOpen = false;
    // False until the first snapshot has been published, so the first tenth
    // of a second reads as "waiting" rather than as all-zero measurements.
    bool haveData = false;

    std::array<DiagnosticsRow, kMaxRows> rows{};
    // Whole-session: the scheduler's queues are shared across peers.
    std::size_t scheduledCount = 0;
    std::size_t heldCount = 0;
    std::uint64_t notesRejectedByScheduler = 0;
    // Should never move. Surfaced because a session where it does is one
    // where an assumption about slot lifetimes stopped holding.
    std::uint64_t peersExhausted = 0;
};

// A duration for a player to read, not a logger: microseconds under a
// millisecond, one decimal of a millisecond above that. Negative inputs keep
// their sign.
std::string FormatMicros(std::int64_t us);

// The clock offset, or the fact that there isn't one yet. Signed, because
// which way the peer's clock runs is the informative half - and never a bare
// "0", which is indistinguishable from "not measured".
std::string FormatOffset(std::int64_t us, bool locked);

// One peer's line. A free function taking a POD, the RosterRowText
// precedent (session_panel.h): these tests construct no Component, so a
// decision reachable only from paint() is a decision no session can check.
std::string DiagnosticsRowText(const DiagnosticsRow& row);

// The line above the rows: what is being measured, or why nothing is.
std::string DiagnosticsStatusText(const DiagnosticsSnapshot& snapshot);

// The timing panel. Hidden until asked for, and custom-painted, matching
// SessionPanel and NoteKeyboard rather than a juce::ListBox.
//
// **It owns no timer.** SessionPanel already polls at kPollHz and this panel
// wants the same rate, so JamWindowContent drives Poll() from that one tick:
// one tick, one order, and one StopPolling to stop them both.
class DiagnosticsPanel final : public juce::Component {
public:
    // Explicit because JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR
    // user-declares a copy constructor, which suppresses the implicit
    // default one. SessionPanel declares its own for the same reason.
    DiagnosticsPanel() = default;

    // Polled once per tick. A pull, not a push, so the audio thread never
    // reaches a Component.
    //
    // **The source is expected to drain its ring to the newest snapshot, and
    // Poll() is called whether or not this panel is visible.** Both halves
    // matter: the ring refuses a push when full rather than overwriting, so a
    // reader that stops draining while hidden would come back to the four
    // oldest snapshots it ever had and keep showing them.
    void SetSnapshotSource(std::function<DiagnosticsSnapshot()> source);

    // Message thread, from the window's poll tick.
    void Poll();

    void paint(juce::Graphics& graphics) override;
    void resized() override;

private:
    std::function<DiagnosticsSnapshot()> snapshotSource_;
    DiagnosticsSnapshot snapshot_;

    juce::Rectangle<int> statusBounds_;
    juce::Rectangle<int> rowsBounds_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(DiagnosticsPanel)
};

}  // namespace jamn::ui
