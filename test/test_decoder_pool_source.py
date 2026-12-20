# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def source(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8")


def between(text: str, start: str, end: str) -> str:
    return text.split(start, 1)[1].split(end, 1)[0]


class DecoderPoolSource(unittest.TestCase):
    def test_filter_hints_cannot_reinitialize_decoder(self):
        # First-hint and filter-removal reinit is prevented by removing the
        # runtime path, not by suppressing a wait that genuine reinit needs.
        paths = (
            "filters/f_decoder_wrapper.c",
            "filters/f_decoder_wrapper.h",
            "filters/filter.h",
            "player/video.c",
            "video/decode/vd_lavc.c",
            "video/filter/vf_d3d11vpp.c",
        )
        removed = (
            "VDCTRL_SET_FILTER_HW_FRAMES",
            "mp_decoder_wrapper_set_filter_hw_frames",
            "set_hwdec_filter_frames",
            "filter_hw_frames_hint",
        )
        for path in paths:
            text = source(path)
            for marker in removed:
                with self.subTest(path=path, marker=marker):
                    self.assertNotIn(marker, text)

        vd = source("video/decode/vd_lavc.c")
        control = between(vd, "static int control(", "static void vd_lavc_process")
        extra_hint = between(
            control, "case VDCTRL_SET_EXTRA_HW_FRAMES:", "case VDCTRL_CHECK_FORCED_EOF:"
        )
        self.assertIn("ctx->extra_hw_frames_hint = *(int *)arg;", extra_hint)
        self.assertNotIn("reinit", extra_hint)
        self.assertNotIn("wait_for_keyframe", control)
        self.assertIn("MP_HWDEC_DEINT_RESERVE", vd)
        self.assertIn("AV_HWDEVICE_TYPE_D3D11VA", vd)

    def test_genuine_reinit_keeps_keyframe_wait(self):
        vd = source("video/decode/vd_lavc.c")
        wait = (
            "ctx->wait_for_keyframe = ctx->use_hwdec ? "
            "HWDEC_WAIT_KEYFRAME_COUNT : 0;"
        )
        reinit = between(vd, "static void reinit(", "static void init_avctx")
        self.assertIn(wait, reinit)
        reset = between(vd, "static void reset_avctx(", "static void flush_all")
        self.assertIn(wait, reset)
        control = between(vd, "static int control(", "static void vd_lavc_process")
        explicit_reinit = between(control, "case VDCTRL_REINIT:", "}")
        self.assertIn("reinit(vd);", explicit_reinit)
        send_packet = between(
            vd, "static int send_packet(", "static void send_queued_packet"
        )
        self.assertIn("Waiting for keyframe after reinit (dropping frame).", send_packet)
        self.assertIn("ctx->wait_for_keyframe--;", send_packet)

    def test_pool_diagnostics_include_active_threads(self):
        vd = source("video/decode/vd_lavc.c")
        init = between(
            vd, "static int init_generic_hwaccel",
            "static enum AVPixelFormat get_format_hwdec",
        )
        for marker in (
            "active_frame_threads",
            "thread consumes one surface",
            "--hwdec-threads",
            "--vd-queue-max-samples",
            "VO retention",
            "Allocated a fixed pool",
        ):
            with self.subTest(marker=marker):
                self.assertIn(marker, init)

    def test_capability_reserve_is_recorded_and_enforced(self):
        vd = source("video/decode/vd_lavc.c")
        self.assertIn("fns->get_temporal_refs(hw_frames_ctx)", vd)
        self.assertIn("new_fctx->user_opaque = info;", vd)
        self.assertIn("new_temporal                != old_temporal", vd)
        self.assertIn("temporal reserve %d", vd)

        d3d = source("video/d3d.c")
        self.assertIn("mp_d3d11vpp_compute_temporal_reserve(rate_caps, count)", d3d)
        self.assertIn("D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST", d3d)
        self.assertIn("D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST", d3d)

        vf = source("video/filter/vf_d3d11vpp.c")
        self.assertIn("mp_hwdec_pool_info_get(fctx)", vf)
        self.assertIn("required > pool_info->temporal_refs", vf)


if __name__ == "__main__":
    unittest.main()
