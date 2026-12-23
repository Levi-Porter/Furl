"""Quick one-off builds with the shipping toolchain (Clang, MSVC ABI, C++26), for experiments and benches.

    python tools/cxx.py out.exe a.cpp b.cpp [extra clang flags]
"""
import os, subprocess, sys

from vsenv import ROOT as root, environment

env = environment()
out, args = sys.argv[1], sys.argv[2:]
sys.exit(subprocess.run(
    ["clang++", "--target=x86_64-pc-windows-msvc", "-std=c++26", "-O3", "-march=x86-64-v3", "-fuse-ld=link", "-fms-runtime-lib=static",
     "-DNOMINMAX", "-DWIN32_LEAN_AND_MEAN", "-DUNICODE", "-D_UNICODE", "-D_CRT_SECURE_NO_WARNINGS",
     "-I" + os.path.join(root, "src"), "-I" + os.path.join(root, "include"), "-I" + os.path.join(root, "bench"), *args, "-o", out],
    env=env).returncode)
