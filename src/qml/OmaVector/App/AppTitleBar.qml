import QtQuick
import QtQuick.Window
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Menus, workspace navigation and actions adapt to narrow tiled windows.
// Menu instances are retained when moving into the compact menu.
Rectangle {
    id: root
    objectName: "appTitleBar"
    property Window target: null
    property var shell: null
    property var canvas: null
    property alias workspace: workspaces.current

    implicitHeight: stacked ? Theme.hTitleBar + Theme.hControl + Theme.s2 : Theme.hTitleBar
    color: Theme.panelBg
    // On a narrow window the action cluster gives up its labels first,
    // then its view toggles, so the menus and workspace tabs never collide.
    readonly property bool compact: width < 1800
    readonly property bool tight: width < 1500
    property var topMenus: []
    property real fullMenuWidth: 0
    property bool menusReady: false
    readonly property bool menusCollapsed: menusReady && width < 20 + fullMenuWidth + windowControls.implicitWidth + Theme.s3 * 4
    readonly property real navigationWidth: menusCollapsed ? menuButton.implicitWidth : fullMenuWidth
    readonly property real inlineBase: identity.width + navigationWidth + actions.implicitWidth + windowControls.implicitWidth + Theme.s3 * 5
    readonly property bool stacked: width < inlineBase + workspacePicker.width
    readonly property bool workspaceCollapsed: stacked ? width < workspaces.implicitWidth + actions.implicitWidth + Theme.s3 * 3 : width < inlineBase + workspaces.implicitWidth
    readonly property bool navigationOpen: workspacePicker.popup.visible || compactMenu.visible || topMenus.some(menu => menu.visible)
    function arrangeMenus() {
        if (!menusReady) return
        compactMenu.dismiss()
        for (const menu of topMenus) menu.dismiss()
        if (menusCollapsed) {
            while (menuBar.count) compactMenu.addMenu(menuBar.takeMenu(0))
        } else {
            while (compactMenu.count) menuBar.addMenu(compactMenu.takeMenu(0))
        }
    }
    onMenusCollapsedChanged: arrangeMenus()
    Component.onCompleted: {
        const menus = []
        for (let i = 0; i < menuBar.count; ++i) menus.push(menuBar.menuAt(i))
        topMenus = menus
        fullMenuWidth = menuBar.implicitWidth
        menusReady = true
        arrangeMenus()
    }

    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
    Rectangle { visible: root.stacked; y: Theme.hTitleBar; width: parent.width; height: Theme.hairline; color: Theme.border }
    TapHandler {
        onDoubleTapped: if (root.target) root.target.visibility = root.target.visibility === Window.Maximized ? Window.Windowed : Window.Maximized
    }
    DragHandler { target: null; onActiveChanged: if (active && root.target) root.target.startSystemMove() }

    Row {
        id: identity
        objectName: "titleIdentity"
        anchors.left: parent.left
        anchors.leftMargin: Theme.s3
        y: (Theme.hTitleBar - height) / 2
        spacing: Theme.s2
        Icon { anchors.verticalCenter: parent.verticalCenter; name: "pen-tool"; size: 20; color: Theme.accent }
        Text { id: identityLabel; visible: root.menusCollapsed ? root.width >= 380 : root.width >= 20 + implicitWidth + Theme.s2 + root.fullMenuWidth + windowControls.implicitWidth + Theme.s3 * 4; anchors.verticalCenter: parent.verticalCenter; text: Theme.appName; font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading; color: Theme.textPrimary }
    }

    C.MenuBar {
        id: menuBar
        objectName: "titleMenus"
        visible: !root.menusCollapsed
        anchors.left: identity.right
        anchors.leftMargin: Theme.s3
        y: 0
        height: Theme.hTitleBar
        onImplicitWidthChanged: if (root.menusReady && !root.menusCollapsed && count === root.topMenus.length) root.fullMenuWidth = implicitWidth
        background: Item {}
        delegate: C.MenuBarItem {
            id: mbi
            implicitHeight: Theme.hControl + Theme.s1
            padding: Theme.s2
            contentItem: Text {
                text: mbi.text
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                color: mbi.highlighted ? Theme.textPrimary : Theme.textSecondary
                horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter
            }
            background: Rectangle { radius: Theme.rControl; color: mbi.highlighted ? Theme.controlBg : "transparent" }
        }
        StyledMenu {
            title: qsTr("File")
            SMenuItem { text: qsTr("New…"); shortcut: "Ctrl+N"; onTriggered: root.shell.newDialog.open() }
            SMenuItem { text: qsTr("New from Template…"); shortcut: "Ctrl+Shift+N"; onTriggered: root.shell.openTemplateDocument() }
            SMenuItem { text: qsTr("Open…"); shortcut: "Ctrl+O"; onTriggered: root.shell.openFileDialog(root.shell.openDialog) }
            StyledMenu {
                id: recentMenu
                objectName: "recentFilesMenu"
                title: qsTr("Open Recent")
                property var files: backend.recentFiles
                enabled: files.length > 0 && !root.shell.documentBusy
                onAboutToShow: files = backend.recentFiles
                Instantiator {
                    model: recentMenu.files
                    delegate: SMenuItem { required property var modelData; text: modelData.name + "  —  " + modelData.folder; onTriggered: root.shell.requestDocumentAction({kind: "open", url: modelData.url}) }
                    onObjectAdded: (i, o) => recentMenu.insertItem(i, o)
                    onObjectRemoved: (i, o) => recentMenu.removeItem(o)
                }
                MenuSep {}
                SMenuItem { text: qsTr("Clear List"); onTriggered: backend.clearRecentFiles() }
            }
            SMenuItem { objectName: "recoverDocumentsAction"; text: qsTr("Recover Documents…"); enabled: backend.recoveryFiles.length > 0 && !root.shell.documentBusy; onTriggered: root.shell.recoveryDialog.open() }
            MenuSep {}
            SMenuItem { objectName: "closeDocumentAction"; text: qsTr("Close"); shortcut: "Ctrl+W"; enabled: !root.shell.documentBusy; onTriggered: root.shell.closeDocument() }
            MenuSep {}
            SMenuItem { text: qsTr("Save"); shortcut: "Ctrl+S"; onTriggered: root.shell.save() }
            SMenuItem { objectName: "recentVersionsAction"; text: qsTr("Recent Versions…"); onTriggered: root.shell.recentVersionsDialog.open() }
            SMenuItem { text: qsTr("Save a Copy…"); shortcut: "Ctrl+Alt+S"; onTriggered: root.shell.saveDocumentCopy() }
            SMenuItem { text: qsTr("Save As…"); shortcut: "Shift+Ctrl+S"; onTriggered: root.shell.openFileDialog(root.shell.saveDialog) }
            MenuSep {}
            SMenuItem { text: qsTr("Export…"); shortcut: "Ctrl+Alt+E"; onTriggered: root.shell.workspace = "Export" }
            SMenuItem { text: qsTr("Place Image…"); shortcut: "Shift+Ctrl+P"; enabled: !root.shell.documentBusy; onTriggered: root.shell.placeDialog.open() }
            SMenuItem { text: qsTr("Place Artwork…"); enabled: !root.shell.documentBusy; onTriggered: root.shell.placeArtworkDialog.open() }
            SMenuItem { text: qsTr("Colour Settings…"); shortcut: "Ctrl+Shift+K"; onTriggered: root.shell.colorSettingsDialog.open() }
            SMenuItem { text: qsTr("Files & Linked Resources…"); onTriggered: root.shell.openFiles() }
            SMenuItem { objectName: "dataVariablesMenu"; text: qsTr("Data Variables…"); onTriggered: root.shell.variablesDialog.open() }
            SMenuItem { objectName: "assetExportMenu"; text: qsTr("Asset Export…"); onTriggered: root.shell.assetExportDialog.open() }
            SMenuItem { objectName: "packageForSharing"; text: qsTr("Package for sharing…"); shortcut: "Ctrl+Alt+Shift+P"; enabled: !root.shell.documentBusy; onTriggered: root.shell.openPackage() }
            StyledMenu {
                title: qsTr("Document Colour Profile")
                SMenuItem { text: "sRGB"; checkable: true; checked: backend.colorProfile === "sRGB"; onTriggered: backend.colorProfile = "sRGB" }
                SMenuItem { text: "Display P3"; checkable: true; checked: backend.colorProfile === "Display P3"; onTriggered: backend.colorProfile = "Display P3" }
                SMenuItem { text: "Adobe RGB"; checkable: true; checked: backend.colorProfile === "Adobe RGB"; onTriggered: backend.colorProfile = "Adobe RGB" }
                MenuSep {}
                SMenuItem { text: qsTr("The working space the colour numbers are in; PNG and JPEG exports carry it"); enabled: false }
            }
            MenuSep {}
            SMenuItem { text: qsTr("Quit"); shortcut: "Ctrl+Q"; onTriggered: { if (backend.windowManagementEnabled) backend.quitApplication(); else root.target.close() } }
        }
        StyledMenu {
            title: qsTr("Edit")
            SMenuItem { text: backend.canUndo ? qsTr("Undo %1").arg(backend.undoText) : qsTr("Undo"); shortcut: "Ctrl+Z"; enabled: backend.canUndo; onTriggered: backend.undo() }
            SMenuItem { text: backend.canRedo ? qsTr("Redo %1").arg(backend.redoText) : qsTr("Redo"); shortcut: "Shift+Ctrl+Z"; enabled: backend.canRedo; onTriggered: backend.redo() }
            MenuSep {}
            SMenuItem { text: qsTr("Cut"); shortcut: "Ctrl+X"; enabled: backend.selectedCount > 0; onTriggered: backend.cut() }
            SMenuItem { text: qsTr("Copy"); shortcut: "Ctrl+C"; enabled: backend.selectedCount > 0; onTriggered: backend.copy() }
            SMenuItem { text: qsTr("Paste"); shortcut: "Ctrl+V"; onTriggered: backend.paste() }
            SMenuItem { text: qsTr("Paste in Front"); shortcut: "Ctrl+F"; onTriggered: backend.paste("front") }
            SMenuItem { text: qsTr("Paste Behind"); shortcut: "Ctrl+B"; onTriggered: backend.paste("back") }
            SMenuItem { text: qsTr("Paste in Place"); shortcut: "Ctrl+Shift+V"; onTriggered: backend.paste("place") }
            SMenuItem { text: qsTr("Paste on All Artboards"); shortcut: "Alt+Shift+Ctrl+V"; onTriggered: backend.pasteOnAllArtboards() }
            SMenuItem { text: qsTr("Duplicate"); enabled: backend.selectedCount > 0; onTriggered: backend.duplicateSelection() }
            SMenuItem { text: qsTr("Delete"); shortcut: "Del"; enabled: backend.selectedCount > 0; onTriggered: backend.deleteSelection() }
            MenuSep {}
            SMenuItem { objectName: "recolorArtworkAction"; text: qsTr("Recolour Artwork…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.openRecolorArtwork() }
            MenuSep {}
            SMenuItem { objectName: "keyboardShortcutsMenu"; text: qsTr("Keyboard Shortcuts…"); onTriggered: root.shell.shortcutsEditorDialog.open() }
            SMenuItem { text: qsTr("Preferences…"); shortcut: "Ctrl+K"; onTriggered: root.shell.preferencesDialog.open() }
        }
        StyledMenu {
            title: qsTr("Object")
            SMenuItem { text: qsTr("Group"); shortcut: "Ctrl+G"; enabled: backend.selectedCount > 0; onTriggered: backend.groupSelection() }
            SMenuItem { text: qsTr("Ungroup"); shortcut: "Shift+Ctrl+G"; enabled: backend.selectionIsGroup; onTriggered: backend.ungroupSelection() }
            MenuSep {}
            StyledMenu {
                title: qsTr("Arrange")
                SMenuItem { text: qsTr("Bring to Front"); shortcut: "Shift+Ctrl+]"; enabled: backend.selectedCount > 0; onTriggered: backend.arrange("front") }
                SMenuItem { text: qsTr("Bring Forward"); shortcut: "Ctrl+]"; enabled: backend.selectedCount > 0; onTriggered: backend.arrange("forward") }
                SMenuItem { text: qsTr("Send Backward"); shortcut: "Ctrl+["; enabled: backend.selectedCount > 0; onTriggered: backend.arrange("backward") }
                SMenuItem { text: qsTr("Send to Back"); shortcut: "Shift+Ctrl+["; enabled: backend.selectedCount > 0; onTriggered: backend.arrange("back") }
            }
            StyledMenu {
                title: qsTr("Repeat, Rotate and Flip")
                SMenuItem { objectName: "transformAgain"; text: qsTr("Transform Again"); shortcut: "Ctrl+D"; enabled: backend.canRepeatTransform; onTriggered: backend.repeatTransform() }
                SMenuItem { text: qsTr("Rotate 90° Clockwise"); enabled: backend.selectedCount > 0; onTriggered: backend.rotateSelection(90) }
                SMenuItem { text: qsTr("Rotate 90° Anticlockwise"); enabled: backend.selectedCount > 0; onTriggered: backend.rotateSelection(-90) }
                SMenuItem { text: qsTr("Flip Horizontal"); enabled: backend.selectedCount > 0; onTriggered: backend.flip("h") }
                SMenuItem { text: qsTr("Flip Vertical"); enabled: backend.selectedCount > 0; onTriggered: backend.flip("v") }
            }
            StyledMenu {
                title: qsTr("Clipping Mask")
                SMenuItem { text: qsTr("Make"); shortcut: "Ctrl+7"; enabled: backend.canMakeClip; onTriggered: backend.makeClippingMask() }
                SMenuItem { text: qsTr("Release"); shortcut: "Alt+Ctrl+7"; enabled: backend.selectionClipped; onTriggered: backend.releaseClippingMask() }
                SMenuItem { text: qsTr("Edit Clipping Path"); enabled: backend.selectionClipped; onTriggered: backend.editClipPath("", false) }
            }
            StyledMenu {
                title: qsTr("Opacity Mask")
                SMenuItem { text: qsTr("Make"); shortcut: "Shift+Ctrl+7"; enabled: backend.canMakeClip; onTriggered: backend.makeOpacityMask() }
                SMenuItem { text: qsTr("Release"); shortcut: "Alt+Shift+Ctrl+7"; enabled: backend.selectionMasked; onTriggered: backend.releaseOpacityMask() }
                SMenuItem { text: qsTr("Edit Opacity Mask"); enabled: backend.selectionMasked; onTriggered: backend.editClipPath("", true) }
            }
            StyledMenu {
                title: qsTr("Pattern")
                SMenuItem { text: qsTr("Edit Pattern Tile"); enabled: backend.fillPattern !== "" || backend.strokePattern !== ""; onTriggered: backend.editPattern(backend.fillPattern !== "" ? backend.fillPattern : backend.strokePattern) }
                SMenuItem { text: qsTr("Exit Pattern Editing"); enabled: backend.editingPattern !== ""; onTriggered: backend.exitPatternEdit(true) }
                SMenuItem { text: qsTr("Reset Pattern Transform"); enabled: backend.fillPattern !== "" || backend.strokePattern !== ""; onTriggered: { if (backend.fillPattern !== "") backend.resetPatternTransform("fill"); if (backend.strokePattern !== "") backend.resetPatternTransform("stroke") } }
            }
            StyledMenu {
                title: qsTr("Symbol")
                SMenuItem { text: qsTr("Make Symbol"); shortcut: "F8"; enabled: backend.selectedCount > 0; onTriggered: backend.makeSymbol() }
                SMenuItem { text: qsTr("Edit Symbol"); enabled: backend.selectionIsSymbol; onTriggered: backend.editSymbol() }
                SMenuItem { text: backend.editingClip !== "" ? qsTr("Exit Clip Editing") : backend.editingPattern !== "" ? qsTr("Exit Pattern Editing") : qsTr("Exit Symbol Editing"); enabled: backend.editingSymbol !== "" || backend.editingClip !== "" || backend.editingPattern !== ""; onTriggered: backend.exitSymbolEdit(true) }
                MenuSep {}
                SMenuItem { text: qsTr("Break Link to Symbol"); shortcut: "Alt+Shift+F8"; enabled: backend.selectionIsSymbol; onTriggered: backend.breakSymbolLink() }
                SMenuItem { text: qsTr("Redefine Symbol from Selection"); enabled: backend.selectedCount > 0 && backend.symbolCount > 0 && backend.editingSymbol === ""; onTriggered: root.shell.redefineDialog.open() }
                SMenuItem { text: qsTr("Select All Instances"); enabled: backend.selectionIsSymbol; onTriggered: backend.selectSymbolInstances(backend.selectionSymbolId) }
                MenuSep {}
                SMenuItem { text: qsTr("Symbols in the Assets Workspace"); shortcut: "Ctrl+Shift+3"; onTriggered: root.shell.workspace = "Assets" }
            }
            StyledMenu {
                title: qsTr("Align")
                SMenuItem { text: qsTr("Left"); enabled: backend.selectedCount > 0; onTriggered: backend.align("left", false) }
                SMenuItem { text: qsTr("Horizontal Centre"); enabled: backend.selectedCount > 0; onTriggered: backend.align("hcenter", false) }
                SMenuItem { text: qsTr("Right"); enabled: backend.selectedCount > 0; onTriggered: backend.align("right", false) }
                SMenuItem { text: qsTr("Top"); enabled: backend.selectedCount > 0; onTriggered: backend.align("top", false) }
                SMenuItem { text: qsTr("Vertical Centre"); enabled: backend.selectedCount > 0; onTriggered: backend.align("vcenter", false) }
                SMenuItem { text: qsTr("Bottom"); enabled: backend.selectedCount > 0; onTriggered: backend.align("bottom", false) }
                MenuSep {}
                SMenuItem { text: qsTr("Centre on Artboard"); enabled: backend.selectedCount > 0; onTriggered: { backend.align("hcenter", true); backend.align("vcenter", true) } }
            }
            MenuSep {}
            SMenuItem { text: qsTr("Lock"); shortcut: "Ctrl+2"; enabled: backend.selectedCount > 0; onTriggered: backend.lockSelection() }
            SMenuItem { text: qsTr("Unlock All"); shortcut: "Alt+Ctrl+2"; onTriggered: backend.unlockAll() }
            SMenuItem { text: qsTr("Hide"); shortcut: "Ctrl+3"; enabled: backend.selectedCount > 0; onTriggered: backend.hideSelection() }
            SMenuItem { text: qsTr("Show All"); shortcut: "Alt+Ctrl+3"; onTriggered: backend.showAll() }
            MenuSep {}
            StyledMenu {
                title: qsTr("Layers")
                SMenuItem { text: qsTr("New Layer"); onTriggered: backend.addLayer() }
                SMenuItem { text: qsTr("New Sublayer"); onTriggered: backend.addSublayer() }
            }
            StyledMenu {
                title: qsTr("Artboards")
                SMenuItem { text: qsTr("New Artboard…"); onTriggered: root.shell.artboardDialog.open() }
                SMenuItem { text: qsTr("Fit Artboard in Window"); shortcut: "Ctrl+0"; onTriggered: root.canvas.fitArtboard(-1) }
                SMenuItem { text: qsTr("Artboard Tool"); shortcut: "Shift+O"; onTriggered: backend.tool = "artboard" }
                MenuSep {}
                SMenuItem { objectName: "fitArtboardArtworkMenu"; text: qsTr("Fit to Artwork Bounds"); onTriggered: backend.fitArtboardToArtwork(-1) }
                SMenuItem { objectName: "fitArtboardSelectionMenu"; text: qsTr("Fit to Selected Art"); enabled: backend.selectedCount > 0; onTriggered: backend.fitArtboardToSelection(-1) }
                SMenuItem { objectName: "convertToArtboardsMenu"; text: qsTr("Convert Selection to Artboards"); enabled: backend.selectedCount > 0; onTriggered: backend.convertSelectionToArtboards() }
            }
            StyledMenu {
                title: qsTr("Transform")
                SMenuItem { text: qsTr("Rotate…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.transformDialog.openKind("rotate") }
                SMenuItem { text: qsTr("Scale…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.transformDialog.openKind("scale") }
                SMenuItem { text: qsTr("Reflect…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.transformDialog.openKind("reflect") }
                SMenuItem { text: qsTr("Shear…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.transformDialog.openKind("shear") }
                SMenuItem { objectName: "transformEachMenu"; text: qsTr("Transform Each…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.transformEachDialog.open() }
                MenuSep {}
                SMenuItem { text: qsTr("Rotate 90° Clockwise"); enabled: backend.selectedCount > 0; onTriggered: backend.rotateSelection(90) }
                SMenuItem { text: qsTr("Flip Horizontal"); enabled: backend.selectedCount > 0; onTriggered: backend.flip("h") }
                SMenuItem { text: qsTr("Flip Vertical"); enabled: backend.selectedCount > 0; onTriggered: backend.flip("v") }
            }
            StyledMenu {
                title: qsTr("Blend")
                SMenuItem { text: qsTr("Make…"); enabled: backend.selectedCount >= 2; onTriggered: root.shell.blendDialog.open() }
                SMenuItem { text: qsTr("Expand Blend"); enabled: backend.selectionIsLiveBlend; onTriggered: backend.expandBlend() }
                SMenuItem { text: qsTr("Release Blend"); enabled: backend.selectionIsLiveBlend; onTriggered: backend.releaseBlend() }
                MenuSep {}
                SMenuItem { text: qsTr("Replace Spine"); enabled: backend.canReplaceBlendSpine; onTriggered: backend.replaceBlendSpine() }
                SMenuItem { text: qsTr("Reverse Spine"); enabled: backend.selectionIsLiveBlend; onTriggered: backend.reverseBlendSpine() }
                SMenuItem { text: qsTr("Reverse Front to Back"); enabled: backend.selectionIsLiveBlend; onTriggered: backend.reverseBlendStack() }
            }
            StyledMenu {
                title: qsTr("Repeat")
                SMenuItem { text: qsTr("Radial Repeat"); enabled: backend.selectedCount > 0; onTriggered: backend.makeRepeat("radial") }
                SMenuItem { text: qsTr("Grid Repeat"); enabled: backend.selectedCount > 0; onTriggered: backend.makeRepeat("grid") }
                SMenuItem { text: qsTr("Mirror Repeat"); enabled: backend.selectedCount > 0; onTriggered: backend.makeRepeat("mirror") }
                MenuSep {}
                SMenuItem { text: qsTr("Expand Repeat"); enabled: backend.selectionIsRepeat; onTriggered: backend.expandRepeat() }
                SMenuItem { text: qsTr("Release Repeat"); enabled: backend.selectionIsRepeat; onTriggered: backend.releaseRepeat() }
            }
            StyledMenu {
                title: qsTr("Text Wrap")
                SMenuItem { text: qsTr("Make Text Wrap"); enabled: backend.selectedCount > 0 && !backend.selectionIsText; onTriggered: backend.makeTextWrap() }
                SMenuItem { text: qsTr("Release Text Wrap"); enabled: backend.selectionHasTextWrap; onTriggered: backend.releaseTextWrap() }
            }
            StyledMenu {
                title: qsTr("Intertwine")
                SMenuItem { objectName: "intertwineMakeMenu"; text: qsTr("Make"); enabled: backend.selectedCount >= 2; onTriggered: backend.makeIntertwine() }
                SMenuItem { objectName: "intertwineSwapMenu"; text: qsTr("Swap Overlap Order"); enabled: backend.selectionIsIntertwine; onTriggered: backend.swapIntertwineZone(0) }
                SMenuItem { objectName: "intertwineReleaseMenu"; text: qsTr("Release"); enabled: backend.selectionIsIntertwine; onTriggered: backend.releaseIntertwine() }
            }
            StyledMenu {
                title: qsTr("Dimension")
                SMenuItem { objectName: "dimWidthMenu"; text: qsTr("Add Width Dimension"); enabled: backend.selectedCount > 0; onTriggered: backend.addDimensionForSelection("linear") }
                SMenuItem { objectName: "dimHeightMenu"; text: qsTr("Add Height Dimension"); enabled: backend.selectedCount > 0; onTriggered: backend.addDimensionForSelection("height") }
                SMenuItem { objectName: "dimRadialMenu"; text: qsTr("Add Radial Dimension"); enabled: backend.selectedCount > 0; onTriggered: backend.addDimensionForSelection("radial") }
                SMenuItem { objectName: "dimAngularMenu"; text: qsTr("Add Angular Dimension"); enabled: backend.selectedCount > 0; onTriggered: backend.addDimensionForSelection("angular") }
            }
            StyledMenu {
                title: qsTr("Mockup")
                SMenuItem { objectName: "mockupCardMenu"; text: qsTr("Wrap on Perspective Card"); enabled: backend.selectedCount > 0; onTriggered: backend.makeMockup("perspective-card") }
                SMenuItem { objectName: "mockupMugMenu"; text: qsTr("Wrap on Cylinder / Mug"); enabled: backend.selectedCount > 0; onTriggered: backend.makeMockup("cylinder-mug") }
                SMenuItem { objectName: "mockupPosterMenu"; text: qsTr("Wrap on Curved Poster"); enabled: backend.selectedCount > 0; onTriggered: backend.makeMockup("curved-poster") }
                SMenuItem { objectName: "mockupShirtMenu"; text: qsTr("Wrap on T-Shirt Drape"); enabled: backend.selectedCount > 0; onTriggered: backend.makeMockup("tshirt-drape") }
                MenuSep {}
                SMenuItem { objectName: "mockupReleaseMenu"; text: qsTr("Release Mockup"); enabled: backend.selectedCount > 0; onTriggered: backend.releaseMockup() }
            }
            StyledMenu {
                title: qsTr("Slices")
                SMenuItem { text: qsTr("Make Slice from Selection"); enabled: backend.selectedCount > 0; onTriggered: backend.makeSliceFromSelection() }
                SMenuItem { text: qsTr("Show Slices"); checkable: true; checked: backend.showSlices; onTriggered: backend.showSlices = !backend.showSlices }
                SMenuItem { text: qsTr("Show Self-Intersections"); checkable: true; checked: backend.showSelfIntersections; onTriggered: backend.showSelfIntersections = !backend.showSelfIntersections }
                SMenuItem { text: qsTr("Delete All Slices"); enabled: backend.slices.length > 0; onTriggered: backend.clearSlices() }
            }
            SMenuItem { text: qsTr("Rasterize…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.rasterizeDialog.open() }
            SMenuItem { text: qsTr("Vectorize Image…"); enabled: backend.selectionIsImage; onTriggered: root.shell.vectorizeDialog.open() }
            SMenuItem { text: qsTr("Make Pattern…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.patternDialog.open() }
            SMenuItem { text: qsTr("Create Gradient Mesh…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.meshDialog.open() }
        }
        StyledMenu {
            title: qsTr("Path")
            SMenuItem { text: qsTr("Convert to Path"); shortcut: "Shift+Ctrl+O"; enabled: backend.selectedCount > 0 && !backend.selectionIsPath; onTriggered: backend.convertToPath() }
            SMenuItem { text: qsTr("Reverse Direction"); enabled: backend.selectionIsPath; onTriggered: backend.reversePath() }
            MenuSep {}
            StyledMenu {
                title: qsTr("Pathfinder")
                SMenuItem { text: qsTr("Unite"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "unite"}) }
                SMenuItem { text: qsTr("Minus Front"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "minusFront"}) }
                SMenuItem { text: qsTr("Intersect"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "intersect"}) }
                SMenuItem { text: qsTr("Exclude"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "exclude"}) }
                MenuSep {}
                SMenuItem { text: qsTr("Divide"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "divide"}) }
                SMenuItem { text: qsTr("Trim"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "trim"}) }
                SMenuItem { text: qsTr("Merge"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "merge"}) }
                SMenuItem { text: qsTr("Crop"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "crop"}) }
                SMenuItem { text: qsTr("Outline"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "outline"}) }
                SMenuItem { text: qsTr("Minus Back"); enabled: backend.selectedCount > 1; onTriggered: backend.startNativeJob("pathfinder", {op: "minusBack"}) }
            }
            StyledMenu {
                title: qsTr("Envelope Distort")
                SMenuItem { text: qsTr("Make with Mesh…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.envelopeDialog.open() }
                SMenuItem { text: qsTr("Release"); enabled: backend.selectionHasEnvelope; onTriggered: backend.releaseEnvelope() }
                SMenuItem { text: qsTr("Expand"); enabled: backend.selectionHasEnvelope; onTriggered: backend.expandEnvelope() }
            }
            StyledMenu {
                title: qsTr("3D & Materials")
                SMenuItem { text: qsTr("Extrude…"); enabled: backend.canMakeSolid3D; onTriggered: { backend.makeSolid3D(0); if (backend.selectionHasSolid3D) root.shell.solid3DDialog.open() } }
                SMenuItem { text: qsTr("Revolve…"); enabled: backend.canMakeSolid3D; onTriggered: { backend.makeSolid3D(1); if (backend.selectionHasSolid3D) root.shell.solid3DDialog.open() } }
                SMenuItem { text: qsTr("Inflate…"); enabled: backend.canMakeSolid3D; onTriggered: { backend.makeSolid3D(2); if (backend.selectionHasSolid3D) root.shell.solid3DDialog.open() } }
                SMenuItem { text: qsTr("Edit 3D & Materials…"); enabled: backend.selectionHasSolid3D; onTriggered: root.shell.solid3DDialog.open() }
                SMenuItem { text: qsTr("Release"); enabled: backend.selectionHasSolid3D; onTriggered: backend.releaseSolid3D() }
                SMenuItem { text: qsTr("Expand"); enabled: backend.selectionHasSolid3D; onTriggered: backend.expandSolid3D() }
            }
            StyledMenu {
                title: qsTr("Puppet Warp")
                SMenuItem { objectName: "makePuppetWarp"; text: qsTr("Make / Edit Pins"); enabled: backend.canPuppetWarp; onTriggered: backend.makePuppetWarp() }
                SMenuItem { text: qsTr("Reset Pose"); enabled: backend.selectionHasPuppet; onTriggered: backend.resetPuppetPose() }
                SMenuItem { text: qsTr("Release"); enabled: backend.selectionHasPuppet; onTriggered: backend.releasePuppetWarp() }
                SMenuItem { text: qsTr("Expand"); enabled: backend.selectionHasPuppet; onTriggered: backend.expandPuppetWarp() }
            }
            StyledMenu {
                title: qsTr("Brush")
                SMenuItem { text: qsTr("Apply Brush…"); enabled: backend.selectedCount > 0 && backend.symbolCount > 0; onTriggered: root.shell.brushDialog.open() }
                SMenuItem { text: qsTr("Paint with a Brush…"); enabled: backend.symbolCount > 0; onTriggered: root.shell.brushDialog.openForTool() }
                SMenuItem { text: qsTr("Paint Plain Strokes"); enabled: Object.keys(backend.currentBrush).length > 0; onTriggered: backend.currentBrush = ({}) }
                MenuSep {}
                SMenuItem { text: qsTr("Expand"); enabled: backend.selectionHasBrush; onTriggered: backend.expandBrush() }
                SMenuItem { text: qsTr("Remove"); enabled: backend.selectionHasBrush; onTriggered: backend.removeBrush() }
            }
            StyledMenu {
                title: qsTr("Compound Shape")
                SMenuItem { text: qsTr("Make with Unite"); enabled: backend.selectedCount > 1; onTriggered: backend.makeCompound("unite") }
                SMenuItem { text: qsTr("Make with Minus Front"); enabled: backend.selectedCount > 1; onTriggered: backend.makeCompound("minusFront") }
                SMenuItem { text: qsTr("Make with Intersect"); enabled: backend.selectedCount > 1; onTriggered: backend.makeCompound("intersect") }
                SMenuItem { text: qsTr("Make with Exclude"); enabled: backend.selectedCount > 1; onTriggered: backend.makeCompound("exclude") }
                MenuSep {}
                SMenuItem { text: qsTr("Release"); enabled: backend.selectionIsCompound; onTriggered: backend.releaseCompound() }
                SMenuItem { text: qsTr("Expand"); enabled: backend.selectionIsCompound; onTriggered: backend.expandCompound() }
            }
            StyledMenu {
                title: qsTr("Live Paint")
                SMenuItem { text: qsTr("Make"); enabled: backend.selectedCount > 0 && !backend.selectionIsLivePaint; onTriggered: backend.makeLivePaint() }
                SMenuItem { text: qsTr("Merge Groups"); enabled: backend.selectedCount > 1; onTriggered: backend.mergeLivePaint() }
                SMenuItem { text: qsTr("Expand to Paths"); enabled: backend.selectionIsLivePaint; onTriggered: backend.expandLivePaint() }
                SMenuItem { text: qsTr("Release Boundaries"); enabled: backend.selectionIsLivePaint; onTriggered: backend.releaseLivePaint() }
            }
            MenuSep {}
            SMenuItem { text: qsTr("Add Anchor — double-click a segment with Direct Selection"); enabled: false }
            SMenuItem { text: qsTr("Delete Anchors"); shortcut: "Del"; enabled: root.canvas && root.canvas.selectedAnchors > 0; onTriggered: root.canvas.deleteAnchors() }
            StyledMenu {
                title: qsTr("Anchor Type")
                SMenuItem { text: qsTr("Corner"); enabled: root.canvas && root.canvas.selectedAnchors > 0; onTriggered: root.canvas.setAnchorType("corner") }
                SMenuItem { text: qsTr("Smooth"); enabled: root.canvas && root.canvas.selectedAnchors > 0; onTriggered: root.canvas.setAnchorType("smooth") }
                SMenuItem { text: qsTr("Symmetric"); enabled: root.canvas && root.canvas.selectedAnchors > 0; onTriggered: root.canvas.setAnchorType("symmetric") }
            }
            MenuSep {}
            SMenuItem { text: qsTr("Join"); shortcut: "Ctrl+J"; enabled: backend.selectionIsPath; onTriggered: backend.joinPaths() }
            SMenuItem { text: qsTr("Average Anchors"); shortcut: "Alt+Ctrl+J"; enabled: root.canvas && root.canvas.selectedAnchors > 1; onTriggered: root.canvas.averageAnchors("both") }
            MenuSep {}
            SMenuItem { text: qsTr("Outline Stroke"); enabled: backend.selectedCount > 0 && !backend.strokeNone; onTriggered: backend.outlineStroke() }
            SMenuItem { text: qsTr("Offset Path…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.offsetDialog.open() }
            SMenuItem { text: qsTr("Simplify…"); enabled: backend.selectionIsPath; onTriggered: root.shell.simplifyDialog.open() }
            SMenuItem { text: qsTr("Repair Self-Intersections"); enabled: backend.selectionIsPath; onTriggered: backend.repairSelfIntersections() }
        }
        StyledMenu {
            title: qsTr("Type")
            SMenuItem { text: qsTr("Type Tool"); shortcut: "T"; onTriggered: backend.tool = "text" }
            SMenuItem { text: qsTr("Edit Text…"); enabled: backend.selectionIsText; onTriggered: root.shell.editText() }
            SMenuItem { objectName: "documentFontsMenu"; text: qsTr("Document Fonts…"); onTriggered: root.shell.openDocumentFonts() }
            SMenuItem { objectName: "findReplaceFontMenu"; text: qsTr("Find & Replace Font…"); onTriggered: root.shell.openFindReplaceFont() }
            SMenuItem { objectName: "glyphsPanelMenu"; text: qsTr("Glyphs…"); checkable: true; checked: backend.showGlyphsPanel; onTriggered: backend.showGlyphsPanel = !backend.showGlyphsPanel }
            MenuSep {}
            SMenuItem { text: qsTr("Larger"); shortcut: "Shift+Ctrl+."; enabled: backend.selectionIsText; onTriggered: backend.selectionFontSize = backend.selectionFontSize + 2 }
            SMenuItem { text: qsTr("Smaller"); shortcut: "Shift+Ctrl+,"; enabled: backend.selectionIsText; onTriggered: backend.selectionFontSize = Math.max(1, backend.selectionFontSize - 2) }
            MenuSep {}
            MenuSep {}
            SMenuItem { text: qsTr("Convert to Area Text"); enabled: backend.selectionIsText && backend.selectionTextKind !== "area"; onTriggered: backend.setSelectionTextKind("area") }
            SMenuItem { text: qsTr("Convert to Point Text"); enabled: backend.selectionIsText && backend.selectionTextKind !== "point"; onTriggered: backend.setSelectionTextKind("point") }
            SMenuItem { text: qsTr("Text on Path"); enabled: backend.canTextOnPath; onTriggered: backend.textOnPath() }
            SMenuItem { text: qsTr("Release from Path"); enabled: backend.selectionTextKind === "path"; onTriggered: backend.releaseTextPath() }
            StyledMenu {
                title: qsTr("Change Case")
                SMenuItem { text: qsTr("UPPERCASE"); enabled: backend.selectionIsText; onTriggered: backend.selectionCase = "uppercase" }
                SMenuItem { text: qsTr("lowercase"); enabled: backend.selectionIsText; onTriggered: backend.selectionCase = "lowercase" }
                SMenuItem { text: qsTr("Capitalize Words"); enabled: backend.selectionIsText; onTriggered: backend.selectionCase = "capitalize" }
                SMenuItem { text: qsTr("As Typed"); enabled: backend.selectionIsText; onTriggered: backend.selectionCase = "" }
            }
            MenuSep {}
            SMenuItem { text: qsTr("Create Outlines…"); enabled: backend.selectionIsText; onTriggered: root.shell.outlinesDialog.open() }
            MenuSep {}
            SMenuItem { text: qsTr("Link Text Frames"); enabled: backend.canLinkTextFrames; onTriggered: backend.linkTextFrames() }
            SMenuItem { text: qsTr("Unlink Text Frames"); enabled: backend.selectionLinked; onTriggered: backend.unlinkTextFrames() }
            SMenuItem { text: qsTr("Typography Workspace"); shortcut: "Ctrl+Shift+2"; onTriggered: root.shell.workspace = "Typography" }
        }
        StyledMenu {
            title: qsTr("Select")
            SMenuItem { text: qsTr("All"); shortcut: "Ctrl+A"; onTriggered: backend.selectAll() }
            SMenuItem { text: qsTr("Deselect"); shortcut: "Shift+Ctrl+A"; onTriggered: backend.clearSelection() }
            MenuSep {}
            StyledMenu {
                title: qsTr("Same")
                SMenuItem { text: qsTr("Fill Colour"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSame("fill") }
                SMenuItem { text: qsTr("Stroke"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSame("stroke") }
                SMenuItem { text: qsTr("Similar Fill Colour"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSame("fill-similar") }
                SMenuItem { text: qsTr("Similar Stroke Colour"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSame("stroke-similar") }
                SMenuItem { text: qsTr("Stroke Weight"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSame("stroke-weight") }
                SMenuItem { text: qsTr("Object Type"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSame("type") }
                SMenuItem { text: qsTr("Appearance"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSame("appearance") }
                SMenuItem { text: qsTr("Opacity and Blend"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSame("opacity") }
                SMenuItem { objectName: "selectSameFontMenu"; text: qsTr("Font Family"); enabled: backend.selectionIsText; onTriggered: backend.selectSameExtra("font") }
                SMenuItem { objectName: "selectSameBlendMenu"; text: qsTr("Blending Mode"); enabled: backend.selectedCount > 0; onTriggered: backend.selectSameExtra("blend") }
            }
            StyledMenu {
                title: qsTr("Object")
                SMenuItem { objectName: "selectStrayPointsMenu"; text: qsTr("Stray Points"); onTriggered: backend.selectObjects("stray-points") }
                SMenuItem { objectName: "selectEmptyTextMenu"; text: qsTr("Empty Text Objects"); onTriggered: backend.selectObjects("empty-text") }
                SMenuItem { objectName: "selectClippingMasksMenu"; text: qsTr("Clipping Masks"); onTriggered: backend.selectObjects("clipping-masks") }
                SMenuItem { objectName: "selectPathGuidesMenu"; text: qsTr("Path Guides"); onTriggered: backend.selectObjects("path-guides") }
            }
            MenuSep {}
            SMenuItem { objectName: "startGlobalEditMenu"; text: qsTr("Start Global Edit"); enabled: backend.selectedCount === 1 && !backend.globalEditActive; onTriggered: backend.startGlobalEdit() }
            SMenuItem { objectName: "syncGlobalEditMenu"; text: qsTr("Sync Global Edit"); enabled: backend.globalEditActive; onTriggered: backend.propagateGlobalEdit() }
            SMenuItem { objectName: "stopGlobalEditMenu"; text: qsTr("Stop Global Edit"); enabled: backend.globalEditActive; onTriggered: backend.stopGlobalEdit() }
            SMenuItem { text: qsTr("All Anchors"); enabled: backend.tool === "node" && root.canvas && root.canvas.anchorNodeId !== ""; onTriggered: root.canvas.selectAllAnchors() }
            MenuSep {}
            SMenuItem { text: qsTr("Save Selection…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.saveSelectionDialog.open() }
            StyledMenu {
                id: savedMenu
                title: qsTr("Saved")
                enabled: backend.savedSelections.length > 0
                Instantiator {
                    model: backend.savedSelections
                    delegate: SMenuItem { required property string modelData; text: modelData; onTriggered: backend.selectSaved(modelData) }
                    onObjectAdded: (i, o) => savedMenu.insertItem(i, o)
                    onObjectRemoved: (i, o) => savedMenu.removeItem(o)
                }
            }
            StyledMenu {
                id: forgetMenu
                title: qsTr("Delete Saved Selection")
                enabled: backend.savedSelections.length > 0
                Instantiator {
                    model: backend.savedSelections
                    delegate: SMenuItem { required property string modelData; text: modelData; onTriggered: backend.deleteSavedSelection(modelData) }
                    onObjectAdded: (i, o) => forgetMenu.insertItem(i, o)
                    onObjectRemoved: (i, o) => forgetMenu.removeItem(o)
                }
            }
        }
        StyledMenu {
            title: qsTr("Effect")
            SMenuItem { text: qsTr("Blur…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("blur"); root.shell.rightTab = 2 } }
            SMenuItem { text: qsTr("Drop Shadow…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("drop-shadow"); root.shell.rightTab = 2 } }
            SMenuItem { text: qsTr("Inner Shadow…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("inner-shadow"); root.shell.rightTab = 2 } }
            SMenuItem { text: qsTr("Outer Glow…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("outer-glow"); root.shell.rightTab = 2 } }
            SMenuItem { text: qsTr("Inner Glow…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("inner-glow"); root.shell.rightTab = 2 } }
            SMenuItem { text: qsTr("Feather…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("feather"); root.shell.rightTab = 2 } }
            SMenuItem { text: qsTr("Recolour…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("recolor"); root.shell.rightTab = 2 } }
            MenuSep {}
            SMenuItem { text: qsTr("Offset Path…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("offset"); root.shell.rightTab = 2 } }
            SMenuItem { text: qsTr("Round Corners…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("round-corners"); root.shell.rightTab = 2 } }
            StyledMenu {
                title: qsTr("Distort & Transform")
                SMenuItem { text: qsTr("Pucker & Bloat…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("pucker-bloat"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Twist…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("twist"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Tweak…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("tweak"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Free Distort…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("free-distort"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Zigzag…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("zigzag"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Roughen…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("roughen"); root.shell.rightTab = 2 } }
                MenuSep {}
                SMenuItem { text: qsTr("Transform Copies…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("transform"); root.shell.rightTab = 2 } }
            }
            StyledMenu {
                title: qsTr("Stylize")
                SMenuItem { text: qsTr("Scribble…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("scribble"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Convert to Shape…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("convert-to-shape"); root.shell.rightTab = 2 } }
            }
            StyledMenu {
                title: qsTr("Texture & Artistic")
                SMenuItem { text: qsTr("Film Grain…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("grain"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Colour Halftone…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("halftone"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Mezzotint…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("mezzotint"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Glass Distortion…"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("glass"); root.shell.rightTab = 2 } }
            }
            SMenuItem { text: qsTr("Envelope…"); enabled: backend.selectedCount > 0; onTriggered: root.shell.envelopeDialog.open() }
            StyledMenu {
                title: qsTr("Warp")
                SMenuItem { text: qsTr("Arc"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-arc"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Arch"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-arch"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Bulge"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-bulge"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Flag"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-flag"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Wave"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-wave"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Rise"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-rise"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Inflate"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-inflate"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Squeeze"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-squeeze"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Twist"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-twist"); root.shell.rightTab = 2 } }
                SMenuItem { text: qsTr("Fisheye"); enabled: backend.selectedCount > 0; onTriggered: { backend.addEffect("warp-fisheye"); root.shell.rightTab = 2 } }
            }
            MenuSep {}
            SMenuItem { text: qsTr("Add New Fill"); shortcut: "Ctrl+/"; enabled: backend.selectedCount > 0; onTriggered: { backend.addFill(); root.shell.rightTab = 2 } }
            SMenuItem { text: qsTr("Add New Stroke"); shortcut: "Alt+Ctrl+/"; enabled: backend.selectedCount > 0; onTriggered: { backend.addStroke(); root.shell.rightTab = 2 } }
            MenuSep {}
            SMenuItem { text: qsTr("Expand Appearance"); enabled: backend.selectionHasStack || backend.selectionHasBrush; onTriggered: backend.expandAppearance() }
            SMenuItem { text: qsTr("Clear Appearance"); enabled: backend.selectionHasStack; onTriggered: backend.clearAppearance() }
            SMenuItem { text: qsTr("Reduce to Basic Appearance"); enabled: backend.selectedCount > 0; onTriggered: backend.reduceToBasicAppearance() }
        }
        StyledMenu {
            title: qsTr("View")
            SMenuItem { text: qsTr("Outline"); shortcut: "Ctrl+Y"; checkable: true; checked: backend.outlineMode; help: qsTr("Show every shape as a thin wireframe, without fills or strokes."); onTriggered: backend.outlineMode = !backend.outlineMode }
            SMenuItem { objectName: "pixelPreviewMenuItem"; text: qsTr("Pixel Preview"); shortcut: "Alt+Ctrl+Y"; checkable: true; checked: backend.pixelPreview; help: qsTr("Show the artwork as it will rasterise at 100%, with each pixel drawn as a block when zoomed in. Exports are not affected."); onTriggered: backend.pixelPreview = !backend.pixelPreview }
            SMenuItem { text: qsTr("Smooth Preview"); checkable: true; checked: backend.smoothPreview; onTriggered: backend.smoothPreview = !backend.smoothPreview }
            SMenuItem { text: qsTr("Overprint Preview"); checkable: true; checked: backend.overprintPreview; onTriggered: backend.overprintPreview = !backend.overprintPreview }
            StyledMenu {
                title: qsTr("Soft Proof")
                SMenuItem { text: qsTr("Off"); checkable: true; checked: backend.proofMode === "off"; onTriggered: backend.proofMode = "off" }
                SMenuItem { text: qsTr("sRGB (what most screens and the web show)"); checkable: true; checked: backend.proofMode === "srgb"; onTriggered: backend.proofMode = "srgb" }
                SMenuItem { text: qsTr("Grayscale"); checkable: true; checked: backend.proofMode === "gray"; onTriggered: backend.proofMode = "gray" }
                SMenuItem { text: qsTr("CMYK (press profile: %1)").arg(backend.printProfileName); checkable: true; checked: backend.proofMode === "cmyk"; onTriggered: backend.proofMode = "cmyk" }
                MenuSep {}
                SMenuItem { text: qsTr("Gamut Warning (clipped colours in grey)"); checkable: true; checked: backend.gamutWarning; enabled: backend.proofMode !== "off"; onTriggered: backend.gamutWarning = !backend.gamutWarning }
            }
            MenuSep {}
            SMenuItem { text: qsTr("Zoom In"); shortcut: "Ctrl++"; onTriggered: root.canvas.zoomIn() }
            SMenuItem { text: qsTr("Zoom Out"); shortcut: "Ctrl+−"; onTriggered: root.canvas.zoomOut() }
            SMenuItem { text: qsTr("Fit Artboard"); shortcut: "Ctrl+0"; onTriggered: root.canvas.fitArtboard(-1) }
            SMenuItem { text: qsTr("Fit All Artboards"); shortcut: "Alt+Ctrl+0"; onTriggered: root.canvas.fitAll() }
            SMenuItem { text: qsTr("Fit Selection"); enabled: backend.selectedCount > 0; onTriggered: root.canvas.fitSelection() }
            SMenuItem { text: qsTr("Actual Size"); shortcut: "Ctrl+1"; onTriggered: root.canvas.zoom100() }
            StyledMenu {
                title: qsTr("Rotate View")
                SMenuItem { text: qsTr("Clockwise 15°"); shortcut: "Alt+Ctrl+]"; onTriggered: root.canvas.rotateView(15) }
                SMenuItem { text: qsTr("Anticlockwise 15°"); shortcut: "Alt+Ctrl+["; onTriggered: root.canvas.rotateView(-15) }
                SMenuItem { text: qsTr("Reset Rotation"); shortcut: "Alt+Ctrl+\\"; enabled: root.canvas && root.canvas.viewRotation !== 0; onTriggered: root.canvas.resetRotation() }
            }
            SMenuItem { objectName: "navigatorMenuItem"; text: qsTr("Navigator"); checkable: true; checked: backend.showNavigator; onTriggered: backend.showNavigator = !backend.showNavigator }
            SMenuItem { objectName: "colorGuideMenuItem"; text: qsTr("Colour Guide"); checkable: true; checked: backend.showColorGuide; onTriggered: backend.showColorGuide = !backend.showColorGuide }
            SMenuItem { objectName: "separationsPreviewMenuItem"; text: qsTr("Separations Preview"); checkable: true; checked: backend.showSeparationsPreview; onTriggered: backend.showSeparationsPreview = !backend.showSeparationsPreview }
            MenuSep {}
            SMenuItem { text: qsTr("Rulers"); shortcut: "Ctrl+R"; checkable: true; checked: root.shell.rulersVisible; onTriggered: root.shell.rulersVisible = !root.shell.rulersVisible }
            SMenuItem { text: qsTr("Grid"); shortcut: "Ctrl+'"; checkable: true; checked: backend.showGrid; onTriggered: backend.showGrid = !backend.showGrid }
            SMenuItem { text: qsTr("Snap to Grid"); shortcut: "Shift+Ctrl+'"; checkable: true; checked: backend.snapToGrid; onTriggered: backend.snapToGrid = !backend.snapToGrid }
            StyledMenu {
                title: qsTr("Perspective Grid")
                SMenuItem { text: qsTr("New One-Point Grid"); onTriggered: backend.makePerspectiveGrid(1) }
                SMenuItem { text: qsTr("New Two-Point Grid"); onTriggered: backend.makePerspectiveGrid(2) }
                SMenuItem { text: qsTr("Edit Grid"); enabled: backend.perspectiveActive; onTriggered: { backend.showGrid = true; backend.tool = "perspective" } }
                SMenuItem { text: qsTr("Draw on Plane"); enabled: backend.perspectiveActive; checkable: true; checked: backend.perspectiveActive && backend.perspectiveSettings.drawing; onTriggered: backend.setPerspectiveSetting("drawing", !backend.perspectiveSettings.drawing) }
            }
            SMenuItem { text: qsTr("New Grid"); onTriggered: { backend.addGrid(backend.gridKind); root.shell.lowerTab = 3 } }
            StyledMenu {
                title: qsTr("Grid Kind")
                SMenuItem { text: qsTr("Rectangular"); checkable: true; checked: backend.gridKind === "rect"; onTriggered: backend.gridKind = "rect" }
                SMenuItem { text: qsTr("Isometric"); checkable: true; checked: backend.gridKind === "iso"; onTriggered: backend.gridKind = "iso" }
                SMenuItem { text: qsTr("Polar"); checkable: true; checked: backend.gridKind === "polar"; onTriggered: backend.gridKind = "polar" }
            }
            SMenuItem { text: qsTr("Smart Guides"); shortcut: "Ctrl+U"; checkable: true; checked: backend.smartGuides; onTriggered: backend.smartGuides = !backend.smartGuides }
            SMenuItem { text: qsTr("Artboard Names"); checkable: true; checked: backend.showArtboardLabels; onTriggered: backend.showArtboardLabels = !backend.showArtboardLabels }
            SMenuItem { text: qsTr("Bleed and Margins"); checkable: true; checked: backend.showBleed; onTriggered: backend.showBleed = !backend.showBleed }
            MenuSep {}
            StyledMenu {
                title: qsTr("Guides")
                SMenuItem { text: qsTr("Show Guides"); shortcut: "Ctrl+;"; checkable: true; checked: backend.guidesVisible; onTriggered: backend.guidesVisible = !backend.guidesVisible }
                SMenuItem { text: qsTr("Lock Guides"); shortcut: "Alt+Ctrl+;"; checkable: true; checked: backend.guidesLocked; onTriggered: backend.guidesLocked = !backend.guidesLocked }
                SMenuItem { text: qsTr("Snap to Guides"); checkable: true; checked: backend.snapToGuides; onTriggered: backend.snapToGuides = !backend.snapToGuides }
                MenuSep {}
                SMenuItem { text: qsTr("New Guide…"); onTriggered: root.shell.guideDialog.open() }
                SMenuItem { text: qsTr("Make Guides from Selection"); shortcut: "Ctrl+5"; enabled: backend.selectedCount > 0; onTriggered: backend.guidesFromSelection() }
                SMenuItem { objectName: "makePathGuidesMenu"; text: qsTr("Make Path Guides"); enabled: backend.canMakePathGuides; onTriggered: backend.makePathGuides() }
                SMenuItem { objectName: "releasePathGuidesMenu"; text: qsTr("Release Path Guides"); enabled: backend.selectionIsGuide; onTriggered: backend.releasePathGuides() }
                SMenuItem { text: qsTr("Clear Guides"); enabled: backend.guideCount > 0; onTriggered: backend.clearGuides() }
            }
        }
        StyledMenu {
            objectName: "windowMenu"
            title: qsTr("Window")
            SMenuItem { objectName: "newWindow"; text: qsTr("New window"); enabled: backend.windowManagementEnabled && !root.shell.documentBusy; onTriggered: backend.newWindow() }
            SMenuItem { text: qsTr("Bring All Panels Back"); enabled: root.shell && root.shell.detachedPanels && root.shell.detachedPanels.length > 0; onTriggered: root.shell.attachAllPanels() }
            MenuSep {}
            SMenuItem { text: qsTr("Tools"); checkable: true; checked: root.shell.toolDockVisible; onTriggered: root.shell.toolDockVisible = !root.shell.toolDockVisible }
            SMenuItem { text: qsTr("Panels"); checkable: true; checked: root.shell.rightDockVisible; onTriggered: root.shell.rightDockVisible = !root.shell.rightDockVisible }
            SMenuItem { text: qsTr("Swatches"); checkable: true; checked: root.shell.swatchesVisible; onTriggered: root.shell.swatchesVisible = !root.shell.swatchesVisible }
            SMenuItem { text: qsTr("Canvas Only"); shortcut: "Tab"; onTriggered: root.shell.toggleCanvasOnly() }
            MenuSep {}
            SMenuItem { text: qsTr("Illustrate"); shortcut: "Ctrl+Shift+1"; onTriggered: root.shell.workspace = "Illustrate" }
            SMenuItem { text: qsTr("Typography"); shortcut: "Ctrl+Shift+2"; onTriggered: root.shell.workspace = "Typography" }
            SMenuItem { text: qsTr("Assets"); shortcut: "Ctrl+Shift+3"; onTriggered: root.shell.workspace = "Assets" }
            SMenuItem { text: qsTr("Export"); shortcut: "Ctrl+Shift+4"; onTriggered: root.shell.workspace = "Export" }
            MenuSep {}
            SMenuItem { text: qsTr("Reset Layout"); onTriggered: root.shell.resetLayout() }
            MenuSep {}
            SMenuItem { text: qsTr("Scripts…"); onTriggered: root.shell.scriptDialog.open() }
            SMenuItem { objectName: "macrosMenuItem"; text: qsTr("Macros…"); onTriggered: root.shell.macroDialog.open() }
            SMenuItem { objectName: "macroStopMenuItem"; text: qsTr("Stop Recording"); enabled: backend.macros.recording; onTriggered: { root.shell.finishDocumentEdits(); backend.macros.stop(); root.shell.macroDialog.open() } }
            StyledMenu {
                id: savedScriptsMenu
                objectName: "savedScriptsMenu"
                title: qsTr("Run Script")
                onAboutToShow: backend.scriptLibrary.refresh()
                Instantiator {
                    model: backend.scriptLibrary.entries
                    delegate: SMenuItem {
                        required property var modelData
                        objectName: "runScript-" + modelData.id
                        text: modelData.name + (modelData.builtin ? qsTr(" (example)") : "")
                        onTriggered: root.shell.scriptDialog.runSaved(modelData.id)
                    }
                    onObjectAdded: (index, object) => savedScriptsMenu.insertItem(index, object)
                    onObjectRemoved: (index, object) => savedScriptsMenu.removeItem(object)
                }
            }
            SMenuItem { text: qsTr("Run Script File…"); onTriggered: root.shell.scriptFileDialog.open() }
        }
        StyledMenu {
            title: qsTr("Help")
            SMenuItem { text: qsTr("User Guide"); shortcut: "F1"; onTriggered: root.shell.openGuide("") }
            SMenuItem { text: qsTr("Guide to the Current Tool"); onTriggered: root.shell.openGuide("tool-" + backend.tool) }
            SMenuItem { text: qsTr("Keyboard Shortcuts"); shortcut: "?"; onTriggered: root.shell.shortcutsVisible = !root.shell.shortcutsVisible }
            SMenuItem { objectName: "performanceReportAction"; text: qsTr("Performance Report…"); onTriggered: root.shell.performanceDialog.open() }
            SMenuItem { objectName: "importReportAction"; text: root.shell && root.shell.importNotesOnly ? qsTr("Import notes (%1)…").arg(root.shell.importFindingCount) : qsTr("Import Report…"); enabled: !!backend.importReport.source; onTriggered: root.shell.importReportDialog.open() }
            SMenuItem { text: qsTr("About OmaVector"); onTriggered: root.shell.about() }
        }
    }

    ToolButton { tip: qsTr("Every menu in one place when the window is narrow.");
        id: menuButton
        objectName: "compactMenuButton"
        visible: root.menusCollapsed
        anchors.left: identity.right; anchors.leftMargin: Theme.s3
        y: (Theme.hTitleBar - height) / 2
        iconName: "menu"; text: qsTr("Menu"); showLabel: true
        onClicked: compactMenu.visible ? compactMenu.dismiss() : compactMenu.popup(menuButton, 0, height)
        Keys.onDownPressed: compactMenu.popup(menuButton, 0, height)
    }
    StyledMenu { id: compactMenu; objectName: "compactApplicationMenu" }
    Shortcut {
        sequences: ["F10", "Alt+M"]
        enabled: root.menusCollapsed && root.visible
        onActivated: { menuButton.forceActiveFocus(); compactMenu.popup(menuButton, 0, menuButton.height) }
    }
    WorkspaceBar {
        id: workspaces
        objectName: "titleWorkspaces"
        visible: !root.workspaceCollapsed
        readonly property real menuRight: root.menusCollapsed ? menuButton.x + menuButton.width : menuBar.x + root.fullMenuWidth
        x: root.stacked ? Theme.s3 : Math.min(Math.max((parent.width - width) / 2, menuRight + Theme.s3), actions.x - width - Theme.s3)
        y: root.stacked ? Theme.hTitleBar : 0
        height: root.stacked ? root.height - Theme.hTitleBar : Theme.hTitleBar
        onActivated: name => root.shell.workspace = name
    }
    ComboField { tip: qsTr("Switch workspace: Illustrate, Typography, Assets or Export.");
        id: workspacePicker
        objectName: "titleWorkspacePicker"
        visible: root.workspaceCollapsed
        // A navigation choice must receive arrows after a mouse opens it.
        focusPolicy: Qt.StrongFocus
        width: 142
        x: root.stacked ? Theme.s3 : Math.min(Math.max((parent.width - width) / 2, workspaces.menuRight + Theme.s3), actions.x - width - Theme.s3)
        y: root.stacked ? Theme.hTitleBar + (root.height - Theme.hTitleBar - height) / 2 : (Theme.hTitleBar - height) / 2
        Accessible.name: qsTr("Workspace")
        model: workspaces.workspaces
        currentIndex: workspaces.workspaces.indexOf(root.workspace)
        onActivated: i => root.shell.workspace = workspaces.workspaces[i]
    }

    Row {
        id: actions
        objectName: "titleActions"
        anchors.right: parent.right
        anchors.rightMargin: root.stacked ? Theme.s2 : windowControls.width + Theme.s3
        y: root.stacked ? Theme.hTitleBar + (root.height - Theme.hTitleBar - height) / 2 : (Theme.hTitleBar - height) / 2
        spacing: Theme.s1
        // The violet actions never silently alter work: Vectorize
        // Image is the built-in tracer, Generate Pattern turns the selection
        // into a repeating tile; both go through a dialog.
        Repeater {
            model: [["sparkles", qsTr("Vectorize Image"), 0], ["wand-sparkles", qsTr("Generate Pattern"), 1]]
            Rectangle {
                required property var modelData
                readonly property bool live: modelData[2] === 0 ? backend.selectionIsImage : backend.selectedCount > 0
                anchors.verticalCenter: parent.verticalCenter
                width: aiRow.implicitWidth + (root.compact ? Theme.s2 : Theme.s3) * 2; height: Theme.hControl + Theme.s1
                radius: Theme.rControl
                color: Theme.aiAccent
                opacity: live ? 1 : Theme.disabledOpacity
                TapHandler { enabled: parent.live; onTapped: { if (modelData[2] === 0) root.shell.vectorizeDialog.open(); else root.shell.patternDialog.open() } }
                Row {
                    id: aiRow
                    anchors.centerIn: parent
                    spacing: Theme.s2
                    Icon { anchors.verticalCenter: parent.verticalCenter; name: modelData[0]; size: 14; color: Theme.aiAccentText }
                    Text { visible: !root.compact; anchors.verticalCenter: parent.verticalCenter; text: modelData[1]; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.aiAccentText }
                }
                HoverHandler { id: aiHover }
                Tip { visible: aiHover.hovered; text: modelData[2] === 0 ? (backend.selectionIsImage ? qsTr("Vectorize Image — trace the selected image into colour shapes") : qsTr("Vectorize Image — select an image first")) : (backend.selectedCount > 0 ? qsTr("Generate Pattern — the selection becomes a repeating tile") : qsTr("Generate Pattern — select the artwork that should repeat")) }
            }
        }
        Item { width: Theme.s2; height: 1 }
        IconButton { tip: qsTr("Undo the last change."); iconName: "undo-2"; text: backend.canUndo ? qsTr("Undo %1").arg(backend.undoText) : qsTr("Nothing to undo"); shortcut: "Ctrl+Z"; enabled: backend.canUndo; anchors.verticalCenter: parent.verticalCenter; onClicked: backend.undo() }
        IconButton { tip: qsTr("Redo the change you undid."); iconName: "redo-2"; text: backend.canRedo ? qsTr("Redo %1").arg(backend.redoText) : qsTr("Nothing to redo"); shortcut: "Shift+Ctrl+Z"; enabled: backend.canRedo; anchors.verticalCenter: parent.verticalCenter; onClicked: backend.redo() }
        Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }
        IconButton { tip: qsTr("Show or hide the document grid."); visible: !root.tight; iconName: "grid-3x3"; text: qsTr("Grid"); shortcut: "Ctrl+'"; checked: backend.showGrid; anchors.verticalCenter: parent.verticalCenter; onClicked: backend.showGrid = !backend.showGrid }
        IconButton { tip: qsTr("Snap moves and drawing to the grid."); visible: !root.tight; iconName: "magnet"; text: qsTr("Snap to grid"); shortcut: "Shift+Ctrl+'"; checked: backend.snapToGrid; anchors.verticalCenter: parent.verticalCenter; onClicked: backend.snapToGrid = !backend.snapToGrid }
        IconButton { tip: qsTr("Show or hide the panels around the canvas."); visible: !root.tight; iconName: "panel-right"; text: qsTr("Panels"); checked: root.shell.rightDockVisible; anchors.verticalCenter: parent.verticalCenter; onClicked: root.shell.rightDockVisible = !root.shell.rightDockVisible }
        IconButton { tip: qsTr("Preferences: autosave, nudge, grid, brushes, renderer and more."); iconName: "settings"; text: qsTr("Preferences"); shortcut: "Ctrl+K"; anchors.verticalCenter: parent.verticalCenter; onClicked: root.shell.preferencesDialog.open() }
    }
    Row {
        id: windowControls
        objectName: "titleWindowControls"
        anchors.right: parent.right; anchors.rightMargin: Theme.s2
        y: (Theme.hTitleBar - height) / 2
        spacing: Theme.s1
        IconButton { tip: qsTr("Minimise the window."); iconName: "minus"; text: qsTr("Minimise"); anchors.verticalCenter: parent.verticalCenter; onClicked: if (root.target) root.target.showMinimized() }
        IconButton { tip: qsTr("Maximise or restore the window."); iconName: "square"; text: qsTr("Maximise"); anchors.verticalCenter: parent.verticalCenter; onClicked: if (root.target) root.target.visibility = root.target.visibility === Window.Maximized ? Window.Windowed : Window.Maximized }
        IconButton { tip: qsTr("Close OmaVector; you are asked about unsaved documents."); iconName: "x"; text: qsTr("Close"); anchors.verticalCenter: parent.verticalCenter; iconColor: hovered ? Theme.danger : Theme.textSecondary; onClicked: if (root.target) root.target.close() }
    }
}
