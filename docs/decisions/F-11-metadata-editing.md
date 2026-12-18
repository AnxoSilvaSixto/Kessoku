# F-11 Owner Decision Brief: Metadata Editing Surface

Status: **Open owner decision.** Engineering has not implemented tag editing.
The player currently reads a sparse subset (title, artist, album, track
number) through TagLib over a handle-bound stream and exposes no write path.

## Decision needed

1. Is metadata editing part of the first distributed release, or does the
   initial release stay read-only?
2. If editing is in scope, which fields are editable (title, artist, album,
   track number, disc number, album artist, genre, year, comment, multi-value
   fields, embedded artwork, ReplayGain tags)?
3. What is the editing surface: inline list editing, a track-properties
   dialog, bulk/album editing, or no in-app editor?
4. How are FLAC Vorbis comments and WAV ID3v2 chunks mapped so files edited
   here round-trip through MusicBrainz Picard and TagLib without losing
   unknown tags, multi-values, or artwork?
5. What happens when another process changes or locks a file, the disk fills
   up, or a save is interrupted?
6. Is tag editing allowed to rewrite the container file while the track is
   playing, or must playback stop first?

## Options

- **A — Read-only for the initial release (smallest scope).** Keep the
  documented read-only subset; no write risk to users' libraries. Revisit
  editing after packaging/release decisions. This matches the current v1
  scope in `CLAUDE.md`.
- **B — Limited properties editor.** Explicit field list, manual save, one
  file at a time. Requires agreement on field list and format mappings
  before implementation.
- **C — Picard-compatible tag editor.** Broad tag/artwork/multi-value editing.
  Largest data-preservation surface and test burden; not recommended without
  a concrete user requirement.

## Constraints for any approved implementation

- Tag writes must stay inside the single library root. Open/validate handles
  through `core::FileHandle::OpenContained`; never trust a path check followed
  by a reopen. Stage temporary files inside the same validated root and
  replace atomically only after verification.
- Preserve the encoded audio stream bytes bit-for-bit (hash or byte-compare
  audio frames/stream before and after). No resampling, DSP, or format
  conversion.
- Preserve metadata outside the edited fields, including unknown frames,
  multi-value fields, large artwork, and Picard conventions. Malformed tags
  must fail closed rather than be silently rewritten.
- Offline only: no network metadata lookup, telemetry, or auto-update.
- Failure paths need explicit tests: read-only/locked file, malformed tags,
  interrupted write, disk-full simulation, concurrent external modification,
  Unicode paths/tags, containment escape attempts, and ASan runs.
- Editing UX must satisfy the keyboard/accessibility work already applied to
  the player (tab order, accessible names, wide error messages).

## Evidence required before closing

A written owner decision naming the chosen option and field/mapping rules;
if editing is implemented, FLAC/WAV fixtures covering Picard and TagLib
round-trips, intact audio-stream verification, write-containment tests,
and clean build/test evidence on the release target.
