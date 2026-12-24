"""Summarises what every thread did when: time per stage, and a coarse picture of who was busy when.

    cargo build --profile quick -p furl-cli --features trace
    set FURL_TRACE=log.txt, run target/quick/furl.exe, then: python tools/trace.py log.txt [COLUMNS]
"""
import sys
E = [l.rstrip("\n").split("\t") for l in open(sys.argv[1])]
R = {}  # milliseconds a stage has really been running: the rest of its time it waited, for example for memory pages
for n, _, _, _, r in E: R[n] = R.get(n, 0) + float(r)
E = [(n, int(t), float(a), float(b)) for n, t, a, b, _ in E]
end = max(b for _, _, _, b in E)
names = {}
for n, t, a, b in E:
    x = names.setdefault(n, [0, 0, 1e9, 0, 0])
    x[0] += b - a; x[1] += 1; x[2] = min(x[2], a); x[3] = max(x[3], b); x[4] = max(x[4], b - a)
print(f"{'stage':16}{'thread ms':>10}{'running':>9}{'calls':>7}{'longest':>9}{'from':>8}{'to':>8}")
for n, x in sorted(names.items(), key=lambda k: k[1][2]):
    print(f"{n:16}{x[0]:10.0f}{100 * R[n] / max(x[0], .001):7.0f} %{x[1]:7}{x[4]:9.1f}{x[2]:8.0f}{x[3]:8.0f}")
# nested spans: subtract inner ones when counting busy threads
cols = int(sys.argv[2]) if len(sys.argv) > 2 else 60; w = end / cols
print(f"\nwall {end:.0f} ms, one column = {w:.1f} ms; busy threads by stage")
order = [n for n, _ in sorted(names.items(), key=lambda k: k[1][2]) if not n.startswith("(")]
tot = [0.0] * cols
for n in order:
    v = [0.0] * cols
    for m, t, a, b in E:
        if m != n: continue
        i = int(a / w)
        while i < cols and i * w < b:
            v[i] += max(0, min(b, (i + 1) * w) - max(a, i * w)) / w; i += 1
    for i in range(cols): tot[i] += v[i]
    print(f"{n:14}|" + "".join(" " if x < .3 else (str(min(9, int(x + .5))) if x < 9.5 else chr(ord('a') + min(25, int(x) - 10))) for x in v) + "|")
print(f"{'all':14}|" + "".join(" " if x < .3 else (str(min(9, int(x + .5))) if x < 9.5 else chr(ord('a') + min(25, int(x) - 10))) for x in tot) + "|  (a=10 .. w=32)")
