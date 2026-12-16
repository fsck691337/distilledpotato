#!/usr/bin/env python3
# bench-stats.py <vodka.log> <samples.tsv> <gpu.csv> [warmup_s]: frame-time, CPU and GPU figures of one vodka-bench run.
# Frame times come from VODKA's own 5-second lines (larp_gpu::host); the first warmup_s seconds of the title are left out.
import csv
import re
import sys
from datetime import datetime

ANSI = re.compile(r"\x1b\[[0-9;]*m")
TIMES = re.compile(r"^(\S+Z) .*times between presents over (\d+) frames: shortest ([\d.]+) ms, median ([\d.]+), "
                   r"95th percentile ([\d.]+), 99th ([\d.]+), longest ([\d.]+);.*total interval (\d+) us")
RATE = re.compile(r"^(\S+Z) .*larp_gpu::host: ([\d.]+) fps, ([\d.]+) ms/frame \(([\d.]+) ms preparing.*?; ([\d.]+) ms on the GPU;"
                  r".*\), (\d+) draws/frame; dropped per frame: (\d+) without a host pipeline \((\d+) being made\)")


def when(stamp):
    return datetime.fromisoformat(stamp.replace("Z", "+00:00")).timestamp()


log, samples, gpu = sys.argv[1:4]
warmup = float(sys.argv[4]) if len(sys.argv) > 4 else 30.0
windows, rates, start = [], [], None
with open(log, errors="replace") as f:
    for line in f:
        line = ANSI.sub("", line)
        if start is None and line[:4].isdigit() and "T" in line[:12]:
            try:
                start = when(line.split()[0])
            except ValueError:
                pass
        m = TIMES.match(line)
        if m:
            g = m.groups()
            windows.append((when(g[0]), int(g[1]), *map(float, g[2:7]), int(g[7]) / 1e6))
        m = RATE.match(line)
        if m:
            g = m.groups()
            rates.append((when(g[0]), *map(float, g[1:5]), int(g[5]), int(g[6]), int(g[7])))

start = start or (windows[0][0] if windows else 0)
w = [x for x in windows if x[0] - start >= warmup]
r = [x for x in rates if x[0] - start >= warmup]
if w:
    frames, span = sum(x[1] for x in w), sum(x[7] for x in w)
    wavg = lambda i: sum(x[i] * x[1] for x in w) / frames
    print(f"frames after {warmup:.0f} s: {frames} over {span:.0f} s = {frames / span:.1f} fps; frame ms median {wavg(3):.2f}, "
          f"p95 {wavg(4):.2f}, p99 {wavg(5):.2f} (frame-weighted 5 s windows), longest {max(x[6] for x in w):.1f}; "
          f"windows with a frame over 50 ms: {sum(x[6] > 50 for x in w)} of {len(w)}")
else:
    print(f"no frame-time windows after {warmup:.0f} s ({len(windows)} in all)")
if r:
    n = len(r)
    print(f"per frame: {sum(x[3] for x in r) / n:.2f} ms preparing, {sum(x[4] for x in r) / n:.2f} ms on the GPU, "
          f"{sum(x[5] for x in r) / n:.0f} draws, {sum(x[6] for x in r) / n:.1f} dropped without a pipeline; "
          f"pipelines being made at the end: {r[-1][7]}")

with open(samples) as f:
    s = [x for x in csv.DictReader(f, delimiter="\t")]
late = [x for x in s if float(x["t"]) >= warmup]
if len(late) > 2:
    wall = float(late[-1]["t"]) - float(late[0]["t"]) or 1
    cpu = float(late[-1]["cpu_s"]) - float(late[0]["cpu_s"])
    frames = sum(x[1] for x in w) if w else 0
    print(f"vodka.exe CPU after {warmup:.0f} s: {cpu / wall:.2f} cores avg"
          + (f", {cpu * 1000 / frames:.1f} CPU-ms per frame" if frames else "")
          + f"; peak RSS {max(int(x['rss_mb']) for x in s)} MiB")

g = []
pstates = {}
with open(gpu) as f:
    for row in csv.reader(f):
        # the P-state column (P0, P2) when the query has it
        if len(row) > 7:
            pstates[row[7].strip()] = pstates.get(row[7].strip(), 0) + 1
            row = row[:7]
        try:
            g.append([float(v) for v in row[1:]])
        except ValueError:
            pass
g = g[int(warmup):] or g
if g:
    n = len(g)
    print(f"GPU util avg {sum(x[0] for x in g) / n:.0f}%, clock avg {sum(x[1] for x in g) / n:.0f} MHz, "
          f"power avg {sum(x[2] for x in g) / n:.0f} W, VRAM peak {max(x[3] for x in g):.0f} MiB, "
          f"temp peak {max(x[4] for x in g):.0f} C"
          + (f", memory clock avg {sum(x[5] for x in g) / n:.0f} MHz" if len(g[0]) > 5 else "")
          + (", P-states " + " ".join(f"{k} {v}" for k, v in sorted(pstates.items())) if pstates else ""))
