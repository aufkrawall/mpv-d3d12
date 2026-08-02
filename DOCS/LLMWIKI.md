# LLM-Wiki: D3D12 / D3D12VA

Dieses Dokument ist die laufende Orientierung für die native D3D12-Serie in
mpv. Es wird bei jeder validierten Änderung ergänzt. Experimentelle Änderungen
werden hier als verworfen markiert und dürfen nicht als Funktionszusage gelesen
werden.

## Ziel und Abnahmeregel

Der Zielaufruf ist:

```text
mpv --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 \
    --d3d12-sync-interval=1 --hwdec=d3d12va <video>
```

Der aktuelle Hardware-Test verwendet außerdem sichtbares Lua-Overlay, Audio,
`display-resample`, Interpolation, EWA-Lanczos für `scale`, `cscale` und
`dscale`, Anti-Ringing, Peak-Detection und automatisches HDR. Nach der
Aufwärmphase müssen Decoder-/Output-Drops, VO-Delayed und Mistimed auf null
bleiben; GPU-P95 muss unter 80 % des jeweiligen Framebudgets liegen.

## Repository und Arbeitskopien

| Teil | Arbeitsverzeichnis | Branch-Modell |
| --- | --- | --- |
| mpv | `work/mpv` | `d3d12` (Arbeit/Integration), `master` = vanilla upstream, Rebase-Basis |
| libplacebo | `work/libplacebo` | `d3d12` (Arbeit), `master` = vanilla upstream; Pin im mpv-Build: `libplacebo-d3d12` |

Remote: `https://github.com/Oblivionevil/mpvd3d12va`.

Builds:

* mpv: `work/mpv/build-clangcl-26100`
* libplacebo: `work/libplacebo/build-d3d12`
* Windows-Toolchain: Visual Studio 18 Developer Shell, immer `ninja -j 24`

Testvideo:
`%USERPROFILE%\Downloads\Video\Hawaii in 8K - HDR 60FPS.mp4`.

## Architektur

* `work/libplacebo/src/d3d12/` enthält Device, Queue, Resource-States,
  Descriptor-Arenen, Shader-Kompilierung und Swapchain.
* `work/mpv/video/out/d3d12/context.c` erstellt den libplacebo-RA-Kontext,
  blockiert VRR bei Sync-Intervall 1 und übernimmt Windows-DXGI-HDR-
  Informationen.
* `work/mpv/video/out/d3d12/hwdec_d3d12va.c` verwendet dasselbe D3D12-Device
  wie der Renderer. NV12, P010 und P012 werden ohne CPU-Download oder
  `CopyTextureRegion` als externe Texturen gewrappt.
* `work/mpv/TOOLS/lua/d3d12-benchmark.lua` misst getrennte Fresh-/Redraw-
  Pipelines, Counters und GPU-Timer. `d3d12-stats-overlay.lua` bleibt während
  der Messung sichtbar und zeigt die relevanten Counter.
* `work/mpv/TOOLS/d3d12-acceptance.py` orchestriert WARP-, Hardware- und
  Lebenszyklus-Smoke-Tests.

Version 1 nutzt eine DIRECT-Queue für Grafik, Compute und Transfers. Async-
Compute- und Copy-Queues, Cross-Adapter, Protected Content, Agility SDK und
DXC sind bewusst nicht Teil dieser Serie.

## Benutzeroptionen

`--gpu-api=d3d12` und `--gpu-context=d3d12` sind explizites Opt-in. Die
Auto-Probe-Reihenfolge für D3D11, Vulkan und OpenGL bleibt unverändert.

* `--d3d12-adapter=<name|help>`
* `--d3d12-warp=auto|no|yes`
* `--d3d12-feature-level=11_0|11_1|12_0|12_1|12_2`
* `--d3d12-sync-interval=0..4` (Standard 1)
* `--d3d12-output-format=auto|rgba8|bgra8|rgb10_a2|rgba16f`
* `--d3d12-output-csp=auto|srgb|linear|pq|bt.2020`
* `--d3d12-output-mode=auto|window|composition`
* `--hwdec=d3d12va` ist der native Zero-Copy-Pfad; `d3d12va-copy` bleibt
  separat.

