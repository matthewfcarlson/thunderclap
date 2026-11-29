#!/usr/bin/env python3
"""The 64-bit native front ends (MS C++ ABI, `*-pc-windows-msvc`) that the x64 gate's syntax pass compiles every
changed TU with (tools/x64_gate.py native_front; CLAUDE.md "64-bit gate"). The flags are the shelved native links'
(tools/native_mac.py FRONT, tools/native_elf.py flags(); those tools were removed 2026-11-29, last in 259ef1d11).
The output switches (-S -emit-llvm) are the callers' to drop or keep.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import clang_probe as cp  # noqa: E402

# arm64 macOS's front end (android-arm64 shares it; only its compiler, the NDK's clang, differs)
FRONT = (["--target=aarch64-pc-windows-msvc", "-fms-extensions", "-fms-compatibility",
          "-fms-compatibility-version=13.10", "-std=c++14", "-O0", "-S", "-emit-llvm"]
         + cp.NATIVE + ["-fcheck-new", "-ffp-eval-method=double", "-ffp-contract=off"] + cp.W64)
# each target's front-end triple
TRIPLES = {"macos-arm64": "aarch64-pc-windows-msvc", "linux-x64": "x86_64-pc-windows-msvc",
           "android-arm64": "aarch64-pc-windows-msvc"}


def front(target):
    """TARGET's front-end flags: FRONT with TARGET's triple. x86-64 also keeps frame pointers (the x86-64 Windows
    front end leaves them out; the arm64 ones keep them)."""
    f = ["--target=" + TRIPLES[target]] + [x for x in FRONT if not x.startswith("--target=")]
    if target == "linux-x64":
        f.append("-fno-omit-frame-pointer")
    return f


def cxx(target):
    """The clang++ argv prefix for TARGET's front end (the tree's LLVM; android-arm64 would take the NDK's)."""
    return [cp.tool("clang++")]
