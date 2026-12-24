"""Compares builds or settings of Furl with each other, and with zstd, while they take turns. That shows differences of a few percent
even on a PC that has other things to do, where one after the other would not.

    python bench/ab.py a|x RUNS INPUT[,INPUT...] "target\\release\\furl.exe -2" "old\\furl.exe -2 NAME=VALUE" "zstd.exe -T0" ...

a packs, x unpacks what each program has packed before. NAME=VALUE goes to the environment. Shows size, wall time (best, lower quarter,
middle) and processor time (middle). Inputs are single files. --keep-order: do not change who begins.
"""
import ctypes, os, shutil, subprocess, sys, tempfile, time
from ctypes import wintypes

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))
import benchlock

k = ctypes.WinDLL("kernel32")
k.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.c_void_p] * 4


def run(command, settings):
    start = time.perf_counter()
    p = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL,
                         env=dict(os.environ, **settings), creationflags=subprocess.HIGH_PRIORITY_CLASS)
    p.wait()
    wall = time.perf_counter() - start
    if p.returncode:
        sys.exit(f"{command} failed with {p.returncode}")
    t = [ctypes.c_ulonglong() for _ in range(4)]
    k.GetProcessTimes(int(p._handle), *[ctypes.byref(x) for x in t])
    return wall * 1e3, t[2].value / 1e4, t[3].value / 1e4


def main():
    args = [a for a in sys.argv[1:] if a != "--keep-order"]
    if len(args) < 4 or args[0] not in ("a", "x"):
        sys.exit(__doc__)
    unpack, runs, inputs = args[0] == "x", int(args[1]), args[2].split(",")
    programs = []
    for text in args[3:]:
        exe, *rest = text.split()
        programs.append((text, os.path.abspath(exe) if os.path.dirname(exe) else exe, [r for r in rest if "=" not in r],
                         dict(r.split("=", 1) for r in rest if "=" in r)))
    benchlock.normal_io_priority()
    for source in map(os.path.abspath, inputs):
        name, work = os.path.basename(source), tempfile.mkdtemp(prefix="furl-ab-")
        try:
            def pack(i):
                _, exe, options, settings = programs[i]
                archive = os.path.join(work, f"{i}.arc")
                if os.path.exists(archive):
                    os.remove(archive)
                zstd = "zstd" in os.path.basename(exe)
                command = [exe, "-q", "-f", *options, source, "-o", archive] if zstd else [exe, "a", *options, "-q", archive, source]
                return run(command, settings), os.path.getsize(archive)

            def restore(i):
                _, exe, _, settings = programs[i]
                archive, folder = os.path.join(work, f"{i}.arc"), os.path.join(work, "out")
                if os.path.exists(os.path.join(folder, name)):
                    os.remove(os.path.join(folder, name))
                os.makedirs(folder, exist_ok=True)
                zstd = "zstd" in os.path.basename(exe)
                command = ([exe, "-q", "-f", "-d", archive, "-o", os.path.join(folder, name)] if zstd else
                           [exe, "x", "-q", "-y", "-o", folder, archive])
                return run(command, settings)

            sizes = [pack(i)[1] for i in range(len(programs))]
            results = [[] for _ in programs]
            for turn in range(runs):
                for i in range(len(programs)):
                    i = i if "--keep-order" in sys.argv else (i + turn) % len(programs)
                    results[i].append(restore(i) if unpack else pack(i)[0])
            for (text, *_), size, r in zip(programs, sizes, results):
                wall = sorted(x[0] for x in r)
                middle = lambda column: sorted(x[column] for x in r)[len(r) // 2]
                print(f"{name[:16]:16} {args[0]} {text[-44:]:44} {size:>13,}  wall {wall[0]:5.0f} / {wall[len(wall) // 4]:5.0f} / "
                      f"{wall[len(wall) // 2]:5.0f} ms, system {middle(1):5.0f}, program {middle(2):6.0f}", flush=True)
        finally:
            shutil.rmtree(work, ignore_errors=True)


main()
