import QtQuick
import Infinity

Rectangle {
    id: root
    property bool checked: false
    signal toggled(bool value)

    implicitWidth: 44
    implicitHeight: 24
    radius: 12
    color: checked ? Style.accent : (area.containsMouse ? Style.tintHover : Style.tint)
    Behavior on color { ColorAnimation { duration: Style.motion > 0 ? Math.max(80, Style.motion * 0.7) : 0 } }

    Rectangle {
        width: 16; height: 16; radius: 8
        y: 4
        x: root.checked ? parent.width - width - 4 : 4
        color: root.checked ? Style.accentText : Style.text
        opacity: root.checked ? 1 : 0.75
        Behavior on x { NumberAnimation { duration: Style.motion > 0 ? Math.max(90, Style.motion) : 0; easing.type: Easing.OutQuint } }
    }
    MouseArea {
        id: area
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: root.toggled(!root.checked)
    }
}
