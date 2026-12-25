"""Draws the chart in the README from measured numbers, for light and for dark pages, and writes the tables in docs/BENCHMARKS.md.

    python bench/compare.py --json docs/benchmarks.json input...      measures and writes the numbers down
    python bench/chart.py                                             docs/images/benchmarks-light.svg, -dark.svg, docs/BENCHMARKS.md

One block for every input, with a bar for every tool: size, time to pack, time to unpack. Bars begin at zero, and every one says its value, so
there are no axes. Furl has a colour, everything else is there to compare with. The tables stand between "<!-- numbers: INPUT -->" and "<!-- end -->".
"""
import json, os, re
from xml.sax.saxutils import escape

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# input, title, what it is
PANELS = [
    ("py", "A folder", "Python's source code, {mb} in {files} files"),
    ("silesia.tar", "One large file", "The Silesia corpus with mixed contents, {mb}"),
    ("packages", "Files that are packed already", "Packages for .NET, Java and Rust, which are ZIP and GZIP files, {mb} in {files} files"),
    ("bigfolder", "A large folder with much in common", "A project with all that its compiler left there, {mb} in {files} files"),
]
# names in the measurements, name in the chart, whether it is Furl
TOOLS = [
    (("Furl -1",), "Furl Fast", True),
    (("Furl -2 (default)",), "Furl Balanced", True),
    (("Furl -3",), "Furl Maximum", True),
    (("zstd (default, -3)", "tar + zstd (default, -3)"), "zstd", False),
    (("7-Zip (default, -mx5)",), "7-Zip", False),
    (("7-Zip -mx9",), "7-Zip Ultra", False),
]
COLUMNS = [("Size", lambda r: r["size"] / 1e6), ("Time to pack", lambda r: r["pack"][0]), ("Time to unpack", lambda r: r["unpack"][0])]
# Furl's coral from the app, one step for each background; all others from the usual greys
THEMES = {
    "light": dict(furl="#e0562a", other="#8d939a", ink="#191919", second="#5c6167", line="#c9ccd0"),
    "dark": dict(furl="#ff7a4d", other="#6b7178", ink="#efefef", second="#a0a6ad", line="#454b52"),
}
WIDTH, LEFT, GAP = 880, 104, 22
BAR, ROW = 12, 20
VALUE = 64  # room for the number behind a bar


def number(v, unit):
    text = f"{v:,.0f}" if v >= 99.5 else f"{v:.1f}" if v >= 9.95 else f"{v:.2f}"
    return f"{text} {unit}"


def bar(x, y, w, color):
    """Square where it begins, round where it ends."""
    w = max(w, 1.5)
    r = min(4, w / 2)
    return (f'<path fill="{color}" d="M{x:.1f} {y}h{w - r:.1f}a{r:.1f} {r:.1f} 0 0 1 {r:.1f} {r:.1f}v{BAR - 2 * r:.1f}'
            f'a{r:.1f} {r:.1f} 0 0 1 {-r:.1f} {r:.1f}h{-(w - r):.1f}z"/>')


