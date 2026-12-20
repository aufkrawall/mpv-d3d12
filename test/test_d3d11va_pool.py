# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

from contextlib import redirect_stdout
import io
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[1]
HARNESS = runpy.run_path(str(ROOT / "TOOLS" / "d3d12-acceptance.py"))


def check(text: str, **kwargs):
    output = io.StringIO()
    with redirect_stdout(output):
        result = HARNESS["check_d3d11va_pool"](text, **kwargs)
    return result, output.getvalue()


def allocation(total: int, codec: int, threads: int, extra: int,
               vo_refs: int = 3, player_hints: int = 8,
               temporal: int = 16) -> str:
    return (
        f"Allocated a fixed pool of {total} hw surfaces "
        f"({codec} for the codec including {threads} active frame threads, "
        f"{extra} extra for the player, queue and temporal filters; "
        f"VO frame refs {vo_refs}, player hints {player_hints}, "
        f"temporal reserve {temporal}).\n"
    )


def rejection(total: int, codec: int, extra: int, threads: int,
              temporal: int = 16) -> str:
    return (
        f"Fixed D3D11VA pool needs {total} surfaces "
        f"({codec} for the codec, {extra} extra for the player and temporal "
        f"filters, including {temporal} temporal), exceeding the driver "
        f"limit of 64. Each active frame thread consumes one surface "
        f"(currently {threads}). Reduce --hwdec-threads.\n"
    )


class D3D11VAPoolLogs(unittest.TestCase):
    def test_default_threads_allocation_and_boundary(self):
        (ok, failures), output = check(allocation(50, 21, 4, 30))
        self.assertTrue(ok, failures)
        self.assertEqual(failures, [])
        self.assertIn("result=allocated total=50 codec=21", output)
        self.assertIn("active_frame_threads=4", output)
        self.assertIn("max_active_threads_at_64=18", output)

    def test_one_thread_has_no_frame_thread_surcharge(self):
        (ok, failures), output = check(
            allocation(63, 17, 0, 47, vo_refs=20),
            expected_codec=17, expected_threads=0,
        )
        self.assertTrue(ok, failures)
        self.assertIn("max_active_threads_at_64=1", output)

    def test_av1_capability_reserve_allocation(self):
        (ok, failures), output = check(
            allocation(33, 9, 0, 25, vo_refs=11, temporal=3),
            expected_codec=9, expected_threads=0, expected_codec_base=9,
        )
        self.assertTrue(ok, failures)
        self.assertEqual(failures, [])
        self.assertIn("result=allocated total=33 codec=9", output)
        self.assertIn("temporal=3", output)
        self.assertIn("max_active_threads_at_64=31", output)

    def test_duplicate_allocation_proves_reallocation(self):
        text = allocation(50, 21, 4, 30) * 2
        (ok, failures), _ = check(text)
        self.assertFalse(ok)
        self.assertTrue(any("allocated 2 times" in failure
                            for failure in failures))

    def test_heavy_default_rejection_is_arithmetically_checked(self):
        text = rejection(67, 21, 47, 4)
        (ok, failures), output = check(text, allow_rejection=True)
        self.assertTrue(ok, failures)
        self.assertIn("result=rejected total=67 codec=21", output)
        self.assertIn("max_active_threads_at_64=1", output)

        (ok, failures), _ = check(text)
        self.assertFalse(ok)
        self.assertTrue(any("rejected" in failure for failure in failures))

    def test_bad_arithmetic_and_missing_record_fail(self):
        (ok, failures), _ = check(
            allocation(66, 21, 4, 47, vo_refs=20),
            allow_rejection=True,
        )
        self.assertFalse(ok)
        self.assertTrue(any("does not equal" in failure
                            for failure in failures))
        self.assertTrue(any("above the limit" in failure
                            for failure in failures))

        (ok, failures), _ = check("no pool record\n")
        self.assertFalse(ok)
        self.assertIn("no D3D11VA fixed-pool allocation or rejection record",
                      failures)

    def test_mixed_records_fail_without_losing_the_parse(self):
        text = allocation(50, 21, 4, 30) + rejection(67, 21, 47, 4)
        (ok, failures), _ = check(text, allow_rejection=True)
        self.assertFalse(ok)
        self.assertTrue(any("both pool allocation and rejection" in failure
                            for failure in failures))

    def test_opt_in_case_inventory(self):
        default = HARNESS["TestCase"](name="default")
        self.assertEqual(default.hardware_hwdec, "d3d12va")
        self.assertEqual(default.hardware_pixel_format, "d3d12")
        self.assertFalse(default.allow_hwdec_rejection)
        basic = HARNESS["d3d11va_pool_cases"](ROOT, "basic")
        self.assertEqual({case.name for case in basic}, {
            "d3d11va-h264-pool-toggle", "d3d11va-h264-heavy-budget",
        })
        maximum = HARNESS["d3d11va_pool_cases"](ROOT, "max-refs")
        self.assertEqual([case.name for case in maximum],
                         ["d3d11va-h264-max-refs"])
        self.assertTrue(all(case.hardware_only for case in basic + maximum))
        self.assertTrue(all(case.hardware_hwdec == "d3d11va" and
                            case.hardware_pixel_format == "d3d11"
                            for case in basic + maximum))
        self.assertEqual({case.name for case in basic + maximum},
                         set(HARNESS["D3D11VA_POOL_CASES"]))
        heavy = next(case for case in basic
                     if case.name == "d3d11va-h264-heavy-budget")
        self.assertTrue(heavy.allow_hwdec_rejection)
        self.assertTrue(all(not case.allow_hwdec_rejection
                            for case in basic + maximum if case != heavy))


if __name__ == "__main__":
    unittest.main()
