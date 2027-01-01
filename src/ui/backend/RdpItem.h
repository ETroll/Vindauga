#pragma once
#include <QElapsedTimer>
#include <QImage>
#include <QList>
#include <QQuickItem>
#include <QSizeF>
#include <QString>
#include <QTimer>
#include <QtQml/qqmlregistration.h>
#include <memory>
#include <utility>

#include "AadWebAuthenticator.h"
#include "CertificateTrustDialog.h"
#include "KeyboardCapture.h"
#include "RdstlsCredentialDialog.h"
#include "Rdp/KeyboardCaptureState.h"
#include "Rdp/PressedInputTracker.h"
#include "Rdp/RdpSession.h"

class QSGNode;
class QFocusEvent;
class QWindow;

namespace vindauga {

// Qt Quick item that displays and drives one RDP session. Owns one RdpSession (created
// in connectToSession) plus the two concrete handlers it needs (AadWebAuthenticator and
// RdstlsCredentialDialog). Mouse/keyboard/wheel/geometry events are forwarded to
// RdpSession via QMetaObject::invokeMethod(..., Qt::QueuedConnection), since RdpSession
// lives on its own QThread.
//
// Rendering: a raw QQuickItem with updatePaintNode() rather than QQuickPaintedItem.
// There is no CPU-side compositing at all: every incoming damage region (already a
// precise (QImage, QRect) list from FreeRDP's GDI, see RdpSession) is passed straight to
// RdpRenderNode, which uploads it to its exact place in a persistent GPU texture.
// m_desktopSize (from onDesktopResized) is the authoritative source of the desktop's
// dimensions for mapToRemote() and cursor scaling.
class RdpItem : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    // Set from QML (bound to AppController::useDisplayScaleFactor). MEMBER keeps the
    // property and the field in sync without a setter pair. Default false keeps the
    // always-100% behaviour if RdpItem is instantiated without setting it.
    Q_PROPERTY(bool useDisplayScaleFactor MEMBER m_useDisplayScaleFactor)
    // Set from QML (bound to AppController::frameBufferMs). Number of milliseconds
    // onFrameReady() waits after the first frame of a burst before drawing (see
    // m_frameBufferTimer); collects more frames than plain coalescing would, at the cost
    // of that much extra visual latency. Default 0 (off: draw as soon as possible).
    Q_PROPERTY(int frameBufferMs MEMBER m_frameBufferMs)
    // Set from QML (bound to AppController::preventSessionLockSeconds); applied to each
    // session created by connectToSession (see RdpSession::setPreventSessionLockSeconds).
    Q_PROPERTY(int preventSessionLockSeconds MEMBER m_preventSessionLockSeconds)
    // Set from QML (bound to AppController::captureKeyboard). Whether the desktop's own
    // shortcuts (Alt+Tab, the Windows key, ...) go to the session while it has focus.
    // Takes effect immediately. Default false if RdpItem is instantiated without setting it.
    Q_PROPERTY(bool captureKeyboard READ captureKeyboard WRITE setCaptureKeyboard NOTIFY
                   captureKeyboardChanged)
    // Whether the desktop's shortcuts currently go to the session, as far as the desktop has
    // told us (see KeyboardCapture::isActive).
    Q_PROPERTY(bool keyboardCaptured READ keyboardCaptured NOTIFY keyboardCapturedChanged)
    // Whether minimizeWindow() does anything on this desktop.
    Q_PROPERTY(bool canMinimize READ canMinimize CONSTANT)
    // Silent token source for every session created by connectToSession, as a QObject so
    // QML can bind it (AadTokenProvider is not a QObject; AuthManager is both). Typically
    // bound to AppController::auth. Objects that do not implement AadTokenProvider are
    // ignored with a warning.
    Q_PROPERTY(QObject* aadTokenProvider READ aadTokenProviderObject WRITE
                   setAadTokenProviderObject NOTIFY aadTokenProviderChanged)
    // Technical details of the last failed connection attempt (see
    // RdpSession::failureDetails), for the error card. Empty while connecting, after a
    // successful connect and when a session that was up ended.
    Q_PROPERTY(QString failureDetails READ failureDetails NOTIFY failureDetailsChanged)
public:
    explicit RdpItem(QQuickItem* parent = nullptr);
    ~RdpItem() override;

    // rdpText is the contents of the .rdp file. connectionId is SavedConnection::id
    // (optional; empty = no credential caching), the shared key for keychain lookups in
    // AadWebAuthenticator/RdstlsCredentialDialog. Creates and starts an RdpSession. May
    // be called again for a retry as long as the previous session has already
    // disconnected; the old session is cleaned up first. No-op (with a warning) if
    // called while a session is still connected.
    Q_INVOKABLE void connectToSession(const QString& rdpText, const QString& connectionId = QString());

