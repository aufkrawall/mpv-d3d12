# llm-wiki index

Routing table for the mpv D3D12 / D3D12VA project (`mpvd3d12va`).

| Page | Purpose | Last verified | Stale risk |
| --- | --- | --- | --- |
| `overview.md` | Repository layout, branches, D3D12 architecture, key files | 2026-08-02 | low |
| `log/recent.md` | Newest-first rolling memory: builds, fixes, open issues | 2026-08-02 | low (keep current) |
| `debug-tools.md` | Crash dumps, PE/COFF inspection, mpv/D3D12 diagnostics | 2026-08-02 | low |
| `feature-parity.md` | Baseline vs shinchiro builds + no-WSL2 parity plan | 2026-08-03 | medium (reference releases move) |
| `DOCS/release-build.md` | Reproducible Windows x64 release build + per-project toolchain | 2026-08-02 | medium (upstream versions move) |
| `DOCS/LLMWIKI.md` | Detailed D3D12 sync/zero-copy running log (German) | 2026-08-02 | low |

Rules: mistrust every page until verified against code/logs; update pages when durable knowledge
changes; keep chronology in `log/recent.md`.
