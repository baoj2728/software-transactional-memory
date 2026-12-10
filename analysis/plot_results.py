#!/usr/bin/env python3
"""Turn the benchmark CSV into SVG figures for the results page and poster.

Standard library only (no matplotlib needed). Usage, from the repo root:

    python3 analysis/plot_results.py [path/to/results.csv]

Reads report_data_ghc/results_ghc.csv by default: the final 870-run sweep on
ghc77 that the report uses. Writes analysis/figures/<name>.svg (standalone, for the
poster) and refreshes every <!-- FIG:name --> ... <!-- /FIG:name --> block in
analysis/results.html with the inline chart plus a data table (median and
min-max of the trials). Everything it writes stays inside analysis/.
"""

import csv
import html
import math
import re
import statistics
import sys
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
CSV_PATH = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "report_data_ghc" / "results_ghc.csv"
FIG_DIR = HERE / "figures"
PAGE = HERE / "results.html"

# Series identity. STM strategies take categorical slots 1-4 (validated for CVD
# separation on white); lock baselines are neutral inks with dashes + square
# markers, so lock vs. STM never relies on hue alone.
MODES = ["tl2", "ostm", "eager_opt", "eager_pess", "coarse", "fine"]
STM_MODES = MODES[:4]
STYLE = {
    "tl2":        dict(label="TL2 (lazy, opt/opt)",         color="#257de0", dash=None,  marker="circle"),
    "ostm":       dict(label="OSTM (lazy, opt/pess)",       color="#f47230", dash=None,  marker="circle"),
    "eager_opt":  dict(label="Eager (opt reads)",           color="#00b894", dash=None,  marker="circle"),
    "eager_pess": dict(label="Eager (pess reads)",          color="#f2a600", dash=None,  marker="circle"),
    "coarse":     dict(label="Coarse-grained lock",         color="#191919", dash="7 4", marker="square"),
    "fine":       dict(label="Fine-grained locks",          color="#666666", dash="2 3", marker="square"),
}
INK, INK2, GRID, AXIS, SURFACE = "#191919", "#666666", "#e7e7e7", "#c2c2c2", "#ffffff"
FONT = 'system-ui, -apple-system, "Segoe UI", sans-serif'

W, H = 640, 410
M_LEFT, M_RIGHT, M_TOP, M_BOTTOM = 62, 20, 106, 52


def load(path):
    """{(sweep, workload, threads, objects, tx_size, read_pct, mode): [(kops, abort_pct), ...]}"""
    data = defaultdict(list)
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            key = (r["sweep"], r["workload"], int(r["threads"]), int(r["objects"]),
                   int(r["tx_size"]), int(r["read_pct"]), r["mode"])
            data[key].append((float(r["kops_s"]), float(r["abort_pct"])))
    return data


def summarize(values):
    return statistics.median(values), min(values), max(values)


# ---------------------------------------------------------------- scales/ticks

def nice_step(span, target=5):
    raw = span / target
    mag = 10 ** math.floor(math.log10(raw))
    for m in (1, 2, 2.5, 5, 10):
        if raw <= m * mag:
            return m * mag
    return 10 * mag


def linear_ticks(lo, hi):
    step = nice_step(hi - lo)
    start = math.floor(lo / step) * step
    ticks, t = [], start
    while t <= hi + step * 1e-9:
        ticks.append(round(t, 10))
        t += step
    if ticks[-1] < hi:
        ticks.append(ticks[-1] + step)
    return ticks


def log_ticks(lo, hi):
    ticks = []
    for e in range(math.floor(math.log10(lo)), math.ceil(math.log10(hi)) + 1):
        for m in (1, 2, 5):
            v = m * 10 ** e
            if lo / 1.0001 <= v <= hi * 1.0001:
                ticks.append(v)
    return ticks


def fmt_num(v):
    if v >= 100 or v == int(v):
        return f"{v:,.0f}"
    if v >= 1:
        return f"{v:.1f}".rstrip("0").rstrip(".")
    return f"{v:.2f}".rstrip("0").rstrip(".")


# ---------------------------------------------------------------- chart