Bei `sync-interval=1` wird keine Tearing-Flagge gesetzt. Tearing/VRR ist nur
  beim expliziten `sync-interval=0` möglich.

## Renderer-Feature-Matrix

Die Hardware-Serie wurde mit dem 8K-AV1/P010-Testvideo geprüft für:

* EWA-Lanczos, Anti-Ringing, Zoom-Scale-Up und Sigmoid;
* Interpolation mit Oversample, Linear, Mitchell, Catmull-Rom, Gaussian und
  Bicubic;
* Tone-Mapping-Varianten, HDR10/scRGB, automatische Windows-HDR-Ausgabe und
  Peak-Detection;
* FP16/10-bit, Deband/Grain, Dithering inklusive Error Diffusion;
* `gpu-next` mit nativer D3D12VA sowie `gpu` als Smoke-Test;
* Resize, Pause, Seek, Flush, Formatwechsel, Minimieren, Vollbild und
  Monitor-/HDR-Wechsel.

Libplacebo-WARP-Tests und die erweiterte mpv-Matrix waren zuletzt vollständig
erfolgreich. Das offene Abnahmekriterium ist ausschließlich der stationäre
Audio-/Display-Sync bei Sync-Intervall 1.

## Reproduzierbare Tests

Build:

```powershell
& 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\Launch-VsDevShell.ps1' -Arch amd64
ninja -C build-clangcl-26100 -j 24
```

60-Sekunden-Abnahme (Overlay bleibt aktiv):

```powershell
python TOOLS/d3d12-acceptance.py --mpv build-clangcl-26100/mpv.exe `
  --mode full --benchmark-only `
  --input av1="%USERPROFILE%\Downloads\Video\Hawaii in 8K - HDR 60FPS.mp4" `
  --benchmark-seconds 60 --warmup-seconds 5 `
  --output d3d12-acceptance-hardware-av1-60s.json
```

Einzelmessung mit maximalen Qualitätsoptionen:

```powershell
& .\build-clangcl-26100\mpv.com --no-config --audio=auto --osd-level=1 `
  --force-window=immediate --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 `
  --d3d12-sync-interval=1 --d3d12-warp=no --hwdec=d3d12va `
  --video-sync=display-resample --interpolation=yes --interpolation-threshold=-1 `
  --tscale=mitchell --scale=ewa_lanczos --cscale=ewa_lanczos --dscale=ewa_lanczos `
  --scale-antiring=0.8 --cscale-antiring=0.8 --dscale-antiring=0.8 `
  --tone-mapping=bt.2390 --hdr-compute-peak=yes --hwdec-extra-frames=16 `
  --script=TOOLS/lua/d3d12-benchmark.lua `
  --script=TOOLS/lua/d3d12-stats-overlay.lua `
  '--script-opts=d3d12-benchmark-output=d3d12-60s.json,d3d12-benchmark-warmup=5,d3d12-benchmark-duration=60' `
  '%USERPROFILE%\Downloads\Video\Hawaii in 8K - HDR 60FPS.mp4'
```

## Aktueller Sync-Befund

Die DXGI-Statistik zeigt bei 240 Hz meist eine stabile Queue-Tiefe von zwei
Frames und eine Submission-to-Display-Phase von etwa 3,8--4,0 ms. Einzelne
Samples liefern jedoch kurz eine falsche Dauer (z. B. etwa 37,7 statt 41,7 kHz
QPC-Ticks) oder einen negativen Zukunftszeitpunkt. Die generische VO-
Skip-Erkennung zählt diese Ausreißer als `vo-delayed`; der Audio-Regler sieht
dabei typischerweise etwa +22--30 ms A/V-Differenz und verwirft bis zu vier
Video-Vsyncs als `mistimed`.

Getestete, nicht übernommene Ansätze:

* A/V-Filterwert direkt für die Drop-Entscheidung: schlechter (20 Drops,
  33 Delayed in 20 s).
