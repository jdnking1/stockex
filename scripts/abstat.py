#!/usr/bin/env python3
"""abstat.py - statistics for an ab_orderbook.sh results directory.

    python3 scripts/abstat.py results/ab-<date> [--csv report.csv] [--pooled] [--plot | --show]
                              [--boot 10000] [--labels NAME_A,NAME_B]

Method
  * The unit of comparison is the RUN, not the individual operation: samples inside one
    run are correlated (same book state, same thermal state), so each run is reduced to
    one number per metric (mean, p50, p90, p99, p99.9, p99.99, max).
  * A and B are compared on the median of those per-run numbers.
  * 95% CI of the relative difference (B vs A) by bootstrap over runs.
  * p-value: Mann-Whitney U on the per-run numbers (two-sided).
  * Verdict only when the CI excludes 0 AND p < 0.05. Run an A/A test (the same book as -a and -b) to see how
    large a difference your setup reports when nothing changed.
  * The replay checksums of every run must be identical, otherwise the books did
    not do the same work and the comparison is flagged.
  * Latencies are core cycles (PREFIX_<OP>.u32, written by abReplay --timer pmc).
    Older result directories in ns (PREFIX_<OP>.f32) are still read; runs in different
    units are never compared with each other.
  * "~ns" next to cycles is an estimate: cycles / the core clock abReplay measured
    around each timed pass (median over a variant's runs). Statistics use cycles.
  * Per operation type, abReplay also records instructions per op and IPC, over all ops
    and over the slowest 1% (ops at or above the run's p99). These are compared the same
    way, one number per run.
  * The two variants are shown by name: from variants.csv written by ab_orderbook.sh
    (its -L option, else the book or build names), or --labels for older results.

--matches adds MATCH latency by the number of orders filled and of levels touched.

--plot saves up to three pictures per dataset in the results directory; --show also opens them:
  <dataset>.png               latency by percentile, run-to-run spread of p99, B vs A with 95% CIs
  <dataset>-distribution.png  how many ops took how long, all runs together: the body on a
                              linear scale, and the whole range on a log scale
  <dataset>-matches.png       MATCH latency by orders filled and levels touched

Needs numpy (and matplotlib for --plot); uses scipy for the exact Mann-Whitney test when available.
"""
import argparse
import csv
import math
import os
import sys
from collections import defaultdict

import numpy as np

try:
    from scipy.stats import mannwhitneyu
except ImportError:  # pragma: no cover
    mannwhitneyu = None

OPS = ("ADD", "CANCEL", "REDUCE", "EXEC", "MATCH")  # those present in the results are reported
METRICS = (("mean", None), ("p50", 50), ("p90", 90), ("p99", 99),
           ("p99.9", 99.9), ("p99.99", 99.99), ("max", 100))


BANDS = ("p0-p50", "p50-p90", "p90-p99", "p99-p99.9", "p99.9+")
EVENT_TITLE = {"l2": "from L2", "l3": "from L3", "ram": "from RAM", "walk": "page walks", "brn": "mispredicts"}


def print_bands(op, prefixes, label):
    """What happened inside the ops of each latency band (abReplay --events), median over runs."""
    metas = [m for m in (read_meta(p + ".meta") for p in prefixes) if m.get("events_counted")]
    if not metas or len({m["events_counted"] for m in metas}) > 1:
        return
    events = metas[0]["events_counted"].split(",")
    rows = {}
    for b in BANDS:
        runs = [[float(x) for x in m[f"band.{op}.{b}"].split(",")] for m in metas if f"band.{op}.{b}" in m]
        runs = [r for r in runs if r[0] > 0]
        if runs:
            rows[b] = np.median(np.array(runs), axis=0)
    ops = sum(r[0] for r in rows.values())
    time = sum(r[0] * r[1] for r in rows.values())
    if not ops or not time:
        return
    print(f"   inside {label}: per op, and (% of the ops with at least one)")
    print(f"     {'latency band':<12} {'ops':>7} {'time':>7} {'cycles':>8} {'ins':>7}"
          + "".join(f" {EVENT_TITLE.get(e, e):>15}" for e in events))
    for b, r in rows.items():
        cells = "".join(f" {f'{r[3 + 2 * k]:.2f} ({r[4 + 2 * k] * 100:3.0f}%)':>15}" for k in range(len(events)))
        print(f"     {b:<12} {r[0] / ops * 100:6.1f}% {r[0] * r[1] / time * 100:6.1f}% {fmt_cycles(r[1]):>8} {r[2]:7.0f}{cells}")


def read_meta(path):
    meta = {}
    try:
        with open(path) as f:
            for line in f:
                if "=" in line:
                    k, v = line.rstrip("\n").split("=", 1)
                    meta[k] = v
    except OSError:
        pass
    return meta


# Sample files: raw core cycles (current) or float32 ns (results from before the
# switch to cycles). Returns (path, dtype, unit) or None.
SAMPLE_FORMATS = ((".u32", "<u4", "cycles"), (".f32", "<f4", "ns"))


def sample_file(prefix, op):
    for ext, dtype, unit in SAMPLE_FORMATS:
        path = f"{prefix}_{op}{ext}"
        if os.path.exists(path):
            return path, dtype, unit
    return None


def load_samples(prefix, op, count=-1):
    path, dtype, _ = sample_file(prefix, op)
    return np.fromfile(path, dtype=dtype, count=count).astype(np.float64)


def run_unit(prefix):
    """Unit of one run: from .meta, else from its sample files."""
    unit = read_meta(prefix + ".meta").get("unit")
    if unit:
        return unit
    for op in OPS:
        f = sample_file(prefix, op)
        if f:
            return f[2]
    return "ns"


