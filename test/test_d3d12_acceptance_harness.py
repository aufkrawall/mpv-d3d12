#!/usr/bin/env python3
"""Tests for the parts of TOOLS/d3d12-acceptance.py that decide about a case."""

import importlib.util
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parent.parent


def load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


acc = load("d3d12_acceptance", REPO / "TOOLS" / "d3d12-acceptance.py")
hidden_desktop = load("hidden_desktop", REPO / "TOOLS" / "hidden_desktop.py")


def log(*lines: str) -> str:
    return "".join(f"[{n:8.3f}][v][vo/gpu-next] {line}\n"
                   for n, line in enumerate(lines))


class EndOfCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.log = Path(self.tmp.name) / "case.log"
        self.stop = Path(self.tmp.name) / "case.stop"

    def watch(self, **case):
        case = acc.TestCase(name="x", **case)
        return acc.CaseWatch(case, list(case.required), self.log, self.stop)

    def write(self, text: str) -> None:
        with self.log.open("a", encoding="utf-8", newline="\n") as stream:
            stream.write(text)

    def test_waits_for_everything(self):
        watch = self.watch(required=("first", "second"),
                           required_any=(("this", "that"),),
                           post_check=lambda text: ("settled" in text, ["no"]))
        watch.poll()  # no log yet
        for text in ("the first\n", "the sec", "ond\n", "that\n"):
            self.write(text)
            watch.poll()
            self.assertFalse(self.stop.exists(), text)
        self.write("settled\n")
        watch.poll()
        self.assertTrue(self.stop.exists())
        self.assertTrue(watch.stopped)

    def test_order_does_not_matter_and_nothing_is_searched_twice(self):
        watch = self.watch(required=("a1", "b2"))
        self.write("b2\n" + "x" * 10000 + "\n")
        watch.poll()
        self.assertEqual(watch.missing, ["a1"])
        self.write("a1\n")
        watch.poll()
        self.assertTrue(self.stop.exists())

    def test_measurement_is_judged_once(self):
        watch = self.watch(required=("end",), measurement=True,
                           post_check=lambda text: (False, ["too slow"]))
        self.write("end\n")
        watch.poll()
        self.assertTrue(self.stop.exists())

    def test_scale_direction(self):
        watch = self.watch(scale_direction="up")
        self.write("Video scale: 0.500000/0.500000\n")
        watch.poll()
        self.assertFalse(self.stop.exists())
        self.write("Video scale: 2.000000/2.000000\n")
        watch.poll()
        self.assertTrue(self.stop.exists())


class NoRealTimeInFunctionalCases(unittest.TestCase):
    def test_measurements_are_separate(self):
        timing = acc.display_timing_cases(REPO)
        self.assertTrue(all(case.measurement for case in timing))
        self.assertTrue(all(case.name.startswith("display-timing-")
                            for case in timing))
        functional = [
            *acc.feature_cases(True), *acc.vrr_cases(REPO),
            *acc.pause_refresh_cases(REPO), acc.lifecycle_case(REPO, True),
            acc.ewa_resize_case(REPO), *acc.frame_gen_cases(Path("x"))]
        by_rate = {acc.check_vsync_rate_converged, acc.check_pause_refresh_cadence,
                   acc.check_vrr_presents_paced, acc.check_vrr_auto_transition,
                   acc.check_no_startup_underrun}
        for case in functional:
            with self.subTest(case=case.name):
                self.assertFalse(case.measurement)
                self.assertFalse(case.environment_skip)
                self.assertNotIn(case.post_check, by_rate)

    def test_scripts_wait_for_events(self):
        # A step after a fixed time is a guess about the speed of the machine.
        for name in ("lifecycle", "ewa-resize", "vrr-pause", "range-conversion"):
            source = (REPO / "TOOLS" / "lua" / f"d3d12-{name}.lua").read_text(
                encoding="utf-8")
            self.assertNotIn("add_timeout", source, name)

    def test_slow_machine_is_fine(self):
        def paused(presents, seconds):
            rate = (presents - 1) / seconds
            numbers = (f"after {presents} presents in {seconds:.3f} s "
                       f"({rate:.3f} Hz, display 144.000 Hz)")
            return log("Paused refresh: re-presenting the current frame on every "
                       "refresh", f"Paused refresh: running {numbers}",
                       f"Paused refresh: stopped {numbers}")

        for presents, seconds in ((120, 0.83), (125, 0.83), (120, 60.0)):
            self.assertTrue(acc.check_paused_refresh_state(
                paused(presents, seconds))[0], (presents, seconds))
        self.assertFalse(acc.check_paused_refresh_state(paused(240, 0.83))[0])
        text = paused(120, 0.83)
        for start in ("re-presenting", "running", "stopped"):
            broken = "".join(line for line in text.splitlines(True)
                             if f"Paused refresh: {start}" not in line)
            self.assertFalse(acc.check_paused_refresh_state(broken)[0], start)

        def clock(measured, estimated, simulated=True):
            display = ("Presenting to a simulated 144.000 Hz display" if simulated
                       else "display-fps: 143.963000")
            return acc.check_display_clock(log(
                display, f"D3D12 display sync: measured {measured} Hz differs",
                f"D3D12 sync: nominal 1000.000 Hz, estimated {estimated} Hz,"))[0]

        self.assertTrue(clock(144.0, 144.0))
        self.assertTrue(clock(144.0, 20.0))
        self.assertFalse(clock(144.0, 0.0))
        self.assertFalse(clock(144.0, 1000.0))
        self.assertFalse(clock(1000.0, 144.0))
        # Only a real display can lose refreshes.
        self.assertFalse(clock(74.2, 92.2))
        self.assertTrue(clock(74.2, 92.2, simulated=False))
        self.assertFalse(clock(1000.0, 144.0, simulated=False))

    def test_interpolation_off(self):
        for text, bad in (
            ("VRR presentation active, disabling interpolation", True),
            ("Frame generation active, disabling interpolation", True),
            ("Detected fps ratio 0.0000 below threshold 0.0100, disabling "
             "interpolation", False),
        ):
            self.assertEqual(bool(acc.find_matches([acc.INTERPOLATION_OFF], text)),
                             bad, text)

    def test_no_real_display(self):
        commands = []

        def run(command, timeout, poll):
            commands.append(command)
            return 0, False, "", 0.0, {}

        with (tempfile.TemporaryDirectory() as tmp,
              mock.patch.object(acc, "run_process", run)):
            for case in (*acc.feature_cases(True), *acc.vrr_cases(REPO),
                         *acc.display_timing_cases(REPO)):
                acc.run_case(Path("mpv"), Path("x"), case, "warp",
                             Path(tmp) / "x.log", 1, REPO)
                simulated = [arg for arg in commands[-1]
                             if arg.startswith("--d3d12-test-display=")]
                self.assertEqual(simulated, [] if case.measurement else
                                 ["--d3d12-test-display=144"], case.name)

    def test_resize_compiles(self):
        polar = ("fragment shader source:", "// pl_shader_sample_polar",
                 "Compiled new pass (cache miss)")
        other = ("fragment shader source:", "// something else",
                 "Compiled new pass (cache miss)")
        mark = "D3D12 ewa resize: {} ok".format

        def check(warm=(), playing=(), pausing=(), paused=()):
            return acc.check_no_resize_compiles(log(
                *warm, mark("playing step 1"), *playing, mark("playing"), *pausing,
                mark("paused step 1"), *paused, mark("paused")))[0]

        self.assertTrue(check(warm=polar, playing=other, pausing=polar))
        self.assertFalse(check(playing=polar))
        self.assertFalse(check(paused=polar))
        self.assertFalse(acc.check_no_resize_compiles(log(*other))[0])


