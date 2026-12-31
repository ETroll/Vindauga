import QtQuick
import QtQuick.Controls.FluentWinUI3
import QtQuick.Layouts
import Vindauga

// Full-surface RdpItem with an auto-hidden "notch" toolbar revealed by moving the
// mouse to the top edge, so no permanent screen space is taken during a session. A
// failed connection shows an error card with retry/back instead of a blank window.
// RdpItem owns the RdpSession, AadWebAuthenticator and credential dialog internally;
// this page only supplies rdpText and starts the connection.
Page {
    id: page
    property string rdpText: ""
    property string connectionId: ""
    property string errorText: ""
    // True from startConnecting() until either sessionConnected or sessionDisconnected;
    // drives the connecting overlay.
    property bool sessionActive: false
    // Set from RdpItem::sessionReconnecting (FreeRDP's own retry mechanism). Empty means
    // no specific reason has been reported yet, so the overlay shows a generic text.
    property string reconnectingText: ""

    signal backRequested()

    background: Rectangle { color: "black" }

    // Maps known FreeRDP error strings to user-friendly text. Not exhaustive; unknown
    // reasons are shown as-is.
    function friendlyError(reason) {
        if (reason.indexOf("Logon failed") !== -1)
            return qsTr("Wrong username or password. Click «Try again» to re-enter it.")
        if (reason.indexOf("Starting your VM") !== -1 || reason.indexOf("TARGET_BOOTING") !== -1)
            return qsTr("The desktop took too long to start (Azure boots it automatically). Try again in a few minutes.")
        if (reason.indexOf("Cancelled") !== -1)
            return qsTr("Cancelled.")
        // freerdp_get_last_error_string() returns a literal "Success." when the session
        // was torn down by a mid-session protocol error (e.g. an unexpected PDU) without
        // an ERRCONNECT code being set. That message is meaningless on its own, so show
        // a generic interruption text instead.
        if (reason.trim().toLowerCase() === "success.")
            return qsTr("The connection was unexpectedly interrupted (unknown cause). Click «Try again».")
        return reason
    }

    // Whether the technical details add anything to the message friendlyError() shows.
    function showsFailureDetails(reason) {
        return reason.indexOf("Logon failed") === -1 && reason.indexOf("Cancelled") === -1
    }

    RdpItem {
        id: rdpItem
        anchors.fill: parent
        focus: true
        // Live binding: RdpItem re-reads this on every window resize, so toggling it
        // mid-session takes effect at the next resize.
        useDisplayScaleFactor: app.useDisplayScaleFactor
        // Live binding: RdpItem re-reads this for every burst of frames, so a change
        // takes effect from the next burst.
        frameBufferMs: app.frameBufferMs
        // Applied to the session at connect time (see RdpSession).
        preventSessionLockSeconds: app.preventSessionLockSeconds
        // Live binding: takes effect immediately.
        captureKeyboard: app.captureKeyboard
        onKeyboardCaptureAnnounced: (captured) => {
            captureHint.text = captured
                ? qsTr("Alt+Tab and the Windows key go to this session. Ctrl+Alt+Enter releases them.")
                : qsTr("Keyboard released. Ctrl+Alt+Enter captures it again.")
            captureHint.shown = true
            captureHintTimer.restart()
        }
        // Silent tokens at connect time (gateway and, with enablerdsaadauth, the session
        // host) from the feed sign-in. Null when not signed in; RdpItem then falls back
        // to the web view as before.
        aadTokenProvider: app.signedIn ? app.auth : null
        onSessionConnected: {
            page.sessionActive = true
            page.reconnectingText = ""
        }
        onSessionDisconnected: (reason) => {
            page.sessionActive = false
            page.reconnectingText = ""
            if (reason.length > 0)
                page.errorText = reason
        }
        // `what` is FreeRDP's own description of what is being retried (e.g. "Starting
        // your VM. It may take up to 5 minutes." for a deallocated session host).
        // maxAttempts <= 1 means FreeRDP gave no meaningful cap, so omit the "(x/y)" suffix.
        onSessionReconnecting: (what, attempt, maxAttempts) => {
            page.reconnectingText = maxAttempts > 1 ? (what + " (" + attempt + "/" + maxAttempts + ")") : what
            // A mid-session reconnect (RdpSession's auto-reconnect after a network drop)
            // arrives while sessionActive is still true; drop it so the overlay with the
            // reconnect status shows over the last frame. sessionConnected sets it again.
            page.sessionActive = false
        }
    }

    function startConnecting() {
        page.errorText = ""
        page.sessionActive = false
        page.reconnectingText = ""
        rdpItem.connectToSession(page.rdpText, page.connectionId)
    }

    Component.onCompleted: page.startConnecting()

    // Invisible hover zone along the top edge that reveals the notch.
    Item {
        id: topReveal
        anchors.top: parent.top
        anchors.horizontalCenter: parent.horizontalCenter
        width: notch.width + 80
        height: 14

        MouseArea {
            id: revealArea
            anchors.fill: parent
            hoverEnabled: true
            onEntered: notch.revealed = true
            onExited: hideTimer.restart()
        }
    }

    Rectangle {
        id: notch
        property bool revealed: false
        width: 200
        height: 36
        radius: height / 2
        color: "#e6202024"
        border.color: "#33ffffff"
        border.width: 1
        anchors.horizontalCenter: parent.horizontalCenter
        y: revealed ? 8 : -height
        Behavior on y {
            NumberAnimation { duration: 200; easing.type: Easing.OutCubic }
        }

        Row {
            anchors.centerIn: parent
            spacing: 6
            Label { text: "⟵"; color: "white"; font.pixelSize: 14 }
            Label { text: qsTr("End session"); color: "white"; font.pixelSize: 13 }
        }

        MouseArea {
            id: notchArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onEntered: notch.revealed = true
            onExited: hideTimer.restart()
            onClicked: page.backRequested()
        }
    }

    Timer {
        id: hideTimer
        interval: 400
        onTriggered: {
            if (!revealArea.containsMouse && !notchArea.containsMouse)
                notch.revealed = false
        }
    }

    // Brief message about where the desktop's shortcuts go; ignores the mouse.
    Rectangle {
        id: captureHint
        property alias text: captureHintLabel.text
        property bool shown: false
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 48
        width: captureHintLabel.width + 36
        height: captureHintLabel.height + 20
        radius: 18
        color: "#e6202024"
        border.color: "#33ffffff"
        border.width: 1
        opacity: shown ? 1 : 0
        visible: opacity > 0
        Behavior on opacity { NumberAnimation { duration: 200 } }

        Label {
            id: captureHintLabel
            anchors.centerIn: parent
            width: Math.min(implicitWidth, page.width - 84)
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignHCenter
            color: "white"
            font.pixelSize: 13
        }
        Timer {
            id: captureHintTimer
            interval: 4000
            onTriggered: captureHint.shown = false
        }
    }

    // Scrim + dialog while waiting for the connection (and while FreeRDP retries). Covers
    // both the short AAD/RDSTLS negotiation and the long wait while Azure boots a
    // deallocated session host (up to several minutes). Hidden once the session connects
    // or the error card below takes over.
    // TODO: the design also lists per-step progress (signed in / resolved gateway / opening
    // session / waiting for desktop); the backend does not report steps yet.
    Rectangle {
        anchors.fill: parent
        visible: !page.sessionActive
        color: Theme.scrim

        Rectangle {
            id: connectCard
            visible: page.errorText.length === 0
            anchors.centerIn: parent
            width: Math.min(460, parent.width - 48)
            height: connectColumn.implicitHeight + 44
            radius: Theme.radiusDialog
            color: Theme.surface
            border.color: Theme.border

            ColumnLayout {
                id: connectColumn
                anchors.fill: parent
                anchors.margins: 24
                anchors.topMargin: 20
                spacing: 16

                RowLayout {
                    spacing: 14
                    Rectangle {
                        Layout.preferredWidth: 44
                        Layout.preferredHeight: 44
                        radius: 11
                        color: Theme.accentTint
                        BusyIndicator {
                            anchors.centerIn: parent
                            width: 28
                            height: 28
                            running: connectCard.visible
                        }
                    }
                    Text {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.text
                        font.family: Theme.sans
                        font.pixelSize: 17
                        font.weight: Font.DemiBold
                        text: qsTr("Connecting…")
                    }
                }
                Text {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.muted
                    font.family: Theme.sans
                    font.pixelSize: 13
                    text: page.reconnectingText.length > 0 ? page.reconnectingText
                                                           : qsTr("Opening the RDP session")
                }
                DButton {
                    Layout.alignment: Qt.AlignRight
                    text: qsTr("Cancel")
                    onClicked: page.backRequested()
                }
            }
        }
    }

    // Error card shown when the session ends unexpectedly (wrong password, host
    // unavailable after all retries, ...). "Try again" reuses the same RdpItem.
    Rectangle {
        anchors.centerIn: parent
        visible: page.errorText.length > 0
        width: Math.min(460, parent.width - 48)
        height: errorColumn.implicitHeight + 48
        radius: Theme.radiusDialog
        color: Theme.surface
        border.color: Theme.border

        ColumnLayout {
            id: errorColumn
            anchors.fill: parent
            anchors.margins: 24
            spacing: 12

            Text {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.text
                font.family: Theme.sans
                font.pixelSize: 17
                font.weight: Font.DemiBold
                text: qsTr("Connection failed")
            }
            Text {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.textSoft
                font.family: Theme.sans
                font.pixelSize: 13
                text: page.friendlyError(page.errorText)
            }
            // What FreeRDP itself reported (error code, its own error lines, version).
            // Selectable so it can be pasted into a bug report as-is. Left out for a
            // plain wrong password and a cancel, where it would only be noise.
            TextEdit {
                Layout.fillWidth: true
                visible: text.length > 0
                readOnly: true
                selectByMouse: true
                wrapMode: TextEdit.WrapAnywhere
                color: Theme.textSoft
                selectionColor: Theme.border
                selectedTextColor: Theme.text
                font.family: Theme.mono
                font.pixelSize: 11
                text: page.showsFailureDetails(page.errorText) ? rdpItem.failureDetails : ""
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: 8
                DButton {
                    text: qsTr("Back to connections")
                    onClicked: page.backRequested()
                }
                DButton {
                    kind: "primary"
                    text: qsTr("Try again")
                    onClicked: page.startConnecting()
                }
            }
        }
    }
}
