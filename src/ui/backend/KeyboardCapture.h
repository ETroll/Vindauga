#pragma once
#include <QPointer>
#include <QWindow>
#include <functional>
#include <utility>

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

    // Called whenever isActive() changes.
    void setChangedCallback(std::function<void()> callback) { m_changed = std::move(callback); }

    // Returns whether the request was made (or already stands). False when the desktop has
    // no support for it, in which case its shortcuts keep working as usual.
    bool start(QWindow* window);
    void stop();
    // Whether capture is in effect. On Wayland that is up to the compositor: it confirms a
    // request some time after start(), and can take its shortcuts back at any point.
    bool isActive() const { return m_active; }

private:
    static void onInhibitorActive(void* data, zwp_keyboard_shortcuts_inhibitor_v1*);
    static void onInhibitorInactive(void* data, zwp_keyboard_shortcuts_inhibitor_v1*);
    void setActive(bool active);
    bool startWayland(QWindow* window);
    bool bindWaylandManager();

    std::function<void()> m_changed;
    bool m_requested = false; // between start() and stop()
    bool m_active = false;
    QPointer<QWindow> m_grabbedWindow; // non-Wayland only
    bool m_waylandManagerLookedUp = false;
    zwp_keyboard_shortcuts_inhibit_manager_v1* m_waylandManager = nullptr;
    zwp_keyboard_shortcuts_inhibitor_v1* m_waylandInhibitor = nullptr;
};

} // namespace vindauga
