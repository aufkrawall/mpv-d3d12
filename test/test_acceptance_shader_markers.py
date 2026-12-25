#!/usr/bin/env python3
"""Guards the shader text that the EWA anti-ringing acceptance cases look for.

libplacebo's debug log only shows generated names for shader variables, so the
cases can match GLSL statements only. Checks that the marker still exists in
the sampler, and inside the block that depends on anti-ringing: without that,
the cases would either fail for no reason or pass without anti-ringing.
"""

import importlib.util
import pathlib
import re
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent
SAMPLER = REPO / "subprojects" / "libplacebo" / "src" / "shaders" / "sampling.c"
SPEC = importlib.util.spec_from_file_location(
    "d3d12_acceptance", REPO / "TOOLS" / "d3d12-acceptance.py")
acc = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(acc)


def main() -> int:
    marker = acc.POLAR_ANTIRING_MARKER
    cases = [c for c in acc.feature_cases(True)
             if c.name.startswith("ewa-lanczos-") and c.name.endswith("-antiring")]
    assert len(cases) == 3, [c.name for c in cases]
    for case in cases:
        assert marker in case.required, case.name

    if not SAMPLER.is_file():
        print("SKIP: libplacebo is not built from subprojects/")
        return 77

    source = SAMPLER.read_text(encoding="utf-8")
    start = source.index("static void polar_sample_loops(")
    body = source[start:source.index("\n}\n", start)]
    before, guard, block = body.partition("if (antiring > 0) {")
    assert guard, "the anti-ringing condition was not found"
    assert re.search(marker, block), "marker missing from the anti-ringing code"
    assert not re.search(marker, before), "marker does not depend on anti-ringing"
    return 0


if __name__ == "__main__":
    sys.exit(main())
