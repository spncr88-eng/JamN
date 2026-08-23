#include "jamn_ui/jam_window_content.h"

namespace jamn::ui {

JamWindowContent::JamWindowContent() {
    addAndMakeVisible(blipButton_);
    blipButton_.onClick = [this] {
        if (onButtonClicked) {
            onButtonClicked();
        }
    };

    // Red, and the only coloured control in the window. A player reaching
    // for it is not reading labels.
    panicButton_.setColour(juce::TextButton::buttonColourId, juce::Colours::darkred);
    addAndMakeVisible(panicButton_);
    panicButton_.onClick = [this] { FirePanic(); };

    volumeSlider_.setRange(0.0, 1.0);
    volumeSlider_.setValue(kDefaultGain, juce::dontSendNotification);
    addAndMakeVisible(volumeSlider_);
    volumeSlider_.onValueChange = [this] {
        if (onGainChanged) {
            onGainChanged(static_cast<float>(volumeSlider_.getValue()));
        }
    };

    // Forwarded rather than handled: this class knows no more about a
    // note than it does about a gain.
    addAndMakeVisible(keyboard_);
    keyboard_.onNotePressed = [this](std::uint8_t pitch) {
        if (onNotePressed) {
            onNotePressed(pitch);
        }
    };
    keyboard_.onNoteReleased = [this](std::uint8_t pitch) {
        if (onNoteReleased) {
            onNoteReleased(pitch);
        }
    };

    // Forwarded on the same principle as the piano's.
    addAndMakeVisible(session_);
    session_.onJoinRequested = [this](const std::string& address) {
        if (onJoinRequested) {
            onJoinRequested(address);
        }
    };
    session_.onTextEntryFocusChanged = [this](bool hasFocus) {
        if (onTextEntryFocusChanged) {
            onTextEntryFocusChanged(hasFocus);
        }
    };
    // One tick drives both panels. The diagnostics pull is unconditional -
    // **not gated on diagnosticsVisible_** - because the source drains a ring
    // that refuses rather than overwrites when full: a reader that stopped
    // draining while hidden would return to the four oldest snapshots it ever
    // had and keep showing them.
    //
    // **This leans on onPollTick firing before SessionPanel's own
    // `if (!snapshotSource_) return;`**, which its declaration states as the
    // contract. The dependency is invisible from that side: moving the
    // callback below that check would stop the diagnostics drain whenever
    // the *session* source happens to be unset, and the symptom would be a
    // timing panel frozen on its first four snapshots, nowhere near the edit.
    session_.onPollTick = [this] {
        if (onSessionPollTick) {
            onSessionPollTick();
        }
        diagnostics_.Poll();
    };

    addChildComponent(diagnostics_);

    diagnosticsButton_.onClick = [this] { SetDiagnosticsVisible(!diagnosticsVisible_); };
    addAndMakeVisible(diagnosticsButton_);

    // So Escape has somewhere to land. JUCE bubbles an unhandled key press
    // from the focused component up through its parents, so this catches
    // it whether focus sits on a child control or on nothing in
    // particular - which is where it ends up after clicking the piano,
    // since NoteKeyboard does not want focus itself.
    setWantsKeyboardFocus(true);

    // Taller than T6.1's 620x300 by exactly the session strip plus its
    // gap, so the piano keeps the height it already had.
    setSize(620, kBaseHeight);
}

void JamWindowContent::SetDiagnosticsVisible(bool visible) {
    diagnosticsVisible_ = visible;
    diagnostics_.setVisible(visible);
    // Grow by exactly the panel plus its gap, so nothing already on screen
    // changes size - the same rule the session strip followed. MainWindow
    // took its content with useBoundsForContentComponent, so resizing here
    // resizes the window.
    setSize(getWidth(), kBaseHeight + (visible ? kDiagnosticsHeight + kSectionGap : 0));
    // The panel may have been hidden while snapshots were arriving, so what
    // it holds is current but has never been drawn.
    if (visible) diagnostics_.repaint();
}

void JamWindowContent::SetSessionSnapshotSource(std::function<SessionSnapshot()> source) {
    session_.SetSnapshotSource(std::move(source));
}

void JamWindowContent::SetSessionAddressError(const std::string& message) {
    session_.SetAddressError(message);
}

void JamWindowContent::SetDiagnosticsSnapshotSource(std::function<DiagnosticsSnapshot()> source) {
    diagnostics_.SetSnapshotSource(std::move(source));
}

void JamWindowContent::StopSessionPolling() {
    session_.StopPolling();
}

void JamWindowContent::FirePanic() {
    // Release before panicking, so the note-off reaches peers by the
    // ordinary route. Panic itself is local.
    keyboard_.ReleaseHeldNote();
    if (onPanicClicked) {
        onPanicClicked();
    }
}

bool JamWindowContent::keyPressed(const juce::KeyPress& key) {
    if (key == juce::KeyPress::escapeKey) {
        FirePanic();
        return true;
    }
    return false;
}

void JamWindowContent::resized() {
    auto bounds = getLocalBounds().reduced(20);
    auto buttonRow = bounds.removeFromTop(40);
    // Panic takes the right third and sits apart from the blip button, so
    // it is not somewhere a hand lands by accident.
    panicButton_.setBounds(buttonRow.removeFromRight(buttonRow.getWidth() / 3).reduced(4, 0));
    // The toggle sits next to it rather than beside Blip: it is a thing you
    // look for deliberately, not one you hit while playing.
    diagnosticsButton_.setBounds(buttonRow.removeFromRight(buttonRow.getWidth() / 3).reduced(4, 0));
    blipButton_.setBounds(buttonRow);
    bounds.removeFromTop(20);
    // Above the slider: who is here is read more often than the gain is
    // changed, and a strip that moves as peers arrive would push the
    // controls beneath it around.
    session_.setBounds(bounds.removeFromTop(140));
    bounds.removeFromTop(20);
    // Directly under the strip it explains, and only when shown - the space
    // is not reserved, so the window with it hidden is exactly the window
    // T6.2 left behind.
    if (diagnosticsVisible_) {
        diagnostics_.setBounds(bounds.removeFromTop(kDiagnosticsHeight));
        bounds.removeFromTop(kSectionGap);
    }
    volumeSlider_.setBounds(bounds.removeFromTop(40));
    bounds.removeFromTop(20);
    // Whatever is left, so the keys grow with the window rather than
    // sitting at a fixed size in the middle of it.
    keyboard_.setBounds(bounds);
}

}  // namespace jamn::ui
