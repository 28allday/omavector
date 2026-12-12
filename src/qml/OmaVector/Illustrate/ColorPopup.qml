import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// The colour editor in a popup below a swatch button.
C.Popup {
    id: root
    property string target: "fill"
    width: 300
    padding: Theme.s3
    modal: false
    closePolicy: C.Popup.CloseOnEscape | C.Popup.CloseOnPressOutside
    background: Rectangle { color: Theme.panelRaised; border.width: Theme.hairline; border.color: Theme.borderStrong; radius: Theme.rMenu }
    contentItem: ColorEditor { id: editor; target: root.target; width: root.width - root.padding * 2 }
    // The editor's Fill / Stroke switch assigns its target; every opening
    // starts again from the paint this popup belongs to.
    onAboutToShow: editor.target = Qt.binding(() => root.target)
}
