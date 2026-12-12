---
name: omavector
description: >
  Create, inspect, edit and export vector artwork through OmaVector's headless
  CLI. Use for drawing illustrations, editing SVG/SVGZ documents, adjusting
  paths, shapes, text, colours, layers or artboards, and exporting artwork to
  images or PDF with OmaVector. Also supports explicitly targeted open desktop
  documents. Not for developing the app's source code.
---

# Using OmaVector

Run `omavector` from the terminal; document commands need no window or display.
They return JSON on stdout and diagnostics on stderr. Read `ok`, `result`,
`error` and export warnings. Exit codes: 0 success, 1 operation failure,
2 invalid request, 3 file/connection failure, 4 busy/conflict, 5 timeout.

## Create, edit, check, export

```sh
omavector new --width 800 --height 600 --output drawing.svg
omavector ops --name addRect
omavector apply drawing.svg --ops - <<'JSON'
[
  {"op":"call","name":"addRect","args":[20,20,240,120,12],"as":"box"},
  {"op":"set","name":"fill","value":"#287da8"},
  {"op":"call","name":"addText","args":[30,180,"Made with OmaVector"]},
  {"op":"patch","node":{"$ref":"box"},"changes":{"name":"Background"}}
]
JSON
omavector inspect drawing.svg
omavector validate drawing.svg
omavector export drawing.svg --output drawing.png
```

Use `ops` for the typed command/property catalogue and `ops --name NAME` for
specific overloads. Look up argument types and returned values; do not guess
method names or enum values. Geometry uses pixels; document units control the
displayed measurement unit.

For existing artwork, inspect first. IDs are generated: use returned IDs,
`as`/`$ref` within a batch, or IDs from `inspect`; names are not IDs.
`inspect FILE --node ID` includes precise geometry and an SVG fragment.
Page large documents with `--offset`/`--limit` and the returned `nextOffset`.

Style properties act on the current selection. A newly added shape is selected.
For existing objects, put `call selectIds` with `args:[["ID"]]` before `set` in
the **same batch or persistent session**; selection does not survive separate
file commands. Use `get FILE PROPERTY` for document properties, and batch
selection plus `get` for selection properties. For text size the property is
`selectionFontSize`. `patch` edits a specific node's geometry/name/text without
canvas gestures; read the reference before constructing path/handle data.

## Saving and verification

- File edits (`call`, `set`, `patch`, `apply`, `script`) save changed SVG/SVGZ in
  place. Use `--output COPY.svg` for a separate editable result. Imported PDF,
  AI, EPS and other supported input formats need explicit SVG/SVGZ output.
- Batches run in order. A failed batch does not automatically save, but earlier
  steps remain in a persistent/live session; explicit save/export operations
  can already have written files. Inspect before retrying partial work.
- `ok:true` can mean a valid no-op, such as an empty selection. Check returned
  IDs, values and inspected geometry to confirm the intended edit.
- Export preserves the source. Formats: png, jpg, webp, tif, svg, svgz, pdf, ai,
  eps, dxf, psd, ora. Check returned `files` and `warnings`; multiple artboards
  or slices can produce more than one file. Inspect a rendered export when
  appearance matters.

## Sessions and open desktop documents

For long work, `omavector serve [FILE]` accepts newline-delimited JSON requests.
Read one response before sending the next. Selection, clipboard and undo persist;
**save explicitly** before quitting. See [the CLI reference](references/cli.md)
for request shapes, document switching, undo/redo, exact path patches, export
jobs, scripts and resource limits.

When asked to edit an open desktop document, use `omavector live documents`,
then pass its exact ID with `--document ID`. Live edits never save implicitly.
Use the returned revision with `--if-revision` to reject stale edits. `BUSY`
means execution was refused and can be retried after the edit finishes.
`UNCONFIRMED` means execution may have happened: inspect before retrying.
File and session commands work without a running desktop.

## Availability

`omavector skill` reports this skill's location and agent registrations.
`omavector skill --link` registers the bundled copy for the current user's
agents; start a new agent task or restart the agent to discover it. App upgrades
update the linked skill. Existing custom skills are preserved; explicit
`--link --force` backs them up before replacement and reports the backup paths.
