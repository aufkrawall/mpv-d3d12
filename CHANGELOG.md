# Changelog

## Unreleased

### New

- **Developer tooling and agent instructions:** integrated the standardized baseline from `llm-prompt-templates`, including `TOOLS/discover-debug-tools.ps1`, `tool-paths.example.env`, and guidelines for changelogs, secret leak prevention, and security debugging.

### Improved

### Fixed

- **D3D12VA MPEG-2 playback:** fixed block corruption in open-GOP videos by preserving the preceding reference picture while decoding I-pictures.
- **Windows release build:** fixed parallel builds aborting with `OSError: [Errno 22]` while generating AOM's RTCD headers; AOM sources now always compile after the headers they include.
