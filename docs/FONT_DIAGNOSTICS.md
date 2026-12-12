# Font diagnostics

Open **Type → Document Fonts** or **Fonts…** in the Typography toolbar.
Families with missing fonts, missing glyphs or substitutions appear first.
Choose a family and use **Faces & glyphs** to inspect:

- Requested weight, italic setting and variable axes, alongside the resolved
  family, face name and physical or variable weight.
- Unavailable weights, synthesized italics, unsupported axes and values
  outside a variable face's supported range.
- Text fragments with missing glyphs, or characters supplied by another
  font. Each entry shows Unicode code points, the fallback face, occurrence
  count and affected artwork or definition names/IDs.

The scan includes mixed formatting, hidden/locked text, symbols, patterns,
clips, masks and all of a linked story, including overflow. Continuations do
not count the same story again. Saved styles contribute face references;
their stored sample strings are not treated as document text. During an
isolated definition edit, the current edit replaces that definition in the
report. Scanning changes neither artwork nor undo history.

**Replace family** shows a side-by-side preview and is one undo step. Replacement preserves weight, italics and axes, so inspect the new
diagnostics after replacing; another family may not support those settings.
Finish a definition edit before replacing throughout the document. **Refresh**
rescans after fonts are installed outside the app. Export validation uses the
same face and glyph checks. Try `examples/font-diagnostics.svg` or the
missing-family workflow in `examples/missing-fonts.svg`.

The resolved font's OpenType `OS/2` weight/style flags and `fvar` axis ranges
distinguish physical faces from a requested setting echoed by the font
matcher. Variable weights use the requested axis coordinate within that
face's range. [OpenType face metrics](https://learn.microsoft.com/en-us/typography/opentype/spec/os2)
and [variation axes](https://learn.microsoft.com/en-us/typography/opentype/spec/fvar)
define these fields.

Character coverage uses Qt shaping with the text's font, features and axes.
It checks Unicode grapheme clusters together, preserving surrogate pairs,
combining sequences, joiners and variation selectors. Missing glyph indices
and visible glyphs supplied by another physical font produce separate
reports. [QTextLayout glyph runs](https://doc.qt.io/qt-6/qtextlayout.html#glyphRuns)
and [QRawFont](https://doc.qt.io/qt-6/qrawfont.html) provide this information.
Whitespace and standalone formatting controls do not require visible glyphs.

Coverage does not certify word-level shaping, bidirectional layout,
ligatures, emoji sequence presentation or colour/bitmap font artwork. Check
those visually. The report shows at most 200 distinct fragments per family
and 12 locations per entry; totals still include the complete scan. Shaped
fragment results are reused within one scan, with a 4096-entry cache; reports
are recomputed to avoid stale results after editing or font changes.

The read-only scripting methods are `backend.documentFonts(true)` for family
summaries and `backend.documentFontDiagnostics(family)` for face/glyph details.
Omit `family` to scan the whole document. The report does not install or
relink font files, package fonts or check embedding rights.
