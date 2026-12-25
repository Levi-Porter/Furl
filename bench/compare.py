"""Fair comparison of Furl, 7-Zip and zstd on the same input: size, time to pack and to unpack, memory.

    python bench/compare.py [-n RUNS] [--slow] [--quick] [--cores N] [--furl PATH] [--7z PATH] [--zstd PATH] [--out table.md] [--json FILE] input...

Inputs are files or folders. zstd only knows single files, so for a folder it works together with the tar.exe of Windows, connected
by a pipe: tar | zstd to pack, zstd | tar to unpack. The tools take turns, run one at a time a little above normal priority (tools/benchlock.py), read from and
write to the same disk, and everything unpacked is compared with the original. Files are in the system's cache for all
of them. The best and the middle one of all runs are shown; slow settings run less often. --slow adds the strongest
settings of the other tools, --quick leaves out all slow ones. --cores gives every tool only so many cores, with both of
their threads. --json brings a file with the numbers up to date, from which bench/chart.py draws the chart in the README.
"""
import argparse, ctypes, filecmp, json, os, shutil, statistics, subprocess, sys, tempfile, time
from ctypes import wintypes

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))
import benchlock


class Counters(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("faults", wintypes.DWORD)] + [
        (n, ctypes.c_size_t) for n in ("peak_ws", "ws", "a", "b", "c", "d", "pagefile", "peak_pagefile")]


def run(commands):
    """Wall time, processor time and peak memory of programs that are connected by pipes, the last one's output is not wanted."""
    start = time.perf_counter()
    running, source = [], subprocess.DEVNULL
    for i, command in enumerate(commands):
        last = i + 1 == len(commands)
        p = subprocess.Popen(command, stdin=source, stdout=subprocess.DEVNULL if last else subprocess.PIPE,
                             stderr=subprocess.PIPE if last else subprocess.DEVNULL, creationflags=subprocess.ABOVE_NORMAL_PRIORITY_CLASS)
        if i:
            source.close()  # it belongs to the new program alone, which notices when the other one ends
        source = p.stdout
        running.append(p)
    error = running[-1].stderr.read()
    codes = [p.wait() for p in running]
    wall = time.perf_counter() - start
    if any(codes):
        sys.exit(f"{commands} failed: {error.decode('utf-8', 'replace')[-500:]}")
    kernel = ctypes.WinDLL("kernel32")
    kernel.GetProcessTimes.argtypes = [ctypes.c_void_p] + [ctypes.c_void_p] * 4
    psapi = ctypes.WinDLL("psapi")
    psapi.GetProcessMemoryInfo.argtypes = [ctypes.c_void_p, ctypes.c_void_p, wintypes.DWORD]
    cpu = peak = 0
    for p in running:
        t = [ctypes.c_ulonglong() for _ in range(4)]
        kernel.GetProcessTimes(int(p._handle), *[ctypes.byref(x) for x in t])
        memory = Counters(cb=ctypes.sizeof(Counters))
        psapi.GetProcessMemoryInfo(int(p._handle), ctypes.byref(memory), memory.cb)
        cpu += (t[2].value + t[3].value) / 1e7
        peak += memory.peak_ws
    return wall, cpu, peak


def size_of(path):
    if os.path.isfile(path):
        return os.path.getsize(path), 1
    total = files = 0
    for folder, _, names in os.walk(path):
        for n in names:
            total += os.path.getsize(os.path.join(folder, n))
            files += 1
    return total, files


def same(a, b):
    if os.path.isfile(a):
        return filecmp.cmp(a, b, shallow=False)
    c = filecmp.dircmp(a, b)
    if c.left_only or c.right_only or c.funny_files:
        return False
    if filecmp.cmpfiles(a, b, c.common_files, shallow=False)[1:] != ([], []):
        return False
    return all(same(os.path.join(a, d), os.path.join(b, d)) for d in c.common_dirs)


def processors():
    """How many this script and all that it starts may use. Others can limit that, and Python does not notice."""
    ours, all_of_them = ctypes.c_size_t(), ctypes.c_size_t()
    k32 = benchlock.k32
    k32.GetProcessAffinityMask.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p]
    k32.GetProcessAffinityMask(k32.GetCurrentProcess(), ctypes.byref(ours), ctypes.byref(all_of_them))
    return ours.value.bit_count()


