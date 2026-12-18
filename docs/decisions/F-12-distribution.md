# F-12 Owner Decision Brief: Distribution and Target Hardware

Status: **Open owner decision.** There is no packaged build, installer,
signing configuration, or public release artifact. Release/RelWithDebInfo
binaries currently target this development machine's CPU and load vcpkg
dependencies from the build output directory.

## Current facts

- Release-class builds use MSVC `/O2 /Ob3 /Oi /Ot /GF /Gy /Gw /Zc:inline
  /arch:AVX2 /fp:fast` plus `/GL /LTCG /OPT:REF /OPT:ICF`. The project-local
  `x64-windows-native` vcpkg triplet builds FLAC/TagLib/zlib/libogg with the
  same AVX2 tuning. Binaries are not portable to older x64 CPUs lacking AVX2;
  a startup guard exits with an error dialog when AVX2 or OS AVX state is
  unavailable.
- The app links dynamically to vcpkg-built FLAC/TagLib DLLs and the MSVC
  dynamic runtime. There is no packaging manifest, installer, uninstaller,
  file association, code signing, or third-party notice bundle yet.
- The app is offline by invariant: no runtime network calls, telemetry,
  account, license check, or update check.
- PGO is opt-in via `scripts\pgo.ps1`; normal Release builds must not import
  `pgort140.dll`.

## Decisions needed

1. **Distribution format:** portable ZIP, MSI, EXE installer, or MSIX.
2. **CPU/ISA baseline:** AVX2-only tuned build (clearly labeled, matching the
   current triplets) or a portable x64 baseline (requires changing app flags
   and using/creating a matching vcpkg triplet; measure the performance
   impact rather than assuming).
3. **Installation model:** per-user vs per-machine, install location,
   shortcuts, uninstall/repair behavior.
4. **File associations:** whether Kessoku registers `.flac`/`.wav`, and how
   uninstall restores prior associations.
5. **Code signing and SmartScreen expectations**, and whether signing is in
   scope for the first release.
6. **Runtime deployment:** vcpkg DLL deployment and VC++ runtime strategy
   (app-local files vs redistributable prerequisite).
7. **Notices and metadata:** third-party license/notice files, app icon,
   version resource, publisher/product naming.
8. **Update policy:** manually downloaded releases only unless the owner
   explicitly decides otherwise. Auto-update or telemetry must not be added
   by default.

## Option tradeoffs

- **Portable ZIP:** fastest to produce, no installer policy or registry
  changes, easy offline use. No uninstall, Start Menu shortcut, or file
  associations unless documented manually. Good fit for a strictly local,
  minimal player if the owner accepts manual extraction.
- **MSI or EXE installer:** familiar install/uninstall, shortcuts, optional
  associations and per-user install. Adds installer authoring, signing,
  upgrade/uninstall testing, and association cleanup rules.
- **MSIX:** modern packaging/service integration, but adds manifest, signing,
  identity, and OS policy constraints; may require extra infrastructure for
  a small offline app.

## Requirements before any release

- Record a clean-checkout strict gate run (`scripts\release-gate.ps1`) at the
  release commit, plus the opt-in PGO evidence if PGO is claimed.
- Test the packaged artifact on a clean Windows 11 x64 machine/VM matching the
  declared CPU baseline: install/extract, launch, pick a library, play and
  seek FLAC and WAV through the exclusive endpoint, exit cleanly, uninstall
  (if applicable), and verify file associations if promised.
- Verify the package contains all required DLLs/notices and no
  `pgort140.dll`; verify runtime behavior makes no network calls.
- Publish the commit, artifact hashes, supported CPU baseline, and
  supported-format limitations alongside the artifact.

Engineering will not choose packaging, signing, association, or CPU-baseline
policy without the owner's decision.