def load_variants(results, impls, override):
    """Name, book, build and flags of each variant."""
    info = {v: {"label": impls.get(v, v), "impl": impls.get(v, "?"), "build": "", "flags": ""} for v in ("A", "B")}
    path = os.path.join(results, "variants.csv")
    if os.path.exists(path):
        with open(path) as f:
            for row in csv.DictReader(f):
                if row["variant"] in info:
                    info[row["variant"]].update({k: row.get(k, "") or "" for k in ("label", "impl", "build", "flags")})
    if override:
        parts = override.split(",")
        if len(parts) != 2 or not all(x.strip() for x in parts):
            sys.exit("--labels wants two names separated by a comma")
        info["A"]["label"], info["B"]["label"] = (x.strip() for x in parts)
    if info["A"]["label"] == info["B"]["label"]:  # A/A run
        info["A"]["label"] += " (A)"
        info["B"]["label"] += " (B)"
    return info


def run_clock(prefix):
    """Core clock in GHz measured by abReplay around the timed pass, or None."""
    v = read_meta(prefix + ".meta").get("core_ghz")
    return float(v) if v else None


# Per-op instruction metrics written to .meta by abReplay: (row name, meta key, kind)
IPC_METRICS = (("instructions", "ins_mean", "ins"), ("instr. slowest 1%", "ins_slow1", "ins"),
               ("IPC", "ipc", "ipc"), ("IPC slowest 1%", "ipc_slow1", "ipc"))


def run_metrics(samples):
    out = {"n": samples.size}
    if samples.size == 0:
        return out
    qs = [q for _, q in METRICS if q is not None]
    vals = np.percentile(samples, qs, method="higher")
    for (name, q), v in zip([m for m in METRICS if m[1] is not None], vals):
        out[name] = float(v)
    out["mean"] = float(samples.mean(dtype=np.float64))
    return out


def mwu_p(a, b):
    if len(a) < 2 or len(b) < 2:
        return float("nan")
    if mannwhitneyu is not None:
        return float(mannwhitneyu(a, b, alternative="two-sided").pvalue)
    # normal approximation with tie correction
    x = np.concatenate([a, b])
    order = x.argsort(kind="mergesort")
    ranks = np.empty(len(x))
    sx = x[order]
    i = 0
    while i < len(x):
        j = i
        while j + 1 < len(x) and sx[j + 1] == sx[i]:
            j += 1
        ranks[order[i:j + 1]] = (i + j) / 2 + 1
        i = j + 1
    n1, n2 = len(a), len(b)
    u = ranks[:n1].sum() - n1 * (n1 + 1) / 2
    _, counts = np.unique(x, return_counts=True)
    n = n1 + n2
    sigma = math.sqrt(n1 * n2 / 12 * ((n + 1) - (counts ** 3 - counts).sum() / (n * (n - 1))))
    if sigma == 0:
        return 1.0
    z = (abs(u - n1 * n2 / 2) - 0.5) / sigma
    return math.erfc(z / math.sqrt(2))


def bootstrap_rel(a, b, n_boot, rng):
    ia = rng.integers(0, len(a), (n_boot, len(a)))
    ib = rng.integers(0, len(b), (n_boot, len(b)))
    ma = np.median(a[ia], axis=1)
    mb = np.median(b[ib], axis=1)
    with np.errstate(divide="ignore", invalid="ignore"):
        rel = mb / ma - 1.0
    rel = rel[np.isfinite(rel)]
    if rel.size == 0:
        return float("nan"), float("nan")
    lo, hi = np.percentile(rel, [2.5, 97.5])
    return float(lo), float(hi)


def timer_resolution(prefixes, unit):
    """Timer tick in the results' unit: from .meta when recorded, else estimated from the
    data as the smallest gap between distinct latency values of one run (older results)."""
    vals = [read_meta(p + ".meta").get(f"timer_resolution_{unit}") for p in prefixes]
    vals = [float(v) for v in vals if v]
    if vals:
        return max(vals), "recorded"
    for p in prefixes:
        for op in OPS:
            if not sample_file(p, op):
                continue
            s = load_samples(p, op, count=200000)
            u = np.unique(s.astype(np.float64))
            gaps = np.diff(u)
            gaps = gaps[gaps > 1e-3]
            if gaps.size:
                return float(gaps.min()), "estimated from data"
    return 0.0, "unknown"


def spread(x):
    """Run-to-run noise: median absolute deviation relative to the median, in %."""
    med = np.median(x)
    return float(np.median(np.abs(x - med)) / med * 100) if med else float("nan")


# ---------------------------------------------------------------- plotting
# Validated default palette: slot 1 (blue) = A, slot 2 (orange) = B, on a white surface.
COLOR = {"A": "#257de0", "B": "#f47230"}
INK, INK2, GRID = "#191919", "#666666", "#e6e6e6"
NINES_TICKS = [(0, "p0"), (1, "p90"), (2, "p99"), (3, "p99.9"), (4, "p99.99"), (5, "p99.999")]


def percentile_curve(samples):
    """Latency at evenly spaced 'nines' (x = -log10(1 - q)), up to the largest sample."""
    n = samples.size
    x = np.linspace(0, math.log10(n), 160)
    q = np.clip(1 - 10.0 ** (-x), 0, 1) * 100
    return x, np.percentile(samples, q, method="higher")


