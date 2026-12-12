# OmaVector CLI for agents

OmaVector has a structured, window-free CLI, a persistent JSON-lines session and
an explicitly targeted connection to an open desktop. All use the same document
engine and undo commands. No pointer automation or JavaScript is required.

## Agent skill installation

The package includes `usr/share/omavector/skills/omavector/SKILL.md` and its
self-contained CLI reference. Register it once for each user:

```sh
omavector skill                 # report paths and current registrations; no writes
omavector skill --link          # register for this user's agents
omavector skill --link --force  # back up conflicting skills, then register
```

`bin/install` registers after a successful Arch package installation as the
invoking user. Direct pacman installations print the per-user command; package
hooks run as root and do not change anyone's home directory. Run the command
once for each user who runs agents. Restart the agent or start a new task to
discover the new skill.

Links go in `~/.agents/skills` and `~/.claude/skills`, plus existing Codex
(`CODEX_HOME` or `~/.codex`), Pi and Hermes installations and Hermes profiles.
Existing files, directories and different symlinks are preserved by default.
`--force` requires `--link` and moves conflicts into unique folders under
`$XDG_DATA_HOME/omavector/skill-backups` (default `~/.local/share/omavector`),
outside agent discovery directories. JSON `result.places` reports links,
conflicts and backup paths. Registration can partly succeed; a failed response
identifies the locations needing attention. A repeated successful link is a
no-op. App upgrades update the skill through its links; user-local bundles use
the stable `current` path. Relocated packages carry their own skill and reference.

## Quick start

```sh
omavector ops                         # discover typed commands and properties
omavector ops --name addRect          # all supported argument counts
omavector new --width 800 --height 600 --output drawing.svg
omavector new --preset A4 --output page.svg   # 210 × 297 mm, rulers in mm
omavector call drawing.svg addRect --args '[20,20,240,120,12]'
omavector inspect drawing.svg
omavector export drawing.svg --output drawing.png
omavector validate drawing.svg
```

`new`, `set`, `call`, `patch`, `apply` and `script` save changed artwork to the
input SVG/SVGZ, or to `--output FILE.svg`. `save INPUT --output OUTPUT.svgz`
converts or copies an editable document. Imported PDF, AI, EPS, DXF, pictures
(PNG, JPEG, WebP, TIFF, GIF, BMP) and layered PSD/OpenRaster inputs open as an
untitled document and need an explicit SVG/SVGZ output to retain edits; the
source file is never written. A picture becomes one artboard of its pixel size
with the picture embedded on a layer named after the file; a PSD or OpenRaster
file keeps one image per layer. `inspect` reports the conversion in
`importReport`. Exporting never changes
the input. A failed operation does **not** automatically save partial edits.
Commands with their own explicit file effects (save, export, library operations)
can still have published those effects before a later step fails.

`new` takes a size with `--width`/`--height`, a named size with `--preset`, or
both (the width and height then override the preset). `--unit px|pt|pc|mm|cm|in`
is the unit of `--width`/`--height` and of the new document's rulers, so
`--unit mm --width 210 --height 297` is an A4 page. A preset brings its own unit
when `--unit` is not given. The presets are the sizes the New Document dialog
offers: `a4`, `a4-landscape`, `a3`, `a3-landscape`, `a5`, `letter`, `legal`,
`tabloid`, `full-hd`, `square-1080`, `instagram-story` and `icon-512` (case,
spaces and underscores do not matter). An unknown preset is an invalid request
(exit 2).

Every structured command prints one versioned JSON response. Qt diagnostics use
stderr. `cli` before the verb explicitly selects structured mode. A lowercase
word that is not an existing file and not a command, such as a mistyped verb,
is answered with an `INVALID_ARGUMENTS` error (exit 2) instead of opening a
window. To open a GUI file whose name is a CLI verb or such a word, pass its
absolute path or `./name`. `omavector VERB --help` shows that verb's usage and
options; `omavector --help` lists every verb and also documents the
`--script`, `-e` and `--commands` script interface.

## Responses and errors

