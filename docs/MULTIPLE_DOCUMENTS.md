# Multiple live documents

New, Open, SVG drops, command-line paths and Recover create live tabs. Only the
unchanged startup placeholder is replaced automatically. Opening a file that
is already live selects its tab, including symlink aliases, without reloading
its unsaved work. Save As refuses a path owned by another live document.

Click a tab or use Ctrl+Tab / Ctrl+Shift+Tab to switch. Drag a tab horizontally
or use its context menu to move it. Middle-click or the close button closes it.
Tabs are available in every workspace. Closing the final tab creates a blank.

A document keeps its actual Document object and undo stacks, selection, active
layer, drawing defaults, brush, proof/outline settings, collapsed layer rows,
canvas zoom/pan in both illustration workspaces, and export-panel settings.
Text and pen drafts finish before switching; active pointer drags cancel and
symbol/pattern/mask edits commit to the outgoing document. Transient node
handles, text ranges and transform pivots reset on switching. Each window has
its own workspace and controls. Saved preferences, the script library and the
clipboard are shared by the application.

Close prompts for that tab's unsaved changes. Closing a window reviews its tabs;
File → Quit (Ctrl+Q) reviews every window and every dirty tab.
Save failures and cancelled Save As dialogs stop the operation. Discard during
a quit review records a decision; tabs and recovery stay intact if a later
prompt is cancelled. Explicitly discarded recovery copies are removed only
after every quit decision is complete and the final session checkpoint succeeds.
Successful saves during a cancelled quit remain saved.

Each dirty live document gets a separate recovery copy, even when inactive.
Saving or explicitly closing one tab leaves the others' copies alone. Recover
opens another tab; if the original filename is already live, the recovered
version is untitled so it cannot overwrite the other tab accidentally.

Queued exports remember the source tab and queued selection. They render the
source's current artwork through a detached document without changing the
visible tab. Switching/new/open/close are refused while a queue or script runs.
Restored tabs retain their source IDs, so queued jobs can run from their current
restored artwork after a restart. If a source is closed or cannot be restored,
its job fails with an explanation and must be added again. Queue entries do not
contain independent, immutable artwork snapshots.

Closed documents release their artwork, undo stacks and per-view state. Macro
recording stops before a document change.

## Moving documents between windows

Window → New window (Ctrl+Shift+N) opens another window. A tab's context menu
has Move to new window and Move to window, listing the available destinations.
Drag a tab out of its strip to detach it, or drop it over another window to move
it there. Horizontal dragging within the strip still reorders tabs. Moving the
final tab leaves a blank in its source window; an untouched destination blank
is replaced. Busy destinations and active scripts/export queues block transfer.

The live Document and its undo stacks move intact, including redo history,
unsaved changes, linked-resource baselines and per-document views. Models and
macro hooks rebind to their new owner, so undo still works after the source
window closes. Inline text, pen and definition edits finish before transfer;
pointer drags cancel. A destination checkpoint is committed before changing
ownership. A failed write leaves the document in its original window.

Windows share one export queue. Jobs find their source across windows and
continue working after a move. Opening an already live file focuses its window;
Save As refuses filenames owned by any other live tab. Recovery copies belong
to documents, so moving or closing the source window cannot delete the moved
artwork's recovery. Keyboard shortcuts operate in their owning active window.

Quit reviews all windows before closing any of them. Tentative Discard choices
are excluded from periodic checkpoints until every review succeeds. Cancel,
including a cancelled Save As, keeps all document windows and recovery intact.
Already reviewed windows pause editing, popup input and shortcuts until Quit
completes or is cancelled.
A failed final checkpoint stays open for retry. Completed saves remain saved.
A window closed separately releases its artwork and UI after keeping the chosen
snapshots for next launch; later saves in other windows retain those snapshots.

## Session restore

Desktop startup restores each window's tabs, tab order, active document, size
and workspace, plus the active window, before opening
command-line paths. Both saved and unsaved tabs have SVG snapshots, so a missing
or changed disk file does not erase the version previously open. The Files
review identifies disk changes and protects them from unreviewed overwrites.
Linked image paths and their accepted content fingerprints survive restarts;
image files themselves remain external unless embedded.

Per-tab illustration/typography zoom and pan, proof/outline/gamut settings,
selection, active layer, current tool, collapsed layer rows and export-panel
settings return. Artwork settings serialized in SVG return with the document.
Full undo/redo history, drawing defaults, unfinished pen/pointer gestures and
transient handles/ranges do not persist. Open inline text drafts and active
symbol/pattern/clip/mask edits are included in checkpoints without committing
or changing the live undo stack. Restart opens their completed artwork for
normal editing, with a fresh undo history.

Quit adds **Keep for next time** for unsaved artwork. Save writes the SVG file;
Keep stores it as unsaved in the session. Discard restores a saved tab's current
disk version on next launch and removes an untitled tab; unreadable or missing
saved files are omitted when explicitly discarded. Cancel leaves artwork and
recovery intact, including earlier tentative Discard choices. A failed final
checkpoint keeps the app open for retry. Explicit Close removes the tab from
the checkpoint before retiring its recovery copy.

The desktop process checkpoints after one second without further changes,
during autosave and at orderly exit. Unchanged SVG snapshots are reused when
only view state changes. Storage is `session/session.json` and content-addressed
`snapshots/*.svg` beneath Qt's application local data directory (normally
`$XDG_DATA_HOME/omavector/omavector`, or `~/.local/share/omavector/omavector`).
Each SVG is committed before the manifest is atomically replaced. A failed
write retains the last complete checkpoint. Autosave recovery newer than the
manifest is preferred when available; malformed tabs produce a notice and
retain their original manifest and available snapshots for manual recovery.
Unsupported future formats are left intact with session restore disabled.

One desktop process owns the shared session using a process lock. Normal later
launches forward absolute file paths to that process over a user-local socket;
launching without files creates another managed window. The bounded request
format accepts file-open/new-window requests, not script execution. Headless
scripts/export workers bypass this connection and do not restore or overwrite
desktop sessions. If another independent process owns the saved session, the
fallback window reports that it cannot keep tabs for next launch; recovery still
works, and transfers are confined to its managed windows.

The session also checkpoints unsaved script text, the script name and cursor, and macro
recordings and their names. Restored scripts never execute automatically;
restored recordings are stopped. Unreadable draft formats retain a separate
copy of the original manifest. Portable document
folders are available through File ▸ Package for sharing.
Checkpoints reduce crash loss; changes since the last
successful checkpoint can still be lost. Undo survives a live window transfer;
restart still begins fresh undo histories.

External SVG changes are monitored for every live tab. Save refuses an
unreviewed disk version; compare, keep-local and confirmed reload operate on
the selected tab. Linked image status and relinking include definition contents.
See [external files and linked resources](LINKED_RESOURCES.md).
