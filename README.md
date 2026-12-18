# Kessoku

A minimal, native Windows 11 music player. Browse, play, pause, and seek FLAC
and WAV files from one user-selected library folder, played back bit-perfectly
through WASAPI Exclusive Mode. Nothing else, on purpose.

## Supported formats

The accepted subset is deliberately exact: playback never resamples, converts
bit depth, applies DSP, or falls back to shared mode.

- **WAV:** RIFF/WAVE with plain PCM (`WAVE_FORMAT_PCM`, format tag 1) only,
  8/16/24/32-bit, 1–8 channels, a nonzero sample rate, block alignment
  matching the channel count and bit depth, and `fmt `/`data` chunks within
  file bounds. `WAVE_FORMAT_EXTENSIBLE` and non-PCM encodings (such as IEEE
  float or A-law) are rejected as unsupported.
- **FLAC:** native FLAC with a valid STREAMINFO block, 8/16/24/32-bit, 1–8
  channels, and a known nonzero total sample count within the player's frame
  range. Unknown-length FLAC (`totalSamples == 0`) is rejected as unsupported.
- The file extension must be `.wav` or `.flac` (case-insensitive) and match
  the content; missing or unknown extensions are rejected rather than guessed.
- Malformed files and valid-but-unsupported files are omitted from the track
  list and listed in **Issues...** with a per-file reason, so a partial library
  is visible instead of silently dropping tracks.

See `docs/decisions/F-09-format-expansion.md` for the open owner decision on
whether to expand this subset.

## Library folder admission

Only an ordinary local drive-letter folder (`C:\...`) is accepted as the
library root. UNC shares, extended-length/device namespace spellings
(`\\?\...`, `\\.\...`, `\??\...`), alternate-data-stream paths, mapped network
drives, and unsupported drive types are rejected before the folder is opened.
The post-open handle check remains authoritative for what is actually read.

## Downloads

No packaged builds are published yet. The installer/distribution format is
still undecided, so build from source with the steps below. This section will
be updated when binaries are available.

## Requirements

- Windows 11 (x64)
- Visual Studio 2026 with the C++ desktop workload
- CMake 3.31 or newer
- vcpkg, with `VCPKG_ROOT` pointing at the checkout
- Windows SDK 10.0.26100 or newer

Optional developer tooling: LLVM 23 (`clangd`, `clang-tidy`, `clang-format`)
and Ninja. The Visual Studio preset remains the build of record; the Ninja
preset exists only to emit `compile_commands.json` for clangd.

## Build

```powershell
cmake --preset default
cmake --build --preset default
ctest --preset default
```

The executable lands in `build\Debug\Kessoku.exe`. Run it from
`build\Debug` so the vcpkg-deployed DLLs resolve.

The executable embeds `src\Kessoku.manifest` (PerMonitorV2 DPI awareness,
Common Controls v6, Windows 10/11 `supportedOS`, and `asInvoker`) through the
linker manifest tool. The window scales fonts and layout on `WM_DPICHANGED`,
supports keyboard navigation with `WS_TABSTOP`/`IsDialogMessageW`, and shows
UTF-8-derived error messages through wide Win32 dialogs.

Release and RelWithDebInfo builds are tuned for this machine's Zen 3 CPU:
MSVC uses `/O2 /Ob3 /Oi /Ot /GF /Gy /Gw /Zc:inline /arch:AVX2 /fp:fast`,
with `/GL` + `/LTCG /OPT:REF /OPT:ICF` whole-program optimization and a
non-incremental linker. The resulting binaries require an AVX2-capable CPU;
they are not portable to older x64 hardware. Release builds check for AVX2
and OS AVX-state support at startup and exit with an error dialog instead of
faulting when either is missing. Release builds can additionally consume a
local profile-guided optimization database (see below).

The app-side `/arch:AVX2` and `/fp:fast` flags live in `CMakeLists.txt`. A
build for a different CPU must change those flags as well as use a matching
vcpkg triplet; the project-local triplet mirrors the app flags for the
dependencies.

`player_tests` opens the default output device in WASAPI Exclusive Mode. Run
one audio test suite at a time: parallel `ctest` invocations contend for the
same endpoint, and the later run reports device-unavailable SKIPs instead of
exercising playback.

### Tests and benchmarks

`ctest` runs eight executables: `library_root_tests`, `utf8_tests`,
`scanner_tests`, `metadata_tests`, `player_tests`, `transport_position_tests`,
`format_tests`, and `performance_tests`.

