#include "jamn_ui/session_panel.h"

namespace jamn::ui {
namespace {

constexpr int kControlRowHeight = 26;
constexpr int kStatusRowHeight = 22;
constexpr int kJoinButtonWidth = 64;
constexpr int kControlGap = 6;
constexpr float kBodyFontHeight = 14.0f;

bool SameRow(const RosterRow& lhs, const RosterRow& rhs) {
    return lhs.peerId == rhs.peerId && lhs.negotiatedMinor == rhs.negotiatedMinor &&
           lhs.present == rhs.present && lhs.isHost == rhs.isHost;
}

// Field by field rather than memcmp: the padding in a struct of mixed-width
// integers is indeterminate, so a byte compare can report a change that is
// not one and repaint at 10Hz forever.
bool SameSnapshot(const SessionSnapshot& lhs, const SessionSnapshot& rhs) {
    if (lhs.state != rhs.state || lhs.ownPeerId != rhs.ownPeerId || lhs.outcome != rhs.outcome ||
        lhs.hostProtoMajor != rhs.hostProtoMajor || lhs.ourProtoMajor != rhs.ourProtoMajor) {
        return false;
    }
    for (std::size_t index = 0; index < SessionSnapshot::kMaxRows; ++index) {
        if (!SameRow(lhs.rows[index], rhs.rows[index])) return false;
    }
    return true;
}

}  // namespace

// Both terminal failures say "restart" rather than offering a retry:
// EnetTransport::Connect creates its host with a single peer slot and ENet
// is single-threaded, so a second attempt from the message thread would
// race the net thread's Poll and have no slot to use either way.
std::string StatusText(const SessionSnapshot& snapshot, const std::string& address, int peerCount) {
    const std::string named = address.empty() ? std::string() : " from " + address;

    switch (snapshot.state) {
        case SessionSnapshot::State::kSolo:
            return "Not in a session. Playing to yourself.";
        case SessionSnapshot::State::kHosting:
            if (peerCount == 0) return "Hosting. Waiting for peers to join.";
            return "Hosting " + std::to_string(peerCount) + (peerCount == 1 ? " peer." : " peers.");
        case SessionSnapshot::State::kConnecting:
            return address.empty() ? "Connecting..." : "Connecting to " + address + "...";
        case SessionSnapshot::State::kJoined:
            return "In session as peer " + std::to_string(snapshot.ownPeerId) + ".";
        case SessionSnapshot::State::kRefused:
            return RefusalMessage(snapshot.outcome, snapshot.hostProtoMajor, snapshot.ourProtoMajor) +
                   " Restart JamN to try again.";
        case SessionSnapshot::State::kNoAnswer:
            return "No answer" + named + ". Restart JamN to try a different address.";
        case SessionSnapshot::State::kSessionEnded:
            return "The session ended.";
    }
    return {};
}

void SessionPanel::JoinField::focusGained(FocusChangeType cause) {
    juce::TextEditor::focusGained(cause);
    if (onFocusGained) onFocusGained();
}

SessionPanel::SessionPanel() {
    joinField_.setTextToShowWhenEmpty("host:port", juce::Colours::grey);

    // Both halves of the keyboard problem. Without this, Escape would be
    // swallowed by the field and panic would stop working precisely while
    // someone is typing - see jam_window_content.h on why the key binding
    // is not a convenience. onReturnKey still fires either way: JUCE calls
    // it and *then* returns this flag, so Join by Return survives.
    joinField_.setEscapeAndReturnKeysConsumed(false);
    joinField_.onReturnKey = [this] { FireJoinRequest(); };
    joinField_.onFocusGained = [this] {
        if (onTextEntryFocusChanged) onTextEntryFocusChanged(true);
    };
    joinField_.onFocusLost = [this] {
        if (onTextEntryFocusChanged) onTextEntryFocusChanged(false);
    };
    addAndMakeVisible(joinField_);

    joinButton_.onClick = [this] { FireJoinRequest(); };
    addAndMakeVisible(joinButton_);

    startTimerHz(kPollHz);
}

SessionPanel::~SessionPanel() {
    // Explicit, though ~Timer would do it: the source is a lambda owned by
    // jamn_app, and a tick firing between its death and ours would read
    // through it.
    stopTimer();
}

void SessionPanel::SetSnapshotSource(std::function<SessionSnapshot()> source) {
    snapshotSource_ = std::move(source);
}

void SessionPanel::StopPolling() {
    stopTimer();
}

void SessionPanel::SetAddressError(const std::string& message) {
    addressError_ = message;
    repaint();
}

void SessionPanel::FireJoinRequest() {
    if (!CanJoin()) return;

    const std::string address = joinField_.getText().trim().toStdString();
    if (address.empty()) return;

    // Cleared before the attempt, not after it: the handler may set a new
    // one synchronously, and clearing on the way out would erase it.
    addressError_.clear();
    requestedAddress_ = address;
    if (onJoinRequested) onJoinRequested(address);
}

void SessionPanel::timerCallback() {
    // Before the pull, deliberately - jamn_app may publish a deadline
    // expiry here, and this ordering is what makes it visible on this tick
    // rather than the next.
    if (onPollTick) onPollTick();

    if (!snapshotSource_) return;

    const SessionSnapshot fresh = snapshotSource_();
    if (SameSnapshot(fresh, snapshot_)) return;

    snapshot_ = fresh;
    joinField_.setEnabled(CanJoin());
    joinButton_.setEnabled(CanJoin());
    repaint();
}

void SessionPanel::resized() {
    auto bounds = getLocalBounds();

    auto controls = bounds.removeFromTop(kControlRowHeight);
    joinButton_.setBounds(controls.removeFromRight(kJoinButtonWidth));
    controls.removeFromRight(kControlGap);
    joinField_.setBounds(controls);

    statusBounds_ = bounds.removeFromTop(kStatusRowHeight);
    rosterBounds_ = bounds;
}

void SessionPanel::paint(juce::Graphics& graphics) {
    // Compacted, so a peer leaving slot 2 does not leave a hole above the
    // one in slot 3 - the array is a fixed-capacity table, not a display
    // order.
    std::array<const RosterRow*, SessionSnapshot::kMaxRows> present{};
    int presentCount = 0;
    for (std::size_t index = 0; index < SessionSnapshot::kMaxRows; ++index) {
        if (snapshot_.rows[index].present) {
            present[static_cast<std::size_t>(presentCount)] = &snapshot_.rows[index];
            ++presentCount;
        }
    }

    graphics.setFont(juce::Font(juce::FontOptions(kBodyFontHeight)));
    graphics.setColour(addressError_.empty() ? juce::Colours::white : juce::Colours::orange);
    graphics.drawText(
        addressError_.empty() ? StatusText(snapshot_, requestedAddress_, presentCount) : addressError_,
        statusBounds_, juce::Justification::centredLeft, true);

    if (presentCount == 0) {
        graphics.setColour(juce::Colours::grey);
        // A joined client with an empty roster now means one specific
        // thing: the host is built before the host announced itself, so it
        // sent no PeerJoined for itself and this client will never have a
        // row for it. Against a current host this branch is unreachable
        // while joined - there is always at least the Host row. Kept, and
        // kept saying this, because it is the correct wording for that
        // older host rather than a leftover from before the fix.
        graphics.drawText(snapshot_.state == SessionSnapshot::State::kJoined
                              ? "Just you and the host."
                              : "No other peers.",
                          rosterBounds_, juce::Justification::centredLeft, true);
        return;
    }

    for (int index = 0; index < presentCount; ++index) {
        const RowBounds row =
            RosterRowBounds(rosterBounds_.getWidth(), rosterBounds_.getHeight(), index, presentCount);
        const juce::Rectangle<int> area(rosterBounds_.getX() + row.x, rosterBounds_.getY() + row.y,
                                        row.width, row.height);

        // Alternating bands rather than separator lines: the rows are
        // whatever height the strip divides into, and a 3px row with a
        // rule through it reads as noise.
        if (index % 2 == 1) {
            graphics.setColour(juce::Colours::white.withAlpha(0.06f));
            graphics.fillRect(area);
        }

        const RosterRow& peer = *present[static_cast<std::size_t>(index)];
        graphics.setColour(juce::Colours::white);
        graphics.drawText(RosterRowText(peer), area.reduced(4, 0),
                          juce::Justification::centredLeft, true);
    }
}

RowBounds RosterRowBounds(int width, int height, int rowIndex, int rowCount) {
    if (width <= 0 || height <= 0 || rowCount <= 0) return {};
    if (rowIndex < 0 || rowIndex >= rowCount) return {};

    // Cumulative, so row N starts exactly where row N-1 ended and the last
    // row reaches the bottom - see the header's note on why a single
    // `height / rowCount` is not good enough.
    const int top = (rowIndex * height) / rowCount;
    const int bottom = ((rowIndex + 1) * height) / rowCount;
    return {0, top, width, bottom - top};
}

std::string RosterRowText(const RosterRow& row) {
    // Named, not numbered: "Host" is what the player calls the machine they
    // joined, and its id is an implementation detail they never typed.
    const std::string who = row.isHost ? "Host" : "Peer " + std::to_string(row.peerId);
    return who + "   minor " + std::to_string(row.negotiatedMinor);
}

std::string RefusalMessage(JoinOutcome outcome, unsigned hostMajor, unsigned ourMajor) {
    switch (outcome) {
        case JoinOutcome::kVersionMismatch:
            return "This host speaks protocol v" + std::to_string(hostMajor) +
                   ". This build speaks v" + std::to_string(ourMajor) +
                   ". One of you needs to update.";
        case JoinOutcome::kReasonUnknown:
            // Deliberately names no version. A full roster, a wrong
            // passphrase and a Leave that never arrived are
            // indistinguishable at this point, so the numbers we would
            // print here would be our own guess presented as the host's
            // answer.
            return "The host refused the connection, and did not say why. A "
                   "protocol-version difference is the likeliest cause.";
        case JoinOutcome::kNone:
            break;
    }
    return {};
}

}  // namespace jamn::ui