    QString failureDetails() const { return m_failureDetails; }

    bool captureKeyboard() const { return m_captureKeyboard; }
    void setCaptureKeyboard(bool value);
    bool keyboardCaptured() const { return m_keyboardCapture.isActive(); }
    bool canMinimize() const;

    // Toolbar actions. The window ones change a single state flag, so that a full-screen
    // window is still full screen after being minimized and a maximized one is maximized
    // again after full screen; QWindow::showMinimized() and friends replace all flags.
    Q_INVOKABLE void toggleFullScreen();
    Q_INVOKABLE void minimizeWindow();
    // Same as pressing Ctrl+Alt+Enter. Asks again if capture is wanted but not in effect,
    // e.g. after the desktop took its shortcuts back.
    Q_INVOKABLE void toggleKeyboardCapture();
    Q_INVOKABLE void sendCtrlAltDel();

    // Optional silent token source handed to every session created by connectToSession
    // (see RdpSession::setAadTokenProvider). Not owned; nullptr (default) disables it.
    void setAadTokenProvider(AadTokenProvider* provider);
    QObject* aadTokenProviderObject() const;
    void setAadTokenProviderObject(QObject* object);

    // Called by the scene graph on the GUI thread during the sync phase (the render
    // thread is blocked until sync is done), so m_pendingRenderPatches/m_desktopSize can
    // be handed to RdpRenderNode::setContent() without locking; see the threading
    // contract in RdpRenderNode.h.
    QSGNode* updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData* data) override;

signals:
    void sessionConnected();
    void sessionDisconnected(const QString& reason);
    // Forwards RdpSession::reconnecting: FreeRDP's internal retry mechanism, used e.g.
    // when a stopped AVD session host VM is booted automatically ("Starting your VM. It
    // may take up to 5 minutes.").
    void sessionReconnecting(const QString& what, int attempt, int maxAttempts);
    void aadTokenProviderChanged();
    void failureDetailsChanged();
    void captureKeyboardChanged();
    void keyboardCapturedChanged();
    // For telling the user how to switch: emitted when capture first takes effect in a
    // session and whenever Ctrl+Alt+Enter turns it off or on, not when it merely follows
    // focus.
    void keyboardCaptureAnnounced(bool captured);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void hoverMoveEvent(QHoverEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) override;
    void focusOutEvent(QFocusEvent* event) override;
    void itemChange(ItemChange change, const ItemChangeData& value) override;

private slots:
    // RdpSession::frameReady delivers a whole batch of (QImage, QRect) pairs per EndPaint
    // call.
    void onFrameReady(const QList<std::pair<QImage, QRect>>& regions);
    void onDesktopResized(QSize size);
    // See RdpSession::cursorChanged/cursorHidden/cursorReset.
    void onCursorChanged(const QImage& image, const QPoint& hotspot);
    void onCursorHidden();
    void onCursorReset();

    // See m_pendingFrames below. Queued (via onFrameReady) to run only once per burst of
    // pending frames, instead of every frame doing its own update() round.
    void drainPendingFrames();

