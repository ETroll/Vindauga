import QtQuick

// The session's "notch": a pill of window and keyboard actions, hidden above the top edge
// until the mouse touches it. Knows nothing about the session; SessionPage acts on the
// signals. The buttons never take keyboard focus, which has to stay with RdpItem.
Item {
    id: toolbar

    property bool fullScreen: false
    // Whether "Release keyboard" is offered at all, and which way it currently switches.
    property bool keyboardCaptureEnabled: false
    property bool keyboardCaptured: false
    property bool minimizeAvailable: true
    property bool revealed: false

    signal fullScreenRequested()
    signal minimizeRequested()
    signal keyboardCaptureRequested()
    signal ctrlAltDelRequested()
    signal endSessionRequested()

    // Icons only when the labels would not fit.
    readonly property bool compact: width < fullRow.implicitWidth + 60

    height: 52

    component ToolButton: Rectangle {
        id: button
        property string label
        property string iconPath
        property bool compact: toolbar.compact
        signal clicked()

        implicitWidth: content.implicitWidth + 20
        implicitHeight: 28
        radius: 14
        color: area.pressed ? "#40ffffff" : area.containsMouse ? "#26ffffff" : "transparent"
        Accessible.role: Accessible.Button
        Accessible.name: label
        Accessible.onPressAction: button.clicked()

        Row {
            id: content
            anchors.centerIn: parent
            spacing: 6
            SvgIcon {
                anchors.verticalCenter: parent.verticalCenter
                size: 14
                color: "#ffffff"
                path: button.iconPath
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: !button.compact
                text: button.label
                color: "white"
                font.family: Theme.sans
                font.pixelSize: 13
            }
        }
        MouseArea {
            id: area
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: button.clicked()
        }
    }

    // The buttons, also instantiated once invisibly with labels to measure the full width.
    component Buttons: Row {
        id: buttons
        property bool compact: toolbar.compact
        spacing: 2
        ToolButton {
            compact: buttons.compact
            label: qsTr("End session")
            iconPath: "M19 12H5M12 19l-7-7 7-7"
            onClicked: toolbar.endSessionRequested()
        }
        ToolButton {
            compact: buttons.compact
            label: toolbar.fullScreen ? qsTr("Exit full screen") : qsTr("Full screen")
            iconPath: toolbar.fullScreen ? "M9 3v6H3M15 3v6h6M9 21v-6H3M15 21v-6h6"
                                         : "M3 9V3h6M21 9V3h-6M3 15v6h6M21 15v6h-6"
            onClicked: toolbar.fullScreenRequested()
        }
        ToolButton {
            compact: buttons.compact
            visible: toolbar.minimizeAvailable
            label: qsTr("Minimize")
            iconPath: "M5 18h14"
            onClicked: {
                // The pointer leaves without telling us once the window is gone.
                toolbar.revealed = false
                toolbar.minimizeRequested()
            }
        }
        ToolButton {
            compact: buttons.compact
            visible: toolbar.keyboardCaptureEnabled
            label: toolbar.keyboardCaptured ? qsTr("Release keyboard") : qsTr("Capture keyboard")
            iconPath: "M4 6h16a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2V8a2 2 0 0 1 2-2zM7 10h.01M12 10h.01M17 10h.01M8 14h8"
            onClicked: toolbar.keyboardCaptureRequested()
        }
        ToolButton {
            compact: buttons.compact
            label: qsTr("Ctrl+Alt+Del")
            iconPath: "M12 3l8 3v6c0 4.500-3.500 7.500-8 9c-4.500-1.500-8-4.500-8-9V6z"
            onClicked: toolbar.ctrlAltDelRequested()
        }
    }

    Buttons {
        id: fullRow
        visible: false
        compact: false
    }

    // Hover zone along the top edge. Narrower than the toolbar, since clicks in it do not
    // reach the session.
    MouseArea {
        id: revealArea
        anchors.top: parent.top
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(280, parent.width)
        height: 14
        acceptedButtons: Qt.AllButtons
        hoverEnabled: true
        onEntered: toolbar.revealed = true
        onExited: hideTimer.restart()
    }

    Rectangle {
        id: pill
        anchors.horizontalCenter: parent.horizontalCenter
        y: toolbar.revealed ? 8 : -height
        width: row.implicitWidth + 12
        height: 40
        radius: height / 2
        color: "#e6202024"
        border.color: "#33ffffff"
        border.width: 1
        Behavior on y {
            NumberAnimation { duration: 200; easing.type: Easing.OutCubic }
        }

        // Keeps clicks between the buttons, and right and middle clicks on them, from
        // reaching the session.
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
        }

        Buttons {
            id: row
            anchors.centerIn: parent
        }

        HoverHandler {
            id: pillHover
            onHoveredChanged: {
                if (hovered)
                    toolbar.revealed = true
                else
                    hideTimer.restart()
            }
        }
    }

    Timer {
        id: hideTimer
        interval: 400
        onTriggered: {
            if (!revealArea.containsMouse && !pillHover.hovered)
                toolbar.revealed = false
        }
    }
}
