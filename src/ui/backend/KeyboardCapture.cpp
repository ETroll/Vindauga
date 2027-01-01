#include "KeyboardCapture.h"

#include <QGuiApplication>
#include <qpa/qplatformwindow_p.h>

#include <cstring>
#include <wayland-client.h>

#include "Logging.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"

namespace vindauga {

namespace {

// The capture currently requested. A second inhibitor for the same surface is a fatal
// protocol error, and an RdpItem can outlive its page's removal by the length of a page
// transition, so a new capture always ends the previous one first.
KeyboardCapture* s_current = nullptr;

QNativeInterface::QWaylandApplication* waylandApplication() {
    return qGuiApp ? qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>() : nullptr;
}

void onGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t) {
    if (std::strcmp(interface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) != 0)
        return;
    auto** manager = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1**>(data);
    if (!*manager) {
        *manager = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1*>(wl_registry_bind(
            registry, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
    }
}

void onGlobalRemove(void*, wl_registry*, uint32_t) {}

constexpr wl_registry_listener kRegistryListener = {onGlobal, onGlobalRemove};

} // namespace

void KeyboardCapture::onInhibitorActive(void* data, zwp_keyboard_shortcuts_inhibitor_v1*) {
    qCInfo(lcRdp) << "Keyboard capture: the desktop is passing its shortcuts to the session";
    static_cast<KeyboardCapture*>(data)->setActive(true);
}

void KeyboardCapture::onInhibitorInactive(void* data, zwp_keyboard_shortcuts_inhibitor_v1*) {
    qCInfo(lcRdp) << "Keyboard capture: the desktop has taken its shortcuts back";
    static_cast<KeyboardCapture*>(data)->setActive(false);
}

void KeyboardCapture::setActive(bool active) {
    if (active == m_active)
        return;
    m_active = active;
    if (m_changed)
        m_changed();
}

KeyboardCapture::~KeyboardCapture() {
    m_changed = nullptr;
    stop();
    if (m_waylandManager && waylandApplication())
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(m_waylandManager);
}

bool KeyboardCapture::start(QWindow* window) {
    if (m_requested)
        return true;
    if (!window)
        return false;
    if (s_current)
        s_current->stop();

    if (waylandApplication()) {
        m_requested = startWayland(window);
    } else if (window->setKeyboardGrabEnabled(true)) {
        m_grabbedWindow = window;
        m_requested = true;
    }
    if (!m_requested) {
        qCInfo(lcRdp) << "Keyboard capture is not available on this desktop";
        return false;
    }
    s_current = this;
    // A grab is in effect at once; on Wayland the inhibitor's events tell.
    if (m_grabbedWindow)
        setActive(true);
    return true;
}

void KeyboardCapture::stop() {
    if (!m_requested)
        return;
    m_requested = false;
    if (s_current == this)
        s_current = nullptr;
    if (m_grabbedWindow)
        m_grabbedWindow->setKeyboardGrabEnabled(false);
    m_grabbedWindow.clear();
    if (m_waylandInhibitor) {
        // Without an application the Wayland connection is already gone, and the proxy
        // with it.
        if (auto* app = waylandApplication()) {
            zwp_keyboard_shortcuts_inhibitor_v1_destroy(m_waylandInhibitor);
            wl_display_flush(app->display());
        }
        m_waylandInhibitor = nullptr;
    }
    setActive(false);
}

bool KeyboardCapture::startWayland(QWindow* window) {
    auto* app = waylandApplication();
    auto* waylandWindow = window->nativeInterface<QNativeInterface::Private::QWaylandWindow>();
    wl_surface* surface = waylandWindow ? waylandWindow->surface() : nullptr;
    wl_seat* seat = app->seat();
    if (!surface || !seat || !bindWaylandManager())
        return false;
    m_waylandInhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
        m_waylandManager, surface, seat);
    if (!m_waylandInhibitor)
        return false;
    static constexpr zwp_keyboard_shortcuts_inhibitor_v1_listener kInhibitorListener = {
        onInhibitorActive, onInhibitorInactive};
    zwp_keyboard_shortcuts_inhibitor_v1_add_listener(m_waylandInhibitor, &kInhibitorListener, this);
    wl_display_flush(app->display());
    return true;
}

// Looks the protocol up once. The lookup runs on an event queue of its own so that waiting
// for the answer does not dispatch any of Qt's events.
bool KeyboardCapture::bindWaylandManager() {
    if (m_waylandManagerLookedUp)
        return m_waylandManager != nullptr;
    m_waylandManagerLookedUp = true;

    wl_display* display = waylandApplication()->display();
    wl_event_queue* queue = wl_display_create_queue(display);
    auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
    wl_registry* registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    wl_registry_add_listener(registry, &kRegistryListener, &m_waylandManager);
    wl_display_roundtrip_queue(display, queue);
    // Inhibitors inherit the manager's queue; put it on the default one, which Qt
    // dispatches on the GUI thread.
    if (m_waylandManager)
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(m_waylandManager), nullptr);
    wl_registry_destroy(registry);
    wl_event_queue_destroy(queue);
    return m_waylandManager != nullptr;
}

} // namespace vindauga
