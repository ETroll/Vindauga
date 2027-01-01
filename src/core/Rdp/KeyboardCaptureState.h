#pragma once
#include <Qt>

namespace vindauga {

// Decides when the session should receive the desktop's own shortcuts (Alt+Tab, the
// Windows key, ...) and which key combination hands them back. Pure logic; the capture
// itself is done by KeyboardCapture in ui/. Not thread-safe; owned by the GUI thread.
class KeyboardCaptureState {
public:
    void setEnabled(bool enabled) {
        m_enabled = enabled;
        if (!enabled)
            m_released = false;
    }
    void setConnected(bool connected) {
        m_connected = connected;
        if (!connected)
            m_released = false;
    }
    void setItemFocused(bool focused) { m_itemFocused = focused; }
    // Leaving the window ends a manual release, so coming back captures again.
    void setWindowActive(bool active) {
        m_windowActive = active;
        if (!active)
            m_released = false;
    }

    // Whether the user can currently switch capture on or off with the shortcut. When this
    // is false the shortcut is an ordinary key combination and goes to the session.
    bool canToggle() const { return m_enabled && m_connected && m_itemFocused && m_windowActive; }
    void toggle() {
        if (canToggle())
            m_released = !m_released;
    }

    bool wantsCapture() const { return canToggle() && !m_released; }

    // Ctrl+Alt+Enter, on the main keyboard or the keypad.
    static bool isToggleShortcut(int key, Qt::KeyboardModifiers modifiers) {
        return (key == Qt::Key_Return || key == Qt::Key_Enter) &&
               (modifiers & ~Qt::KeypadModifier) == (Qt::ControlModifier | Qt::AltModifier);
    }

private:
    bool m_enabled = false;
    bool m_connected = false;
    bool m_itemFocused = false;
    bool m_windowActive = false;
    bool m_released = false;
};

} // namespace vindauga
