# OSD overlay performance: upload gating and render caching

Summary: the gpu-next OSD path used to re-upload the full packed atlas on
every rendered frame even when the overlay content was unchanged, and the
D3D12 backend submitted the upload copy eagerly. OSD objects and external
overlays (OSC, console, `mp.create_osd_overlay`) now skip libass rendering
on unchanged frames. Subtitles (`OSDTYPE_SUB`/`SUB2`) are untouched; they
stay on the pts-driven `sub_get_bitmaps` path.

## mpv: skip unchanged atlas uploads (`video/out/vo_gpu_next.c`)

- `struct osd_entry` stores the last uploaded `change_id`, `format`,
  `packed_w`, and `packed_h`.
- `update_overlays()` skips `pl_tex_recreate` + `pl_tex_upload` when all
  four match the current `sub_bitmaps`. Overlay parts and the `pl_overlay`
  color/coords are still rebuilt per frame, so HDR metadata, reference
  white, stereo duplication, and window-size-driven geometry stay current.
- The format/size guard covers `--force-rgba-osd` repacks where the packer
  changes the atlas without bumping `change_id`.
- Skipped uploads log at trace level:
  `Skipping unchanged OSD upload (render index %d, change id %d)`.
- Texture growth still recreates the texture (deferred release, no fence
  stall); textures are never shrunk, and cleared entries stay pooled.

## mpv: cache unchanged OSD renders (`sub/osd_libass.c`, `sub/osd.c`)

- `struct osd_object.cache_valid` is set when `osd_object_get_bitmaps()`
  has rendered the current state and libass reported no pending changes.
- While valid, `osd_object_get_bitmaps()` skips `append_ass()` (the
  `ass_render_frame()` calls) and reuses the packer's cached atlas.
- Invalidation points:
  - `update_osd()` (OSD text/progbar/style changed) sets `cache_valid=false`
    before rendering; this is mandatory, otherwise a new OSD message would
    keep returning the stale cached atlas (bug found during bring-up).
  - `osd_set_external()` and `osd_set_external_remove_owner()` invalidate on
    add/update/remove/hide.
  - `check_obj_resize()` invalidates on any OSD resolution change.
- The OSD object's existing early-out (`!osd_changed` -> packer cache) is
  unchanged; the new flag mainly removes per-frame libass work for external
  overlays.

## libplacebo D3D12: batch uploads into the frame submission

- `pl_d3d12_schedule_callback_pending()` schedules the callback against the
  pending fence of the currently open command list instead of eagerly
  submitting it (`src/d3d12/gpu.c`, `gpu.h`).
- `pl_d3d12_tex_upload()` uses the pending variant, so upload copies stay in
  the same list as the render pass and the frame is submitted once at
  `pl_gpu_flush()` instead of as two `ExecuteCommandLists` calls.
- Downloads keep the original eager `pl_d3d12_schedule_callback()` behavior.

## Verification (2026-08-03)

- WARP acceptance `--extended`: 31/31 green, overlay continuously visible.
- `meson test -C build -t 2`: 260/262 OK; the 2 failures are the
  pre-existing libxml2 shell PATH failures.
- Manual trace run confirmed `Skipping unchanged OSD upload` fires on
  steady-state frames and the overlay remains visible.
- Full hardware acceptance (8K AV1 clip) was NOT run: clip not present on
  this machine at implementation time.

## Open questions / stale-risk

- The 1 Hz stats refresh still rasterizes + uploads on the VO thread inside
  `draw_frame()`; that per-change spike is unchanged. Pre-rendering OSD on
  the playloop/script thread before the presentation frame would remove it,
  but is a larger architectural change and was deliberately deferred.
- `pl_tex_recreate` growth reallocations on layout changes (e.g., the
  built-in stats pages) still cost the change frame; a stable-layout overlay
  avoids it.

Last verified: 2026-08-03.
