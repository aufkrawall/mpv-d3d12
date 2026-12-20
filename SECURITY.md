# Security Policy

This repository is a downstream fork of [mpv](https://github.com/mpv-player/mpv).
Most of the code is upstream mpv and libplacebo; the fork adds the D3D12
renderer, the D3D12VA and zero-copy d3d11va decode paths, the fork options and
the Windows packaging. Security handling follows upstream where the defect is
upstream's, and this repository where it is the fork's.

## Supported Versions

Only the most recent release of this fork is supported with security updates.
Older releases are **not** maintained and will not receive patches. For vanilla
mpv, see the upstream policy in `mpv-player/mpv`.

## What Qualifies as a Security Issue

mpv is a desktop media player. It is not designed to be exposed to untrusted
environments. By design, mpv provides features such as loading user scripts,
running subprocesses, and controlling playback via IPC. These documented
mechanisms are not considered security vulnerabilities.

A security issue is a bug in mpv's own code that allows untrusted input to cause
harm beyond the expected scope of playback. Examples include:

- Exploitable memory corruption (buffer overflows, use-after-free, etc.) caused
  by crafted media files, subtitles, or playlists.
- Arbitrary code execution or unexpected file system access triggered by
  malicious input.
- Information disclosure (e.g. unintended local file reads) through crafted
  input.

The following are generally **not** considered security issues:

- Behavior resulting from documented features and interfaces.
- Denial of service (crashes, excessive memory or CPU usage) from crafted input.
  These are typically unavoidable when processing complex media formats and are
  treated as regular bugs.
- Bugs in third-party dependencies (FFmpeg, libass, libplacebo, etc.) that are
  not caused by mpv-specific usage. These should be reported to the respective
  upstream projects - except in this fork's own patches (the D3D12VA open-GOP
  and reference-only slot fixes, and the d3d11va external-sync patch), which are
  maintained here and belong in this repository's advisory.

When in doubt, report it. We would rather triage a non-issue than miss a real
vulnerability.

## Reporting a Vulnerability

If you discover a security vulnerability in this fork, please report it
responsibly. **GitHub private vulnerability reporting is available only on
public repositories.** This repository is currently private, so the Security
tab's "Report a vulnerability" action is not available to outside reporters.
Do not use that dead form and do not post vulnerability details publicly.

Private vulnerability reporting will be enabled at the same time as the
repository's visibility flip. Until then, this policy does not direct reporters
to a public issue or to a form that cannot accept their report.

For more information on this process, see
[GitHub's documentation on private vulnerability reporting](https://docs.github.com/en/code-security/security-advisories/guidance-on-reporting-and-writing/privately-reporting-a-security-vulnerability).

## Direct Contact

If you already have a private channel to the maintainer, use that channel and
include the affected versions, reproduction steps, and potential impact. Do not
open a public issue or post the details publicly while this repository is
private.

## Upstream Reports

If the defect is in vanilla mpv or libplacebo rather than in this fork's code,
also report it to the respective upstream project
([`mpv-player/mpv`](https://github.com/mpv-player/mpv/security),
[`videolan/libplacebo`](https://code.videolan.org/videolan/libplacebo)). Reporting
it here as well is fine; it will be forwarded or fixed by the next upstream sync.

## Disclosure Policy

- Please **do not** open public issues for security vulnerabilities.
- We aim to acknowledge reports promptly and work toward a fix in a reasonable
  timeframe.