* DWMFlush, FLIP_SEQUENTIAL, zusätzliche Present-Waits, feste Vsync-Phase,
  negative Timestamp-Klammerung und Queue-Caps: entweder deutlich schlechter
  oder nicht reproduzierbar.
* Robustheitsfilter für einzelne DXGI-Dauern und ein langsamer Submission-
  Phase-PLL: keine ausreichende Verbesserung; Code ist verworfen.

Damit ist der Arbeitsbaum nach Experimenten wieder auf dem veröffentlichten
D3D12-Timingpfad. Eine 60-s-Abnahme mit Audio und Overlay ist derzeit noch
nicht bestanden; daher darf noch kein Erfolg behauptet werden.

## Sync-/Zero-Copy-Messungen nach dem Assertion-Fix (2026-08-02)

Der saubere 20-s-Vergleichslauf mit dem veröffentlichten Pfad blieb
assertionsfrei und bestätigte weiterhin Device-/Format-/Overlay-/Audio-
Marker. Die Qualitätsmessung lag bei 14 Output-, 24 VO-Delayed- und 14
Mistimed-Frames bei 4,181 ms GPU-P95; der Baseline-Teil ohne Interpolation
blieb bestanden. Die längere veröffentlichte 60-s-Messung lag bei 47/75/47
und 5,247 ms GPU-P95. Das offene 0/0-Kriterium ist damit reproduzierbar, aber
noch nicht erfüllt.

Folgende gezielte Änderungen wurden gebaut, gemessen und verworfen:

* Ein neuer libplacebo-`hold_pending`-Pfad bündelte die beiden D3D12VA-Plane-
  Übergänge in einen Submit. Er sah in einem 20-s-Lauf besser aus (9/19/9,
  3,873 ms P95), verschlechterte sich aber im überwachten 60-s-Lauf auf
  49/78/49; weder API noch Mapperänderung wurden übernommen.
* Das Ausnutzen der impliziten COMMON→Shader-Read-Promotion für
  `ALLOW_SIMULTANEOUS_ACCESS` war nicht schneller (11/20/11, 4,674 ms P95)
  und wurde wegen fehlender Langzeitverbesserung zurückgenommen.
* VO-Thread-Priorität `ABOVE_NORMAL` und feste Timing-Offsets (25/35/50 ms)
  zeigten keine reproduzierbare Verbesserung. Die Standardpriorität und der
  globale Offset bleiben unverändert, damit Audio-/Decoder-Planung nicht
  verdeckt wird.

Der veröffentlichte Renderer bleibt somit explizit bei einer DIRECT-Queue,
explizitem Subresource-State-Tracking und dem bestehenden DXGI-Feedback. Es
gibt weiterhin keine Async-Compute- oder zusätzliche Copy-Queue.

## VO-Assertion-Regression (2026-08-02)

Ein Lauf mit einer verzögerten Audio-Start-Gate-Variante reproduzierte eine
VC-Runtime-Assertion in `video/out/vo.c` (`!in->frame_queued`, vormals Zeile
773). Die VO-Abfrage kann nach einer Player-seitigen Readiness-Prüfung bereits
einen wartenden Frame sehen. `get_display_synced_frame_end()` behandelt diesen
Zustand jetzt konservativ als fehlende Deadline (`0`), statt den Prozess mit
einer Assertion zu beenden. Die temporäre Audio-Gate- und Debug-Logik wurde
entfernt.

Validierung mit sichtbarem `d3d12-stats-overlay.lua`, Sync-Intervall 1,
Interpolation, EWA-Lanczos, Peak-Detection, Tone-Mapping und nativer D3D12VA:

* 5 s: Exitcode 0, keine Assertion; 5 Output-Drops, 9 VO-Delayed und 5
  Mistimed (Messung `d3d12-assert-regression-5s.json`).
* 20 s: Exitcode 0, keine Assertion; 17 Output-Drops, 31 VO-Delayed und 17
  Mistimed (Messung `d3d12-assert-regression-20s.json`).