def plot_dataset(ds, names, data, runs_a, runs_b, path, unit, ghz):
    import matplotlib
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    plt.rcParams.update({"font.size": 9, "axes.edgecolor": INK2, "axes.labelcolor": INK,
                         "xtick.color": INK2, "ytick.color": INK2, "axes.titlecolor": INK,
                         "axes.spines.top": False, "axes.spines.right": False})
    ops = [op for op in OPS if op in data]
    fig, axes = plt.subplots(len(ops), 3, figsize=(15, 3.6 * len(ops) + 0.8),
                             gridspec_kw={"width_ratios": [2.2, 1, 1.6]}, squeeze=False)
    label = names

    for row, op in enumerate(ops):
        d = data[op]
        ax_c, ax_r, ax_f = axes[row]

        # 1) latency by percentile: median over runs, band = fastest..slowest run
        for v in ("A", "B"):
            cs = d["curves"][v]
            if not cs:
                continue
            nmax = min(c[0][-1] for c in cs)
            x = np.linspace(0, nmax, 160)
            ys = np.array([np.interp(x, cx, cy) for cx, cy in cs])
            ax_c.fill_between(x, ys.min(axis=0), ys.max(axis=0), color=COLOR[v], alpha=0.15, linewidth=0)
            ax_c.plot(x, np.median(ys, axis=0), color=COLOR[v], linewidth=2, label=label[v])
        ax_c.set_yscale("log")
        ax_c.set_xticks([t for t, _ in NINES_TICKS], [l for _, l in NINES_TICKS])
        ax_c.set_xlim(left=0)
        ax_c.grid(True, which="major", color=GRID, linewidth=0.8)
        ax_c.set_ylabel(f"{op}\nlatency ({unit}, log)")
        if ghz:  # secondary axis: the same latencies as estimated ns
            sec = ax_c.secondary_yaxis("right", functions=(lambda c: c / ghz, lambda n: n * ghz))
            sec.set_ylabel("~ns", color=INK2)
        if row == 0:
            ax_c.set_title("Latency by percentile (line = median run, band = all runs)", loc="left")
            ax_c.legend(frameon=False, loc="upper left")

        # 2) per-run p99: one dot per run, bar = median
        metric = "p99"
        rng = np.random.default_rng(1)
        for i, v in enumerate(("A", "B")):
            vals = np.array([m[metric] for m in d["per"][v] if metric in m])
            if vals.size == 0:
                continue
            xs = i + rng.uniform(-0.12, 0.12, vals.size)
            ax_r.scatter(xs, vals, s=36, color=COLOR[v], edgecolor="white", linewidth=1.5, zorder=3)
            med = np.median(vals)
            ax_r.plot([i - 0.25, i + 0.25], [med, med], color=INK, linewidth=2, zorder=4)
        ax_r.set_xticks([0, 1], [label["A"], label["B"]])
        ax_r.set_xlim(-0.6, 1.6)
        ax_r.grid(True, axis="y", color=GRID, linewidth=0.8)
        ax_r.set_ylabel(f"p99 per run ({unit})")
        if row == 0:
            ax_r.set_title("Run-to-run spread of p99", loc="left")

        # 3) B vs A with 95% CI per metric (filled = significant)
        rows = [r for r in d["rows"] if r["metric"] != "max" and r["kind"] == "latency"]
        ys = np.arange(len(rows))[::-1]
        for y, r in zip(ys, rows):
            sig = r["verdict"].endswith(("faster", "slower"))
            ax_f.plot([r["ci_lo_pct"], r["ci_hi_pct"]], [y, y], color=INK if sig else INK2, linewidth=2)
            ax_f.scatter([r["rel_diff_pct"]], [y], s=48, zorder=3, linewidth=2,
                         color=INK if sig else "white", edgecolor=INK if sig else INK2)
            ax_f.annotate(f'{r["rel_diff_pct"]:+.1f}%  {r["verdict"]}', (1.02, y),
                          xycoords=("axes fraction", "data"), va="center", fontsize=8,
                          color=INK if sig else INK2, annotation_clip=False)
        ax_f.axvline(0, color=INK2, linewidth=1)
        ax_f.set_yticks(ys, [r["metric"] for r in rows])
        ax_f.grid(True, axis="x", color=GRID, linewidth=0.8)
        ax_f.set_xlabel(f"{names['B']} vs {names['A']} (%)  -  left = {names['B']} faster")
        if row == 0:
            ax_f.set_title("Difference with 95% CI (filled = significant)", loc="left")

    fig.suptitle(f"{ds}   {names['A']} ({runs_a} runs)  vs  {names['B']} ({runs_b} runs)",
                 x=0.01, ha="left", fontsize=11, color=INK)
    fig.tight_layout(rect=(0, 0, 0.86, 0.97))
    fig.savefig(path, dpi=130, facecolor="white")
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        plt.close(fig)


HIST_CAP = 1 << 20  # samples above this many units share the last bin


def latency_counts(samples):
    """Ops at each whole cycle (or ns), of one run."""
    return np.bincount(np.minimum(np.rint(samples), HIST_CAP).astype(np.int64), minlength=HIST_CAP + 1)


def count_percentile(cum, q):
    return int(np.searchsorted(cum, math.ceil(q / 100 * cum[-1])))


