---
name: filesystem-security-boundary
description: Path-containment invariant and attack-surface checklist for this project's single-library-root security boundary. Load before writing or reviewing any code that opens, resolves, lists, watches, or validates a filesystem path.
license: MIT
compatibility: opencode
metadata:
  domain: filesystem-security
  risk: high
---

## The invariant

> A runtime path must resolve inside the user-approved library root before the operation is allowed.

This is a hard security boundary, not a UX nicety — see `CLAUDE.md` §1/§8. The application may only ever touch the one folder the user selected and its descendants.

## A string-prefix check is not enough

On Windows, comparing path strings with a prefix check is not sufficient containment. Resolve both the candidate path and the root to their canonical, final form (verify the current recommended API and its exact semantics against Microsoft Learn before relying on it — don't take this from memory) and compare *those*, so a junction, symlink, or reparse point that looks like it's inside the root but actually points outside it gets caught.

## Bind containment to the open handle

A containment check followed by a fresh open is still a check-then-open race: the path can be replaced with a junction or symlink between the two calls. The project closes that window with `core::FileHandle` (`src/core/include/kessoku/core/file_handle.h`):

1. Open the file once with `CreateFileW` and keep the handle.
2. Resolve the final path from that exact handle with `GetFinalPathNameByHandleW`.
3. Compare the resolved path against the canonical root (`LibraryRoot::ContainsResolvedPath`).
4. Parse metadata and play from the same handle; duplicate it when a decoder needs its own handle. A duplicate is not an independent reader: it shares the kernel file object's file position with the original, so every read must seek absolutely (and seeks must be serialized) or the duplicate must come from `ReOpenFile`.

Use `FileHandle::OpenContained(root, path)` for any operation whose path came from outside the already-open set. Do not replace it with `Contains()` plus a later path-based open. Root admission and per-file opens reject UNC spellings, extended/device namespaces (`\\?\...`, `\\.\...`, `\??\...`), alternate-data-stream spellings, embedded NULs, mapped remote drives, and unsupported drive types lexically or via drive-type lookup before `CreateFileW`, so a network path never causes I/O. Only a normal local drive-letter root is admitted. The post-open final-path check on the same handle remains the authority.

## The one path-based exception: directory enumeration

`scanner.cpp` walks directories by path (`directory_iterator`) rather than by handle. Handle-based enumeration is a rewrite the threat model does not justify. A same-user process that swaps a directory for a junction in that window can get names listed from outside the root, but every listed file still goes through `OpenContained` and fails there, so outside content is never read — it only shows as unreadable. Keep the per-file `root.Contains` call in the walk as defense in depth. Do not extend this exception to file opens.

## Attack-surface checklist — think through each for any path-handling change

- `..` traversal
- Absolute paths supplied where a relative one was expected
- Drive letter changes
- UNC paths
- Junctions
- Symbolic links
- Windows reparse points generally
- Case and Unicode-normalization differences
- TOCTOU-style races (the check and the actual file operation aren't atomic; bind them to one handle)

## Testing priorities for anything in this area

- Library-root containment itself — a path outside the root must be rejected, not silently clamped or ignored, including when it is reached through `..`, a junction, or a symlink
- Handle-bound containment — `OpenContained` must reject the same escapes, and the accepted handle must be the one later read
- File discovery correctly stays within the root
- Unsupported-format files are rejected, not partially processed
- At least one test per attack-surface item above that's relevant to the code being changed

## Stop conditions

Stop and flag rather than deciding if:
- A feature seems to require reading or writing outside the library root, for any reason
- A chosen library or API's path-handling behavior is unclear or under-documented
- A "convenience" shortcut comes up (scanning removable drives, Windows media libraries, network shares, cloud-storage folders) — the answer is no; flag it if it seems necessary
