"""Size and speed of archives of all kinds, made by Furl and by 7-Zip from the same folder.

    python bench/formats.py [-n RUNS] [--furl PATH] [--7z PATH] folder

7-Zip makes ZIP and 7z in one go. For .tar.gz and the like it would have to be started twice, so it is left out there. Unpacking is
timed without writing files (the test of the archive). The best of all runs is shown. Run it through tools/benchlock.py.
"""
import argparse, os, shutil, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))
import benchlock


def best(n, command, before=lambda: None):
    times = []
    for _ in range(n):
        before()
        start = time.perf_counter()
        r = subprocess.run(command, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, creationflags=subprocess.ABOVE_NORMAL_PRIORITY_CLASS)
        times.append(time.perf_counter() - start)
        if r.returncode:
            sys.exit(f"{command} failed: {r.stderr.decode('utf-8', 'replace')[-500:]}")
    return min(times)


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    a.add_argument("folder")
    a.add_argument("-n", type=int, default=3)
    a.add_argument("--furl", default=os.path.join(root, "build", "release", "bin", "furl.exe"))
    a.add_argument("--7z", dest="seven", default=r"C:\Program Files\7-Zip\7z.exe")
    o = a.parse_args()
    benchlock.normal_io_priority()
    source = os.path.abspath(o.folder)
    raw = sum(os.path.getsize(os.path.join(d, f)) for d, _, names in os.walk(source) for f in names)
    work = tempfile.mkdtemp(prefix="furl-formats-")
    print(f"{raw:,} bytes\n\n| | size | pack | MB/s | unpack | MB/s |\n|---|---:|---:|---:|---:|---:|")
    try:
        rows = [(f"{kind} by Furl, {name}", kind, [o.furl, "a", "-q", level, "{}", source], [o.furl, "t", "-q", "{}"])
                for kind in ("furl", "zip", "7z", "tar.gz", "tar.xz", "tar.zst", "tar.bz2")
                for name, level in (("fast", "-1"), ("balanced", "-2"), ("maximum", "-3"))]
        rows += [(f"{kind} by 7-Zip, {level}", kind, [o.seven, "a", f"-t{kind}", level, "-bso0", "-bsp0", "{}", source], [o.seven, "t", "-bso0", "-bsp0", "{}"])
                 for kind in ("zip", "7z") for level in ("-mx1", "-mx5", "-mx9")]
        for name, kind, pack, unpack in rows:
            archive = os.path.join(work, "archive." + kind)
            there = lambda: os.path.exists(archive) and os.remove(archive)
            p = best(o.n, [x.format(archive) for x in pack], there)
            size = os.path.getsize(archive)
            u = best(o.n, [x.format(archive) for x in unpack])
            there()
            print(f"| {name} | {size:,} | {p:.2f} s | {raw / p / 1e6:,.0f} | {u:.2f} s | {raw / u / 1e6:,.0f} |", flush=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)


main()
