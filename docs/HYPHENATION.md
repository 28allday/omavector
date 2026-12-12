# Dictionary hyphenation

Area text uses libhyphen patterns selected by its `xml:lang` language.
Typography → Paragraph → Hyphenation offers the dictionaries available
at startup; the Character panel also accepts a language tag. Enabling
hyphenation on an untagged story sets `en-GB` in the same undo command.
Untagged hyphenated documents also use British English. The choice
does not depend on the computer's locale. A linked frame uses its head's
language, original story, and formatting.

British and American English patterns are bundled. Installed files named
`hyph_<language>.dic` are discovered in the XDG data directories under
`omavector/hyphen`, `hyphen`, and `myspell/dicts`, plus the usual system
directories `/usr/share/hyphen`, `/usr/share/myspell/dicts` and
`/usr/share/myspell`. User locations take precedence, then system files,
then bundled patterns. For example, a user dictionary can live at
`~/.local/share/omavector/hyphen/hyph_fr_FR.dic`. Restart after adding or
changing dictionaries. OmaVector does not install or download dictionaries.

Tags are case-insensitive and accept hyphens or underscores. Exact tags
win; extensions fall back to an installed parent tag. Bare `en` means
`en-GB`. Other bare languages select their locale's default region if
available, then the first installed region in sorted order. Explicit
regional tags do not silently switch to a different region. The panel
shows the dictionary actually selected. Missing, unreadable or unsupported
dictionaries leave words unchanged; emergency wrapping for overlong words
still applies.

Patterns are loaded once and word results have a bounded cache. UTF-8 and
single-byte dictionary encodings supported by the Qt build are accepted.
Lowercasing uses the requested language; NFC normalization and a grapheme
boundary map preserve indices in the original UTF-16 story. No break can
split a combining sequence. Words containing manual U+00AD soft hyphens
retain their author's breaks and receive no automatic ones. Manual soft
hyphens also work when automatic hyphenation is disabled.

Only spelling-preserving breaks are supported. Nonstandard rules that
replace letters at a break (for example historical German `Schiffahrt` →
`Schiff-fahrt`) are skipped, which avoids displaying misspelled words.
Dictionaries are
language resources, not a spellchecker, and do not guarantee every word.

## SVG and editing

Layout tracks original character indices separately from inserted soft
hyphens. Mixed formatting and Touch Type continue to refer to the source
characters; continuation frames reuse breaks calculated for whole words.

Area text stores an `omavector:story` attribute: base64 of UTF-8 JSON with
`version: 1`, `text` and `runs` (`start`, `length`, `props`). This is the
editable source, including exact whitespace, author soft hyphens, mixed
formatting and overflow. Standard positioned `<tspan>` elements contain
only the frame's visible lines, with ordinary hyphens where a line breaks.
Area-text fallbacks are regenerated after text or layout edits, including
edits to a linked head or a preceding frame. Unedited imported text retains
its original XML, including unknown tspan attributes.

Other SVG editors display the positioned fallback. If another editor
changes that fallback without updating/removing `omavector:story`, OmaVector
will continue to use the stored source. Outline text for a final visual
handoff when editability is not needed. Dictionary versions and fonts on a
different machine can change live wrapping; the saved fallback itself does
not require a dictionary in other SVG viewers.

## Dependencies and provenance

The app dynamically links the system `libhyphen`; the Arch package declares
`hyphen` as a dependency. No library source or library binary is vendored.
Upstream offers GPL, LGPL and MPL licensing alternatives; OmaVector uses it
under the LGPL-2.1-or-later option.
See the [upstream library](https://github.com/hunspell/hyphen) and its
[licence notices](https://github.com/hunspell/hyphen/blob/master/README).

English dictionary provenance, exact hashes, and the complete upstream
notices are in `assets/hyphen/`. The Arch package installs both notices in
`/usr/share/licenses/omavector/`.
