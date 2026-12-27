#!/usr/bin/env python3
"""SYS-04: builds and runs nv12_turn_test.cpp (the display scaler's NV12 turn-and-scale loop) with the sanitizers on."""
import os
import shutil
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def main():
    cxx = shutil.which("clang++") or shutil.which("c++")
    if not cxx:
        print("test_nv12_turn: no C++ compiler, skipped")
        return 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "t")
        subprocess.run([cxx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-fsanitize=address,undefined",
                        "-I", os.path.join(REPO, "xnu/src"), os.path.join(REPO, "tools/tests/nv12_turn_test.cpp"),
                        "-o", exe], check=True)
        return subprocess.run([exe]).returncode


if __name__ == "__main__":
    sys.exit(main())