def plot_distribution(ds, names, hists, path, unit, ghz):
    """hists: op -> variant -> ops at each latency, summed over runs."""
    import matplotlib
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    plt.rcParams.update({"font.size": 9, "axes.edgecolor": INK2, "axes.labelcolor": INK,
                         "xtick.color": INK2, "ytick.color": INK2, "axes.titlecolor": INK,
                         "axes.spines.top": False, "axes.spines.right": False})
    ops = [op for op in OPS if op in hists]
    fig, axes = plt.subplots(len(ops), 2, figsize=(14, 3.3 * len(ops) + 0.9), squeeze=False)

    for row, op in enumerate(ops):
        cum = {v: np.cumsum(hists[op][v]) for v in ("A", "B")}
        first = max(1, min(count_percentile(c, 0.01) for c in cum.values()))
        body = max(count_percentile(c, 99) for c in cum.values())
        width = max(1, math.ceil(body / 120))
        linear = np.arange(0, body + width + 1, width)
        last = max(count_percentile(c, 100) for c in cum.values())
        # whole-cycle edges, so that no bin falls between two possible values
        log = np.unique(np.rint(np.geomspace(first, max(last, first + 1) + 1, 90)).astype(np.int64))

        for ax, edges in ((axes[row][0], linear), (axes[row][1], log)):
            for v in ("A", "B"):
                c = np.concatenate([[0], cum[v]])
                share = np.diff(c[np.minimum(edges, HIST_CAP + 1)]) / c[-1] * 100
                if ax is axes[row][1]:
                    share = np.where(share > 0, share, np.nan)
                else:
                    ax.stairs(share, edges, color=COLOR[v], alpha=0.12, fill=True)
                ax.stairs(share, edges, color=COLOR[v], linewidth=1.8, label=names[v], baseline=None)
            ax.grid(True, axis="y", color=GRID, linewidth=0.8)
            ax.set_axisbelow(True)
            ax.set_xlabel(f"latency ({unit})")
            if ghz:
                sec = ax.secondary_xaxis("top", functions=(lambda c: c / ghz, lambda n: n * ghz))
                sec.tick_params(labelsize=8)
                sec.set_xlabel("~ns", color=INK2, fontsize=8)

        ax_l, ax_g = axes[row]
        ax_l.set_xlim(0, linear[-1])
        ax_l.set_ylim(bottom=0)
        ax_l.set_ylabel(f"{op}\n% of ops per {width} {unit if width > 1 else unit.rstrip('s')}")
        for i, v in enumerate(("A", "B")):  # medians, labelled above the plot area's curves
            med = count_percentile(cum[v], 50)
            ax_l.axvline(med, color=COLOR[v], linewidth=1.2, linestyle=(0, (4, 3)))
            ax_l.annotate(f"median {med}", (0.99, 0.94 - 0.10 * i), xycoords="axes fraction", ha="right",
                          color=INK, fontsize=8.5)
            ax_l.plot([0.80, 0.83], [0.955 - 0.10 * i] * 2, transform=ax_l.transAxes, color=COLOR[v],
                      linewidth=1.2, linestyle=(0, (4, 3)))
        ax_g.set_xscale("log")
        ax_g.set_yscale("log")
        ax_g.set_ylabel("% of ops per bin (log)")
        if row == 0:
            ax_l.set_title("Where 99% of the ops land", loc="left", pad=26 if ghz else 8)
            ax_g.set_title("Whole range, log scales (equal-ratio bins)", loc="left", pad=26 if ghz else 8)

    handles, labels = axes[0][0].get_legend_handles_labels()
    fig.suptitle(f"{ds}   distribution of latencies, all runs together", x=0.01, ha="left", fontsize=11, color=INK)
    fig.legend(handles, labels, frameon=False, loc="upper right", ncol=2)
    fig.tight_layout(rect=(0, 0, 1, 0.985))
    fig.savefig(path, dpi=130, facecolor="white")
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        plt.close(fig)


# ---------------------------------------------------------------- matches by size

FEW, FEW_P99 = 100, 1000  # matches a group needs for its median / its p99 to mean much


def size_groups(sizes):
    """1, 2, 3-4, 5-8, 9-16, ... up to the largest: [(label, first, last)]."""
    out, lo, hi = [], 1, 1
    while lo <= sizes.max():
        out.append((str(lo) if lo == hi else f"{lo}-{hi}", lo, hi))
        lo, hi = hi + 1, hi * 2
    return out


def load_matches(prefixes, unit):
    """Latency (runs x matches), orders and levels of every match, extras by name (runs x matches)."""
    def col(p, name):
        f = f"{p}_MATCH_{name}.u32"
        return np.fromfile(f, dtype="<u4").astype(np.float64) if os.path.exists(f) else None
    lat, extras, orders, levels = [], defaultdict(list), None, None
    for p in prefixes:
        o, l = col(p, "fills"), col(p, "levels")
        if unit != "cycles" or o is None or l is None or not sample_file(p, "MATCH"):
            return None
        if orders is not None and not (np.array_equal(o, orders) and np.array_equal(l, levels)):
            return None
        orders, levels = o, l
        lat.append(load_samples(p, "MATCH").astype(np.float64))
        for e in ["ins"] + [e for e in read_meta(p + ".meta").get("events_counted", "").split(",") if e]:
            extras[e].append(col(p, e))
    if orders is None or any(x.size != orders.size for x in lat) or not (orders > 0).any():
        return None
    keep = orders > 0
    return {"lat": np.array(lat)[:, keep], "orders": orders[keep], "levels": levels[keep],
            "extras": {e: np.array(v)[:, keep] for e, v in extras.items()
                       if len(v) == len(lat) and all(x is not None for x in v)}}


def over_runs(rows, f):
    """Median over runs of a statistic of one group's matches."""
    return float(np.median([f(r) for r in rows]))


def pct(q):
    return lambda r: np.percentile(r, q, method="higher")


def fit_match_cost(m):
    """cycles = first + per_order (orders - 1) + per_level (levels - 1), least relative error, median over runs."""
    pairs, cell = np.unique(np.stack([m["orders"], m["levels"]]), axis=1, return_inverse=True)
    cell = cell.ravel()
    n = np.bincount(cell)
    x = np.stack([np.ones(n.size), pairs[0] - 1, pairs[1] - 1], axis=1)
    used = [0] + [k for k in (1, 2) if np.ptp(x[:, k]) > 0]
    fits = []
    for run in m["lat"]:
        mean = np.bincount(cell, run) / n
        pred = np.maximum(mean, 1)
        for _ in range(20):
            w = np.sqrt(n) / pred
            c, *_ = np.linalg.lstsq(x[:, used] * w[:, None], mean * w, rcond=None)
            pred = np.maximum(x[:, used] @ c, 1)
        full = np.zeros(3)
        full[used] = c
        fits.append(full)
    return np.median(fits, axis=0)


