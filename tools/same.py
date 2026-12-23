"""Checks that two builds of furl.exe make the same archives, whatever compiler they come from and however many threads they use.

    python tools/same.py a/furl.exe b/furl.exe [--rounds N] [files or folders...]

Without files it makes up contents of all kinds. Archives are compared from the first block up to the index: that holds the
time at which the archive was made.
"""
import os, random, struct, subprocess, sys, tempfile

args, rounds = sys.argv[1:], 200
if "--rounds" in args:
    i = args.index("--rounds")
    rounds = int(args[i + 1])
    del args[i:i + 2]
if len(args) < 2:
    sys.exit(__doc__)
one, two, inputs = os.path.abspath(args[0]), os.path.abspath(args[1]), args[2:]


def payload(exe, level, threads, source, archive):
    if os.path.exists(archive):
        os.remove(archive)
    subprocess.run([exe, "a", "-q", f"-{level}", "-t", str(threads), archive, source], check=True)
    with open(archive, "rb") as f:
        data = f.read()
    return data[64:struct.unpack("<Q", data[16:24])[0]]


def made_up(r):
    n = r.choice([100, 5000, 70_000, 600_000, 3_000_000])
    kind = r.randrange(6)
    words = [bytes(r.choices(b"etaoinshrdlucmfwypvbgkjqxz", k=r.randrange(2, 11))) for _ in range(r.choice([20, 300, 3000]))]
    if kind == 0:
        return b" ".join(r.choices(words, k=n // 6))
    if kind == 1:
        return b"".join(b"%s.%s(%d, \"%s\");\n" % (r.choice(words), r.choice(words), r.randrange(100), r.choice(words)) for _ in range(n // 30))
    if kind == 2:
        return b"".join(struct.pack("<IIhh", i, 1000 + 7 * i + r.randrange(5), r.randrange(300), 1) for i in range(n // 12))
    if kind == 3:
        return bytes(r.choices(bytes(range(256)), weights=[1 + (k % 16 == 0) * 8 for k in range(256)], k=n))
    if kind == 4:
        with open(r.choice([one, two, sys.executable]), "rb") as f:
            data = f.read()
        at = r.randrange(max(1, len(data) - n))
        return data[at:at + n]
    b = bytearray(r.randbytes(300))
    while len(b) < n:
        at = r.randrange(len(b))
        b += b[at:at + r.randrange(4, 400)] + (r.randbytes(r.randrange(6)) if r.random() < 0.5 else b"")
    return bytes(b)


bad = 0
with tempfile.TemporaryDirectory() as folder:
    archive, source = os.path.join(folder, "a.furl"), os.path.join(folder, "data")
    for k in range(len(inputs) or rounds):
        if inputs:
            source = inputs[k]
        else:
            with open(source, "wb") as f:
                f.write(made_up(random.Random(k)))
        for level in (1, 2, 3):
            a, b = (payload(x, level, t, source, archive) for x, t in ((one, 0), (two, 3)))
            if a != b:
                bad += 1
                print(f"-{level} makes different archives of {source if inputs else f'number {k}'}: {len(a)} and {len(b)} bytes")
print("all the same" if not bad else f"{bad} differ")
sys.exit(bad != 0)
