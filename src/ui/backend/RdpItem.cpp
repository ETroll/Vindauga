#include "RdpItem.h"

#include <QCursor>
#include <QFocusEvent>
#include <QHoverEvent>
#include <QKeyEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QQuickWindow>
#include <QWheelEvent>
#include <algorithm>

#include "DesktopFeatures.h"
#include "Logging.h"
#include "RdpRenderNode.h"

namespace vindauga {

RdpItem::RdpItem(QQuickItem* parent) : QQuickItem(parent) {
    setAcceptedMouseButtons(Qt::AllButtons);
    setAcceptHoverEvents(true);
    setFlag(QQuickItem::ItemAcceptsInputMethod, true);
    setFlag(QQuickItem::ItemIsFocusScope, true);
    // QQuickPaintedItem sets this internally; a raw QQuickItem does not, and without it
    // updatePaintNode() is never called and the item stays invisible.
    setFlag(QQuickItem::ItemHasContents, true);

    // See m_resizeDebounceTimer in RdpItem.h. 200 ms is long enough to collapse a whole
    // window-drag/WM-animation sequence into one resize request, short enough to still
    // feel responsive for a single deliberate resize.
    m_resizeDebounceTimer.setSingleShot(true);
    m_resizeDebounceTimer.setInterval(200);
    connect(&m_resizeDebounceTimer, &QTimer::timeout, this,
            [this]() { requestRemoteResize(m_pendingResizeSize); });

    // Used only when m_frameBufferMs > 0; see onFrameReady(). The interval is not set
    // here but from onFrameReady() before each start(), since m_frameBufferMs is a live
    // Q_PROPERTY that can change during a session.
    m_frameBufferTimer.setSingleShot(true);
    connect(&m_frameBufferTimer, &QTimer::timeout, this, &RdpItem::drainPendingFrames);

    connect(this, &QQuickItem::activeFocusChanged, this, [this](bool focused) {
        m_captureState.setItemFocused(focused);
        updateKeyboardCapture();
    });
    m_keyboardCapture.setChangedCallback([this]() { onKeyboardCaptureChanged(); });
}

RdpItem::~RdpItem() {
    // ~QQuickItem can still take focus away from the item, and the members these handlers
    // use are gone by then.
    disconnect(this, &QQuickItem::activeFocusChanged, this, nullptr);
    disconnect(m_windowActiveConnection);
    m_keyboardCapture.setChangedCallback(nullptr);
}

void RdpItem::setAadTokenProvider(AadTokenProvider* provider) {
    m_aadTokenProvider = provider;
    m_aadTokenProviderObject = nullptr;
    emit aadTokenProviderChanged();
}

QObject* RdpItem::aadTokenProviderObject() const {
    return m_aadTokenProviderObject;
}

void RdpItem::setAadTokenProviderObject(QObject* object) {
    if (object == m_aadTokenProviderObject)
        return;
    auto* provider = dynamic_cast<AadTokenProvider*>(object);
    if (object && !provider)
        qCWarning(lcRdp) << "aadTokenProvider object does not implement AadTokenProvider; ignoring";
    m_aadTokenProvider = provider;
    m_aadTokenProviderObject = provider ? object : nullptr;
    emit aadTokenProviderChanged();
}

void RdpItem::setCaptureKeyboard(bool value) {
    if (value == m_captureKeyboard)
        return;
    m_captureKeyboard = value;
    m_captureState.setEnabled(value);
    updateKeyboardCapture();
    emit captureKeyboardChanged();
}

void RdpItem::updateKeyboardCapture() {
    if (m_captureState.wantsCapture())
        m_keyboardCapture.start(window());
    else
        m_keyboardCapture.stop();
}

void RdpItem::onKeyboardCaptureChanged() {
    emit keyboardCapturedChanged();
    if (keyboardCaptured() && !m_captureAnnounced) {
        m_captureAnnounced = true;
        emit keyboardCaptureAnnounced(true);
    }
}

void RdpItem::toggleKeyboardCapture() {
    if (!m_captureState.canToggle())
        return;
    // Keys held for the shortcut are down in the session too; let go of them there.
    releaseHeldInput();
    if (m_captureState.wantsCapture() && !keyboardCaptured()) {
        // The desktop has not granted capture, or has taken it back. There is nothing to
        // release, so the user means to capture: make a new request.
        m_keyboardCapture.stop();
    } else {
        m_captureState.toggle();
    }
    // Turning capture on is announced once the desktop confirms it.
    m_captureAnnounced = false;
    updateKeyboardCapture();
    if (!m_captureState.wantsCapture())
        emit keyboardCaptureAnnounced(false);
}

bool RdpItem::canMinimize() const {
    return desktopSupportsMinimize(qEnvironmentVariable("XDG_CURRENT_DESKTOP"));
}

void RdpItem::toggleFullScreen() {
    if (QQuickWindow* w = window())
        w->setWindowStates(w->windowStates() ^ Qt::WindowFullScreen);
}

void RdpItem::minimizeWindow() {
    if (QQuickWindow* w = window())
        w->setWindowStates(w->windowStates() | Qt::WindowMinimized);
}

void RdpItem::sendCtrlAltDel() {
    if (!m_session || !m_connected)
        return;
    // X11 keycodes, as RdpSession::sendKeyEvent expects: left Ctrl, left Alt, Delete.
    const QList<PressedInputTracker::KeyEvent> events = m_pressedInput.chord({37, 64, 119});
    QMetaObject::invokeMethod(
        m_session.get(),
        [session = m_session.get(), events]() {
            for (const auto& event : events)
                session->sendKeyEvent(event.nativeScanCode, event.down, false);
        },
        Qt::QueuedConnection);
    m_session->requestWakeUp();
}

void RdpItem::connectToSession(const QString& rdpText, const QString& connectionId) {
    if (m_session && m_connected) {
        qCWarning(lcRdp) << "connectToSession() called while a session is already "
                             "connected — ignoring";
        return;
    }
    m_rdpText = rdpText;
    m_connectionId = connectionId;
    // A fresh attempt by the user: start from the sign-in domain that worked last time
    // for this connection and allow one automatic retry with the other one (see the
    // disconnected handler in startSession()).
    m_rdstlsPrompt.setConnectionKey(connectionId);
    m_useAlternateLogonDomain = m_rdstlsPrompt.storedUseAlternateLogonDomain();
    m_triedOtherLogonDomain = false;
    if (!m_failureDetails.isEmpty()) {
        m_failureDetails.clear();
        emit failureDetailsChanged();
    }
    startSession();
}

void RdpItem::startSession() {
    const QString& rdpText = m_rdpText;
    const QString& connectionId = m_connectionId;
    // Reusing the same RdpItem for a retry: the previous session has finished (the
    // callers guarantee it is not connected). It is cleaned up (stop() + thread join in
    // ~RdpSession()) before a new one is created; RdpSession does not support
    // reconnecting a live session.
    m_session.reset();
    // Do not let the previous session's last frame linger in RdpRenderNode's GPU texture
    // (e.g. as a frozen image behind the error card). With m_desktopSize empty,
    // updatePaintNode() returns nullptr and Qt deletes the old node; the item stays blank
    // until the new session's first DesktopResize arrives.
    m_desktopSize = QSize();
    m_pendingFrames.clear();
    m_pendingRenderPatches.clear();
    m_pendingPatchBytes = 0;
    m_mirror = QImage();
    m_pressedInput.clear();
    update();

    m_session = std::make_unique<RdpSession>(rdpText, QString());
    if (!m_session->contextValid()) {
        qCWarning(lcRdp) << "Invalid .rdp content — context was not created";
        m_session.reset();
        return;
    }
    m_session->setAadInteractiveAuth(&m_aadAuth);
    if (m_aadTokenProvider)
        m_session->setAadTokenProvider(m_aadTokenProvider);
    m_session->setRdstlsCredentialPrompt(&m_rdstlsPrompt);
    m_session->setCertificatePrompt(&m_certPrompt);
    m_session->setPreventSessionLockSeconds(m_preventSessionLockSeconds);
    m_session->setUseAlternateLogonDomain(m_useAlternateLogonDomain);

    // Show the AAD web view, the RDSTLS dialog and the certificate prompt as overlays
    // inside our window rather than as separate top-level windows. Falls back to a
    // separate window if window() is null (item not in a scene yet).
    m_aadAuth.setHostWindow(window());
    m_rdstlsPrompt.setHostWindow(window());
    m_certPrompt.setHostWindow(window());

    // Shared credential key for both handlers, so the RDSTLS dialog can be skipped and
    // the AAD web view autofilled with the same stored credentials. See CredentialStore.
    m_aadAuth.setConnectionKey(connectionId);
    m_rdstlsPrompt.setConnectionKey(connectionId);

    // The RDSTLS stage (where credentials are captured and stored) comes after the AAD
    // stage in the freerdp_connect() sequence, so for a brand-new connection the keychain
    // would still be empty when the AAD web view loads and autofill would not work on
    // the first attempt. Ask proactively here, before session->start():
    // requestCredentials() checks the keychain first, so this is either an instant cache
    // hit or shows the dialog once and stores the result. Either way credentials are
    // available before the AAD web view loads.
    if (!connectionId.isEmpty()) {
        const QStringList creds =
            m_rdstlsPrompt.requestCredentials(QString(), QStringLiteral("AzureAD"));
        if (creds.size() != 3) {
            qCDebug(lcRdp) << "User cancelled credential entry before the connection started";
            m_session.reset();
            emit sessionDisconnected(tr("Cancelled"));
            return;
        }
    }

    m_everConnected = false;
    connect(m_session.get(), &RdpSession::frameReady, this, &RdpItem::onFrameReady);
    connect(m_session.get(), &RdpSession::desktopResized, this, &RdpItem::onDesktopResized);
    connect(m_session.get(), &RdpSession::cursorChanged, this, &RdpItem::onCursorChanged);
    connect(m_session.get(), &RdpSession::cursorHidden, this, &RdpItem::onCursorHidden);
    connect(m_session.get(), &RdpSession::cursorReset, this, &RdpItem::onCursorReset);
    connect(m_session.get(), &RdpSession::connected, this, [this]() {
        // The automatic retry with the other sign-in domain is what got us in: remember
        // it for this connection so the next connect starts with it.
        if (!m_everConnected && m_triedOtherLogonDomain) {
            qCInfo(lcRdp) << "Desktop sign-in succeeded with the"
                          << (m_useAlternateLogonDomain ? "alternate" : "primary")
                          << "domain — remembering it for this connection";
            m_rdstlsPrompt.storeUseAlternateLogonDomain(m_useAlternateLogonDomain);
        }
        m_connected = true;
        m_everConnected = true;
        // The AAD/RDSTLS overlay takes Quick scene focus, and nothing gives it back to
        // RdpItem when the overlay is removed. connected() is the point where that is
        // guaranteed to be over, so reclaim focus here.
        forceActiveFocus();
        if (window())
            window()->requestActivate();
        // Sync the remote resolution to our actual (HiDPI-corrected) window size right
        // away rather than waiting for a later geometryChange; otherwise the session would
        // always start in the .rdp file's baked-in default resolution (typically 1024x768).
        requestRemoteResize(boundingRect().size());
        emit sessionConnected();
        m_captureAnnounced = false;
        m_captureState.setConnected(true);
        updateKeyboardCapture();
    });
    connect(m_session.get(), &RdpSession::disconnected, this, [this](const QString& reason) {
        m_connected = false;
        m_captureState.setConnected(false);
        updateKeyboardCapture();
        // The server releases everything when the session ends; nothing left to release.
        m_pressedInput.clear();
        // Do not let an RDP pointer shape from the finished session linger over the UI
        // shown afterwards.
        unsetCursor();
        // The host rejected the username/password before the session ever came up, and
        // the domain sent with them was our guess ("AzureAD" or empty, see
        // resolveLogonIdentity): the guess may be what was wrong, not the password. Try
        // once more with the other domain before bothering the user. Limited to one
        // retry per user-initiated connect so a genuinely wrong password costs at most
        // two failed logons, and to connections with a keychain key so the retry reuses
        // the credentials just entered instead of asking for them again. The retry is
        // queued: this handler runs inside a signal from the session it would destroy.
        if (!m_everConnected && !m_triedOtherLogonDomain && !m_connectionId.isEmpty() &&
            m_session && m_session->failedAtLogon() && m_session->logonDomainWasGuessed()) {
            m_triedOtherLogonDomain = true;
            m_useAlternateLogonDomain = !m_useAlternateLogonDomain;
            qCInfo(lcRdp) << "Desktop sign-in was rejected — retrying once with the"
                          << (m_useAlternateLogonDomain ? "alternate" : "primary") << "domain";
            QMetaObject::invokeMethod(this, &RdpItem::startSession, Qt::QueuedConnection);
            return;
        }
        if (!m_everConnected && m_session) {
            const QString details = m_session->failureDetails();
            if (details != m_failureDetails) {
                m_failureDetails = details;
                emit failureDetailsChanged();
            }
        }
        // The session never connected and cached RDSTLS credentials were used without
        // showing the dialog: most likely they are stale or wrong (e.g. a password change).
        // Invalidate them so the next attempt asks again instead of failing identically.
        if (!m_everConnected && m_rdstlsPrompt.usedCachedCredentialsLastAttempt()) {
            qCDebug(lcRdp) << "Cached RDSTLS credentials did not lead to a "
                              "successful session — removing them from keychain";
            m_rdstlsPrompt.clearCachedCredentials();
        }
        emit sessionDisconnected(reason);
    });
    connect(m_session.get(), &RdpSession::reconnecting, this,
            [this](const QString& what, int attempt, int maxAttempts) {
                emit sessionReconnecting(what, attempt, maxAttempts);
            });

    m_session->start();
    forceActiveFocus();
}

QSGNode* RdpItem::updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData*) {
    // Check m_desktopSize.isEmpty() unconditionally, whether or not oldNode exists.
    // Returning nullptr when no resolution is known yet (or it was just reset by
    // connectToSession()) makes Qt Quick delete oldNode itself; it must not be deleted
    // manually.
    if (m_desktopSize.isEmpty() || !window())
        return nullptr;

    auto* node = static_cast<RdpRenderNode*>(oldNode);
    if (!node)
        node = new RdpRenderNode(window());

    // Hand this burst's damage regions plus the current item size and desktop resolution
    // straight to the render node; there is no CPU-side compositing. Called
    // unconditionally: setContent() works out what actually changed, and
    // m_pendingRenderPatches is usually empty for a pure geometry update.
    node->setContent(boundingRect(), m_desktopSize, m_pendingRenderPatches);
    m_pendingRenderPatches.clear();
    m_pendingPatchBytes = 0;
    return node;
}

