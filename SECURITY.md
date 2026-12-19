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
responsibly using **GitHub's private vulnerability reporting** feature:

1. Go to the [Security](https://github.com/aufkrawall/mpv-d3d12/security) tab of
   this repository.
2. Click **"Report a vulnerability"**.
3. Fill in the advisory form with as much detail as possible, including steps to
   reproduce, affected versions, and potential impact.

This creates a private advisory visible only to you and the maintainer, allowing
us to discuss and address the issue before any public disclosure.

For more information on this process, see
[GitHub's documentation on private vulnerability reporting](https://docs.github.com/en/code-security/security-advisories/guidance-on-reporting-and-writing/privately-reporting-a-security-vulnerability).

## Direct Contact

If you are unable to use GitHub's reporting feature, open a minimal public issue
that says only that you have a security report and how to reach you, without
describing the defect. Do not post the details publicly.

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