private:
    // Scales a point in the item's local coordinates (boundingRect()) to the pixel
    // position in the remote desktop (m_desktopSize). The two are not necessarily 1:1,
    // since RdpRenderNode draws the texture scaled to the item's boundingRect().
    QPoint mapToRemote(const QPointF& itemPos) const;

    // Asks the server for a resolution matching physical pixels, not logical ones:
    // logicalSize (Qt Quick's DPI-independent units) is multiplied by
    // window()->devicePixelRatio() before being sent to RdpSession::requestResize.
    // Otherwise a HiDPI screen would get a remote session at half the real pixel density,
    // visibly blurry. Used both on geometry changes and right after connected(), so the
    // session matches the window size at connect time.
    void requestRemoteResize(const QSizeF& logicalSize);

    // Releases every key and mouse button the local user is still holding on the remote
    // side. Called when the window loses focus or activation, since the matching key-up
    // or button-up will not reach this item (see PressedInputTracker).
    void releaseHeldInput();

    // Debounce for remote resize requests. A window drag or WM animation delivers many
    // intermediate geometries, and each resize request is a full round trip to the server
    // (new resolution negotiated on the display channel, video decoder reinitialised), so
    // the session never stabilises while the chain is in progress. Only send once the
    // geometry has been unchanged for the timer interval (see the constructor).
    QTimer m_resizeDebounceTimer;
    QSizeF m_pendingResizeSize;

    // Starts or stops m_keyboardCapture to match m_captureState. Call after every change to
    // the latter.
    void updateKeyboardCapture();
    // Capture took effect or ended.
    void onKeyboardCaptureChanged();

    bool m_captureKeyboard = false;
    KeyboardCaptureState m_captureState;
    KeyboardCapture m_keyboardCapture;
    // Cleared when the next capture to take effect should be announced.
    bool m_captureAnnounced = false;
    // Scan code of the Enter key that switched capture, until it is released: the session
    // never saw it go down, so it must not see it repeat or come up either. 0 = none.
    quint32 m_captureShortcutKey = 0;

    PressedInputTracker m_pressedInput;
    // Last pointer position on the remote desktop, used to place button releases sent by
    // releaseHeldInput().
    QPoint m_lastRemotePointer;
    QMetaObject::Connection m_windowActiveConnection;

    bool m_useDisplayScaleFactor = false;
    int m_frameBufferMs = 0;
    // Single-shot, connected once in the constructor to drainPendingFrames(). Used only
    // when m_frameBufferMs > 0; see onFrameReady().
    QTimer m_frameBufferTimer;

    std::unique_ptr<RdpSession> m_session;
    AadWebAuthenticator m_aadAuth;
    AadTokenProvider* m_aadTokenProvider = nullptr; // not owned
    QObject* m_aadTokenProviderObject = nullptr;    // the same object, for the QML property
    int m_preventSessionLockSeconds = 0;
    RdstlsCredentialDialog m_rdstlsPrompt;
    CertificateTrustDialog m_certPrompt;
    // Authoritative source of the desktop's dimensions (set by onDesktopResized). Empty
    // means "no active session with a known resolution yet"; updatePaintNode() returns
    // early then.
    QSize m_desktopSize;
    bool m_connected = false;
    bool m_everConnected = false; // whether cached RDSTLS credentials should be invalidated

    // Creates and starts one RdpSession for m_rdpText/m_connectionId. connectToSession()
    // is the user-initiated entry point; the disconnected handler calls this directly for
    // the one automatic retry with the other sign-in domain.
    void startSession();
    QString m_rdpText;
    QString m_connectionId;
    // Which of the two sign-in domains the next session uses, and whether the automatic
    // retry with the other one has been spent for this user-initiated connect. See
    // RdpSession::setUseAlternateLogonDomain.
    bool m_useAlternateLogonDomain = false;
    bool m_triedOtherLogonDomain = false;
    QString m_failureDetails;

    // Frame coalescing. RdpSession::frameReady is a cross-thread Qt::QueuedConnection,
    // so each emit would otherwise be its own GUI-thread event with its own full update()
    // round; during a burst (video, scrolling, a window opening) that queue grows faster
    // than the GUI thread can drain it, which shows as freezes followed by a catch-up.
    // onFrameReady() is therefore deliberately cheap (one QList::append) and
    // drainPendingFrames() handles the whole pending batch, queued once per burst (see
    // m_frameDrainScheduled). No pixel data is dropped: every damage region must still be
    // uploaded for correctness; this only reduces the number of event-loop rounds.
    // GUI-thread state only, no locking needed.
    //
    // This is event coalescing, not bounded backpressure: under sustained overload (the
    // worker decodes faster than the GUI thread drains) m_pendingFrames still grows
    // without bound. Accepted deliberately.
    QList<std::pair<QImage, QRect>> m_pendingFrames;
    bool m_frameDrainScheduled = false;

    // Second-stage queue: drainPendingFrames() moves m_pendingFrames here, and
    // updatePaintNode() hands the whole list to RdpRenderNode::setContent(). Kept
    // separate from m_pendingFrames because it can accumulate over several bursts before
    // the scene graph's sync phase actually runs (sync is not synchronous with update()).
    QList<std::pair<QImage, QRect>> m_pendingRenderPatches;

    // CPU copy of the whole remote desktop, kept in step with every patch (GUI thread only).
    // Qt does not render a window that is not on screen (another workspace, minimised), so
    // updatePaintNode() stops draining m_pendingRenderPatches while FreeRDP keeps producing
    // damage regions. When the queue passes kMaxPendingPatchBytes it is collapsed into one
    // patch cut from this mirror, which bounds the memory to roughly one desktop frame plus
    // the cap without losing any pixels.
    // Last pointer state from the server, re-applied whenever the desktop or item size
    // changes: the QCursor pixmap carries a devicePixelRatio computed from both sizes, so a
    // cursor set during a resize would otherwise stay mis-scaled (possibly invisible) until
    // the server happens to send a new shape.
    enum class CursorMode { Default, Hidden, Image };
    void applyCursor();
    CursorMode m_cursorMode = CursorMode::Default;
    QImage m_cursorImage;
    QPoint m_cursorHotspot;
    QElapsedTimer m_sinceResize;

    QImage m_mirror;
    qint64 m_pendingPatchBytes = 0;
    qint64 m_collapseCount = 0;
    static constexpr qint64 kMaxPendingPatchBytes = 32 * 1024 * 1024;
};

} // namespace vindauga