void RdpItem::onFrameReady(const QList<std::pair<QImage, QRect>>& regions) {
    // Deliberately cheap; see m_pendingFrames in RdpItem.h. regions is a whole batch
    // from one EndPaint call (possibly several disjoint rects); append(QList) adds them
    // all.
    m_pendingFrames.append(regions);
    if (!m_frameDrainScheduled) {
        m_frameDrainScheduled = true;
        // With frame buffering enabled, wait m_frameBufferMs after the first frame of
        // the burst before draining, instead of draining as soon as the GUI thread is
        // free: a jitter buffer that deliberately collects more frames than plain
        // coalescing would, trading a little latency for smoother delivery.
        // m_frameBufferMs is read live; a change while the timer is already running
        // affects the next burst, not the current one. Like the coalescing itself this
        // is not bounded backpressure: a long buffer at a high frame rate can accumulate
        // many QImages before one heavy drain.
        if (m_frameBufferMs > 0)
            m_frameBufferTimer.start(m_frameBufferMs);
        else
            QMetaObject::invokeMethod(this, &RdpItem::drainPendingFrames, Qt::QueuedConnection);
    }
}

void RdpItem::drainPendingFrames() {
    m_frameDrainScheduled = false;
    if (m_pendingFrames.isEmpty())
        return;

    // No CPU-side compositing: every damage region is moved as-is to
    // m_pendingRenderPatches (consumed by updatePaintNode()), and RdpRenderNode uploads
    // it straight into the GPU texture. Only one update() round per burst, not one per
    // incoming frame.
    if (m_desktopSize.isValid() && !m_desktopSize.isEmpty() &&
        m_mirror.size() != m_desktopSize) {
        m_mirror = QImage(m_desktopSize, QImage::Format_ARGB32);
        m_mirror.fill(Qt::black);
    }
    if (!m_mirror.isNull()) {
        QPainter painter(&m_mirror);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        for (const auto& [image, rect] : m_pendingFrames)
            painter.drawImage(rect.topLeft(), image);
    }
    for (const auto& frame : m_pendingFrames)
        m_pendingPatchBytes += frame.first.sizeInBytes();
    m_pendingRenderPatches.append(m_pendingFrames);
    m_pendingFrames.clear();

    if (m_pendingPatchBytes > kMaxPendingPatchBytes && !m_mirror.isNull()) {
        QRect bounds;
        for (const auto& frame : m_pendingRenderPatches)
            bounds = bounds.united(frame.second);
        bounds = bounds.intersected(m_mirror.rect());
        const qsizetype dropped = m_pendingRenderPatches.size();
        m_pendingRenderPatches.clear();
        if (!bounds.isEmpty()) {
            m_pendingRenderPatches.append({m_mirror.copy(bounds), bounds});
            m_pendingPatchBytes = m_pendingRenderPatches.constFirst().first.sizeInBytes();
        } else {
            m_pendingPatchBytes = 0;
        }
        ++m_collapseCount;
        if (m_collapseCount <= 3 || m_collapseCount % 100 == 0)
            qCInfo(lcRdp) << "Frame queue passed" << kMaxPendingPatchBytes / (1024 * 1024)
                          << "MiB (window probably not being drawn); collapsed" << dropped
                          << "patches into" << bounds << "- collapse #" << m_collapseCount;
    }
    update();
}