A response contains `version:1`, `ok`, `exitCode` and `result`, or
`error:{code,message}`. Document responses also carry `documentId`, `revision`,
`dirty`, `changed` and `status`. The caller's JSON `id` is echoed. `changed`
means the active document or undo index changed; a selection or preference change
can instead change the revision. Inspect the relevant result/property when a
command's effect matters. Valid void setters/commands can be no-ops (unchanged
value, empty selection); `ok` does not promise artwork changed. Boolean mutation
failures and emitted worker errors are failures; a query returning false is valid.
Commands refuse arguments they cannot honour rather than doing something else:
an unknown `transformSelection` kind, an `applyGradient` kind other than
`linear`/`radial`, an unknown `imageFit`, moving a layer into a group (a layer
moved into another layer becomes its sublayer; `addSublayer` makes one inside
the current layer), or an eyedropper sample with nothing but its source selected fail with
`COMMAND_FAILED` and the reason as the message.

Exit codes: 0 success, 1 operation failure, 2 invalid request/argument, 3 file or
connection failure, 4 busy/conflict, 5 timeout. A persistent session returns an
error response for a failed request and continues. It exits successfully after a
successful `quit`, or clean EOF. EOF with dirty documents exits 4 with an error;
clients must save before closing their pipe. Explicit `quit` refuses unsaved
work unless `discard:true` is supplied.

`ifRevision` (or `--if-revision TOKEN`) rejects an edit if the document changed
since inspection. A lost live connection produces `UNCONFIRMED`: an operation
may already have completed. Inspect before retrying a mutation. `BUSY` means the
request was refused before execution and can be retried after the edit finishes.
`CANCELLED` means a live request was stopped by Escape in the desktop or by its
client disconnecting; changes completed before that can be undone. `NO_RUNTIME_DIR`
means there is no usable `XDG_RUNTIME_DIR`, so no desktop can be reached.
`NO_DESKTOP` names the endpoint path it tried. Unix socket paths are limited to
107 bytes, so a very long `XDG_RUNTIME_DIR` prevents the desktop from creating
its endpoint; the message says so when the path is too long, and the desktop's
log names the path and the reason.
Revisions are session tokens, not persistent file identities.

## Persistent sessions

Run `omavector serve [FILE]` and write one JSON object per line to stdin. Read
exactly one response before sending the next request. The process owns documents,
selection, undo/redo, isolation state and an in-process clipboard until it exits.
Save work explicitly. Requests use paths relative to the server's launch directory
unless `cwd` is supplied. One-shot commands set `cwd` to the caller's directory.
Use absolute paths in generic `call` arguments whose declared type is QString;
QUrl arguments and structured open/save/export paths resolve through `cwd`.

```json
{"id":1,"op":"new","width":800,"height":600}
{"id":2,"op":"call","name":"addRect","args":[20,20,240,120,12]}
{"id":3,"op":"set","name":"fill","value":"#287da8"}
{"id":4,"op":"undo"}
{"id":5,"op":"redo"}
{"id":6,"op":"save","path":"drawing.svg"}
{"id":7,"op":"quit"}
```

The remaining document operations are `open` with `path`, `documents`,
`activate` with `document`, `close` with optional `document` and `discard`,
`inspect`, `validate` and `export`. New/Open/Undo/Redo and entering/exiting
symbol, pattern or clip isolation are available between structured requests.
`request --json '{...}'` or `request --request-file FILE_OR_-` executes one
request against a temporary backend. Use `apply` inside it for a whole workflow.

## Batches and object inspection

```json
[
  {"op":"call","name":"addRect","args":[20,20,240,120,12],"as":"box"},
  {"op":"set","name":"fill","value":"#287da8"},
  {"op":"call","name":"addText","args":[30,180,"Made with OmaVector CLI"]},
  {"op":"patch","node":{"$ref":"box"},"changes":{"name":"Background"}}
]
```

Save this as `operations.json`, then use
`omavector apply drawing.svg --ops operations.json`. `--ops -` reads stdin.
`as` names a result; a sole `{"$ref":"name"}` object anywhere in a later step
substitutes that result. An `apply` request has an `operations` array. Results
contain `completed`, per-step `results` and `variables`. On failure, they identify
`failedOperation`, `completed` and `partial`. Completed steps remain undoable in
persistent/live sessions; batches are sequential, not all-or-nothing transactions.
Nested apply/quit is rejected. Batches accept up to 100,000 operations, with no
JavaScript call limit. Split larger work across requests.

`inspect` returns document metadata, artboards, selection, history, import
warnings and a flat node listing with parent/child IDs. Use `offset`/`limit`
(default 200, maximum 5,000) and `nextOffset` to page. `node:ID` adds exact geometry
and an SVG fragment with definitions; `svg:true` includes the complete document.
Properties such as fonts, layers, symbols, swatches, grid, appearance, effect,
text, export queue and preferences are discoverable with `ops` and readable with
`get`. Selection-specific properties use `call selectIds` first.