class Measurements(unittest.TestCase):
    CONTROL = {"rate_hz": 143.9, "longest_gap_ms": 7.0}

    def test_doubts(self):
        self.assertEqual(acc.timing_doubts(144.0, self.CONTROL, 0.02, 0.4), [])
        for arguments in (
            (144.0, None, 0.02, 0.4),
            (None, self.CONTROL, 0.02, 0.4),
            (144.0, {**self.CONTROL, "rate_hz": 120.0}, 0.02, 0.4),
            (144.0, self.CONTROL, 0.5, 0.6),
            (144.0, self.CONTROL, 0.02, 0.97),
            (144.0, self.CONTROL, None, None),
        ):
            with self.subTest(arguments=arguments):
                self.assertEqual(len(acc.timing_doubts(*arguments)), 1)


@unittest.skipUnless(hidden_desktop.AVAILABLE, "Windows only")
class HiddenDesktop(unittest.TestCase):
    TOOL = str(REPO / "TOOLS" / "hidden_desktop.py")
    NAME = ("import ctypes; u=ctypes.windll.user32; "
            "k=ctypes.windll.kernel32; b=ctypes.create_unicode_buffer(99); "
            "u.GetThreadDesktop.restype=ctypes.c_void_p; "
            "u.GetUserObjectInformationW(ctypes.c_void_p("
            "u.GetThreadDesktop(k.GetCurrentThreadId())),2,b,198,None); "
            "print('desktop', b.value, flush=True); ")

    def test_children_are_on_it(self):
        inner = self.NAME + "import subprocess, sys; "
        code = (inner + "subprocess.run([sys.executable, '-c', " +
                repr(self.NAME) + "]); sys.exit(7)")
        proc = subprocess.run([sys.executable, self.TOOL, sys.executable, "-c",
                               code], capture_output=True, text=True)
        names = re.findall(r"desktop (\S+)", proc.stdout)
        self.assertEqual(proc.returncode, 7, proc.stderr)
        self.assertEqual(len(names), 2, proc.stdout + proc.stderr)
        self.assertTrue(names[0].startswith("mpv-tests-"), names)
        self.assertEqual(names[0], names[1])

    def test_nothing_outlives_it(self):
        with tempfile.TemporaryDirectory() as tmp:
            pid_file = Path(tmp) / "pid"
            code = ("import os, pathlib, time; "
                    f"p = pathlib.Path({str(pid_file)!r}); "
                    "p.with_suffix('.tmp').write_text(str(os.getpid())); "
                    "p.with_suffix('.tmp').rename(p); time.sleep(600)")
            proc = subprocess.Popen([sys.executable, self.TOOL, sys.executable,
                                     "-c", code])
            while not pid_file.exists():
                self.assertIsNone(proc.poll())
                time.sleep(0.02)
            pid = int(pid_file.read_text())
            kernel32 = hidden_desktop._kernel32
            kernel32.OpenProcess.restype = ctypes_handle()
            child = kernel32.OpenProcess(0x100000, False, pid)  # SYNCHRONIZE
            self.assertTrue(child)
            proc.kill()
            proc.wait()
            # Returns 0 once the child has ended.
            self.assertEqual(kernel32.WaitForSingleObject(child, 60000), 0)
            kernel32.CloseHandle(child)


def ctypes_handle():
    from ctypes import wintypes
    return wintypes.HANDLE


if __name__ == "__main__":
    unittest.main()