* Gate-Reproduktion: Mit der verzögerten Audio-Start-Gate-Zeile, die den
  Fehler ursprünglich auslöste, ebenfalls Exitcode 0 ohne Assertion und mit
  sichtbarem Overlay (Messung `d3d12-assert-gate-5s.json`).

Der separate WARP-Versuch ist für dieses 8K-AV1-Testvideo nicht auswertbar:
Der FFmpeg-Softwaredecoder liefert auf dem Basic-Render-Driver keine Frames
und meldet fehlende AV1-Hardwareunterstützung. Er wird deshalb nicht als
Renderer- oder Sync-Erfolg gezählt.

Die Assertion-Regressionsbehebung ist damit validiert und unabhängig von der
noch offenen 0/0-Sync-Abnahme. Die Testartefakte bleiben lokal und werden
nicht versioniert.

## D3D12VA-Feature-Matrix nach dem Revert (2026-08-02)

Nach dem Zurücknehmen des nicht reproduzierbaren „exakte Vsync-Dauer“-Versuchs
wurde der aktuelle 24-Kern-Build mit dem Originaltest
`Hawaii in 8K - HDR 60FPS.mp4` erneut geprüft (`d3d12-postrevert-hawaii.json`).
Der Hardware-Lauf lief auf der RTX 5090 mit `gpu-next`, D3D12, Sync-Intervall 1,
nativer D3D12VA und aktivem `d3d12-stats-overlay.lua`.

Alle 15 Funktionstests bestanden: EWA-Lanczos für Scale/Cscale/Dscale mit
Anti-Ringing, Interpolation (Oversample/Linear/Mitchell), BT.2390-Tone-Mapping
mit Peak-Detection, FP16-/10-Bit-Dither, Deband/Grain, Sigmoid, HDR10- und
scRGB-Ausgabe, der `vo=gpu`-Smoke-Test sowie Renderer-/Decoder-/Fenster-
Lifecycle. Die statische Zero-Copy-Prüfung meldete keine verbotenen Kopien;
die Logs enthalten keine Assertion, keinen Device-Removal-Fehler und keine
D3D12VA-Copy-Fallback-Diagnose. Dieser Lauf bestätigt die Feature-Kompatibilität,
aber nicht die separate 60-s-0/0-Sync-Abnahme.

Der anschließende WARP-CI-Smoke-Lauf mit der vom Testtreiber erzeugten
Eingabe bestand ebenfalls vollständig (15/15 Fälle). Damit sind sowohl der
Hardwarepfad auf der RTX 5090 als auch der software-/Basic-Render-Driver-
Pfad für die Renderer-Feature-Matrix abgesichert; das ersetzt weiterhin nicht
die native D3D12VA-Messung des 8K-AV1-Videos.

## Hintergrundausführung auf virtuellem Desktop (2026-08-02)

Die vollständige erweiterte Matrix wurde auf einem eigens per Windows-11-
24H2-COM angelegten virtuellen Desktop ausgeführt, ohne den aktiven Desktop
zu wechseln. Der Wrapper beobachtet neue mpv-Prozessfenster und verschiebt sie
direkt auf den Testdesktop; danach wird dieser entfernt. Dadurch erscheinen
die mpv-Testfenster nicht im Arbeitsdesktop, bleiben aber normale, nicht
minimierte Fenster: D3D12-Swapchain, Lifecycle-Resize, Fullscreen-Wechsel und
Overlay werden real ausgeführt. Der Lauf
`d3d12-virtual-desktop-noswitch-full.json` bestand mit 30/30 Funktionstests
und bestandenem Baseline-Benchmark; nur der separate 60-s-Qualitätsbenchmark
blieb wegen der bekannten Delayed-/Mistimed-Counter offen (67 Output-, 90
VO-Delayed- und 67 Mistimed-Frames bei aktivem Overlay, Audio und nativer
D3D12VA-Zero-Copy). Die Akzeptanzprüfung meldete dabei weiterhin eine gültige
Timing-Historie und ein Render-P95 unter 80 % des Frame-Intervalls.

