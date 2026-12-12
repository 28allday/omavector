# Scripting OmaVector

For structured agent workflows, use [the full CLI](CLI.md). This page covers
the JavaScript interface.

OmaVector runs JavaScript against the open document. The commands are the same ones the
interface calls, with lifecycle restrictions described below.

## Running a script

```
omavector poster.svg --script tidy.js            # headless, no window
omavector poster.svg --script export.js -- out/  # `script.args` = ["out/"]
omavector poster.svg -e "print(backend.objectCount)"
omavector --commands                             # every command and property
```

`--script` and `-e` run without a window (the Qt platform goes offscreen
unless `QT_QPA_PLATFORM` is set). `print()` output goes to stdout, an
error to stderr as `file:line: message`. Exit status: 0 ran, 1 script
error, 2 the document could not be opened.

Inside the app, Window ▸ Scripts… (Ctrl+Alt+S) opens the script library.
Window ▸ Run Script lists saved scripts and bundled examples for direct
execution, opening the editor with the result. Window ▸ Run Script File…
runs a `.js` file. Document edits from a run share one undo step,
"Script: name"; a run that changes nothing leaves no step. Changes made
before a JavaScript error remain in the document and can be undone.

## Recording a macro

1. Select the objects to use as inputs, then open Window ▸ Macros… and
   click Record. The panel closes so you can work on the canvas.
2. Draw, recolour, transform, duplicate, group or run supported path/text
   commands. The status bar shows the number of recorded steps.
3. Click the recording indicator (or Window ▸ Stop Recording), review the
   steps, enter a name and choose Save to library. Review code opens an
   editable copy in the script editor without executing it.
4. Select the same number of objects in any document and run the saved
   macro from Window ▸ Run Script. Selection order maps the original inputs
   to these objects. Created/duplicated objects receive fresh ids and later
   steps refer to those results. The complete replay is one undo step.

The shared `backend.commandRegistry` catalogue identifies recordable
commands. `backend.executeCommand(name, args)` validates and dispatches
them and returns `{ok, value, error}`. UI actions and scripts call the same
backend implementations. Drawing stores SVG fragments including appearance
and dependencies; drags store the final transform, not pointer events.
Numeric move/rotate commands operate on the replay selection; drawn geometry
and canvas transform matrices retain their recorded document coordinates.

Recording covers drawing, affine/projective transform gestures,
fill/stroke/gradient and appearance-stack commands, whole-object text
formatting, duplication, grouping, alignment, arrangement and common path
commands. Gradient-stop, mesh-corner, paragraph and custom-pivot context is
captured with each step. A macro requires the recorded input count and
compatible object types; a replay failure leaves earlier edits undoable.

Unsupported document mutations, Undo/Redo, document replacement, isolation,
text-range/part edits, or targeting existing objects outside the starting
selection stop recording with a visible explanation. Earlier supported
steps remain available. A recording is limited to 500 steps / 1 MiB.
Closing the panel retains the draft; quitting offers save/discard/keep
editing. Drafts are session-only and are not crash recovery files. Saved
macros use the script library's atomic, locked storage and Undo Delete.

## Personal script library

- Search saved scripts and the three bundled examples: Selection report,
  Outline selection and Circle grid. Examples can be edited and saved as
  personal copies; the bundled originals remain available.
- New creates a draft. Load file reads a local UTF-8 `.js` file into the
  editor for review without executing it or changing the original file.
- Save stores the name and source together; Save copy creates another entry.
  Saved names are unique ignoring case. Delete offers Undo Delete for the
  most recent deletion in this session, separate from document undo.
- Run (or Ctrl+Enter in the editor) executes the current editor text, including
  unsaved edits. Output, returned values and errors with line numbers appear
  below the editor. Menu execution runs the saved source.
- Switching scripts or quitting with a draft offers Save and continue,
  Discard edits or Keep editing. Closing just the library keeps the draft
  available until the application exits; drafts are not crash recovery files.
- While the library is open, Ctrl+N creates a script, Ctrl+O loads one,
  Ctrl+S saves it and Shift+Ctrl+S saves a copy.