void RdpItem::onDesktopResized(QSize size) {
    // Info level so resolution/input problems can be diagnosed at the default log level.
    // The item's own (logical) size and devicePixelRatio are logged alongside: the scale
    // factor used by mapToRemote() and the cursor code is the ratio between the two, not
    // `size` alone.
    qCInfo(lcRdp) << "Remote desktop resized:" << size << "— item:" << boundingRect().size()
                  << "dpr:" << (window() ? window()->devicePixelRatio() : -1.0);
    // RdpRenderNode rebuilds and clears its GPU texture when it sees the new desktopSize
    // via setContent(), so old content from a larger resolution does not linger around
    // new, smaller damage regions. Pending patches in the previous resolution are
    // discarded here as well: FreeRDP never sends a surface command for the new
    // resolution before the DesktopResize PDU has been processed, so everything queued
    // here is stale.
    if (m_desktopSize != size) {
        m_desktopSize = size;
        m_pendingFrames.clear();
        m_pendingRenderPatches.clear();
        m_pendingPatchBytes = 0;
        m_mirror = QImage();
        m_sinceResize.start();
        applyCursor();
        update();
    }
}

void RdpItem::onCursorChanged(const QImage& image, const QPoint& hotspot) {
    if (image.isNull())
        return;
    m_cursorMode = CursorMode::Image;
    m_cursorImage = image;
    m_cursorHotspot = hotspot;
    if (m_sinceResize.isValid() && m_sinceResize.elapsed() < 10000)
        qCInfo(lcRdp) << "Cursor shape from server" << image.size() << "hotspot" << hotspot
                      << m_sinceResize.elapsed() << "ms after resize";
    applyCursor();
}