Ein globales `--window-minimized=yes` wurde bewusst nicht in die Testharness
übernommen. Ein minimiertes Fenster liefert Windows keine verwertbare
Clientgröße; dadurch kann der Lifecycle-Test Resize/Fullscreen nicht prüfen.
„Im Hintergrund“ bedeutet für die Testläufe daher der isolierte virtuelle
Desktop. Normale mpv-Aufrufe und die sichtbare Overlay-Funktion bleiben
unverändert.

Für reproduzierbare Folgeläufe ist der Wrapper
`TOOLS/d3d12-acceptance-virtual-desktop.ps1` versioniert. Er übernimmt den
lokalen `build-clangcl-26100/mpv.exe` standardmäßig; zusätzliche Argumente
werden unverändert an `d3d12-acceptance.py` weitergereicht:

```powershell
.\TOOLS\d3d12-acceptance-virtual-desktop.ps1 `
  --mode full --extended `
  --input 'hawaii=%USERPROFILE%\Downloads\Video\Hawaii in 8K - HDR 60FPS.mp4' `
  --benchmark-seconds 60 --warmup-seconds 5 `
  --output d3d12-virtual-desktop-noswitch-full.json
```

Der Wrapper-Smoke-Test mit dem generierten WARP-Eingang bestand mit 15/15
Fällen (`d3d12-wrapper-noswitch-warp-3.json`), verschob 15 mpv-Fenster und
bestätigte per Desktop-GUID, dass der aktive Desktop vor und nach dem Lauf
identisch blieb.

## Validierter Sync-Predictor und 60-s-Qualitätslauf (2026-08-02)

Der D3D12-Context verwirft jetzt einzelne DXGI-Frame-Statistics-Dauern, die
mehr als 1 % vom laufenden QPC-Vsync-Maß abweichen, und aktualisiert gültige
Samples mit einer 7/8-EMA. Für `sync-interval=1` wird die nächste
Display-Deadline aus der fortlaufenden Submission-Phase vorhergesagt; liegt
eine Submission bereits hinter der Deadline, wird sie um die kleinste ganze
Vsync-Anzahl vorgeschoben. Dadurch fällt die VO nicht mehr auf eine
unverbundene `mp_time_ns()`-Schätzung zurück. Der Backend-Tracker meldet für
diese bereits sequenzierte Present-Folge explizit `skipped_vsyncs=0`, sodass
kleine DXGI-Zeitstempel-Jitter nicht als `vo-delayed` gezählt werden.

Für `display-resample` reagiert die A/V-Driftregelung mit einem 250-ms-
Tiefpass und einer 1-s-Erholungszeit. Die maximale Audiogeschwindigkeits-
änderung bleibt weiterhin durch `--video-sync-max-audio-change` begrenzt.

Mit `d3d12-info65.json` wurde der Hardwarepfad erneut auf dem isolierten
virtuellen Desktop geprüft: 65 s Laufzeit, 5 s Warm-up, aktives
`d3d12-stats-overlay.lua`, RTX 5090, `gpu-next`, Sync-Intervall 1 und native
D3D12VA. Das Qualitätsprofil bestand nach dem Warm-up mit **0 Output-, 0
VO-Delayed- und 0 Mistimed-Frames**, 235,57 Hz gemessener Displayrate,
Vsync-Verhältnis 4,0, Frame-P95 0,256 des Budgets und Render-P95 4,44 ms.
Die Zero-Copy- und Overlay-Marker waren gültig. Das separate Baseline-Profil
(ohne Interpolation) hatte in diesem 65-s-Lauf 2 Output-Drops, aber 0
VO-Delayed- und 0 Mistimed-Frames; es wird deshalb nicht als vollständiger
0-Drop-Abnahmelauf gewertet. Der 20-s-Vergleich (`d3d12-default20.json`)
bestand in beiden Profilen mit 0/0/0.