def print_matches(ma, mb, names):
    W = max(9, *(len(n) for n in names.values()))
    total = {v: over_runs(m["lat"], np.sum) for v, m in (("A", ma), ("B", mb))}
    for by, title in (("orders", "orders filled"), ("levels", "levels touched")):
        print(f"\n   by {title}: cycles per match (A = {names['A']}, B = {names['B']})")
        print(f"     {by:>10} {'matches':>9} {'time A':>7} | {'p50 A':>8} {'p50 B':>8} {'change':>8} |"
              f" {'p99 A':>8} {'p99 B':>8} {'change':>8} | {'per order A':>11} {'B':>7}")
        for label, lo, hi in size_groups(ma[by]):
            g = (ma[by] >= lo) & (ma[by] <= hi)
            n = int(g.sum())
            if not n:
                continue
            la, lb = ma["lat"][:, g], mb["lat"][:, g]
            a, b = over_runs(la, np.median), over_runs(lb, np.median)
            cells = f"{fmt_cycles(a):>8} {fmt_cycles(b):>8} {(b / a - 1) * 100:+7.1f}% |"
            if n >= FEW_P99:
                a, b = over_runs(la, pct(99)), over_runs(lb, pct(99))
                cells += f" {fmt_cycles(a):>8} {fmt_cycles(b):>8} {(b / a - 1) * 100:+7.1f}% |"
            else:
                cells += f" {'-':>8} {'-':>8} {'-':>8} |"
            filled = ma["orders"][g].sum()
            cells += f" {over_runs(la, np.sum) / filled:11.1f} {over_runs(lb, np.sum) / filled:7.1f}"
            few = "  few matches" if n < FEW else ""
            print(f"     {label:>10} {n:9,} {over_runs(la, np.sum) / total['A'] * 100:6.1f}% | {cells}{few}")

    print("\n   cost of a match, fitted over all of them:")
    for v, m in (("A", ma), ("B", mb)):
        c = fit_match_cost(m)
        worst = 0.0
        for _, lo, hi in size_groups(m["orders"]):
            g = (m["orders"] >= lo) & (m["orders"] <= hi)
            if g.sum() >= FEW:
                real = over_runs(m["lat"][:, g], np.mean)
                fit = np.mean(c[0] + c[1] * (m["orders"][g] - 1) + c[2] * (m["levels"][g] - 1))
                worst = max(worst, abs(fit / real - 1))
        print(f"     {names[v]:<{W}}  {c[0]:.0f} cycles for one order, {c[1]:+.1f} per extra order, "
              f"{c[2]:+.1f} per extra level  (off by up to {worst * 100:.0f}% on a group's mean)")

    for v, m in (("A", ma), ("B", mb)):
        extras = m["extras"]
        if len(extras) < 2:
            continue
        print(f"\n   inside {names[v]}: per match, by orders filled")
        print(f"     {'orders':>10} {'cycles':>9} {'ins':>8}"
              + "".join(f" {EVENT_TITLE.get(e, e):>12}" for e in extras if e != "ins"))
        for label, lo, hi in size_groups(m["orders"]):
            g = (m["orders"] >= lo) & (m["orders"] <= hi)
            if g.any():
                print(f"     {label:>10} {fmt_cycles(over_runs(m['lat'][:, g], np.mean)):>9}"
                      f" {over_runs(extras['ins'][:, g], np.mean):8,.0f}"
                      + "".join(f" {over_runs(x[:, g], np.mean):12.2f}" for e, x in extras.items() if e != "ins"))


