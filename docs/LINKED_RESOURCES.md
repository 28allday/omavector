# External files and linked resources

Open **File → Files & Linked Resources** to review the active document or choose
another live tab. A `!` on a tab marks an SVG that changed, disappeared or became
unreadable. The **Files · N to review** status button counts document and linked
image issues across all tabs.

## SVG changes

OmaVector monitors open SVG/SVGZ files without replacing local artwork. Content
fingerprints distinguish actual changes from a byte-identical rewrite or the
application's own save. File and directory watches handle atomic replacements,
deletions and recreation; a 2.5-second metadata poll provides a fallback.
**Check files now** rereads contents, including files whose metadata did not
change. Detection depends on the local filesystem delivering notifications or
observable metadata changes; this is not a filesystem transaction or remote sync.

Saving over an unreviewed disk version stops and opens the review dialog. A
failed save during Close or Quit cancels that operation and retains the tabs.

- **Compare disk copy** opens the reviewed disk contents as a separate untitled
  tab, preserving the original document's edits, undo and recovery. This is a
  second live canvas, not a visual diff or merge tool. Its images retain their
  original locations; saving the copy requires Save As.
- **Keep local** acknowledges the reviewed disk version. The next save may
  replace that version; another external edit requires a fresh review. It also
  permits recreating a deleted file, which remains marked missing until saved.
  The retained version is marked unsaved, including a formerly clean tab, so
  Close and crash recovery protect it until it is saved.
- **Reload from disk** requires an explicit confirmation that artwork and undo
  history will be replaced. The file must parse successfully and still match
  the reviewed fingerprint. Success keeps the tab identity and removes only
  its recovery copy. Failure leaves the artwork, history and recovery intact.

Recovery metadata records the original disk fingerprint so a recovered document
can detect subsequent external edits. A recovery file without a fingerprint
starts monitoring from the disk version present when recovered.

## Linked images

The browser groups linked image nodes by their resolved local path, including
hidden artwork and symbol, pattern and clip/mask definitions. It reports the
number of image nodes using each path, rather than the number of rendered symbol
instances. Embedded data images do not need a disk file and are omitted.

Statuses are **current**, **updated**, **missing**, **unreadable** and
**unsupported**. Remote URLs and fragment image references are listed as
unsupported; the browser does not download them. Files with invalid image data
are unreadable. Existing file URLs and percent-encoded local paths are resolved.

Linked images follow the latest disk contents. Detected changes invalidate image,
pattern and brush caches without changing SVG artwork or undo history. **Refresh**
validates the image and acknowledges its current contents. It does not retain a
previous pixel version; embed an image when its bytes should travel with the SVG.

**Relink** validates a replacement image, then changes every use of the selected
path in the current document as one undo step. Image geometry, transforms,
opacity and aspect settings stay intact. **Embed** stores the original image
bytes, including colour profiles, in every use as one undo step. Both actions
are disabled during definition editing or an active script/export queue. They
stop macro recording because resource edits cannot be replayed as macros.

Save As and SVG exports rebase local image paths for their destination folder.
The live document retains a stable image base so Undo and Redo after Save As
continue resolving the same files. Recovery and disk comparison tabs also
preserve their image locations. SVGZ saves retain gzip compression.

This browser covers editable image nodes, not font installation, arbitrary URLs
inside preserved foreign XML/CSS, library packaging or recursive dependencies
inside an externally linked SVG. **File → Package for sharing** copies the
editable SVG and supported linked images into a new portable folder. It does
not search folders automatically, collect recursive dependencies or write a
ZIP project.