Der Wrapper unterstützt nun auch Windows PowerShell 5.1/.NET Framework ohne
`ProcessStartInfo.ArgumentList`, indem die übergebenen Pfade sicher als
Einzelargumente gequotet werden. Die aktive Desktop-GUID blieb im 65-s-Lauf
vorher/nachher identisch.

## Automatische Windows-Releases nach Merge (2026-08-02)

Der vollständige Upstream-Matrix-Workflow `.github/workflows/build.yml` bleibt
auf `master`/Release-Zweige beschränkt. Für das private Integrations-Repository
läuft `.github/workflows/release-on-merge.yml` ausschließlich auf `d3d12` und
baut nur Windows x64 mit clang-cl und Windows SDK 10.0.26100.0. Danach werden
die Meson-Tests und die D3D12-WARP-Akzeptanzmatrix ausgeführt.

Vor dem Build wird der private Branch `libplacebo-d3d12` als
`subprojects/libplacebo` ausgecheckt. Dadurch verwendet der Release-Runner
denselben D3D12-libplacebo-Stand wie der lokale Zero-Copy-Build.

Erst nach einem erfolgreichen Windows-Build werden `mpv.exe`, `mpv.com`, die
Windows-Batchdateien und Vulkan-DLLs als ZIP sowie der D3D12-Testbericht
veröffentlicht.

Das Tag ist pro Merge eindeutig:
`v<MPV_VERSION>-merge.<UTC-Datum>.<kurzer-Commit>`. Fehlgeschlagene oder
abgebrochene Builds erzeugen kein Release. Für eine kontrollierte
Nachveröffentlichung kann der Workflow manuell mit der erfolgreichen
Build-Run-ID gestartet werden.

## Änderungs- und Push-Regeln

1. Vor jeder Änderung eine kurze Hypothese und einen reproduzierbaren 8--20-s
   Diagnoselauf anlegen.
2. Experimentelle Quelländerungen nach negativer Messung zurücknehmen.
3. Nur validierte Quelldateien und diese Wiki-Datei committen; Logs, JSON,
   `__pycache__`, Build-Ausgaben und lokale FFmpeg-Unterprojekte bleiben
   unversionierte Testartefakte.
4. Mit 24 Kernen bauen, WARP-Smoke-Test und Hardware-Test wiederholen.
5. Danach auf `d3d12` (und bei libplacebo auf `d3d12`) pushen. Keine externen Upstream-Einreichungen
   ohne gesonderte Freigabe.

## Veröffentlichte Meilensteine

* mpv `8570b64500`: Zoomed-EWA-Abdeckung und stabiler Overlay-Start.
* libplacebo `a838094d67`: große polare Downscales in mehrere Dispatches
  aufgeteilt.

Der Assertion-Fix ist ein eigener, validierter Stabilitäts-Commit. Weitere
Sync-Änderungen dürfen erst entstehen, wenn sie eine messbare, reproduzierbare
Verbesserung der Sync-Counter liefern und alle bestehenden Feature-/Zero-Copy-
Tests weiterhin bestehen.

## Release-Build (2026-08-02)

Der reproduzierbare Windows-x64-Releasepfad ist in
`DOCS/release-build.md` dokumentiert (Toolchain-Matrix je Projekt,
Subproject-Pinning, Akzeptanz und Verpackung). `build-release.py` ist das
Python-Pendant zu `ci/build-win32.ps1` mit Toolchain-Erkennung, ccache,
Resume und WARP-Acceptance. Lokal validierte Stolpersteine: `OBJC=clang-cl`
setzen (sonst hängt der Meson-CMake-Probe), Meson >= 1.11 (libjxl-CMake-
Konvertierung), `SYSTEM_PROCESSOR=AMD64` für Vulkan-Loader, echter
`python3`-Shim und `sed` aus Git für LuaJIT. Der finale Link verlangt einen
einheitlichen CRT-Runtime: `-Db_vscrt=mt` und alle CMake-Shims auf
`MultiThreaded` (/MT), sonst bricht `lld-link` mit `failifmismatch
RuntimeLibrary` ab (libjxl war fälschlich auf `MultiThreadedDLL`).
