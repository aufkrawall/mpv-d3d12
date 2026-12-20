#!/usr/bin/env python3
"""Committed tests for the VRR auto acceptance post-checks.

Pins check_vrr_auto_transition and check_vrr_presents_paced from
TOOLS/d3d12-acceptance.py against synthetic log captures:

  * per-monitor outcome correlation (a refusal on one monitor neither masks
    nor fails an engagement on another),
  * engagement followed by confirmation revert is a failure,
  * retry after a display-mode change that ends locked still passes,
  * legacy captures without monitor tokens fall back to one bucket,
  * duplicated log-file+console captures and truncated console tails cannot
    invent or hide outcomes (event scanning uses log-file-formatted lines),
  * pacing is judged per engagement interval, so one converged interval
    cannot mask a later un-paced one.

Exits non-zero if any scenario disagrees with the expected verdict.
"""

import importlib.util
import pathlib
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent
SPEC = importlib.util.spec_from_file_location(
    "d3d12_acceptance", REPO / "TOOLS" / "d3d12-acceptance.py")
acc = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(acc)

check_auto = acc.check_vrr_auto_transition
check_paced = acc.check_vrr_presents_paced


def L(body: str, t: float = 12.345) -> str:
    """A --log-file line: "[%8.3f][%c][%s] <text>" (common/msg.c)."""
    return f"[{t:8.3f}][i][vo/gpu-next/d3d12] D3D12 VRR: {body}\n"


def S(body: str, t: float = 13.0) -> str:
    """A stats-overlay sync line as it lands in the log file."""
    return f"[{t:8.3f}][i][d3d12-stats-overlay] {body}\n"


def C(body: str) -> str:
    """The console copy of a VRR line: same text, no log-file prefix."""
    return f"[info] D3D12 VRR: {body}\n"


def CS(body: str) -> str:
    """The console copy of a sync line."""
    return f"[info] {body}\n"


REFUSE1 = ("auto not engaging, the monitor states no variable-refresh range "
           "in its EDID (monitor 1, range 0.0-0.0 Hz); "
           "--d3d12-vrr=yes forces managed VRR")
REFUSE2 = ("auto not engaging, the monitor states its adaptive-sync range "
           "only in a DisplayID 2.0 block, which mpv does not parse "
           "(monitor 2, range 48.0-144.0 Hz); "
           "--d3d12-vrr=yes forces managed VRR")
ENGAGE1 = ("engaged, declaring 120.000 Hz presentation rate (display "
           "reported 144.000 Hz, sync interval 0 + ALLOW_TEARING, monitor 1)")
ENGAGE2 = ("engaged, declaring 72.000 Hz presentation rate (display "
           "reported 144.000 Hz, sync interval 0 + ALLOW_TEARING, monitor 2)")
LOCKED1 = "display locked at 119.940 Hz (target 120.000 Hz, monitor 1)"
LOCKED2 = "display locked at 71.970 Hz (target 72.000 Hz, monitor 2)"
REVERT1 = ("display did not follow the declared 120.000 Hz (measured "
           "144.000 Hz, panel nominal 144.000 Hz, monitor 1); VRR is "
           "probably disabled for mpv in the driver profile. Reverting to "
           "synchronized presentation")
DISENGAGE1 = ("disengaged (display did not follow the presented rate), back "
              "to sync interval 1 (monitor 1)")
DISENGAGE_RATE1 = ("disengaged (display refresh rate changed), back to sync "
                   "interval 1 (monitor 1)")
DISENGAGE2 = ("disengaged (display monitor changed), back to sync interval "
              "1 (monitor 2)")
RETARGET1 = "retargeting to 96.000 Hz for 24.000 fps content"
PACED_OK = ("D3D12 sync: nominal 120.000 Hz, estimated 119.990 Hz, jitter "
            "0.0010, gpu peak 3.00 ms, VRR on, delayed 0, mistimed 0, "
            "output drops 0")
PACED_OK2 = ("D3D12 sync: nominal 72.000 Hz, estimated 71.990 Hz, jitter "
             "0.0010, gpu peak 3.00 ms, VRR on, delayed 0, mistimed 0, "
             "output drops 0")
PACED_BAD = ("D3D12 sync: nominal 120.000 Hz, estimated 144.000 Hz, jitter "
             "0.5000, gpu peak 3.00 ms, VRR on, delayed 3, mistimed 1, "
             "output drops 0")
# Legacy bodies without a monitor token (pre-identity logs).
ENGAGE_LEGACY = ("engaged, declaring 120.000 Hz presentation rate (display "
                 "reported 144.000 Hz, sync interval 0 + ALLOW_TEARING)")
LOCKED_LEGACY = "display locked at 119.940 Hz (target 120.000 Hz)"
REFUSE_LEGACY = ("auto not engaging, the monitor states no variable-refresh "
                 "range in its EDID; --d3d12-vrr=yes forces managed VRR")


def dupe(log: str) -> str:
    """Simulate run_case()'s combined capture: log file + console copy.

    The console copy carries the same event bodies without the log-file
    prefix, appended after the whole log file.
    """
    console = []
    for line in log.splitlines():
        body = line.split("] ", 3)[-1]
        if body.startswith("D3D12 VRR: "):
            console.append(C(body[len("D3D12 VRR: "):]))
        elif body.startswith("D3D12 sync: "):
            console.append(CS(body))
    return log + "".join(console)