Environment-dependent tests report `SKIP:` and exit with code 77, which CTest
shows as `Skipped` rather than a pass. Skips cover exclusive-mode audio tests
when no compatible endpoint is available and symlink/junction containment
tests when Developer Mode or elevation is unavailable. Fault-injection seams
deterministically drive seek/read failures, finish-stop failure, and device
loss once an endpoint is acquired, instead of unplugging hardware or waiting
for a real fault; they do not replace the real exclusive-mode playback and
symlink containment tests, which require a capable host for a fully executed
run.

`format_tests` feeds malformed, truncated, and deterministically mutated
WAV/FLAC/metadata inputs through the parsers and checks that content/extension
mismatches fail cleanly instead of reporting empty metadata. Mutation sweeps
assert an outcome class for every case (accepted with a self-consistent
format, or rejected with a non-empty error) across a widened byte/offset
window, rather than only checking that nothing crashed. The suite also covers
boundary conditions such as case-sensitive RIFF chunk IDs, zero-size chunks,
the exact 1 MB `fmt` allocation cap, and FLAC STREAMINFO sample-rate limits.

`player_tests` includes device-free rejection checks for malformed input,
unsupported bit depths and channel layouts, unknown FLAC sample counts, and
WAV files with no data chunk, so those cases fail before touching audio
hardware.

`performance_tests` times library and decode workloads: scanning 2,000 files,
scanning a mixed 2,000-file library that contains 500 audio tracks,
scan-plus-metadata startup for a 500-track artist/album tree with RIFF INFO
tags and non-audio sidecars, 2,000 containment checks, 100 WAV and FLAC
metadata reads, opening and decoding a 10-second FLAC, rejecting 200 malformed
WAV files, and hot helper loops for transport conversions, time formatting,
and UTF-8 path round-trips. Budgeted scenarios are warmed up, measured three
times, and held to the 400 ms Doherty Threshold in Release. Debug runs the
same workload unoptimized, so it enforces a 600 ms canary instead; its median
at 1,000 tracks is about 0.40 seconds, and a 400 ms gate there failed on
scheduling noise rather than on a regression. AddressSanitizer builds execute
the same workloads but do not enforce wall-clock budgets, because sanitizer
instrumentation changes timing rather than application behavior. Measurements
are warm-cache and cover the scan/parse path, not UI row painting or
audio-device initialization.

The same startup path is also budgeted over 1,000 tagged tracks, the declared
lower bound of the expected library scale. On the development machine it is
roughly 0.25 seconds in Release and 0.40 seconds in Debug, so the Release
target holds at both 500 and 1,000 tracks. The 10,000-track upper bound of the
declared scale is measured without a budget: about 2.4 seconds in Release and
3.9 seconds in Debug, which is the number that matters if indexing ever needs
to be revisited.

The repository has no CI configuration. Every build, test, and timing result
in this README is a local run on the development machine, not a CI artifact.

### Strict release gate