def draw(results, theme):
    c = THEMES[theme]
    out, y = [], 0
    column = (WIDTH - LEFT - 2 * GAP) / 3
    text = lambda x, y, s, kind: out.append(f'<text x="{x:.1f}" y="{y:.1f}" class="{kind}">{escape(s)}</text>')
    right = lambda y, s: out.append(f'<text x="{WIDTH}" y="{y}" text-anchor="end">{escape(s)}</text>')
    right(18, "Shorter bars are better")
    for key, title, what in PANELS:
        if key not in results:
            continue
        r = results[key]
        size = f"{r['bytes'] / 1e9:.1f} GB" if r["bytes"] >= 1e9 else f"{r['bytes'] / 1e6:.0f} MB"
        y += 18
        text(0, y, title, "title")
        y += 18
        text(0, y, what.format(mb=size, files=f"{r['files']:,}"), "second")
        y += 25
        for i, (name, _) in enumerate(COLUMNS):
            text(LEFT + i * (column + GAP), y, name, "head")
        y += 9
        rows = [(name, is_furl, next((r["tools"][n] for n in names if n in r["tools"]), None)) for names, name, is_furl in TOOLS]
        rows = [x for x in rows if x[2]]
        for i, (_, value) in enumerate(COLUMNS):
            x = LEFT + i * (column + GAP)
            most = max(value(t) for _, _, t in rows)
            for k, (_, is_furl, t) in enumerate(rows):
                top, v = y + k * ROW + (ROW - BAR) / 2, value(t)
                w = v / most * (column - VALUE)
                out.append(bar(x, top, w, c["furl" if is_furl else "other"]))
                text(x + max(w, 1.5) + 6, top + BAR - 2, number(v, "MB" if i == 0 else "s"), "furl" if is_furl else "value")
            out.append(f'<path stroke="{c["line"]}" d="M{x - .5:.1f} {y}v{len(rows) * ROW}"/>')
        for k, (name, is_furl, _) in enumerate(rows):
            text(0, y + k * ROW + ROW / 2 + 4, name, "furl" if is_furl else "value")
        y += len(rows) * ROW + 26
    y -= 20
    style = (f'text{{font:12px system-ui,-apple-system,"Segoe UI",sans-serif;fill:{c["second"]}}}.title{{font-size:15px;font-weight:600;fill:{c["ink"]}}}'
             f'.second{{font-size:13px}}.furl{{font-weight:600;fill:{c["ink"]}}}.value{{fill:{c["second"]}}}.head{{fill:{c["second"]}}}')
    said = "; ".join(describe(results, key, title) for key, title, _ in PANELS if key in results)
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {WIDTH} {y:.0f}" width="{WIDTH}" height="{y:.0f}" role="img">'
            f'<title>{escape(said)}</title><style>{style}</style>' + "".join(out) + "</svg>\n")


def describe(results, key, title):
    """What a chart says to those who cannot see it."""
    t = results[key]["tools"]
    size = lambda *names: next((f"{t[n]['size'] / 1e6:,.0f} MB in {t[n]['pack'][0]:.2g} s" for n in names if n in t), "nothing")
    return (f"{title}: Furl Balanced {size('Furl -2 (default)')}, zstd {size('zstd (default, -3)', 'tar + zstd (default, -3)')}, "
            f"7-Zip Ultra {size('7-Zip -mx9')}")


def table(r):
    raw = r["bytes"]
    lines = [f"**{raw:,} bytes" + (f" in {r['files']:,} files**" if r["files"] > 1 else "**"), "",
             "| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |", "|---|---:|---:|---:|---:|---:|---:|---:|"]
    for name, t in r["tools"].items():
        name = "**Furl -2** (default)" if name.startswith("Furl -2") else name
        p, u, m = t["pack"], t["unpack"], t["memory"]
        lines.append(f"| {name} | {t['size']:,} | {100 * t['size'] / raw:.2f} % | {p[0]:.3f} / {p[1]:.3f} s | {raw / p[0] / 1e6:,.0f} | "
                     f"{u[0]:.3f} / {u[1]:.3f} s | {raw / u[0] / 1e6:,.0f} | {m[0]:,} / {m[1]:,} MB |")
    return "\n".join(lines)


def write_tables(results):
    path = os.path.join(ROOT, "docs", "BENCHMARKS.md")
    with open(path, encoding="utf-8") as f:
        text = f.read()
    fill = lambda m: f"{m[1]}\n{table(results[m[2]])}\n{m[3]}" if m[2] in results else m[0]
    text = re.sub(r"(<!-- numbers: (\S+) -->)\n.*?(<!-- end -->)", fill, text, flags=re.S)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def main():
    with open(os.path.join(ROOT, "docs", "benchmarks.json"), encoding="utf-8") as f:
        results = json.load(f)["inputs"]
    write_tables(results)
    for theme in THEMES:
        with open(os.path.join(ROOT, "docs", "images", f"benchmarks-{theme}.svg"), "w", encoding="utf-8", newline="\n") as f:
            f.write(draw(results, theme))
    print("; ".join(describe(results, key, title) for key, title, _ in PANELS if key in results))


main()
