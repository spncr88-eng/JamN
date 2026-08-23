#include "jamn_platform/key_capture.h"

// JUCE first, X11 second, and nothing after it. Xlib's headers #define
// bare names - KeyPress, Status, Bool, None - that collide with ordinary
// C++ identifiers, so anything that might use those has to be parsed
// before they land.
#include <juce_events/juce_events.h>

#if JUCE_LINUX
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#endif

namespace jamn::platform {

#if JUCE_LINUX

namespace {

// X11 keycodes for the kKeyPositions layout, in that order. Read out of
// this machine's own /usr/share/X11/xkb/keycodes/evdev rather than
// recalled: on any evdev-driven X server these are fixed, because they
// are the kernel's key numbers plus 8, and they describe *positions* -
// which is exactly what survives the user configuring AZERTY or Dvorak.
//
//   lower row: Z S X D C V G B H N J M , L . ; /
//   upper row: Q 2 W 3 E R 5 T 6 Y 7 U I 9 O 0 P
constexpr std::uint32_t kLinuxRawCodes[] = {
    52, 39, 53, 40, 54, 55, 42, 56, 43, 57, 44, 58, 59, 46, 60, 47, 61,
    24, 11, 25, 12, 26, 27, 14, 28, 15, 29, 16, 30, 31, 18, 32, 19, 33,
};

}  // namespace

class KeyCapture::Impl {
public:
    ~Impl() { Close(); }

    std::string Open(::Window window, KeyCallback onKey, FocusLostCallback onFocusLost) {
        Close();

        // Its own connection rather than JUCE's. JUCE's display is
        // reachable only through a native header the public
        // juce_gui_basics.h never includes, and a second client selecting
        // key events on a window another client already selected them on
        // does receive its own copy - verified with two xev processes on
        // one window, 2026-08-16, because the X11 spec's exclusive list
        // (SubstructureRedirect, ResizeRedirect, ButtonPress) not naming
        // the key masks is an argument, not a demonstration.
        display_ = XOpenDisplay(nullptr);
        if (display_ == nullptr) return "cannot open an X display";
        if (window == 0) {
            Close();
            return "no window handle";
        }

        window_ = window;
        onKey_ = std::move(onKey);
        onFocusLost_ = std::move(onFocusLost);

        // Without this, a held key arrives as repeated release+press
        // pairs and every repeat looks like the player retriggering the
        // note. Asking is not enough - the server reports whether it
        // took, and PumpPending's peek filter below is what covers the
        // case where it did not.
        // Plain int, not Bool: Xlib defines Bool as a macro expanding to
        // int, so a qualified ::Bool does not compile.
        int detectable = 0;
        XkbSetDetectableAutoRepeat(display_, True, &detectable);
        detectableAutoRepeat_ = detectable != 0;

        XSelectInput(display_, window_, KeyPressMask | KeyReleaseMask | FocusChangeMask);
        XFlush(display_);

        fd_ = ConnectionNumber(display_);
        // Pumped from JUCE's own event loop, so every callback lands on
        // the message thread and this needs no thread, no lock and no
        // shutdown race of its own.
        juce::LinuxEventLoop::registerFdCallback(fd_, [this](int) { PumpPending(); });

        // Anything the server queued between XSelectInput and the
        // registration: poll() only reports a *newly* readable fd, so an
        // event already sitting in the queue would wait for the next
        // keystroke to be noticed.
        PumpPending();
        return {};
    }

    void Close() {
        if (fd_ >= 0) {
            juce::LinuxEventLoop::unregisterFdCallback(fd_);
            fd_ = -1;
        }
        if (display_ != nullptr) {
            XCloseDisplay(display_);
            display_ = nullptr;
        }
        window_ = 0;
        onKey_ = nullptr;
        onFocusLost_ = nullptr;
    }

    bool running() const { return display_ != nullptr; }

private:
    // True if this KeyRelease is immediately followed by a KeyPress of
    // the same key at the same server time - which is what X11 auto-
    // repeat looks like when detectable auto-repeat is unavailable, and
    // is indistinguishable from a real release any other way.
    bool ReleaseIsARepeat(const XEvent& release) {
        if (detectableAutoRepeat_) return false;
        if (XEventsQueued(display_, QueuedAfterReading) == 0) return false;

        XEvent next;
        XPeekEvent(display_, &next);
        return next.type == KeyPress && next.xkey.time == release.xkey.time &&
               next.xkey.keycode == release.xkey.keycode;
    }

    void PumpPending() {
        if (display_ == nullptr) return;

        while (XPending(display_) > 0) {
            XEvent event;
            XNextEvent(display_, &event);

            switch (event.type) {
                case KeyPress:
                    if (onKey_) onKey_(static_cast<std::uint32_t>(event.xkey.keycode), true);
                    break;
                case KeyRelease:
                    // A repeat's release is dropped *and* its following
                    // press falls out as a press of a key already held,
                    // which KeyNoteInput filters. Both halves are needed:
                    // dropping only the press would leave the note off.
                    if (!ReleaseIsARepeat(event) && onKey_) {
                        onKey_(static_cast<std::uint32_t>(event.xkey.keycode), false);
                    }
                    break;
                case FocusOut:
                    if (onFocusLost_) onFocusLost_();
                    break;
                default:
                    break;
            }
        }
    }

    ::Display* display_ = nullptr;
    ::Window window_ = 0;
    int fd_ = -1;
    bool detectableAutoRepeat_ = false;
    KeyCallback onKey_;
    FocusLostCallback onFocusLost_;
};

bool KeyCapture::supported() { return true; }

const std::uint32_t* KeyCapture::LayoutRawCodes(std::size_t& count) {
    count = sizeof(kLinuxRawCodes) / sizeof(kLinuxRawCodes[0]);
    return kLinuxRawCodes;
}

std::string KeyCapture::Start(void* nativeWindowHandle, KeyCallback onKey, FocusLostCallback onFocusLost) {
    if (impl_ == nullptr) impl_ = std::make_unique<Impl>();
    // JUCE hands the X11 Window back as a void* holding the id itself,
    // not a pointer to it - see LinuxComponentPeer::getNativeHandle.
    return impl_->Open(reinterpret_cast<::Window>(nativeWindowHandle), std::move(onKey), std::move(onFocusLost));
}

#else

// Windows and macOS are T6.1 step 4 and are not written yet. Compiles to
// a backend that reports itself unsupported rather than to nothing, so
// jamn_app needs no per-platform code of its own: a window with no
// keyboard input is a working window, the mouse still plays, and the
// piano is unaffected.
class KeyCapture::Impl {
public:
    void Close() {}
    bool running() const { return false; }
};

bool KeyCapture::supported() { return false; }

const std::uint32_t* KeyCapture::LayoutRawCodes(std::size_t& count) {
    count = 0;
    return nullptr;
}

std::string KeyCapture::Start(void*, KeyCallback, FocusLostCallback) {
    return "no keyboard capture backend on this platform yet";
}

#endif

KeyCapture::KeyCapture() = default;

KeyCapture::~KeyCapture() {
    Stop();
}

void KeyCapture::Stop() {
    if (impl_ != nullptr) impl_->Close();
}

bool KeyCapture::running() const {
    return impl_ != nullptr && impl_->running();
}

}  // namespace jamn::platform
