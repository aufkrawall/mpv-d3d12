# llm-wiki index

Routing table for the mpv D3D12 / D3D12VA project (`mpv-d3d12`).

| Page | Purpose | Last verified | Stale risk |
| --- | --- | --- | --- |
| `overview.md` | Repository layout, branches, D3D12 architecture, feature coverage, key files | 2026-12-17 (repository home move; vanilla defaults + shipped mpv.conf; AOM build order 2026-10-31; build/test/deinterlacing 2026-10-30; other architecture 2026-08-10) | low |
| `d3d12-sync.md` | Sync/timing model: DXGI queue predictor, decode fences, keyed PRE/POST cache pipeline, compatible FBO reuse, managed VRR pacing + timing-discontinuity contract, EDID VRR range + source gating, per-monitor retry blocks, paused refresh (re-present every refresh while paused) | 2026-12-20 (review round: per-monitor blocked set, device-path identity, per-monitor engagement, pure snapshot module; pause path; other timing 2026-08-30) | medium (paused refresh built + unit tested, physical panel rate not yet verified; driver-wide toggles excluded) |
| `d3d11va-interop.md` | Zero-copy d3d11va on the D3D12 renderer: shared NT-handle textures + two shared fences, FFmpeg external-sync patch anchors, vf_d3d11vpp participation, exact share probes, capability-derived temporal reserve with static fallback, rejected chunking experiment, failure modes, verification state | 2026-12-20 (capability reserve built + focused tests + 30-frame 8K software-hash match + user-confirmed real mpv playback; max-ref/performance comparison pending) | high (current-frame overlap and matched efficiency need hardware proof) |
| `renderer-resize.md` | Resize path: dynamic EWA polar, DXBC pl_cache, WM_SIZE coalescing, verified D3D12 fullscreen geometry, harness gotchas | 2026-08-31 | low |
| `scaling-quality.md` | GPU scaling audit, HDR/signed-RGB EWA anti-ringing correction, offscreen pixel regressions, quality/performance follow-ups | 2026-11-13 | medium (manual playback and GPU timing pending) |
| `deinterlacing.md` | Automatic D3D12 GPU BWDIF / temporal CUSTOM selection, field-rate queue, drain/state machine, capability-derived D3D11 reserve and mode-0 passthrough, shared fences, SDK probe, coverage and max-ref hardware gate | 2026-12-20 (capability reserve built + focused tests + 30-frame 8K software-hash match + user-confirmed real mpv playback; max-ref/performance comparison pending) | high (current-frame overlap and matched efficiency need hardware proof) |
| `osd-overlay-perf.md` | OSD atlas upload gating, OSD/external render caching, D3D12 upload batching | 2026-08-04 | low |
| `perf-profiling.md` | `--perfprofiling`: output layout, producer/writer split, 50-field TSV schema, diagnostics flow, frame-generation outcomes | 2026-08-31 | low |
| `display-color.md` | Native RGB range conversion / user hooks, display bit depth, transfer/ICC, SDR gamma, HDR policy, ACM/WCG | 2026-10-30 (range/hooks; display policy 2026-08-05) | medium (new range/hook hardware playback pending) |
| `hdr-tonemapping.md` | HDR peak detection: PRE-owned raw-plane dispatch, prime on reset, rate-limited integration, spatial scene cut detection, diagnostics | 2026-08-29 | medium (manual hardware verification pending) |
| `frame-generation.md` | RIFE 4.25 frame generation: shader/DirectML/ORT-DML backends, PRE-stage contract, cadence, texture tail, governor, measurements, acceptance | 2026-08-25 | medium (active development) |
| `log/recent.md` | Newest-first rolling memory: builds, fixes, releases, open issues | 2026-12-21 | low (keep current) |
| `log/archive-through-2026-08-25.md` | Historical build/debug/implementation entries through August 25; current topics supersede old claims | 2026-10-30 (home paths anonymized) | high (historical) |
| `debug-tools.md` | Crash dumps, WER stacks, PE/COFF, mpv/D3D12 diagnostics; maintained FFmpeg MPEG-2 open-GOP and AV1 reference-only slot fixes with regressions | 2026-12-17 (username path redaction; MPEG-2, AV1 reference-only 2026-10-31; other diagnostics 2026-10-30) | medium (decoder readbacks passed; manual mpv playback and other GPUs pending) |
| `changelog-guidelines.md` | Reusable changelog/release-note policy: unreleased updates, bold anchors, categories | 2026-10-31 | low |
| `secret-leak-prevention.md` | Mandatory pre-commit/post-commit secret leak checks, scanner and manual fallback procedures | 2026-10-31 | low |
| `debug-tools-security-audit.md` | Local security/debug/binary-analysis tool inventory, PE/COFF hardening, secrets, mitigations; links the public llm-prompt-templates baseline | 2026-12-17 (template link + path fix) | low |
| `feature-parity.md` | Baseline vs shinchiro builds + no-WSL2 parity plan | 2026-08-04 | medium (reference releases move) |
| `DOCS/release-build.md` | Reproducible Windows x64 release build + per-project toolchain, converter pitfalls (CRT, CFG, AOM RTCD order), local-first release procedure (`build-release.py --release` gate, publish script, BUILD_HOST provenance) with the dispatch-only CI fallback, tag schemes, libplacebo deploy key (needed only while that repo is private), hosted-runner facts, preflight/build/publish job split with job-scoped permissions + pinned actions + content-keyed ccache, current branch base, clean-clone simulator with preflight simulation + workflow lint | 2026-12-21 (local-first release + dispatch-only fallback; batch D workflow hardening 2026-12-20; hosted runner verified via job record 2026-12-19; CI simulator + Vulkan-Loader pin 2026-12-18) | medium (upstream versions move) |
| `DOCS/d3d12.md` | D3D12 acceptance harness usage (automated matrix, perf runs, copy audit) | 2026-12-17 (vanilla-defaults guard rework) | low |
| `log/fg-handoff.md` | Frame-generation hand-off: implemented state, validation contract, remaining quality work, traps (moved from repo-root HANDOFF.md) | 2026-08-09 | medium (FG evolves) |

Rules: mistrust every page until verified against code/logs; update pages when durable knowledge
changes; keep chronology in `log/recent.md`.