SCENARIOS = [
    # (name, check, combined, expected_pass)
    ("refusal only", check_auto, L(REFUSE1), True),
    ("refusal only (displayid source)", check_auto, L(REFUSE2), True),
    ("refusal on 1, engage+locked+paced on 2", check_auto,
     L(REFUSE1) + L(ENGAGE2, 13) + L(LOCKED2, 14) + S(PACED_OK2, 15), True),
    ("refusal on 1 then engage on 1", check_auto,
     L(REFUSE1) + L(ENGAGE1, 13) + L(LOCKED1, 14) + S(PACED_OK, 15), False),
    ("engage+revert on 1", check_auto,
     L(ENGAGE1) + L(REVERT1, 13) + L(DISENGAGE1, 14), False),
    ("engage+locked, then engage+revert on 1", check_auto,
     L(ENGAGE1) + L(LOCKED1, 13) + S(PACED_OK, 14) +
     L(ENGAGE1, 15) + L(REVERT1, 16) + L(DISENGAGE1, 17), False),
    ("revert then re-engage+locked (retry after mode change)", check_auto,
     L(ENGAGE1) + L(REVERT1, 13) + L(DISENGAGE1, 14) +
     L(ENGAGE1, 15) + L(LOCKED1, 16) + S(PACED_OK, 17), True),
    ("engage with no outcome", check_auto, L(ENGAGE1), False),
    ("no events at all", check_auto, L("unrelated line"), False),
    ("legacy refusal + legacy engage (one unidentified bucket)", check_auto,
     L(REFUSE_LEGACY) + L(ENGAGE_LEGACY, 13) + L(LOCKED_LEGACY, 14) +
     S(PACED_OK, 15), False),
    ("legacy engage+locked+paced", check_auto,
     L(ENGAGE_LEGACY) + L(LOCKED_LEGACY, 13) + S(PACED_OK, 14), True),
    ("two refusals on different monitors", check_auto,
     L(REFUSE1) + L(REFUSE2, 13), True),
    ("locked but no pacing line after (EOF at lock)", check_auto,
     L(ENGAGE1) + L(LOCKED1, 13), False),
    ("locked followed by non-converged pacing only", check_auto,
     L(ENGAGE1) + L(LOCKED1, 13) + S(PACED_BAD, 14), False),
    # F6: duplicated log-file+console capture must not change verdicts.
    ("duplicated capture, passing shape", check_auto,
     dupe(L(REFUSE1) + L(ENGAGE2, 13) + L(LOCKED2, 14) + S(PACED_OK2, 15)),
     True),
    ("duplicated capture, failing shape", check_auto,
     dupe(L(ENGAGE1) + L(REVERT1, 13) + L(DISENGAGE1, 14)), False),
    # F6: a console tail truncated before the outcome must not invent a
    # missing outcome (the old whole-capture scan failed this shape: the
    # duplicated terminal 'engaged' line became last_engage with no outcome
    # after it).
    ("truncated console tail keeps the log-file verdict", check_auto,
     L(ENGAGE2, 12) + L(LOCKED2, 13) + S(PACED_OK2, 14) + C(ENGAGE2), True),
    # F6: console-only capture (no log-file lines) falls back to all lines.
    ("console-only capture, passing shape", check_auto,
     C(REFUSE1) + C(ENGAGE2) + C(LOCKED2) + CS(PACED_OK2), True),
    ("console-only capture, failing shape", check_auto,
     C(ENGAGE1) + C(REVERT1) + C(DISENGAGE1), False),
    # F7: one converged interval must not mask a later un-paced one.
    ("later un-paced interval is not masked", check_auto,
     L(ENGAGE1) + L(LOCKED1, 13) + S(PACED_OK, 14) + L(DISENGAGE_RATE1, 15) +
     L(ENGAGE2, 16) + L(LOCKED2, 17) + S(PACED_BAD, 18), False),
    ("pacing segment ends at retarget", check_auto,
     L(ENGAGE1) + L(LOCKED1, 13) + S(PACED_OK, 14) + L(RETARGET1, 15) +
     S(PACED_BAD, 16), True),
    # check_vrr_presents_paced (yes-mode case) interval scoping.
    ("paced: single converged engagement", check_paced,
     L(ENGAGE1) + S(PACED_OK, 13), True),
    ("paced: single un-paced engagement", check_paced,
     L(ENGAGE1) + S(PACED_BAD, 13), False),
    ("paced: later un-paced interval is not masked", check_paced,
     L(ENGAGE1) + S(PACED_OK, 13) + L(DISENGAGE_RATE1, 14) +
     L(ENGAGE1, 15) + S(PACED_BAD, 16), False),
    ("paced: engagement with no sync line at all", check_paced,
     L(ENGAGE1), False),
    ("paced: duplicated capture still passes", check_paced,
     dupe(L(ENGAGE1) + S(PACED_OK, 13)), True),
]


def main() -> int:
    failed = 0
    for name, check, combined, expected in SCENARIOS:
        ok, failures = check(combined)
        status = "ok  " if ok == expected else "FAIL"
        if ok != expected:
            failed += 1
        print(f"{status} {name}: passed={ok} expected={expected} "
              f"{failures if failures else ''}")
    print(f"{len(SCENARIOS) - failed}/{len(SCENARIOS)} scenarios passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
