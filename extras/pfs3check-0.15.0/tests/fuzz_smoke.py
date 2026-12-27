#!/usr/bin/env python3
"""Deterministic malformed-image smoke fuzzing for pfs3check."""

from __future__ import annotations

import random
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
CHECKER = Path(os.environ.get("PFS3CHECK", ROOT / "build" / "pfs3check"))
FIXTURE = HERE / "make_fixture.py"


def main() -> None:
    cases = 500
    generator = random.Random(0x50465333)
    temp_parent = ROOT / "build"
    temp_parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pfs3check-fuzz-", dir=temp_parent) as temporary:
        directory = Path(temporary)
        clean = directory / "clean.raw"
        subprocess.run([sys.executable, str(FIXTURE), str(clean)], check=True)
        original = clean.read_bytes()
        for case in range(cases):
            candidate = bytearray(original)
            if case % 10 == 0:
                candidate = candidate[: generator.randrange(1, len(candidate))]
            else:
                mutations = 1 + generator.randrange(4)
                for _ in range(mutations):
                    offset = generator.randrange(len(candidate))
                    candidate[offset] ^= 1 << generator.randrange(8)
            path = directory / "mutated.raw"
            path.write_bytes(candidate)
            result = subprocess.run(
                [str(CHECKER), "--raw", "--metadata-only", str(path)],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                timeout=5, check=False,
            )
            if result.returncode not in (0, 1, 2):
                raise AssertionError(
                    f"case {case} terminated abnormally with {result.returncode}"
                )
    print(f"PASS: {cases} deterministic malformed/truncated image cases")


if __name__ == "__main__":
    main()