`scripts\release-gate.ps1` is the local release gate for a capable reference
machine. It requires a clean git working tree, `VCPKG_ROOT`, an interactive
desktop, Developer Mode or elevation (for symlink/junction tests), and an
exclusive-mode-capable audio endpoint with no competing audio apps or test
suites. It deletes and recreates `build-gate\`, configures and builds Debug,
Release, and ASan configurations from scratch, runs all eight suites with
`KESSOKU_STRICT_TESTS=ON` so any `SKIP:` line fails, checks the embedded
manifest, and smoke-tests the app window (launches, closes the startup folder
picker as a normal cancel, requires exit code 0). Commit, host, toolchain,
build/test logs, and smoke result are saved to
`build-gate\release-gate-report.txt`.

The gate does not run or claim PGO; use `scripts\pgo.ps1` separately when PGO
evidence is required. It scans the built executable and deployed DLLs for any
`pgort140.dll` reference so a normal Release artifact cannot silently depend
on the PGO runtime. A release claim is not verified until a gate run on a
capable machine passes with zero skips.

Manual reference-host checks that are not automated by the gate:

- Map a test network share to a drive letter and try to select it (or a UNC
  path) as the library root: the app must show a specific rejection without
  opening the share, confirmed with Resource Monitor or Process Monitor showing
  no SMB traffic from `Kessoku.exe`.
- Move the window across 100%, 150%, and 200% DPI monitors and resize it; check
  that fonts, layout, and list columns scale without clipping.
- Complete the full pick-folder/play/seek/keyboard navigation flow with only
  the keyboard, and inspect control names/status text with Narrator or
  Accessibility Insights.
- Run real exclusive-mode WAV and FLAC playback, including pause/seek and
  device-loss recovery, on the target audio endpoint.

### Presets

| Preset | Purpose |
|---|---|
| `default` | Visual Studio 2026, Debug, native x64-windows dependencies |
| `release` | Build/test the Release configuration of the default preset |
| `asan` | Debug build with MSVC AddressSanitizer |
| `compile-commands` | Ninja build that emits `build/ninja/compile_commands.json` |
| `pgo-generate` | Instrumented Release build for PGO training (`/GENPROFILE`) |
| `pgo-use` | Profile-optimized Release build (`/USEPROFILE`) |

The `default` and `compile-commands` presets use the project-local
`triplets\x64-windows-native.cmake` vcpkg triplet, which builds Release
dependencies with the same `/arch:AVX2` and `/fp:fast` tuning as the app. That
triplet and the app flags are specific to this machine's CPU; a different CPU
needs both a matching triplet and a change to the app-side `/arch:AVX2` and
`/fp:fast` flags in `CMakeLists.txt` (or the stock `x64-windows` triplet plus
those flag changes). `/fp:fast` therefore covers libFLAC, TagLib, zlib and
libogg as well as first-party code; the Release bit-exact FLAC decode test is
the check that those optimized dependency builds still produce identical PCM.

### Profile-guided optimization

Release builds can be trained on this machine's real scan/playback workload.
The workflow is opt-in and local to this machine:

```powershell
scripts\pgo.ps1
```

The script builds `build-pgo` with `/LTCG /GENPROFILE`, generates a small
FLAC/WAV training library under `build-pgo\training`, drives the real UI
(folder pick, scan, play, pause, resume, seek, natural end-of-stream) for both
codecs, merges the generated `.pgc` files into the matching profile databases,
and relinks with `/LTCG /USEPROFILE`: first each vcpkg dependency DLL in its
build tree, then the app. It finishes with the Release CTest suite and a smoke
test of the optimized binary. Use `-SkipTests` or `-SkipSmokeTest` to run only
part of the workflow.

The `pgo-generate`/`pgo-use` presets use the separate
`triplets\x64-windows-native-pgo.cmake` triplet, which adds `/GENPROFILE` to
the same Zen 3 flags as the normal native triplet. Training exercises
`FLAC.dll` (FLAC decode) and `tag.dll` (metadata); `z.dll` is loaded by
TagLib and records whatever counters its scan path touches. Every dependency
DLL is then relinked with `/USEPROFILE`, including untrained ones, which keeps
the PGO runtime out of the deployed binaries. The script verifies with
`dumpbin` that neither `Kessoku.exe` nor any deployed DLL imports
`pgort140.dll`, then removes the runtime from the build tree.

PGO needs an interactive desktop: the script controls the folder picker and
transport controls, so leave the mouse and keyboard alone while it runs, and
make sure no other audio test suite is using the endpoint. Each run deletes
`build-pgo` and the `x64-windows-native-pgo` vcpkg build trees and clears the
binary cache for the run, so instrumented packages are always rebuilt from
source and stale counters cannot be reused. Profiles and training media stay
under `build-pgo\` and are not committed. Re-run the script after meaningful
code or dependency changes.

`scripts\setup-ninja-env.bat` initializes the MSVC environment, configures the
Ninja preset, builds it, and leaves `compile_commands.json` ready for clangd.

### Static analysis

`clang-tidy` is advisory, not a build gate. Generate the Ninja compile
database once, then analyze individual translation units:

```powershell
scripts\setup-ninja-env.bat
clang-tidy -p build\ninja src\main.cpp
```

Add LLVM's `bin` directory to `PATH` if `clang-tidy` is not found. `.clang-tidy`
enables the analyzer plus the bugprone, modernize, performance, and readability
families; checks that conflict with Win32 APIs or established project style are
disabled so real findings stay visible. Prefer analyzing changed files over the
whole tree.

## Layout

```
src/core                  Result/Error types, handle-bound library-root containment, UTF-8 helpers
src/audio                 WASAPI Exclusive playback, FLAC and WAV decoding
src/library               Library scanning and tag reading
src/main.cpp              Win32 + WTL window and transport controls
src/transport_position.h  Integer frame/bar/time mapping shared with the UI tests
tests/                    CTest executables (no external framework)
tests/shared/             Shared test helpers and temporary-directory utilities
scripts/                  Environment setup, release gate, and PGO automation
docs/decisions/           Open owner decision briefs (format expansion, tagging, packaging)
triplets/                 Project-local vcpkg triplets
tools/vcpkg-query/        Offline vcpkg registry query helper
.opencode/                Agent skills and project configuration (opencode.json)
```

## Invariants

- Offline at runtime: no network calls, telemetry, accounts, or update checks.
- Filesystem access is confined to the user-selected library root.
- WASAPI Exclusive Mode only: no shared-mode fallback, resampling, DSP, or
  volume processing.
- FLAC and WAV only. DSD is out of scope.
- Windows 11 native only.

`AGENTS.md` documents the working rules; `CLAUDE.md` holds the full
architecture rationale.