Scripts are stored per user in Qt's application-data location, normally
`~/.local/share/omavector/omavector/script-library.json` on Linux (respecting
`XDG_DATA_HOME`). The versioned JSON file uses atomic writes and a writer
lock; damaged/unsupported files are left untouched with an error shown.
Refresh picks up another window's changes. Writes preserve other entries;
simultaneous edits to the same script use the last successful save.
Names allow 1–100 characters, each source up to 1 MiB, and the library up
to 16 MiB. Scripts live outside SVG documents and are not exported with them.

## What a script sees

- `backend` — the document and its commands. Properties read and write
  (`backend.fill = '#FF0000'`, `backend.strokeWidth = 2`,
  `backend.selectedIds`, `backend.objectCount`, `backend.svgText()`);
  methods do what their menu items do (`backend.pathfinder('unite')`,
  `backend.applyBrush('scatter', symbolId)`, `backend.exportImage(url,
  'artboard', 0, 2, false)`). `backend.commands()` (or `omavector
  --commands`) lists them with their argument types.
  The worker receives plain values: colours as `#AARRGGBB`, URLs as strings,
  points as `{x, y}`, rectangles as `{x, y, width, height}`, and arrays/maps.
  A drag (`knifeCut`, `erase`, `blobStroke`, `smoothSelection`) is an array
  of points, `[{x, y}, …]`, in document units; `erase`, `blobStroke` and
  `addBrushStroke` and `addCalligraphyStroke` take an optional array of
  pressures (0..1), one per point.
  QObject properties such as `scriptLibrary`, signals and QObject lifecycle
  methods are not exposed to scripts.
- Shape commands made for scripts: `addRect(x, y, w, h, radius)`,
  `addEllipse(x, y, w, h)`, `addLine(x1, y1, x2, y2)`, `addPath(d)`,
  `addText(x, y, text)`. Each makes one object in the default style,
  selects it and returns its id.
- `script.args` — the arguments after `--`; `script.path` — the file.
- `print(...)` — joins its arguments with spaces (objects as JSON);
  `console.log` is the same.

There is no direct file-system API, network API or `Qt` global. Backend
commands still have file access: paths go in as strings or `file://` URLs
where a command takes a URL (`saveAs`, `exportSvg`, `exportImage`). Run trusted
scripts; this is not a security sandbox.

JavaScript runs on a worker thread. Document calls are marshalled to the
backend's owning thread, keeping document/Qt objects out of the worker.
The interface displays a modal Stop script control and blocks document
shortcuts during execution. Stop interrupts even an infinite JavaScript
loop; closing the window during a run requests cancellation and leaves the
window open. The synchronous C++/CLI entry point services events while
waiting for the worker, then returns the result.

Runs stop after 10 seconds or 10,000 backend calls (including property
access). Source is limited to 1 MiB, printed output to 1,000 lines / 256 KiB
of UTF-16 text, and completion text to 256 KiB. Limits also cover completion
conversion and error handling. Cancellation/limits keep completed edits in
one undo step, and read-only interruptions preserve redo history. Native
operations such as a single export or geometry calculation finish before
cancellation takes effect; these limits do not provide memory/process
isolation. Qt's [thread-safe engine interruption](https://doc.qt.io/qt-6/qjsengine.html#setInterrupted)
provides the JavaScript stop mechanism.

New/Open/Recover, Undo/Redo, entering isolation and nested script execution
raise a JavaScript error during a run. Open the document before running the
script (or pass it before `--script` on the command line), and exit symbol,
clip or pattern editing first. These restrictions keep the document and
undo stack stable while commands run. Stop macro recording before running
a script or saved macro.

Read-only runs, unchanged setters and failures before an edit preserve the
existing undo/redo history and clean state. Editing runs still form one step,
including any JavaScript executed by a completion value's `toString` method.
Saving at the end of a run marks that state clean. Saving midway through a
run and then editing leaves it dirty: the saved intermediate state may not
correspond to an undo boundary.

## Examples

Recolour every selected object and export at 2×:

```js
backend.selectAll()
backend.fill = '#1D5B25'
backend.strokeWidth = 1.5
print(backend.exportImage('file://' + script.args[0], 'artboard', 0, 2, true))
```

A grid of circles:

```js
for (var r = 0; r < 5; r++)
  for (var c = 0; c < 8; c++)
    backend.addEllipse(40 + c * 60, 40 + r * 60, 40, 40)
backend.selectAll()
backend.groupSelection()
```