def write_down(path, name, raw, files, results, o):
    """The numbers of one input, in place of older ones."""
    everything = {"inputs": {}}
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            everything = json.load(f)
    version = subprocess.run([o.furl, "--version"], capture_output=True, text=True).stdout.strip()
    rounded = lambda times: [round(min(times), 3), round(statistics.median(times), 3)]
    everything["inputs"][name] = dict(
        bytes=raw, files=files, furl=version, day=time.strftime("%Y-%m-%d"), threads=processors(),
        tools={tool: dict(size=r["size"], pack=rounded(r["pack"]), unpack=rounded(r["unpack"]), memory=[round(r["memory"] / 1e6), round(r["memory_x"] / 1e6)],
                          runs=len(r["pack"])) for tool, r in results.items()})
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(everything, f, indent=1)
        f.write("\n")


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    a.add_argument("inputs", nargs="+")
    a.add_argument("-n", type=int, default=9)
    a.add_argument("--slow", action="store_true")
    a.add_argument("--quick", action="store_true")
    a.add_argument("--cores", type=int, default=0)
    a.add_argument("--furl", default=os.path.join(root, "target", "release", "furl.exe"))
    a.add_argument("--7z", dest="seven", default=r"C:\Program Files\7-Zip\7z.exe")
    a.add_argument("--zstd", default=shutil.which("zstd") or "")
    a.add_argument("--work", default=tempfile.gettempdir())
    a.add_argument("--out")
    a.add_argument("--json")
    o = a.parse_args()
    benchlock.normal_io_priority()
    if o.cores:  # inherited by everything that is started from here
        k32 = benchlock.k32
        k32.SetProcessAffinityMask.argtypes = [wintypes.HANDLE, ctypes.c_size_t]
        k32.SetProcessAffinityMask(k32.GetCurrentProcess(), (1 << 2 * o.cores) - 1)

    # Commands to pack and to unpack, end of the name; {i} input, {p} folder it is in, {n} its name, {o} archive, {d} empty folder.
    # With tar, the first one of them for a file and the second one for a folder.
    tar = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32", "tar.exe")
    furl = lambda level: ([[o.furl, "a", "-q", level, "{o}.furl", "{i}"]], [[o.furl, "x", "-q", "-y", "{o}.furl", "-o", "{d}"]], ".furl")
    seven = lambda *s: ([[o.seven, "a", *s, "-bso0", "-bsp0", "-y", "{o}.7z", "{i}"]], [[o.seven, "x", "-bso0", "-bsp0", "-y", "{o}.7z", "-o{d}"]], ".7z")
    zstd = lambda *s: (([[o.zstd, "-q", "-f", *s, "{i}", "-o", "{o}.zst"]], [[tar, "-cf", "-", "-C", "{p}", "{n}"], [o.zstd, "-q", "-f", *s, "-", "-o", "{o}.zst"]]),
                       ([[o.zstd, "-q", "-f", "-d", "{o}.zst", "-o", "{d}/{n}"]], [[o.zstd, "-q", "-d", "-c", "{o}.zst"], [tar, "-xf", "-", "-C", "{d}"]]), ".zst")
    tools = [("Furl -1", furl("-1"), 1), ("Furl -2 (default)", furl("-2"), 1), ("Furl -3", furl("-3"), .5)]
    if o.zstd:
        tools += [("zstd (default, -3)", zstd(), 1), ("zstd -T0", zstd("-T0"), 1), ("zstd -1", zstd("-1"), 1),
                  ("zstd -19 -T0", zstd("-19", "-T0"), .12)]
    if o.quick:
        tools = [t for t in tools if "-19" not in t[0]]
    else:
        tools += [("7-Zip (default, -mx5)", seven("-mx5"), .12), ("7-Zip -mx9", seven("-mx9"), .01)]
    if o.slow:
        if o.zstd:
            tools += [("zstd --ultra -22 -T0", zstd("--ultra", "-22", "-T0"), .01)]
        tools += [("7-Zip -mx9, one solid block", seven("-mx9", "-ms=on", "-md=256m"), .01)]

    lines = []
    for source in o.inputs:
        source = os.path.abspath(source)
        raw, files = size_of(source)
        work = tempfile.mkdtemp(prefix="furl-compare-", dir=o.work)
        before = processors()
        try:
            results = {}
            for name, (pack, unpack, end), share in tools:
                if isinstance(pack, tuple):
                    pack, unpack = pack[os.path.isdir(source)], unpack[os.path.isdir(source)]
                    name = name.replace("zstd", "tar + zstd") if os.path.isdir(source) else name
                results[name] = dict(pack=[], unpack=[], size=0, memory=0, runs=max(1, round(o.n * share)), commands=(pack, unpack, end))
            for turn in range(o.n):
                for name, r in results.items():
                    if turn >= r["runs"]:
                        continue
                    pack, unpack, end = r["commands"]
                    archive = os.path.join(work, "archive")
                    folder = os.path.join(work, "unpacked")
                    os.mkdir(folder)
                    fill = lambda commands: [[x.format(i=source, p=os.path.dirname(source), o=archive, d=folder, n=os.path.basename(source)) for x in c] for c in commands]
                    wall, cpu, memory = run(fill(pack))
                    r["pack"].append(wall)
                    r["cpu"] = cpu
                    r["memory"] = memory
                    r["size"] = os.path.getsize(archive + end)
                    wall, cpu, r["memory_x"] = run(fill(unpack))
                    r["unpack"].append(wall)
                    if turn == 0:
                        if not same(source, os.path.join(folder, os.path.basename(source))):
                            sys.exit(f"{name}: what was unpacked differs from the original")
                    os.remove(archive + end)
                    shutil.rmtree(folder)
            title = f"{os.path.basename(source)}: {raw:,} bytes" + (f" in {files:,} files" if files > 1 else "")
            lines += [f"### {title}", "", "| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |", "|---|---:|---:|---:|---:|---:|---:|---:|"]
            for name, r in results.items():
                p, u = min(r["pack"]), min(r["unpack"])
                lines.append(f"| {name} | {r['size']:,} | {100 * r['size'] / raw:.2f} % | {p:.3f} / {statistics.median(r['pack']):.3f} s | {raw / p / 1e6:,.0f} | "
                             f"{u:.3f} / {statistics.median(r['unpack']):.3f} s | {raw / u / 1e6:,.0f} | {r['memory'] / 1e6:,.0f} / {r['memory_x'] / 1e6:,.0f} MB |")
            lines.append("")
            print("\n".join(lines[-len(results) - 5:]), flush=True)
            if processors() != before:
                print(f"NOT VALID: first there were {before} processors, then {processors()}", flush=True)
            elif o.json:
                write_down(o.json, os.path.basename(source), raw, files, results, o)
        finally:
            shutil.rmtree(work, ignore_errors=True)
    if o.out:
        with open(o.out, "w", encoding="utf-8") as f:
            f.write("\n".join(lines))


main()
