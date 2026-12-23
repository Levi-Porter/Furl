"""Builds targets with the shipping preset and prints only errors, warnings and the result.

    python tools/mk.py [preset] target...
"""
import os, re, shutil, subprocess, sys

from vsenv import ROOT as root, environment

args = sys.argv[1:]
preset = args.pop(0) if args and args[0] in ("release", "msvc", "asan", "ui", "trace", "appdev") else "release"
env = environment()
cmake = r"C:\Program Files\CMake\bin\cmake.exe"
d = os.path.join(root, "build", preset)
if not os.path.exists(os.path.join(d, "build.ninja")):
    r = subprocess.run([cmake, "--preset", preset], cwd=root, env=env, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stdout + r.stderr)
r = subprocess.run([cmake, "--build", d, "-j", str(min(16, os.cpu_count() or 4))] + (["--target"] + args if args else []), cwd=root, env=env, capture_output=True, text=True, errors="replace")
seen, shown = set(), 0
for l in (r.stdout + r.stderr).splitlines():
    l = l.replace(root.replace("\\", "/") + "/", "").replace(root + "\\", "")
    if re.search(r"(error|warning)\b.*:|unresolved|LNK\d+|undefined", l) and l not in seen:
        seen.add(l)
        shown += 1
        if shown <= 30:
            print(l[:260])
if preset == "asan" and r.returncode == 0:  # its programs need this library next to them
    library = "clang_rt.asan_dynamic-x86_64.dll"
    folder = next(p for p in env["PATH"].split(os.pathsep) if os.path.exists(os.path.join(p, library)))
    shutil.copy(os.path.join(folder, library), os.path.join(d, "bin"))
print("built" if r.returncode == 0 else f"FAILED ({shown} messages)")
sys.exit(r.returncode)
