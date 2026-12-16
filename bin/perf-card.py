#!/usr/bin/env python3
# perf-card.py <out.svg> <title> <target fps> <bench folder>...: the figures of vodka-bench runs as a card, and as Markdown on stdout.
# Frame times come from VODKA's own 5-second lines; a window counts as gameplay from 1000 draws a frame on. Frames over 65 ms are
# logged one by one (LARP_HITCH_MS). The first window of each run, the load-in, is left out. Percentiles are the 5-second windows' own, weighted by their frames.
import re
import sys
from datetime import datetime, timedelta
from html import escape

out, title, target, runs = sys.argv[1], sys.argv[2], float(sys.argv[3]), sys.argv[4:]
TIMES = re.compile(r"over (\d+) frames: shortest ([\d.]+) ms, median ([\d.]+), 95th percentile ([\d.]+), 99th ([\d.]+), longest ([\d.]+).*total interval (\d+)")
RATE = re.compile(r"host: ([\d.]+) fps, .*?\(([\d.]+) ms preparing.*?(\d+) draws/frame")
series, frames, secs, slow, prep, med, p95, p99, longest = [], 0, 0.0, [], 0.0, 0.0, 0.0, 0.0, 0.0
for run in runs:
    windows, hitches, last = [], [], None
    for line in open(run + "/vodka.log", errors="replace"):
        line = re.sub(r"\x1b\[[0-9;]*m", "", line)
        try:
            at = datetime.fromisoformat(line[:26])
        except ValueError:
            continue
        if m := TIMES.search(line):
            last = [float(x) for x in m.groups()]
        elif (m := RATE.search(line)) and last:
            if int(m[3]) > 1000:
                windows.append((at, last, float(m[2])))
            last = None
        elif m := re.search(r"hitch:.*?dt_ms=([\d.]+)", line):
            hitches.append((at, float(m[1])))
    windows = windows[1:]
    series.append([w[0] / (w[6] / 1e6) for _, w, _ in windows])
    start = windows[0][0] - timedelta(microseconds=windows[0][1][6])
    slow += [ms for at, ms in hitches if start <= at <= windows[-1][0]]
    for _, w, ms in windows:
        n = w[0]
        frames += n; secs += w[6] / 1e6; prep += ms * n; med += w[2] * n; p95 += w[3] * n; p99 += w[4] * n
        longest = max(longest, w[5])
frames = int(frames); fps = sorted(x for s in series for x in s); count = len(fps)
over100 = sum(ms > 100 for ms in slow); mid = len(slow) - over100; ok = frames - len(slow)
stats = [("Max FPS", f"{fps[-1]:.1f}"), ("Median", f"{fps[count // 2]:.1f}"), ("Average", f"{frames / secs:.1f}"), ("Min FPS", f"{fps[0]:.1f}")]
tiles = [("Median frame time", f"{med / frames:.1f} ms"), ("Frames > 65 ms", str(len(slow))), ("Frames > 100 ms", str(over100)),
         ("Longest spike", f"{longest:.1f} ms"), ("95th percentile", f"{p95 / frames:.1f} ms"), ("99th percentile", f"{p99 / frames:.1f} ms")]
sub = f"{count} gameplay windows ({frames:,} frames) · excl. menus and the first 5 s after loading · {int(secs // 60)}m {int(secs % 60):02d}s · {prep / frames:.1f} ms avg preparing"
share = lambda n: f"{100 * n / frames:.2f}%"

BG, INK, DIM, GRID, LINE = "#191919", "#efefef", "#9c9c9c", "#383838", "#338ced"
PARTS = [(ok, "#0aac23", "≤65 ms"), (mid, "#fbb315", "65–100 ms"), (over100, "#dc3c3d", ">100 ms")]
svg = []
def text(x, y, s, size=13, fill=DIM, anchor="start", weight=400):
    svg.append(f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" fill="{fill}" text-anchor="{anchor}" font-weight="{weight}">{escape(s)}</text>')
L, R, T, B = 64, 936, 152, 322
top = target * 4 / 3; Y = lambda v: B - (B - T) * min(v, top) / top
text(32, 40, title, 18, INK, weight=600); text(32, 62, sub)
for i, (k, v) in enumerate(stats):
    text(32 + i * 150, 106, v, 26, INK, weight=600); text(32 + i * 150, 126, k)
for v in (0, target / 3, target * 2 / 3, target):
    svg.append(f'<line x1="{L}" x2="{R}" y1="{Y(v):.1f}" y2="{Y(v):.1f}" stroke="{GRID if v < target else DIM}" stroke-width="1"{"" if v < target else " stroke-dasharray=\"4 4\""}/>')
    text(L - 10, Y(v) + 4, f"{v:.0f}", 12, anchor="end")
text(R, Y(target) - 10, f"Target: {target:.0f} FPS", 12, anchor="end")
gap = 24; step = (R - L - gap * (len(series) - 1)) / (count - len(series)); x = L
for i, s in enumerate(series):
    svg.append(f'<polyline fill="none" stroke="{LINE}" stroke-width="2" stroke-linejoin="round" points="{" ".join(f"{x + j * step:.1f},{Y(v):.1f}" for j, v in enumerate(s))}"/>')
    text(x, B + 20, f"run {i + 1}: FPS per 5 s" if len(series) > 1 else "FPS per 5 s", 12); x += (len(s) - 1) * step + gap
text(32, 380, "Frame-time stability", 15, INK, weight=600)
x, width = 32, 904
for n, color, _ in PARTS:
    if n:
        w = max(4, width * n / frames - 2) if n != ok else width - sum(6 for m, _, _ in PARTS[1:] if m)
        svg.append(f'<rect x="{x:.1f}" y="394" width="{w:.1f}" height="14" rx="2" fill="{color}"/>'); x += w + 2
for i, (n, color, name) in enumerate(PARTS):
    svg.append(f'<rect x="{32 + i * 190}" y="422" width="10" height="10" rx="2" fill="{color}"/>'); text(48 + i * 190, 431, f"{name} ({share(n)})")
for i, (k, v) in enumerate(tiles):
    text(32 + i * 152, 482, v, 20, INK, weight=600); text(32 + i * 152, 502, k, 12)
open(out, "w").write('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 968 526" font-family="system-ui,-apple-system,Segoe UI,Roboto,sans-serif">'
                     f'<rect width="968" height="526" rx="12" fill="{BG}"/>' + "".join(svg) + "</svg>\n")
print(f"{title}: {sub}\n")
print("| " + " | ".join(k for k, _ in stats + tiles) + " |\n" + "|---" * (len(stats) + len(tiles)) + "|\n| " + " | ".join(v for _, v in stats + tiles) + " |")
print("\n" + ", ".join(f"{name}: {share(n)}" for n, _, name in PARTS))
