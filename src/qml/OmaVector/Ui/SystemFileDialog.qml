import QtQuick
import QtQuick.Dialogs as QtDialogs
import OmaVector.System

// System-default file/folder chooser. Uses xdg-desktop-portal directly over
// D-Bus (PortalFileDialog) so the user's configured desktop picker opens
// regardless of QT_QPA_PLATFORMTHEME; falls back lazily to QtQuick.Dialogs
// only on environments without xdg-desktop-portal.
PortalFileDialog {
    id: root

    property QtObject fallbackDialog: null
    // The window's "replace this file?" dialog: an object with ask(picker).
    // Without one a name that would replace a file unasked is turned down.
    property var overwritePrompt: null

    onOverwriteConfirmationNeeded: {
        if (overwritePrompt) overwritePrompt.ask(root)
        else root.declineOverwrite()
    }

    property Component qtFileComponent: Component {
        QtDialogs.FileDialog {
            onVisibleChanged: root.setFallbackVisible(visible)
            onAccepted: root.acceptFallback(selectedFile, selectedNameFilter ? selectedNameFilter.index : -1)
            onRejected: root.rejectFallback()
        }
    }

    property Component qtFolderComponent: Component {
        QtDialogs.FolderDialog {
            onVisibleChanged: root.setFallbackVisible(visible)
            onAccepted: root.acceptFallback(selectedFolder, -1)
            onRejected: root.rejectFallback()
        }
    }

    onCancelFallback: {
        if (fallbackDialog && fallbackDialog.visible)
            fallbackDialog.close()
    }

    onPortalUnavailable: {
        if (!fallbackDialog) {
            const comp = root.fileMode === PortalFileDialog.SelectFolder ? qtFolderComponent : qtFileComponent
            fallbackDialog = comp.createObject(root)
        }
        if (!fallbackDialog) { root.rejectFallback(); return }
        fallbackDialog.title = root.title
        if (root.currentFolder && root.currentFolder.toString().length > 0)
            fallbackDialog.currentFolder = root.currentFolder
        if (root.fileMode !== PortalFileDialog.SelectFolder) {
            fallbackDialog.fileMode = root.fileMode === PortalFileDialog.SaveFile
                ? QtDialogs.FileDialog.SaveFile : QtDialogs.FileDialog.OpenFile
            if (root.nameFilters && root.nameFilters.length > 0) {
                fallbackDialog.nameFilters = root.nameFilters
                fallbackDialog.selectedNameFilter.index = Math.max(0, Math.min(root.selectedNameFilterIndex, root.nameFilters.length - 1))
            }
            if (root.fileMode === PortalFileDialog.SaveFile && root.defaultSuffix)
                fallbackDialog.defaultSuffix = root.defaultSuffix
            const suggested = root.suggestedFile()
            if (suggested.toString().length > 0)
                fallbackDialog.selectedFile = suggested
        }
        fallbackDialog.open()
    }
}