def plot_matches(ds, names, ma, mb, path, ghz):
    import matplotlib
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.colors import LinearSegmentedColormap, LogNorm, TwoSlopeNorm

    plt.rcParams.update({"font.size": 9, "axes.edgecolor": INK2, "axes.labelcolor": INK,
                         "xtick.color": INK2, "ytick.color": INK2, "axes.titlecolor": INK,
                         "axes.spines.top": False, "axes.spines.right": False})
    fig = plt.figure(figsize=(16, 9.6))
    grid = fig.add_gridspec(2, 6, height_ratios=[1.1, 1])
    data = {"A": ma, "B": mb}
    groups = {by: [g for g in size_groups(ma[by]) if ((ma[by] >= g[1]) & (ma[by] <= g[2])).any()]
              for by in ("orders", "levels")}

    first = None
    for i, (by, title) in enumerate((("orders", "orders filled"), ("levels", "price levels touched"))):
        ax = fig.add_subplot(grid[0, 3 * i:3 * i + 3], sharey=first)
        first = first or ax
        masks = [(ma[by] >= lo) & (ma[by] <= hi) for _, lo, hi in groups[by]]
        n = np.array([g.sum() for g in masks])
        x = np.arange(len(masks))
        for v in ("A", "B"):
            lat = data[v]["lat"]
            p10, p50, p90, p99 = (np.array([over_runs(lat[:, g], pct(q)) for g in masks]) for q in (10, 50, 90, 99))
            ax.fill_between(x, np.where(n >= FEW, p10, np.nan), np.where(n >= FEW, p90, np.nan),
                            color=COLOR[v], alpha=0.13, linewidth=0)
            ax.plot(x, p50, color=COLOR[v], linewidth=2, label=names[v])
            ax.plot(x, np.where(n >= FEW_P99, p99, np.nan), color=COLOR[v], linewidth=1.3, linestyle=(0, (4, 3)),
                    marker="_", markersize=9, markeredgewidth=1.8)
            for few in (False, True):
                k = (n < FEW) == few
                ax.scatter(x[k], p50[k], s=40, zorder=3, linewidth=1.8, edgecolor=COLOR[v],
                           color="white" if few else COLOR[v])
        ax.set_yscale("log")
        ax.set_xticks(x, [f"{label}\n{c:,}" for (label, _, _), c in zip(groups[by], n)])
        ax.set_xlabel(f"{title}   (below: number of matches)")
        ax.grid(True, axis="y", color=GRID, linewidth=0.8)
        ax.set_axisbelow(True)
        ax.set_title(f"MATCH latency by {title}", loc="left")
        if i == 0:
            ax.set_ylabel("latency (cycles, log)")
            ax.plot([], [], color=INK2, linewidth=1.3, linestyle=(0, (4, 3)), marker="_", markersize=9,
                    markeredgewidth=1.8, label=f"p99 ({FEW_P99:,}+ matches)")
            ax.fill_between([], [], [], color=INK2, alpha=0.2, linewidth=0, label="p10 to p90")
            ax.scatter([], [], s=40, color="white", edgecolor=INK2, linewidth=1.8, label=f"fewer than {FEW} matches")
            ax.legend(frameon=False, loc="upper left")
        elif ghz:
            sec = ax.secondary_yaxis("right", functions=(lambda c: c / ghz, lambda t: t * ghz))
            sec.set_ylabel("~ns", color=INK2)

    rows, cols = groups["levels"], groups["orders"]
    med = {v: np.full((len(rows), len(cols)), np.nan) for v in data}
    count = np.zeros((len(rows), len(cols)), dtype=int)
    for r, (_, l0, l1) in enumerate(rows):
        for c, (_, o0, o1) in enumerate(cols):
            g = (ma["levels"] >= l0) & (ma["levels"] <= l1) & (ma["orders"] >= o0) & (ma["orders"] <= o1)
            count[r, c] = g.sum()
            if count[r, c]:
                for v in data:
                    med[v][r, c] = over_runs(data[v]["lat"][:, g], np.median)
    lo, hi = np.nanmin([med["A"], med["B"]]), np.nanmax([med["A"], med["B"]])
    blues = LinearSegmentedColormap.from_list("cost", ["#eaf2fc", "#86b6ef", "#257de0", "#0d366b"])
    versus = LinearSegmentedColormap.from_list("versus", [COLOR["B"], "#f0efec", COLOR["A"]])
    change = (med["B"] / med["A"] - 1) * 100
    span = max(5.0, float(np.nanmax(np.abs(change))))
    panels = ((med["A"], blues, LogNorm(lo, max(hi, lo + 1)), f"{names['A']}: median cycles"),
              (med["B"], blues, LogNorm(lo, max(hi, lo + 1)), f"{names['B']}: median cycles"),
              (change, versus, TwoSlopeNorm(0, -span, span),
               f"{names['B']} vs {names['A']}\nblue: {names['A']} faster, orange: {names['B']} faster"))
    for i, (z, cmap, norm, title) in enumerate(panels):
        ax = fig.add_subplot(grid[1, 2 * i:2 * i + 2])
        ax.pcolormesh(np.arange(len(cols) + 1), np.arange(len(rows) + 1), z, cmap=cmap, norm=norm,
                      edgecolor="white", linewidth=1.5)
        for r in range(len(rows)):
            for c in range(len(cols)):
                if count[r, c]:
                    red, green, blue, _ = cmap(norm(z[r, c]))
                    dark = 0.299 * red + 0.587 * green + 0.114 * blue < 0.55
                    text = f"{z[r, c]:+.0f}%" if i == 2 else f"{z[r, c]:,.0f}"
                    ax.text(c + 0.5, r + 0.5, text + ("*" if count[r, c] < FEW else ""), ha="center", va="center",
                            fontsize=6.5 if len(cols) > 9 else 7.5, color="white" if dark else INK)
        ax.set_xticks(np.arange(len(cols)) + 0.5, [g[0] for g in cols], rotation=45 if len(cols) > 7 else 0)
        ax.set_yticks(np.arange(len(rows)) + 0.5, [g[0] for g in rows])
        ax.tick_params(length=0)
        for s in ax.spines.values():
            s.set_visible(False)
        ax.set_xlabel("orders filled")
        ax.set_title(title, loc="left", fontsize=9)
        if i == 0:
            ax.set_ylabel("price levels touched")
    fig.suptitle(f"{ds}   what the size of a match costs   (* = fewer than {FEW} matches)",
                 x=0.01, ha="left", fontsize=11, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.97))
    fig.savefig(path, dpi=130, facecolor="white")
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        plt.close(fig)


def fmt_cycles(x):
    return f"{x:,.0f}" if x >= 1000 else f"{x:.1f}"


def fmt_ns(ns):
    if ns >= 1e6:
        return f"~{ns / 1e6:.2f} ms"
    if ns >= 1e3:
        return f"~{ns / 1e3:.2f} us"
    return f"~{ns:.1f} ns"