def line_chart(name, title, subtitle, xs, xlabel, series, ylabel, *,
               xlog=False, ylog=False, xfmt=str, yunit="", modes=MODES, vline=None):
    """series: {mode: [(x, median, lo, hi, extra_tooltip), ...]}"""
    pw, ph = W - M_LEFT - M_RIGHT, H - M_TOP - M_BOTTOM
    ys = [p[1] for m in modes for p in series[m]]

    if ylog:
        lo = min(ys) / 1.3
        # top of the axis is the first 1-2-5 tick at or above the largest value
        hi = next(t for t in log_ticks(max(ys), max(ys) * 10) if t >= max(ys))
        yt = log_ticks(lo, hi)
        lo, hi = min(lo, yt[0]), max(hi, yt[-1])
        ymap = lambda v: M_TOP + ph - (math.log10(v) - math.log10(lo)) / (math.log10(hi) - math.log10(lo)) * ph
    else:
        yt = linear_ticks(0, max(ys))
        lo, hi = 0, yt[-1]
        ymap = lambda v: M_TOP + ph - (v - lo) / (hi - lo) * ph

    if xlog:
        lx, hx = math.log2(xs[0]), math.log2(xs[-1])
        xmap = lambda v: M_LEFT + 14 + (math.log2(v) - lx) / (hx - lx) * (pw - 28)
    else:
        xmap = lambda v: M_LEFT + 14 + (v - xs[0]) / (xs[-1] - xs[0]) * (pw - 28)

    o = []
    o.append(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" role="img" '
             f'aria-labelledby="{name}-t {name}-d" font-family=\'{FONT}\' '
             f'style="width:100%;height:auto;background:{SURFACE}">')
    o.append(f'<title id="{name}-t">{html.escape(title)}</title>')
    o.append(f'<desc id="{name}-d">{html.escape(subtitle)}. Hover a point for its value; '
             f'the data table below the chart lists every value.</desc>')
    o.append(f'<rect width="{W}" height="{H}" fill="{SURFACE}"/>')
    o.append(f'<text x="{M_LEFT - 50}" y="24" font-size="16" font-weight="600" fill="{INK}">{html.escape(title)}</text>')
    o.append(f'<text x="{M_LEFT - 50}" y="44" font-size="12.5" fill="{INK2}">{html.escape(subtitle)}</text>')

    # legend: two rows of up to three entries
    lx0, ly0, colw = M_LEFT - 50, 64, 200
    for i, m in enumerate(modes):
        s = STYLE[m]
        x, y = lx0 + (i % 3) * colw, ly0 + (i // 3) * 18
        dash = f' stroke-dasharray="{s["dash"]}"' if s["dash"] else ""
        o.append(f'<line x1="{x}" y1="{y}" x2="{x + 22}" y2="{y}" stroke="{s["color"]}" stroke-width="2"{dash}/>')
        o.append(marker(s, x + 11, y))
        o.append(f'<text x="{x + 30}" y="{y + 4}" font-size="12" fill="{INK}">{html.escape(s["label"])}</text>')

    # grid + y ticks
    for t in yt:
        y = ymap(t)
        o.append(f'<line x1="{M_LEFT}" y1="{y:.1f}" x2="{W - M_RIGHT}" y2="{y:.1f}" '
                 f'stroke="{AXIS if t == yt[0] and not ylog else GRID}" stroke-width="1"/>')
        o.append(f'<text x="{M_LEFT - 8}" y="{y + 4:.1f}" font-size="11.5" fill="{INK2}" '
                 f'text-anchor="end" style="font-variant-numeric:tabular-nums">{fmt_num(t)}</text>')
    o.append(f'<text transform="translate(14 {M_TOP + ph / 2}) rotate(-90)" font-size="12" '
             f'fill="{INK2}" text-anchor="middle">{html.escape(ylabel)}</text>')

    # x ticks
    base = M_TOP + ph
    if ylog:
        o.append(f'<line x1="{M_LEFT}" y1="{base}" x2="{W - M_RIGHT}" y2="{base}" stroke="{AXIS}" stroke-width="1"/>')
    for xv in xs:
        x = xmap(xv)
        o.append(f'<line x1="{x:.1f}" y1="{base}" x2="{x:.1f}" y2="{base + 4}" stroke="{AXIS}" stroke-width="1"/>')
        o.append(f'<text x="{x:.1f}" y="{base + 18}" font-size="11.5" fill="{INK2}" '
                 f'text-anchor="middle">{html.escape(xfmt(xv))}</text>')
    o.append(f'<text x="{M_LEFT + pw / 2}" y="{H - 10}" font-size="12" fill="{INK2}" '
             f'text-anchor="middle">{html.escape(xlabel)}</text>')

    # optional reference line, e.g. the machine's physical core count
    if vline is not None:
        vx, vlabel = vline
        x = xmap(vx)
        o.append(f'<line x1="{x:.1f}" y1="{M_TOP}" x2="{x:.1f}" y2="{base}" stroke="{AXIS}" '
                 f'stroke-width="1" stroke-dasharray="3 3"/>')
        o.append(f'<text x="{x - 6:.1f}" y="{M_TOP + 12}" font-size="11" fill="{INK2}" '
                 f'text-anchor="end">{html.escape(vlabel)}</text>')

    # lines first (locks underneath STM), then markers on top
    for m in reversed(modes):
        s = STYLE[m]
        pts = " ".join(f"{xmap(p[0]):.1f},{ymap(p[1]):.1f}" for p in series[m])
        dash = f' stroke-dasharray="{s["dash"]}"' if s["dash"] else ""
        o.append(f'<polyline points="{pts}" fill="none" stroke="{s["color"]}" stroke-width="2" '
                 f'stroke-linejoin="round" stroke-linecap="round"{dash}/>')
    for m in reversed(modes):
        s = STYLE[m]
        for (xv, med, lo_, hi_, extra) in series[m]:
            x, y = xmap(xv), ymap(med)
            tip = f"{s['label']} · {xlabel}: {xfmt(xv)}\n{fmt_num(med)}{yunit} median (range {fmt_num(lo_)}–{fmt_num(hi_)})"
            if extra:
                tip += f"\n{extra}"
            o.append(f'<g><title>{html.escape(tip)}</title>'
                     f'<circle cx="{x:.1f}" cy="{y:.1f}" r="11" fill="transparent"/>'
                     f'{marker(s, x, y)}</g>')
    o.append("</svg>")
    return "\n".join(o)


def marker(s, x, y):
    ring = f'stroke="{SURFACE}" stroke-width="2"'
    if s["marker"] == "square":
        return f'<rect x="{x - 4.5:.1f}" y="{y - 4.5:.1f}" width="9" height="9" rx="1.5" fill="{s["color"]}" {ring}/>'
    return f'<circle cx="{x:.1f}" cy="{y:.1f}" r="4.5" fill="{s["color"]}" {ring}/>'


def data_table(xs, xlabel, series, yunit, modes, decimals=1):
    head = "".join(f"<th>{html.escape(STYLE[m]['label'])}</th>" for m in modes)
    rows = []
    for i, xv in enumerate(xs):
        cells = []
        for m in modes:
            _, med, lo, hi, _ = series[m][i]
            cells.append(f"<td>{med:,.{decimals}f}<span class=\"rng\"> ({lo:,.{decimals}f}–{hi:,.{decimals}f})</span></td>")
        rows.append(f"<tr><th>{html.escape(str(xv))}</th>{''.join(cells)}</tr>")
    return (f'<details><summary>Data table ({html.escape(yunit.strip() or "value")}; median of 5 trials, '
            f'min–max in parentheses)</summary><div class="tablewrap"><table>'
            f'<thead><tr><th>{html.escape(xlabel)}</th>{head}</tr></thead>'
            f'<tbody>{"".join(rows)}</tbody></table></div></details>')


# ---------------------------------------------------------------- figures

def build(data):
    figs = {}

    def collect(sweep, workload, vary, fixed, metric, modes):
        """vary: index of the varying field among (threads, objects, tx_size, read_pct)."""
        keys = sorted({k for k in data if k[0] == sweep and k[1] == workload})
        xs = sorted({k[2 + vary] for k in keys})
        out = {}
        for m in modes:
            pts = []
            for xv in xs:
                params = list(fixed)
                params[vary] = xv
                vals = data[(sweep, workload, *params, m)]
                if not vals:
                    raise SystemExit(f"missing data: {sweep} {workload} {params} {m}")
                kops = [v[0] / 1000 for v in vals]          # M ops/s
                aborts = [v[1] for v in vals]
                if metric == "tput":
                    med, lo, hi = summarize(kops)
                    extra = f"abort rate {statistics.median(aborts):.1f}%" if m in STM_MODES else ""
                else:
                    med, lo, hi = summarize(aborts)
                    extra = f"throughput {statistics.median(kops):.1f} M ops/s"
                pts.append((xv, med, lo, hi, extra))
            out[m] = pts
        return xs, out

    tput = "Throughput (M ops/s)"
    ab = "Aborted attempts (%)"

    def add(name, title, subtitle, sweep, workload, vary, fixed, metric, xlabel, **kw):
        modes = kw.pop("modes", MODES if metric == "tput" else STM_MODES)
        xs, series = collect(sweep, workload, vary, fixed, metric, modes)
        unit = " M ops/s" if metric == "tput" else "%"
        svg = line_chart(name, title, subtitle, xs, xlabel, series,
                         tput if metric == "tput" else ab, yunit=unit, modes=modes, **kw)
        figs[name] = (svg, data_table(xs, xlabel, series, unit, modes,
                                      decimals=2 if metric == "tput" else 1))

    # fixed = (threads, objects, tx_size, read_pct); vary = index into it
    add("contention_tput", "Throughput vs. number of shared objects (bank)",
        "8 threads, 2 objects per transaction, 20% read-only; fewer objects = more contention",
        "contention", "bank", 1, (8, None, 2, 20), "tput", "Shared objects (log scale)", xlog=True)
    add("contention_aborts", "Abort rate vs. number of shared objects (bank)",
        "8 threads, 2 objects per transaction, 20% read-only",
        "contention", "bank", 1, (8, None, 2, 20), "aborts", "Shared objects (log scale)", xlog=True)
    add("contention_counter_tput", "Throughput vs. number of shared objects (counter)",
        "8 threads, 2 counters incremented per transaction, 0% read-only",
        "contention", "counter", 1, (8, None, 2, 0), "tput", "Shared objects (log scale)", xlog=True)
    cores = (8, "8 cores")
    add("scale_high", "Throughput vs. threads, high contention (bank)",
        "8 shared objects, 2 per transaction, 20% read-only; 16 threads = 2× oversubscribed",
        "scale_obj8", "bank", 0, (None, 8, 2, 20), "tput", "Threads (log scale)", xlog=True, vline=cores)
    add("scale_high_aborts", "Abort rate vs. threads, high contention (bank)",
        "8 shared objects, 2 per transaction, 20% read-only",
        "scale_obj8", "bank", 0, (None, 8, 2, 20), "aborts", "Threads (log scale)", xlog=True, vline=cores)
    add("scale_low", "Throughput vs. threads, low contention (bank)",
        "256 shared objects, 2 per transaction, 20% read-only; 16 threads = 2× oversubscribed",
        "scale_obj256", "bank", 0, (None, 256, 2, 20), "tput", "Threads (log scale)", xlog=True, vline=cores)
    add("read_ratio", "Throughput vs. share of read-only transactions (bank)",
        "8 threads, 256 shared objects, 2 objects per transaction",
        "read_ratio", "bank", 3, (8, 256, 2, None), "tput", "Read-only transactions (%)")
    add("tx_size_tput", "Throughput vs. transaction size (bank)",
        "8 threads, 256 shared objects, 20% read-only",
        "tx_size", "bank", 2, (8, 256, None, 20), "tput", "Objects touched per transaction (log scale)",
        xlog=True, ylog=True)
    add("tx_size_aborts", "Abort rate vs. transaction size (bank)",
        "8 threads, 256 shared objects, 20% read-only",
        "tx_size", "bank", 2, (8, 256, None, 20), "aborts", "Objects touched per transaction (log scale)",
        xlog=True)
    return figs


def main():
    data = load(CSV_PATH)
    figs = build(data)
    FIG_DIR.mkdir(parents=True, exist_ok=True)
    for name, (svg, _) in figs.items():
        (FIG_DIR / f"{name}.svg").write_text(svg + "\n")

    if PAGE.exists():
        page = PAGE.read_text()
        for name, (svg, table) in figs.items():
            pat = re.compile(rf"(<!-- FIG:{name} -->).*?(<!-- /FIG:{name} -->)", re.S)
            if not pat.search(page):
                print(f"note: no FIG:{name} block in {PAGE.name}")
                continue
            block = f'\n<figure class="chart">\n{svg}\n</figure>\n{table}\n'
            page = pat.sub(lambda m: m.group(1) + block + m.group(2), page)
        PAGE.write_text(page)
    print(f"wrote {len(figs)} figures to {FIG_DIR.relative_to(ROOT)}"
          + (f" and refreshed {PAGE.relative_to(ROOT)}" if PAGE.exists() else ""))


if __name__ == "__main__":
    main()