void RdpItem::onCursorHidden() {
    m_cursorMode = CursorMode::Hidden;
    if (m_sinceResize.isValid() && m_sinceResize.elapsed() < 10000)
        qCInfo(lcRdp) << "Server hid the cursor" << m_sinceResize.elapsed() << "ms after resize";
    applyCursor();
}

void RdpItem::onCursorReset() {
    m_cursorMode = CursorMode::Default;
    if (m_sinceResize.isValid() && m_sinceResize.elapsed() < 10000)
        qCInfo(lcRdp) << "Server reset the cursor to default" << m_sinceResize.elapsed()
                      << "ms after resize";
    applyCursor();
}

void RdpItem::applyCursor() {
    switch (m_cursorMode) {
    case CursorMode::Default:
        unsetCursor();
        return;
    case CursorMode::Hidden:
        setCursor(Qt::BlankCursor);
        return;
    case CursorMode::Image:
        break;
    }
    // The image is in remote pixel size (m_desktopSize), which is not necessarily 1:1
    // with the item's logical coordinates (RdpRenderNode draws the desktop scaled to
    // boundingRect(); see mapToRemote), so the pointer is scaled by the same ratio. Done on
    // the image itself instead of through QPixmap::setDevicePixelRatio(): a fractional
    // ratio just below 1 (the server rounds 1261 to 1260 wide) left the pointer invisible
    // on Wayland. Within 2% of 1:1 the image is used unscaled.
    QImage image = m_cursorImage;
    QPoint hotspot = m_cursorHotspot;
    qreal ratio = 1.0;
    if (!m_desktopSize.isEmpty() && width() > 0)
        ratio = width() / static_cast<qreal>(m_desktopSize.width());
    if (qAbs(ratio - 1.0) > 0.02 && ratio > 0.0) {
        const QSize target(qMax(1, qRound(image.width() * ratio)),
                           qMax(1, qRound(image.height() * ratio)));
        image = image.scaled(target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        hotspot = QPoint(qRound(hotspot.x() * ratio), qRound(hotspot.y() * ratio));
    }
    if (m_sinceResize.isValid() && m_sinceResize.elapsed() < 10000)
        qCInfo(lcRdp) << "applyCursor: ratio" << ratio << "->" << image.size() << "hotspot" << hotspot;
    setCursor(QCursor(QPixmap::fromImage(image), hotspot.x(), hotspot.y()));
}

QPoint RdpItem::mapToRemote(const QPointF& itemPos) const {
    if (m_desktopSize.isEmpty() || width() <= 0 || height() <= 0)
        return itemPos.toPoint();
    const qreal sx = static_cast<qreal>(m_desktopSize.width()) / width();
    const qreal sy = static_cast<qreal>(m_desktopSize.height()) / height();
    return QPoint(static_cast<int>(itemPos.x() * sx), static_cast<int>(itemPos.y() * sy));
}

void RdpItem::mousePressEvent(QMouseEvent* event) {
    forceActiveFocus();
    if (!m_session) {
        event->ignore();
        return;
    }
    const QPoint pos = mapToRemote(event->position());
    const Qt::MouseButton button = event->button();
    m_lastRemotePointer = pos;
    m_pressedInput.buttonDown(button);
    QMetaObject::invokeMethod(
        m_session.get(),
        [session = m_session.get(), pos, button]() { session->sendMouseButtonEvent(pos, button, true); },
        Qt::QueuedConnection);
    // See RdpSession::requestWakeUp(): avoids a click waiting up to 100 ms for
    // runConnectionLoop()'s next wake-up.
    m_session->requestWakeUp();
    event->accept();
}

void RdpItem::mouseMoveEvent(QMouseEvent* event) {
    if (!m_session) {
        event->ignore();
        return;
    }
    // queueMouseMove() coalesces (last position wins) and signals the wake event itself;
    // queueing one invokeMethod per mouse move gave a jerky pointer after an idle period.
    m_lastRemotePointer = mapToRemote(event->position());
    m_session->queueMouseMove(m_lastRemotePointer);
    event->accept();
}

void RdpItem::mouseReleaseEvent(QMouseEvent* event) {
    if (!m_session) {
        event->ignore();
        return;
    }
    const QPoint pos = mapToRemote(event->position());
    const Qt::MouseButton button = event->button();
    m_lastRemotePointer = pos;
    m_pressedInput.buttonUp(button);
    QMetaObject::invokeMethod(
        m_session.get(),
        [session = m_session.get(), pos, button]() { session->sendMouseButtonEvent(pos, button, false); },
        Qt::QueuedConnection);
    m_session->requestWakeUp();
    event->accept();
}

void RdpItem::hoverMoveEvent(QHoverEvent* event) {
    if (!m_session) {
        event->ignore();
        return;
    }
    m_session->queueMouseMove(mapToRemote(event->position()));
    event->accept();
}

void RdpItem::wheelEvent(QWheelEvent* event) {
    if (!m_session) {
        event->ignore();
        return;
    }
    const QPoint pos = mapToRemote(event->position());
    const int deltaY = event->angleDelta().y();
    QMetaObject::invokeMethod(
        m_session.get(),
        [session = m_session.get(), pos, deltaY]() { session->sendWheelEvent(pos, deltaY); },
        Qt::QueuedConnection);
    m_session->requestWakeUp();
    event->accept();
}

void RdpItem::keyPressEvent(QKeyEvent* event) {
    if (!m_session) {
        event->ignore();
        return;
    }
    const quint32 scanCode = static_cast<quint32>(event->nativeScanCode());
    const bool autoRepeat = event->isAutoRepeat();
    if (m_captureShortcutKey != 0 && scanCode == m_captureShortcutKey && autoRepeat) {
        event->accept();
        return;
    }
    if (!autoRepeat && m_captureState.canToggle() &&
        KeyboardCaptureState::isToggleShortcut(event->key(), event->modifiers())) {
        m_captureShortcutKey = scanCode;
        toggleKeyboardCapture();
        event->accept();
        return;
    }
    m_pressedInput.keyDown(scanCode);
    QMetaObject::invokeMethod(
        m_session.get(),
        [session = m_session.get(), scanCode, autoRepeat]() {
            session->sendKeyEvent(scanCode, true, autoRepeat);
        },
        Qt::QueuedConnection);
    m_session->requestWakeUp();
    event->accept();
}

void RdpItem::keyReleaseEvent(QKeyEvent* event) {
    if (!m_session) {
        event->ignore();
        return;
    }
    const quint32 scanCode = static_cast<quint32>(event->nativeScanCode());
    const bool autoRepeat = event->isAutoRepeat();
    if (m_captureShortcutKey != 0 && scanCode == m_captureShortcutKey) {
        // On X11 every repeat is a release/press pair; only the last release is real.
        if (!autoRepeat)
            m_captureShortcutKey = 0;
        event->accept();
        return;
    }
    m_pressedInput.keyUp(scanCode);
    QMetaObject::invokeMethod(
        m_session.get(),
        [session = m_session.get(), scanCode, autoRepeat]() {
            session->sendKeyEvent(scanCode, false, autoRepeat);
        },
        Qt::QueuedConnection);
    m_session->requestWakeUp();
    event->accept();
}

void RdpItem::focusOutEvent(QFocusEvent* event) {
    releaseHeldInput();
    QQuickItem::focusOutEvent(event);
}

void RdpItem::itemChange(ItemChange change, const ItemChangeData& value) {
    QQuickItem::itemChange(change, value);
    if (change != ItemSceneChange)
        return;
    QObject::disconnect(m_windowActiveConnection);
    m_keyboardCapture.stop(); // belongs to the previous window
    m_captureState.setWindowActive(value.window && value.window->isActive());
    if (QQuickWindow* newWindow = value.window) {
        // Focus moving inside the scene is covered by focusOutEvent. Losing activation
        // of the whole window (lock screen, another application) is not, and the key-up
        // then goes elsewhere.
        m_windowActiveConnection =
            connect(newWindow, &QWindow::activeChanged, this, [this, newWindow]() {
                if (!newWindow->isActive()) {
                    releaseHeldInput();
                    m_captureShortcutKey = 0;
                }
                m_captureState.setWindowActive(newWindow->isActive());
                updateKeyboardCapture();
            });
    }
}

void RdpItem::releaseHeldInput() {
    const PressedInputTracker::Releases releases = m_pressedInput.takeAll();
    // Not gated on m_connected: a press may already be queued to the session worker
    // while the connection is still being set up, and its release must follow it.
    if (releases.isEmpty() || !m_session)
        return;
    QMetaObject::invokeMethod(
        m_session.get(),
        [session = m_session.get(), releases, pos = m_lastRemotePointer]() {
            for (quint32 scanCode : releases.keys)
                session->sendKeyEvent(scanCode, false, false);
            for (Qt::MouseButton button : releases.buttons)
                session->sendMouseButtonEvent(pos, button, false);
        },
        Qt::QueuedConnection);
    m_session->requestWakeUp();
}

void RdpItem::geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) {
    QQuickItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() != oldGeometry.size())
        applyCursor();
    if (m_session && m_connected && newGeometry.size() != oldGeometry.size()) {
        // Do not send a resize request for every intermediate geometry during a window
        // drag or WM animation; only once the geometry has been unchanged for the timer
        // interval. start() on a running single-shot timer restarts it, so a rapid
        // sequence of calls collapses to one request sent interval() ms after the
        // geometry stopped changing.
        m_pendingResizeSize = newGeometry.size();
        m_resizeDebounceTimer.start();
    }
}

void RdpItem::requestRemoteResize(const QSizeF& logicalSize) {
    if (!m_session)
        return;
    const qreal dpr = window() ? window()->devicePixelRatio() : 1.0;
    const QSize size = (logicalSize * dpr).toSize();
    // Scaling (DesktopScaleFactor/DeviceScaleFactor, see RdpSession::requestResize) is
    // sent as something other than 100% only if the user enabled it in settings
    // (m_useDisplayScaleFactor); by default only the pixel count is scaled, never the DPI
    // metadata.
    const qreal scale = m_useDisplayScaleFactor ? dpr : 1.0;
    // Info level so the whole resize chain (this line, RdpSession::requestResize,
    // onDesktopResized) is visible at the default log level.
    qCInfo(lcRdp) << "requestRemoteResize: logical" << logicalSize << "× dpr" << dpr << "=" << size
                  << "scale=" << scale << "(useDisplayScaleFactor=" << m_useDisplayScaleFactor << ")";
    QMetaObject::invokeMethod(
        m_session.get(),
        [session = m_session.get(), size, scale]() { session->requestResize(size, scale); },
        Qt::QueuedConnection);
}

} // namespace vindauga
