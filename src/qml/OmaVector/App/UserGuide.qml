pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Window
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import "GuideContent.js" as Guide

// The user guide in its own window: a searchable, task-grouped list of pages
// on the left, breadcrumb + prev/next + rich page on the right. F1 opens it on
// the tool in hand.
Window {
    id: root
    objectName: "userGuide"
    title: qsTr("OmaVector User Guide")
    width: 1020; height: 700
    minimumWidth: 680; minimumHeight: 420
    color: Theme.windowBg
    flags: Qt.Window

    readonly property var sections: Guide.sections(Theme.monoFamily, Theme.accent)
    readonly property int sectionCount: sections.length
    property string currentId: "overview"
    property string filter: ""

    function sectionIds() { return sections.map(s => s.id) }
    function open(sectionId) {
        if (sectionId && sections.some(s => s.id === sectionId)) currentId = sectionId
        visible = true; raise(); requestActivate()
    }
    function step(delta) {
        const list = visibleSections
        if (!list.length) return
        const idx = list.findIndex(s => s.id === currentId)
        const next = idx < 0 ? 0 : Math.max(0, Math.min(list.length - 1, idx + delta))
        currentId = list[next].id
    }
    function plain(html) { return html.replace(/<[^>]+>/g, " ").replace(/&amp;/g, "&").replace(/\s+/g, " ").toLowerCase() }
    readonly property var visibleSections: {
        const f = filter.trim().toLowerCase()
        if (f === "") return sections
        return sections.filter(s =>
            s.title.toLowerCase().indexOf(f) >= 0
            || s.group.toLowerCase().indexOf(f) >= 0
            || (s.shortcut && s.shortcut.toLowerCase().indexOf(f) >= 0)
            || plain(s.html).indexOf(f) >= 0)
    }
    readonly property var current: sections.find(s => s.id === currentId) || sections[0]
    readonly property int currentVisibleIndex: visibleSections.findIndex(s => s.id === currentId)

    Shortcut {
        sequence: "Escape"
        onActivated: {
            if (root.filter !== "") { search.text = ""; root.filter = "" }
            else root.close()
        }
    }
    Shortcut { sequences: [StandardKey.Find]; onActivated: search.forceActiveFocus() }

    Rectangle {
        id: side
        width: 276; height: parent.height
        color: Theme.panelBg
        Rectangle { anchors.right: parent.right; width: Theme.hairline; height: parent.height; color: Theme.border }
        Column {
            anchors.fill: parent; anchors.margins: Theme.s2; spacing: Theme.s2
            SearchField {
                id: search
                objectName: "guideSearch"
                width: parent.width
                placeholder: qsTr("Search topics, tools or shortcuts…")
                tip: qsTr("Type a feature, tool name or shortcut (for example Intertwine, CMYK, or Shift+D) to filter the guide.")
                onTextChanged: root.filter = text
            }
            Text {
                visible: root.filter.trim() !== ""
                width: parent.width
                leftPadding: Theme.s2
                text: root.visibleSections.length === 0
                    ? qsTr("No matching topics")
                    : root.visibleSections.length === 1
                        ? qsTr("1 matching topic")
                        : qsTr("%1 matching topics").arg(root.visibleSections.length)
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                color: Theme.textMuted
            }
            Item {
                width: parent.width
                height: parent.height - search.height - Theme.s2 - (root.filter.trim() !== "" ? 20 : 0)
                ListView {
                    id: list
                    objectName: "guideList"
                    anchors.fill: parent
                    clip: true
                    model: root.visibleSections
                    C.ScrollBar.vertical: ScrollBar {}
                    section.property: "group"
                    section.delegate: Text {
                        required property string section
                        width: list.width
                        topPadding: Theme.s3; bottomPadding: Theme.s1; leftPadding: Theme.s2
                        text: section.toUpperCase()
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; font.letterSpacing: 0.6
                        color: Theme.accent
                    }
                    delegate: Rectangle {
                        id: row
                        required property var modelData
                        width: list.width; height: Theme.hRow + Theme.s1
                        radius: Theme.rControl
                        color: row.modelData.id === root.currentId ? Theme.selectionWash : rowHover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
                        HoverHandler { id: rowHover }
                        TapHandler { onTapped: root.currentId = row.modelData.id }
                        Text {
                            anchors.left: parent.left; anchors.leftMargin: Theme.s2
                            anchors.right: keyText.left; anchors.rightMargin: Theme.s1
                            anchors.verticalCenter: parent.verticalCenter
                            text: row.modelData.title; elide: Text.ElideRight
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                            font.weight: row.modelData.id === root.currentId ? Theme.wHeading : Font.Normal
                            color: row.modelData.id === root.currentId ? Theme.textPrimary : Theme.textSecondary
                        }
                        Text {
                            id: keyText
                            anchors.right: parent.right; anchors.rightMargin: Theme.s2
                            anchors.verticalCenter: parent.verticalCenter
                            text: row.modelData.shortcut
                            font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel
                            color: Theme.textMuted
                        }
                    }
                }
                Column {
                    visible: root.visibleSections.length === 0
                    anchors.centerIn: parent
                    width: parent.width - Theme.s4
                    spacing: Theme.s2
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        text: qsTr("No pages match “%1”. Try a tool name, feature, or shortcut.").arg(root.filter.trim())
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                        color: Theme.textSecondary
                    }
                    ToolButton {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: qsTr("Clear search")
                        showLabel: true
                        tip: qsTr("Show all guide topics again.")
                        onClicked: { search.text = ""; root.filter = "" }
                    }
                }
            }
        }
    }
    Rectangle {
        id: headerBar
        anchors.left: side.right; anchors.right: parent.right; anchors.top: parent.top
        height: Theme.hRow + Theme.s3
        color: Theme.panelBg
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
        Row {
            anchors.left: parent.left; anchors.leftMargin: Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
            Text {
                text: root.current.group
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading
                color: Theme.accent
            }
            Text { text: "▸"; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text {
                text: root.current.title
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.weight: Theme.wHeading
                color: Theme.textPrimary
            }
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: Theme.s3
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s1
            ToolButton {
                text: qsTr("← Previous"); showLabel: true
                enabled: root.currentVisibleIndex > 0
                tip: qsTr("Go to the previous guide page.")
                onClicked: root.step(-1)
            }
            ToolButton {
                text: qsTr("Next →"); showLabel: true
                enabled: root.currentVisibleIndex >= 0 && root.currentVisibleIndex < root.visibleSections.length - 1
                tip: qsTr("Go to the next guide page.")
                onClicked: root.step(1)
            }
        }
    }
    Flickable {
        id: page
        anchors.left: side.right; anchors.right: parent.right; anchors.top: headerBar.bottom; anchors.bottom: parent.bottom
        contentHeight: body.implicitHeight + Theme.s5 * 2
        clip: true
        C.ScrollBar.vertical: ScrollBar {}
        onContentHeightChanged: contentY = 0
        TextEdit {
            id: body
            objectName: "guideBody"
            x: Theme.s5; y: Theme.s5
            width: Math.min(page.width - Theme.s5 * 2, 740)
            readOnly: true; selectByMouse: true
            textFormat: TextEdit.RichText
            wrapMode: TextEdit.WordWrap
            text: "<style>h2{font-size:20px;} h3{font-size:14px; color:#A7B1C1; margin-top:14px;} li{margin-bottom:4px;} p{line-height:138%;} a{color:" + Guide.hex(Theme.accent) + "; text-decoration:none; font-weight:600;}</style>" + root.current.html
            font.family: Theme.fontFamily; font.pixelSize: 13
            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
            onLinkActivated: link => root.open(link)
            MouseArea {
                anchors.fill: parent
                acceptedButtons: Qt.NoButton
                cursorShape: body.hoveredLink ? Qt.PointingHandCursor : Qt.IBeamCursor
            }
        }
    }
    Connections { target: root; function onCurrentIdChanged() { page.contentY = 0 } }
}
