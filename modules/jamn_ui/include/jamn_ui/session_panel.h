#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include <juce_gui_basics/juce_gui_basics.h>

namespace jamn::ui {

// T6.2b: what the window shows about the session, and the two decisions in
// it that a session with no display can actually check.
//
// **The snapshot type is defined here, in jamn_ui, not in jamn_session.**
// jamn_ui's only link edge is juce::juce_gui_basics and it stays that way -
// so this is a plain POD that jamn_app fills, mirroring jamn_session's
// JoinFailure and RemotePeer without depending on either. jamn_app maps one
// to the other, and is the only place that sees both.
//
// The POD is deliberately the lowest common denominator of the two sides.
// SessionClient::peers() excludes self and carries no state machine;
// SessionHost's Roster::entries() carries a transport link and a PeerState
// and excludes the host. Host-only PeerState would render blank on a client
// and invite someone to fill it wrongly, so it is left out - and "who am I"
// is ownPeerId, a field, never a row.

// One other peer in the session. Mirrors jamn::session::RemotePeer.
struct RosterRow {
    std::uint16_t peerId = 0;
    std::uint8_t negotiatedMinor = 0;
    bool present = false;
    // Whether this row is the host. A flag rather than a comparison this
    // module makes for itself: jamn_ui's only link edge is
    // juce::juce_gui_basics, so it cannot see the reserved id to compare
    // against. jamn_session derives it and jamn_app copies it across.
    bool isHost = false;
};

// Mirrors jamn::session::JoinFailure without depending on it, per the
// no-edge rule above. The distinction that matters is the same one that
// enum draws: kVersionMismatch was told to us, kReasonUnknown was only
// inferred, and reporting the second as the first is being confidently
// wrong.
enum class JoinOutcome : std::uint8_t {
    kNone = 0,
    kVersionMismatch = 1,
    kReasonUnknown = 2,
};

struct SessionSnapshot {
    // Where this run stands. kRefused/kNoAnswer are terminal for the run:
    // EnetTransport::Connect creates its host with one peer slot and ENet
    // is single-threaded, so a second attempt has neither a free slot nor a
    // safe moment to make it. kSessionEnded is separate from both - the
    // host quit after a successful join, which is an ordinary ending and
    // must not be shown as a refusal.
    enum class State : std::uint8_t {
        kSolo = 0,
        kHosting = 1,
        kConnecting = 2,
        kJoined = 3,
        kRefused = 4,
        kNoAnswer = 5,
        kSessionEnded = 6,
    };

    // Both sides' peer arrays are sized on jamn::core::kMaxPeers.
    // static_assert'd against it in jamn_app, which is the only place that
    // may include jamn_core - see the no-edge rule above.
    static constexpr std::size_t kMaxRows = 8;

    State state = State::kSolo;
    std::uint16_t ownPeerId = 0;
    std::array<RosterRow, kMaxRows> rows{};
    JoinOutcome outcome = JoinOutcome::kNone;
    std::uint8_t hostProtoMajor = 0;
    std::uint8_t ourProtoMajor = 0;
};

// Where one roster row is drawn. Free functions taking and returning ints,
// the PitchAtPoint precedent (note_keyboard.h:35): these are the only parts
// of the panel with a decision in them, so they are testable with no
// display, no window and no session - which is the whole of what a session
// can verify here.
struct RowBounds {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

// Row `rowIndex` of `rowCount`, filling `width` x `height` top to bottom.
// An all-zero result means "nothing to draw": a bad size, an empty roster,
// or an index outside it.
//
// Boundaries are cumulative rather than a repeated `height / rowCount`,
// so the rows tile the full height exactly. Dividing once and multiplying
// loses `height % rowCount` off the bottom, which reads as a roster that
// does not quite reach the edge of the strip it was given.
RowBounds RosterRowBounds(int width, int height, int rowIndex, int rowCount);

// The text of one roster row: "Host   minor 0", or "Peer 2   minor 0" for
// anyone else. A free function for the same reason the bounds are one -
// these tests construct no Component, so a decision reachable only from
// paint() is a decision no session can check.
std::string RosterRowText(const RosterRow& row);

// What to tell the player about a join that did not happen. Both wordings
// live here, in one place, so the tests can hold the distinction above:
// kReasonUnknown must never be rendered as a version mismatch.
//
// kNone and every state that is not a refusal return an empty string -
// including kSessionEnded, which is a status line and never reaches a
// dialog.
std::string RefusalMessage(JoinOutcome outcome, unsigned hostMajor, unsigned ourMajor);

// The session strip's own status line, one wording per State - "The session
// ended.", "Hosting 2 peers.", and so on. A free function for the same
// reason RosterRowText and RefusalMessage are: these tests construct no
// Component, so a wording reachable only from paint() is a wording no
// session can check.
std::string StatusText(const SessionSnapshot& snapshot, const std::string& address, int peerCount);

// The session strip: an address to join, a status line, and the roster.
//
// Follows JamWindowContent's convention exactly - it reports what the user
// did through std::functions on the message thread and knows nothing about
// what happens next. It *pulls* its state rather than being pushed at:
// jamn_app hands it a source it polls, so nothing on the net thread ever
// touches a Component.
//
// The roster is custom-painted rather than a juce::ListBox, matching
// NoteKeyboard - eight rows of two numbers do not need a viewport, a model
// and a row-component recycler.
class SessionPanel final : public juce::Component, private juce::Timer {
public:
    SessionPanel();
    ~SessionPanel() override;

