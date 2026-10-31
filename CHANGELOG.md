# Changelog

## Unreleased

### New

- **Developer tooling and agent instructions:** integrated the standardized baseline from `llm-prompt-templates`, including `TOOLS/discover-debug-tools.ps1`, `tool-paths.example.env`, and guidelines for changelogs, secret leak prevention, and security debugging.

### Improved

### Fixed

- **D3D12VA MPEG-2 playback:** fixed block corruption in open-GOP videos by preserving the preceding reference picture while decoding I-pictures.
- **D3D12VA AV1 on AMD GPUs:** fixed corrupted pictures and the fallback to software decoding after a few hundred frames on drivers that require reference-only decode allocations (e.g. Radeon RX 9070 XT), by backporting FFmpeg's reference-only slot fix.
- **Windows release build:** fixed parallel builds aborting with `OSError: [Errno 22]` while generating AOM's RTCD headers; AOM sources now always compile after the headers they include.