def judge(kind, name, q, n_run, ma, mb, lo, hi, p, res, nb):
    """Verdict for one row, worded with variant B's name."""
    if q is not None and q < 100 and n_run < 10 / (1 - q / 100):
        return "too few samples"
    if not (math.isfinite(lo) and math.isfinite(hi)):
        return "n/a"
    if kind == "latency" and name != "mean" and abs(mb - ma) <= res * 1.001:
        return "within timer resolution"
    words = {"latency": ("faster", "slower"), "ins": ("fewer", "more"), "ipc": ("lower", "higher")}[kind]
    if hi < 0 and p < 0.05:
        return f"{nb} {words[0]}"
    if lo > 0 and p < 0.05:
        return f"{nb} {words[1]}"
    return "no clear difference"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("results")
    ap.add_argument("--csv", help="also write the comparison table to this CSV file")
    ap.add_argument("--matches", action="store_true", help="also print MATCH latency by orders filled and levels touched")
    ap.add_argument("--pooled", action="store_true", help="also print pooled percentiles of all samples")
    ap.add_argument("--boot", type=int, default=10000, help="bootstrap resamples (default 10000)")
    ap.add_argument("--plot", action="store_true", help="save the pictures in the results directory")
    ap.add_argument("--show", action="store_true", help="also open the plots in a window (implies --plot)")
    ap.add_argument("--labels", help="names for variants A and B, e.g. walk,index (overrides variants.csv)")
    args = ap.parse_args()
    args.plot = args.plot or args.show

    manifest = os.path.join(args.results, "manifest.csv")
    if not os.path.exists(manifest):
        sys.exit(f"no manifest.csv in {args.results}")

    runs = defaultdict(list)            # (dataset, variant) -> list of run prefixes
    impls = {}
    with open(manifest) as f:
        for row in csv.DictReader(f):
            if row["exit"] != "0":
                print(f"skipping failed run: {row['dataset']} round {row['round']} {row['variant']}", file=sys.stderr)
                continue
            runs[(row["dataset"], row["variant"])].append(os.path.join(args.results, row["dataset"], row["prefix"]))
            impls[row["variant"]] = row["impl"]

    info = load_variants(args.results, impls, args.labels)
    na, nb = info["A"]["label"], info["B"]["label"]
    names = {"A": na, "B": nb}

    env = os.path.join(args.results, "env.txt")
    if os.path.exists(env):
        with open(env) as f:  # run settings, without the A=/B= books (shown by name below)
            print(" ".join(t for t in f.readline().split() if not t.startswith(("A=", "B="))))

    rng = np.random.default_rng(12345)
    table = []
    datasets = sorted({d for d, _ in runs})
    W = max(20, len(na), len(nb))      # width of a value column

    for ds in datasets:
        pa, pb = runs.get((ds, "A"), []), runs.get((ds, "B"), [])
        if not pa or not pb:
            print(f"\n{ds}: missing runs of {na if not pa else nb}, skipped")
            continue

        sums = {read_meta(p + ".meta").get("checksum") for p in pa + pb}
        mlock_off = sum(read_meta(p + ".meta").get("mlock") == "0" for p in pa + pb)
        check = "identical" if len(sums) == 1 else f"DIFFERENT ({len(sums)} values): books did not do the same work!"
        units = {run_unit(p) for p in pa + pb}
        unit = sorted(units)[0]
        clocks = {}
        for v, prefixes in (("A", pa), ("B", pb)):
            g = [x for x in (run_clock(p) for p in prefixes) if x]
            clocks[v] = float(np.median(g)) if g and len(g) == len(prefixes) and unit == "cycles" else None

        print(f"\n=== {ds}   checksums: {check}")
        for v, prefixes in (("A", pa), ("B", pb)):
            i = info[v]
            what = [f"book {i['impl']}"]
            if i["build"]:
                what.append(f"build {i['build']}")
            if i["flags"].strip():
                what.append(f"flags {i['flags'].replace(';', ',').strip()}")
            cfgs = sorted({read_meta(p + ".meta").get("config", "") for p in prefixes} - {""})
            if cfgs:
                what.append(f"config {'/'.join(cfgs)}")
            replays = {read_meta(p + ".meta").get("replay", "with order table") for p in prefixes}
            if replays != {"evicted"}:
                what.append("replay data left in the caches" if replays == {"book only"}
                            else f"replay {'/'.join(sorted(replays))}")
            lookups = {read_meta(p + ".meta").get("lookup") for p in prefixes} - {None, "table"}
            if lookups:
                what.append("book alone, no id lookup")
            clock = f", core {clocks[v]:.3f} GHz" if clocks[v] else ""
            print(f"    {v} = {i['label']:<{max(len(na), len(nb))}}   {', '.join(what)}   ({len(prefixes)} runs{clock})")
        if len(units) > 1:
            print(f"    error: runs in different units ({', '.join(sorted(units))}): not comparable, skipped")
            continue
        configs = {read_meta(p + ".meta").get("config") for p in pa + pb} - {None}
        if len(configs) > 1:
            print(f"    warning: the books ran at different configs ({', '.join(sorted(configs))}): "
                  "the capacities alone can change latency")
        if mlock_off:
            print(f"    warning: {mlock_off} runs without mlockall (page faults possible in timed ops)")
        if min(len(pa), len(pb)) < 5:
            print("    warning: fewer than 5 runs per variant: confidence intervals are unreliable")
        if clocks["A"] and clocks["B"] and abs(clocks["B"] / clocks["A"] - 1) > 0.002:
            print(f"    warning: the core clocks differ by {abs(clocks['B'] / clocks['A'] - 1) * 100:.2f}%: "
                  "cycles and ns can disagree (was bench-mode on for every run?)")
        timers = {read_meta(p + ".meta").get("timer", "tsc") for p in pa + pb}
        res, res_src = timer_resolution(pa + pb, unit)
        ns_note = ", ~ns = cycles / measured core clock" if clocks["A"] and clocks["B"] else ""
        print(f"    timer {'/'.join(sorted(timers))}, resolution {res:g} {unit} ({res_src}){ns_note}")
        print(f"    change = {nb} relative to {na};  noise = run-to-run spread, {na} / {nb}")
        if res >= 2:
            print("    note: percentile differences of one tick or less are reported as 'within timer resolution';"
                  "\n          the mean is not affected (rounding averages out).")

        def cell(x, v):
            if unit == "cycles" and clocks[v]:
                return f"{fmt_cycles(x)} ({fmt_ns(x / clocks[v])})"
            return fmt_cycles(x)

        def compare(op, kind, name, q, a, b, n_run):
            ma, mb = float(np.median(a)), float(np.median(b))
            rel = mb / ma - 1 if ma else float("nan")
            lo, hi = bootstrap_rel(a, b, args.boot, rng)
            p = mwu_p(a, b)
            verdict = judge(kind, name, q, n_run, ma, mb, lo, hi, p, res, nb)
            if name == "max":
                verdict += " (single sample, noisy)"
            if kind == "latency":
                ca, cb = cell(ma, "A"), cell(mb, "B")
            elif kind == "ipc":
                ca, cb = f"{ma:.3f}", f"{mb:.3f}"
            else:
                ca, cb = fmt_cycles(ma), fmt_cycles(mb)
            print(f"   {name:<17} {ca:>{W}} {cb:>{W}} {rel*100:+8.1f}%   [{lo*100:+6.1f}%, {hi*100:+6.1f}%]"
                  f"  {p:7.4f}  {spread(a):5.1f}% /{spread(b):5.1f}%   {verdict}")
            ns = (lambda x, v: round(x / clocks[v], 3) if kind == "latency" and unit == "cycles" and clocks[v] else "")
            table.append({"dataset": ds, "op": op, "kind": kind, "metric": name,
                          "A_label": na, "B_label": nb, "A_impl": info["A"]["impl"], "B_impl": info["B"]["impl"],
                          "unit": unit if kind == "latency" else kind, "A": round(ma, 5), "B": round(mb, 5),
                          "A_ns": ns(ma, "A"), "B_ns": ns(mb, "B"),
                          "rel_diff_pct": round(rel * 100, 3), "ci_lo_pct": round(lo * 100, 3),
                          "ci_hi_pct": round(hi * 100, 3), "p_mwu": round(p, 6),
                          "noise_A_pct": round(spread(a), 3), "noise_B_pct": round(spread(b), 3),
                          "runs_A": len(a), "runs_B": len(b), "samples_per_run": n_run, "verdict": verdict})

        plot_data = {}
        hists = {}
        matches = None
        for op in OPS:
            if not all(sample_file(p, op) for p in pa + pb):
                continue
            curves = {"A": [], "B": []}
            per = {"A": [], "B": []}
            pooled = {"A": [], "B": []}
            for v, prefixes in (("A", pa), ("B", pb)):
                for p in prefixes:
                    s = load_samples(p, op)
                    m = run_metrics(s)
                    meta = read_meta(p + ".meta")
                    for _, key, _ in IPC_METRICS:
                        if f"{key}.{op}" in meta:
                            m[key] = float(meta[f"{key}.{op}"])
                    per[v].append(m)
                    if args.plot and s.size:
                        curves[v].append(percentile_curve(s))
                        h = hists.setdefault(op, {})
                        h[v] = h.get(v, 0) + latency_counts(s)
                    if args.pooled:
                        pooled[v].append(s)
            n_run = int(np.median([m["n"] for m in per["A"]])) if per["A"] else 0
            if n_run == 0:
                print(f"\n-- {op}: no samples")
                continue

            print(f"\n-- {op}  ({n_run:,} per run)")
            print(f"   {'latency, ' + unit:<17} {na:>{W}} {nb:>{W}} {'change':>9}   {'95% CI':<18} {'p':>7}  "
                  f"{'noise':>14}   verdict")
            for name, q in METRICS:
                a = np.array([m[name] for m in per["A"] if name in m])
                b = np.array([m[name] for m in per["B"] if name in m])
                compare(op, "latency", name, q, a, b, n_run)
            if all(key in m for m in per["A"] + per["B"] for _, key, _ in IPC_METRICS):
                print(f"   {'per op':<17} {na:>{W}} {nb:>{W}}")
                for name, key, kind in IPC_METRICS:
                    a = np.array([m[key] for m in per["A"]])
                    b = np.array([m[key] for m in per["B"]])
                    compare(op, kind, name, None, a, b, n_run)
            print_bands(op, pa, na)
            print_bands(op, pb, nb)
            if op == "MATCH" and (args.matches or args.plot):
                ma, mb = load_matches(pa, unit), load_matches(pb, unit)
                if ma and mb and np.array_equal(ma["orders"], mb["orders"]) and np.array_equal(ma["levels"], mb["levels"]):
                    matches = (ma, mb)
                    if args.matches:
                        print_matches(ma, mb, names)
                elif args.matches:
                    print("   no match sizes: recorded by an older abReplay, or the books made different matches")

            if args.plot:
                plot_data[op] = {"curves": curves, "per": per,
                                 "rows": [r for r in table if r["dataset"] == ds and r["op"] == op]}

            if args.pooled:
                print("   pooled over all runs:")
                for v in ("A", "B"):
                    allv = np.concatenate(pooled[v])
                    qs = [50, 90, 99, 99.9, 99.99, 99.999]
                    vals = np.percentile(allv, qs, method="higher")
                    cells = "  ".join(f"p{q:g}={x:.1f}" for q, x in zip(qs, vals))
                    print(f"     {names[v]}: n={allv.size:,}  {cells}  max={allv.max():.1f}")

        if args.plot and plot_data:
            png = os.path.join(args.results, f"{ds}.png")
            ghz = clocks["A"] if clocks["A"] and clocks["B"] else None
            plot_dataset(ds, names, plot_data, len(pa), len(pb), png, unit, ghz)
            dist = os.path.join(args.results, f"{ds}-distribution.png")
            plot_distribution(ds, names, {op: h for op, h in hists.items() if len(h) == 2}, dist, unit, ghz)
            pictures = [png, dist]
            if matches:
                pictures.append(os.path.join(args.results, f"{ds}-matches.png"))
                plot_matches(ds, names, *matches, pictures[-1], ghz)
            print("\nplots written to " + "\n                 ".join(pictures))

    print("\nnoise = run-to-run median absolute deviation. A difference smaller than the noise,"
          "\nor than what an A/A run reports, is not a real effect."
          "\nIPC slowest 1%: IPC of the ops at or above the run's p99. Low IPC there with the usual"
          "\ninstruction count means stalls (cache misses, mispredicts); many more instructions"
          "\nmeans the slow ops do more work.")

    if args.show:
        import matplotlib.pyplot as plt
        plt.show()

    if args.csv and table:
        with open(args.csv, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(table[0].keys()))
            w.writeheader()
            w.writerows(table)
        print(f"table written to {args.csv}")


if __name__ == "__main__":
    main()