    // The text of the address field, verbatim - jamn_app parses it, since
    // ParseHostPort already lives there and a second parser is a second
    // set of accepted spellings.
    std::function<void(const std::string&)> onJoinRequested;  // message thread

    // True while the address field has keyboard focus. jamn_app suspends
    // the computer-keyboard note capture for the duration: that capture
    // selects key events on the X11 *window*, not on whichever JUCE child
    // has focus, so without this every digit typed into the field also
    // plays a note.
    std::function<void(bool)> onTextEntryFocusChanged;  // message thread

    // Fired at the top of every timer tick, before the snapshot is pulled.
    // jamn_app's connect deadline and failure dialog run here rather than
    // on a timer of their own: one tick, one order, and a deadline that
    // fires on tick N is displayed by tick N rather than N+1.
    //
    // **Unconditional, and that is now load-bearing for a second caller.**
    // It fires even when no snapshot source is set, and T6.3's diagnostics
    // panel hangs its own drain off it - that drain must run every tick or
    // its ring, which refuses rather than overwrites when full, sticks on
    // the oldest snapshots it holds. Do not move this below the source
    // check in timerCallback.
    std::function<void()> onPollTick;  // message thread

    // Polled on the message thread at kPollHz. A pull, not a push, so the
    // net thread never reaches a Component - and the source is expected to
    // be a cheap read of latest-value atomics, not a lock.
    void SetSnapshotSource(std::function<SessionSnapshot()> source);

    // No further ticks. For a caller tearing itself down while the window
    // is still up: the strip freezes at whatever it last showed, which is
    // the right thing for a window that is about to close, and no callback
    // of ours runs part-way through somebody's teardown.
    void StopPolling();

    // Shown in place of the status line until the next Join is pressed.
    // For the one class of failure the snapshot can never carry: an
    // address that was rejected before any connect began - unparseable, or
    // one the transport would not even dial. Nothing reached the net
    // thread, so nothing can come back through the bus, and unlike a
    // refusal this one is worth retrying: the ENetHost was destroyed with
    // the attempt, so the controls stay live.
    void SetAddressError(const std::string& message);

    // Human-paced state, and the rate T6.3's diagnostics panel plans on
    // too. A repaint only happens when the snapshot actually differs.
    static constexpr int kPollHz = 10;

    void paint(juce::Graphics& graphics) override;
    void resized() override;

private:
    // juce::TextEditor has onFocusLost but no onFocusGained, and both
    // halves are needed: the note capture has to be suspended the moment
    // the field takes focus, not merely resumed when it loses it.
    class JoinField final : public juce::TextEditor {
    public:
        std::function<void()> onFocusGained;
        void focusGained(FocusChangeType cause) override;
    };

    void timerCallback() override;
    void FireJoinRequest();

    // Whether the address field and Join button can be used at all. Read
    // off the snapshot rather than kept separately: kSolo is the only state
    // in which joining is possible, and the initial state is published
    // before the window exists, so there is no window in which a second
    // copy of "may I join" could disagree with this one.
    bool CanJoin() const { return snapshot_.state == SessionSnapshot::State::kSolo; }

    std::function<SessionSnapshot()> snapshotSource_;
    SessionSnapshot snapshot_;

    // What was in the field when Join was pressed, for the no-answer line.
    // The snapshot deliberately does not carry it: the panel is the only
    // thing that ever knew the address, and round-tripping it through the
    // net thread to get it back would be a field that can go stale.
    std::string requestedAddress_;
    std::string addressError_;

    JoinField joinField_;
    juce::TextButton joinButton_{"Join"};

    // Filled in resized() so paint() does not re-derive the split.
    juce::Rectangle<int> statusBounds_;
    juce::Rectangle<int> rosterBounds_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SessionPanel)
};

}  // namespace jamn::ui
