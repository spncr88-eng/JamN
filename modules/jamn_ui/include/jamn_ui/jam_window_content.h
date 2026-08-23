#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include <juce_gui_basics/juce_gui_basics.h>

#include "jamn_ui/diagnostics_panel.h"
#include "jamn_ui/note_keyboard.h"
#include "jamn_ui/session_panel.h"

namespace jamn::ui {

// The window: one button, one slider, T6.1's on-screen piano and T6.2b's
// session strip.
//
// Deliberately has no edge to jamn_dsp. It reports what the user did
// through these std::functions and knows nothing about what happens
// next - jamn_app is the only place that wires both halves together. The
// piano's two callbacks are forwarded rather than re-implemented, so
// there is still exactly one place a widget's output is described.
class JamWindowContent final : public juce::Component {
public:
    // Also the slider's initial value. Exposed so the caller can bring
    // whatever it wires onGainChanged to (e.g. MasterBus) up to date with
    // what the slider displays at startup - the slider is constructed with
    // dontSendNotification, so onGainChanged never fires on its own here.
    static constexpr float kDefaultGain = 0.8f;

    JamWindowContent();

    std::function<void()> onButtonClicked;    // called on the message thread
    std::function<void(float)> onGainChanged;  // called on the message thread, linear 0..1

    // Stop every sound now. Fired after the piano has released whatever
    // it was holding, so a peer is not left with a note this machine
    // silenced locally and never ended on the wire.
    //
    // Reachable from the button and from Escape. The key binding is not a
    // convenience: with one mouse you cannot hold a note *and* click the
    // button, because letting go to click is itself the note-off - so
    // without it, the one situation panic exists for is the one situation
    // it cannot be reached in.
    std::function<void()> onPanicClicked;  // message thread

    // The piano's, forwarded. Wired in jamn_app to the same entry point
    // the computer keyboard uses.
    std::function<void(std::uint8_t)> onNotePressed;   // message thread
    std::function<void(std::uint8_t)> onNoteReleased;  // message thread

    // The session strip's, forwarded on the same principle - see
    // session_panel.h for what each one means.
    std::function<void(const std::string&)> onJoinRequested;    // message thread
    std::function<void(bool)> onTextEntryFocusChanged;          // message thread
    std::function<void()> onSessionPollTick;                    // message thread

    void SetSessionSnapshotSource(std::function<SessionSnapshot()> source);
    void SetSessionAddressError(const std::string& message);

    // Polled on the session strip's tick, hidden or not - see
    // diagnostics_panel.h on why the drain must not be gated on visibility.
    void SetDiagnosticsSnapshotSource(std::function<DiagnosticsSnapshot()> source);

    // Stops the one timer, which is both panels' - the diagnostics panel owns
    // none of its own.
    void StopSessionPolling();

    // Window height with the diagnostics panel hidden, which is how it
    // starts. Showing it grows the window by exactly the panel plus its gap,
    // the same rule the session strip followed when it was added.
    static constexpr int kBaseHeight = 460;
    static constexpr int kDiagnosticsHeight = 130;
    static constexpr int kSectionGap = 20;

    void resized() override;
    bool keyPressed(const juce::KeyPress& key) override;

private:
    // The one panic path, so the button and the key cannot drift apart.
    void FirePanic();

    void SetDiagnosticsVisible(bool visible);

    juce::TextButton blipButton_{"Blip"};
    juce::TextButton panicButton_{"Panic (Esc)"};
    juce::TextButton diagnosticsButton_{"Timing"};
    juce::Slider volumeSlider_{juce::Slider::LinearHorizontal, juce::Slider::TextBoxRight};
    SessionPanel session_;
    DiagnosticsPanel diagnostics_;
    NoteKeyboard keyboard_;
    // Off by default: the window the maintainer accepted in T6.1 and T6.2 is
    // the one a player should get, and these numbers mean nothing to them.
    bool diagnosticsVisible_ = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(JamWindowContent)
};

}  // namespace jamn::ui
