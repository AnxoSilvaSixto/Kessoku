# F-09 Owner Decision Brief: Format Subset Expansion

Status: **Open owner decision** for expanding the accepted subset. Current
behavior is implemented and documented: valid files outside the subset are
reported per-file in the scan Issues dialog with an explicit unsupported
reason; they are not silently treated as corrupt.

## Current accepted subset (implemented)

- Plain PCM RIFF/WAVE (`WAVE_FORMAT_PCM`, format tag 1) only; 8/16/24/32-bit;
  1–8 channels; nonzero sample rate; block alignment matching channels and
  bit depth; `fmt ` and `data` chunks inside the file bounds.
- Native FLAC with a valid STREAMINFO block; 8/16/24/32-bit; 1–8 channels; a
  known nonzero total sample count that fits the player's 32-bit frame range.
- Extension must be `.wav` or `.flac` (case-insensitive) and match content;
  missing/unknown extensions and malformed files are rejected explicitly.

## Decision A: `WAVE_FORMAT_EXTENSIBLE` PCM

Currently `WAVE_FORMAT_EXTENSIBLE` is rejected with
`UnsupportedReason::WavExtensibleFormat` and the reason text names
EXTENSIBLE.

The only supportable expansion is exact, conversion-free PCM: the extensible
`SubFormat` must be `KSDATAFORMAT_SUBTYPE_PCM`, with a valid-bits/channel-mask
layout and block alignment that map directly to a WASAPI exclusive-mode PCM
format. IEEE float, non-PCM subformats, and bit-depth conversion remain out
of scope (`/fp:fast` and bit-perfect PCM assumptions stay untouched).

If approved, engineering must add parser validation for the extensible fmt
fields (including valid bits, channel mask consistency, cbSize/subformat
GUID), exclusive-mode negotiation for those layouts, malformed/mutation
tests, and real-device playback checks. If declined, the current explicit
unsupported message and docs stay as-is.

## Decision B: Unknown-length FLAC (`totalSamples == 0`)

Currently rejected with `UnsupportedReason::FlacUnknownLength`.

Unknown-length FLAC has no declared duration, so the current duration display,
seek bar range, seek semantics, end-of-track detection, and 32-bit frame
indexing would need an explicit UX/product design (for example disabling
duration/seek or streaming until EOF). Decoding to an exclusive endpoint
without conversion is technically possible, but the player's state model and
seek bar assume a known `totalFrames`. Keeping it unsupported with a clear
reason is a valid product choice.

## Constraints for either approved expansion

- No resampling, DSP, volume processing, shared-mode fallback, DSD, or format
  conversion.
- Parsing and playback remain bound to the validated file handle.
- Unsupported files must still surface specific reasons in the scan report;
  corrupt files must remain distinguishable from valid-but-unsupported ones.
- Update `README.md`, `format_policy` tests, metadata tests, and player
  format/negotiation tests together, with fault/malformed coverage and ASan.

## Evidence required before closing

An owner decision per item; if approved, fixture and mutation tests,
exclusive-mode hardware playback verification, and updated user-facing
supported-format documentation.
