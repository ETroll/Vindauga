#pragma once
#include <QPointer>
#include <QWindow>

struct zwp_keyboard_shortcuts_inhibit_manager_v1;
struct zwp_keyboard_shortcuts_inhibitor_v1;

namespace vindauga {

// Asks the desktop to send its own shortcuts (Alt+Tab, the Windows key, ...) to a window
// instead of acting on them.
//
// Wayland: the keyboard-shortcuts-inhibit protocol, spoken directly because Qt's Wayland
// plugin does not implement QWindow::setKeyboardGrabEnabled(). The compositor applies it
// only while the window has keyboard focus and may keep some shortcuts for itself.
// Other platforms: QWindow::setKeyboardGrabEnabled().
//
// GUI thread only.
class KeyboardCapture {
public:
    KeyboardCapture() = default;
    ~KeyboardCapture();
    KeyboardCapture(const KeyboardCapture&) = delete;
    KeyboardCapture& operator=(const KeyboardCapture&) = delete;

    // Returns whether the request was made. False when the desktop has no support for it,
    // in which case its shortcuts keep working as usual.
    bool start(QWindow* window);
    void stop();
    bool isActive() const { return m_active; }

private:
    bool startWayland(QWindow* window);
    bool bindWaylandManager();

    bool m_active = false;
    QPointer<QWindow> m_grabbedWindow; // non-Wayland only
    bool m_waylandManagerLookedUp = false;
    zwp_keyboard_shortcuts_inhibit_manager_v1* m_waylandManager = nullptr;
    zwp_keyboard_shortcuts_inhibitor_v1* m_waylandInhibitor = nullptr;
};

} // namespace vindauga
