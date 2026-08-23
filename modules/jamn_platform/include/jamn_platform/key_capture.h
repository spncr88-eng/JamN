#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace jamn::platform {

// Raw key capture for one window, per OS, behind one interface. Feeds
// KeyNoteInput, which turns the raw codes into notes - everything with a
// decision in it lives there, and this is only the plumbing that cannot
// be tested without a display.
//
// **Window-focused, never a global hook.** It sees keys only while the
// window has focus, which is what a jam-room app should do (a global hook
// would steal keystrokes while alt-tabbed away) and also what keeps it
// free of the OS privileges a hook needs - macOS Input Monitoring, an
// elevated Windows process, a raw /dev/input read on Linux. None of those
// are asked for.
//
// Message thread only, including the callbacks: on Linux the X
// connection is pumped from JUCE's own event loop rather than a thread of
// its own, and the other two backends are message-thread by construction.
// That is load-bearing upstream - it is what keeps jamn_app's local-note
// ring a single-producer SpscRing without a merge step.
class KeyCapture {
public:
    // rawCode is the OS's physical key identifier - an X11 keycode, a
    // Windows scan code, a macOS virtual keycode. Never a character, and
    // never translated through the configured text layout, which is the
    // whole reason this exists rather than juce::KeyPress.
    using KeyCallback = std::function<void(std::uint32_t rawCode, bool pressed)>;

    // The window lost focus. Every held key must be released on this, or
    // a chord held while alt-tabbing away is a chord whose release this
    // process never sees - and a stuck note is worse than a dropped one
    // (docs/CLOCK.md). KeyNoteInput::ReleaseAll is the other half.
    using FocusLostCallback = std::function<void()>;

    KeyCapture();
    ~KeyCapture();
    KeyCapture(const KeyCapture&) = delete;
    KeyCapture& operator=(const KeyCapture&) = delete;

    // False on any platform whose backend is not written yet. A caller
    // that gets false has a window with no keyboard input, not a broken
    // one - the mouse still plays.
    static bool supported();

    // This platform's raw codes for the kKeyPositions layout positions,
    // in that order, ready for BuildBindings. Null with count 0 where
    // unsupported.
    static const std::uint32_t* LayoutRawCodes(std::size_t& count);

    // Message thread. `nativeWindowHandle` is
    // juce::ComponentPeer::getNativeHandle() - an X11 Window on Linux, an
    // HWND on Windows, an NSView* on macOS.
    //
    // **Opaque `void*` on purpose.** That handle can only come from
    // juce_gui_basics, which this module deliberately does not link
    // (docs/MODULE_OWNERSHIP.md) - so jamn_app, which links both, is what
    // fetches it and passes it down. Typing this parameter properly would
    // mean adding that edge for one pointer.
    //
    // Returns an empty string on success, or a reason it could not start.
    // A failure is not fatal anywhere: it means no computer-keyboard
    // input, the same stance the app takes toward a missing sound card.
    std::string Start(void* nativeWindowHandle, KeyCallback onKey, FocusLostCallback onFocusLost);

    // Message thread. Safe to call when not running, and called by the
    // destructor - the callbacks must not outlive whatever they capture.
    void Stop();

    bool running() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace jamn::platform