`patch` accepts `node` plus `changes`. Supported fields are `rect` (x/y/width/height),
`transform` ([a,b,c,d,tx,ty]), `path`, `p1`/`p2` ({x,y}), `rx`/`ry`, `text`, `name`,
`visible`, `locked`, `href` and `aspect`. Geometry must match the object type;
unlock an object before changing it. Path data is an array of
`{closed:bool,anchors:[[x,y,inX,inY,outX,outY,type],...]}`; use inspected data to
preserve handle types. This supports anchor/handle editing without canvas gestures.
The whole patch validates before creating its undo step. Use typed `call`/`set`
operations for styles, rich text, effects, definitions and higher-level editing.

JSON numbers must be finite; integers must be integral and in range. Points and
rectangles use named fields, colours use Qt names, `#RRGGBB` or `#AARRGGBB`,
lists are arrays and maps are
objects. The catalogue reports each overload, argument name/type and return type.
It marks internal desktop teardown/preview callbacks unavailable and explains the
replacement. They are not artwork features. `pathfinder`, `simplifyPath` and
`vectorizeImage` run through supervised native workers and return a completion
record rather than a synchronous return value.

## Export and scripts

`export --output drawing.png [--job settings.json]` waits for publication and
returns exact `files` plus preflight `warnings`. Supported format keys are png,
jpg, webp, tif, svg, svgz, pdf, ai, eps, dxf, psd and ora. Use the matching extension
(jpg/tif, not jpeg/tiff). Normal single-output names cannot contain template
braces. For multiple artboards, slices or filename tokens, use a JSON export
request with `job.folder` and `job.pattern`; see `call defaultExportJob` and
`call exportTokens`. Targeting multiple artboards/slices can produce multiple
files even when a base `--output` is given. Existing format fidelity limits and
export resource budgets still apply; inspect warnings.

`validate` checks an export job without writing anything. `result.errors` lists
what would make that export fail: a destination folder that cannot be created
(its nearest existing parent is not a writable folder) or a raster, PSD or
OpenRaster output over the 64-megapixel budget or its per-side limit (32768
pixels, 30000 for layered files). With errors the response fails with
`EXPORT_INVALID` (exit 1) and still carries `result`; `result.warnings` holds
the rest, such as fidelity notes and a folder that will be created.

`script FILE --source SCRIPT.js --timeout 300 --max-calls 1000000` is an
optional JavaScript escape hatch. Structured document operations do not have
JavaScript's New/Open/Undo/Redo restrictions or the 10-second/10,000-call
default of `--script`. Scripts run this way default to 300 seconds/1,000,000 calls.
`timeoutMs` applies to workers/scripts (default 300,000; maximum 86,400,000).
A script stopped by its time limit fails with `TIMEOUT` (exit 5); an error
inside the script is `SCRIPT_FAILED` (exit 1).
Synchronous editing commands are not preempted midway through a document change.
Atomic file saves are allowed to finish before returning a definite result.
Requests are capped at 16 MiB, accumulated batch results at 32 MiB and responses at 64 MiB; use pagination and files
for larger data. The app's import/export worker limits still protect resources.

## Controlling a running desktop

```sh
omavector live documents
omavector live inspect --document DOCUMENT_ID
omavector live call addRect --document DOCUMENT_ID --args '[20,20,100,80]'
omavector live undo --document DOCUMENT_ID
omavector live save --document DOCUMENT_ID --output drawing.svg
omavector live export --document DOCUMENT_ID --output drawing.png
```

IDs come from `live documents`, including the owning `window`. `live new` and
`live open FILE` accept `--window WINDOW_ID`. Live commands require an explicit
target and never implicitly save. Selecting a document activates its tab without
raising the window. The endpoint is a same-user Unix socket tied to the XDG data
profile, available only while the desktop owns its session lock. No
network listener or unauthenticated remote shell is created. CLI jobs can run
over SSH as that user with the matching XDG profile/runtime environment.

While handling a live request the app disables user input in its owned windows,
restores it afterwards and refuses overlapping commands, active gestures and
modal operations. It waits for import/export/native/save workers before replying.
Pressing Escape in the desktop cancels the request, and so does the client
disconnecting; a save or export already publishing its files still completes.
The CLI can still edit files and run sessions without any desktop running.
