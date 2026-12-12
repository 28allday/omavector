# Tab stops

Select point or area text, then open Typography → Paragraph → Tabs.
Tabs in the inline editor move to the next stop after the current pen.
Without a custom stop there, the next four-em grid position is used.
Positions are in document pixels from the line's left edge, after indents.

## Ruler and fields

- Click an empty ruler position to add a left-aligned stop.
- Drag a marker to move it. Drag outside the ruler to remove it.
- Escape cancels a drag. A gesture changes the document only on release,
  with one undo entry; Undo/Redo work while the ruler has keyboard focus.
- Click a marker, then use Left/Right for 1 px changes, Shift+Left/Right
  for 10 px, or Delete/Backspace to remove it.
- The fields below set exact position, left/centre/right/decimal alignment,
  and an optional leader. Decimal alignment recognises a point or comma.
  Moving onto another stop replaces it; stops stay ordered.

The ruler scales to the selected frame's usable width and existing stops.
For point text its initial range is 400 px. Dragging holds that scale fixed.
A changed selection, paragraph, or undo cancels any unfinished gesture.

## Story defaults and paragraph overrides

**Story defaults** sets the stops for all paragraphs that inherit them.
Choose **Paragraph** and pick a numbered excerpt to edit one paragraph.
In paragraph mode, moving the inline caret follows its paragraph. Switching
into paragraph mode uses the current caret location.

The first edit copies the effective stops into that paragraph. Subsequent
changes to story defaults leave it alone. **Use defaults** removes the
override. **Clear** keeps an explicit empty override, so that paragraph
uses the four-em grid independently of the story's custom stops.

Splitting a paragraph copies its settings. Joining paragraphs keeps the
first paragraph's settings. Deleting a complete paragraph preserves the
surviving paragraph's settings. Undo restores both story and overrides.
Edits in several paragraphs that retain the paragraph count keep their
settings in order.
Linked frames use the head's paragraphs and stops, even when a frame starts
mid-paragraph. Linking preserves absorbed paragraphs' effective stops and
runs; unlinking the head transfers its story settings to the next frame.

## SVG representation

`omavector:tabs` holds story defaults as semicolon-separated
`position alignment leaderHex` values (`-` means no leader). The
base64 JSON `omavector:story` source also stores `paragraphTabs`:

```json
{"version":1,"text":"Tea\t3.50\nCake\t4.00","runs":[],
 "paragraphTabs":[{"start":9,"stops":["200 decimal 2e"]}]}
```

`start` is a UTF-16 index at the beginning of a source paragraph. An absent
entry inherits defaults; an entry with `stops: []` explicitly uses the grid.
Invalid paragraph boundaries are ignored on import. Files without
this field use their story-wide stops.

Tabbed point text uses the same exact source metadata as area text. The
visible SVG contains positioned text segments and leaders, with ordinary
formatting tspans, so other SVG viewers display them without understanding
the editor metadata. Generated leaders never become source characters.
Unedited imported tspans keep their original XML.

`examples/tab-stops.svg` demonstrates a shared decimal column, a right-aligned
paragraph override, and a paragraph with an independent left-aligned stop.
