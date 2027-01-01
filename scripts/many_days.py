#!/usr/bin/env python3
"""many_days.py - does one book keep its advantage over another on many stocks and days?

Runs scripts/ab_orderbook.sh on every stock and day, and puts the days together: what --book does
to the common operations, and to the slowest matches, against --against. Every day counts once, and
a stock is shown by its median day. To compare all the queues at once, see full_benchmark.py.

  python3 scripts/many_days.py prepare     # download (spends credits, asks first), convert, profile
  sudo bench-mode on ab
  python3 scripts/many_days.py run --book BOOK         # run it again to go on after a stop
  sudo bench-mode off
  python3 scripts/many_days.py report --book BOOK      # the days together

A day is only a fair test for a book that was not tuned on it: pass others with --days. `prepare`
needs databento, `run` and `report` numpy. `run` reduces each day to one small file in <out>/days
and deletes its samples (several GB for a busy day; --keep keeps them). It refuses to mix two
versions of abReplay.
"""
import argparse
import concurrent.futures
import csv
import hashlib
import json
import os
import shutil
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent
sys.dont_write_bytecode = True      # no __pycache__ in the repository
sys.path.insert(0, str(SCRIPTS))
import mbo_data  # noqa: E402

ROOT = SCRIPTS.parent

STOCKS = ["NVDA", "TSLA", "AAPL", "QQQ", "CSCO", "EXC", "INTC", "AAL", "MELI"]
# Five drawn at random, one from each fifth of 1 September to 17 December 2026, and the
# quarterly expiration of options (18 December).
DAYS = ["2026-09-02", "2026-09-29", "2026-10-22", "2026-11-12", "2026-12-11", "2026-12-18"]

CONFIGS = ["small", "standard", "large", "ipo"]
LONGEST_MATCH = 16_384          # MAX_MATCH_EVENTS of mbo_to_events.py


def stem(stock, day):
    return f"xnas-itch-{stock.lower()}-{day.replace('-', '')}"


def files(data, stock, day):
    s = stem(stock, day)
    return {"dbn": data / f"{s}.mbo.dbn.zst", "events": data / f"{s}.events",
            "json": data / f"{s}.events.json", "profile": data / f"{s}.profile.json"}


def ready(f):
    """Whether a day is converted and profiled, by a version of mbo_to_events.py that does it as today's."""
    return all(f[k].exists() for k in ("events", "json", "profile")) and not old_events(f)


def old_events(f):
    """The first mbo_to_events.py replayed two kinds of matches as reported: those of more than 1,000 orders,
    and those where the feed names the wrong side. Files with neither are the same in both versions."""
    if not f["json"].exists():
        return False
    c = json.loads(f["json"].read_text())
    long = c.get("too_long_groups", 0)
    return ("aggressor on the resting side" in c.get("nonfifo_patterns", {})
            or long > 0 and c.get("too_long_execs", 0) <= long * LONGEST_MATCH)


def book_config(f):
    """The smallest config that holds the day with headroom, from the numbers of its profile: what an old
    profile says itself can be missing, or out of date. ipo if none does."""
    p = json.loads(f["profile"].read_text())
    orders, levels = p["max_live_orders"], max(p["max_price_levels_per_side"].values())
    return next((name for name, most_orders, most_levels in mbo_data.BOOK_CONFIGS
                 if orders * mbo_data.HEADROOM <= most_orders and levels * mbo_data.HEADROOM <= most_levels), None)


def days_of(args):
    return getattr(args, "pairs", None) or [(s, d) for d in args.days for s in args.stocks]


# ---------------------------------------------------------------- prepare
def step(cmd, log):
    """Runs one step with its output in a log. Returns None, or why it failed."""
    with open(log, "w") as f:
        rc = subprocess.run([sys.executable, *map(str, cmd)], stdout=f, stderr=subprocess.STDOUT).returncode
    return None if rc == 0 else f"exit code {rc}, see {log}"


def convert_day(args, tmp, stock, day):
    f = files(args.data, stock, day)
    name = stem(stock, day)
    if not (f["events"].exists() and f["json"].exists()) or old_events(f):
        part = tmp / f"{name}.events"
        if err := step([SCRIPTS / "mbo_to_events.py", f["dbn"], "-o", part], tmp / f"{name}.convert.log"):
            return f"conversion failed: {err}"
        os.replace(part, f["events"])       # then the .json: until it is there, the day is not ready
        os.replace(f"{part}.json", f["json"])
    if not f["profile"].exists():
        part = tmp / f"{name}.profile.json"
        if err := step([SCRIPTS / "mbo_data.py", "profile", f["dbn"], "--json", part], tmp / f"{name}.profile.log"):
            return f"profile failed: {err}"
        os.replace(part, f["profile"])
    return None


def cmd_prepare(args):
    tmp = args.data / "partial"         # nothing gets its real name before it is complete
    tmp.mkdir(parents=True, exist_ok=True)
    todo = days_of(args)
    missing = [(s, d) for s, d in todo if not files(args.data, s, d)["dbn"].exists()
               and not ready(files(args.data, s, d))]
    if old := [f"{s} {d}" for s, d in todo if old_events(files(args.data, s, d))]:
        print("converted by an older mbo_to_events.py, to do again: " + ", ".join(old))
    if missing:
        print(f"{len(missing)} days to download into {args.data}: this spends Databento credits "
              "(price: scripts/mbo_data.py cost STOCK DAY...)")
        if not args.yes and input("Go on? [y/N] ").strip().lower() != "y":
            sys.exit("cancelled")
    for i, (s, d) in enumerate(missing, 1):
        target = files(args.data, s, d)["dbn"]
        part = tmp / target.name
        part.unlink(missing_ok=True)
        print(f"[{i}/{len(missing)}] downloading {s} {d} ...", flush=True)
        if err := step([SCRIPTS / "mbo_data.py", "download", s, d, "--out", tmp, "--yes"], tmp / f"{stem(s, d)}.download.log"):
            sys.exit(f"download of {s} {d} failed: {err}\n(run the same command again to go on from here)")
        os.replace(part, target)

    failed = {}
    print(f"converting and profiling, {args.jobs} days at a time ...", flush=True)
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        jobs = {pool.submit(convert_day, args, tmp, s, d): (s, d) for s, d in todo}
        for n, job in enumerate(concurrent.futures.as_completed(jobs), 1):
            s, d = jobs[job]
            if err := job.result():
                failed[(s, d)] = err
            print(f"[{n}/{len(todo)}] {s} {d}: {failed.get((s, d), 'ok')}", flush=True)

    print(f"\n{'':<17} {'events':>12} {'live orders':>12} {'levels/side':>12} {'largest match':>14}  {'config':<9} notes")
    for s, d in sorted(todo, key=lambda x: args.stocks.index(x[0])):
        f = files(args.data, s, d)
        if (s, d) in failed:
            print(f"{s:<5} {d}   {failed[(s, d)]}")
            continue
        c, p, config = json.loads(f["json"].read_text()), json.loads(f["profile"].read_text()), book_config(f)
        notes = []
        adds = p["actions"].get("A", 0)
        if adds and p["off_tick_prices"] > adds / 1000:
            notes.append(f"{p['off_tick_prices']:,} prices off the cent grid")
        if not config:
            notes.append("too big for the named configs with 2x headroom: runs with ipo")
        m, nf = c.get("match_execs", 0), c.get("nonfifo_execs", 0)
        if m + nf and nf > 0.25 * (m + nf):
            notes.append(f"{100 * nf / (m + nf):.0f}% of executions not in price-time order (replayed as reported)")
        print(f"{s:<5} {d}  {c['events_out']:12,} {p['max_live_orders']:12,} {max(p['max_price_levels_per_side'].values()):12,}"
              f" {c.get('max_execs_per_match', 0):14,}  {config or 'ipo':<9} {'; '.join(notes)}")
    if failed:
        sys.exit(f"\n{len(failed)} days failed (run the same command again to retry them)")
    print("\nready: " + getattr(args, "ready", "sudo bench-mode on ab; python3 scripts/many_days.py run --book BOOK; sudo bench-mode off"))


# ---------------------------------------------------------------- run
def reduce_day(raw, a, b, rounds):
    """The medians over the runs of one comparison: latencies in ns, and what the matches were."""
    import numpy as np
    import abstat

    with open(raw / "manifest.csv") as f:
        rows = list(csv.DictReader(f))
    runs = {v: [str(raw / r["dataset"] / r["prefix"]) for r in rows if r["variant"] == v and r["exit"] == "0"] for v in "AB"}
    if any(len(runs[v]) != rounds for v in "AB"):
        raise RuntimeError(f"only {len(runs['A'])} and {len(runs['B'])} of {rounds} runs succeeded")
    checksums = {abstat.read_meta(p + ".meta").get("checksum") for v in "AB" for p in runs[v]}
    if len(checksums) != 1 or None in checksums:
        raise RuntimeError("the books did not do the same work: checksums differ")

    out = {"A": a, "B": b, "runs": rounds, "ops": {}, "day_ns": {}}
    clock = {v: [abstat.run_clock(p) for p in runs[v]] for v in "AB"}
    total = {v: [0.0] * rounds for v in "AB"}
    for op in abstat.OPS:
        if not all(abstat.sample_file(p, op) for v in "AB" for p in runs[v]):
            continue
        res = {}
        for v in "AB":
            ms = []
            for i, p in enumerate(runs[v]):
                m = abstat.run_metrics(abstat.load_samples(p, op))
                if m["n"]:
                    total[v][i] += m["mean"] * m["n"] / clock[v][i]
                    ms.append({k: x / clock[v][i] for k, x in m.items() if k != "n"} | {"n": m["n"]})
            if ms:
                res["n"] = ms[0]["n"]
                res[v] = {k: float(np.median([m[k] for m in ms])) for k in ms[0] if k != "n"}
        if "n" in res:
            out["ops"][op] = res
    out["day_ns"] = {v: float(np.median(total[v])) for v in "AB"}

    ma, mb = (abstat.load_matches(runs[v], "cycles") for v in "AB")
    if ma and mb:
        orders = ma["orders"]
        out["matches"] = {"n": int(orders.size), "largest": int(orders.max()), "over_64": int((orders > 64).sum()),
                          "orders": int(orders.sum()), "by_orders": []}
        ghz = {v: float(np.median(clock[v])) for v in "AB"}
        for label, lo, hi in abstat.size_groups(orders):
            g = (orders >= lo) & (orders <= hi)
            if g.any():
                out["matches"]["by_orders"].append(
                    {"orders": label, "n": int(g.sum()),
                     **{v: abstat.over_runs(m["lat"][:, g], np.median) / ghz[v] for v, m in (("A", ma), ("B", mb))}})
    return out


def keep_sudo(stop):
    while not stop.wait(60):
        subprocess.run(["sudo", "-nv"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def cmd_run(args):
    replay = args.build / "bench" / "abReplay"
    if not replay.exists():
        sys.exit(f"{replay} not found: cmake --build {args.build} -j")
    sha = hashlib.sha256(replay.read_bytes()).hexdigest()
    done_dir, raw_dir = args.out / "days", args.out / "raw"
    for d in (done_dir, raw_dir):
        d.mkdir(parents=True, exist_ok=True)
    for f in done_dir.glob("*.json"):
        r = json.loads(f.read_text())
        if (r["A"], r["B"]) != (args.against, args.book):
            sys.exit(f"{f} compares {r['B']} with {r['A']}: use another --out")
        if r["abReplay"] != sha:
            sys.exit(f"{f} was measured with another build of abReplay. These days are only a test while the code\n"
                     "stays the same: go back to that build, or start over with another --out.")

    config = {}
    for s in args.stocks:       # one config per stock, so that its days differ by the day only
        names = []
        for d in args.days:
            f = files(args.data, s, d)
            if not ready(f):
                sys.exit(f"{s} {d} is not ready: python3 scripts/many_days.py prepare")
            names.append(book_config(f) or "ipo")
        config[s] = max(names, key=CONFIGS.index)

    todo = [(s, d) for s, d in days_of(args) if not (done_dir / f"{stem(s, d)}.json").exists()]
    if not todo:
        print("everything is measured already, see: many_days.py report")
        return
    size = {(s, d): files(args.data, s, d)["events"].stat().st_size for s, d in todo}
    need = 2 * args.rounds * max(size.values()) // 7      # 4 bytes for each 32-byte event and run, and some more
    if shutil.disk_usage(args.out).free < 2 * need:
        sys.exit(f"needs {2 * need / 1e9:.0f} GB free in {args.out}")

    stop = threading.Event()
    if args.launch == "bench":
        subprocess.run(["sudo", "-v"], check=True)
        threading.Thread(target=keep_sudo, args=(stop,), daemon=True).start()
    git = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--short", "HEAD"], capture_output=True, text=True).stdout.strip()
    failed, start, bytes_done, bytes_all = [], time.time(), 0, sum(size[(s, d)] for s, d in todo)
    print(f"{args.book} against {args.against}: {len(todo)} days of {args.rounds} rounds", flush=True)
    try:
        for i, (s, d) in enumerate(todo, 1):
            a, b = args.against, args.book
            name = stem(s, d)
            raw, log = raw_dir / name, raw_dir / f"{name}.log"
            shutil.rmtree(raw, ignore_errors=True)
            t0 = time.time()
            with open(log, "w") as f:
                rc = subprocess.run([str(SCRIPTS / "ab_orderbook.sh"), "-a", a, "-b", b, "-r", str(files(args.data, s, d)["events"]),
                                     "-C", config[s], "-n", str(args.rounds), "-B", str(args.build), "-l", args.launch,
                                     "-N", "-o", str(raw)], stdout=f, stderr=subprocess.STDOUT, cwd=ROOT).returncode
            if rc == 3:
                sys.exit(f"the counters cannot be read, see {log}")
            what = f"[{i}/{len(todo)}] {s} {d}"
            try:
                if rc != 0:
                    raise RuntimeError(f"exit code {rc}, see {log}")
                r = reduce_day(raw, a, b, args.rounds)
            except (RuntimeError, OSError) as e:
                failed.append(f"{s} {d}: {e}")
                print(f"{what}: FAILED, {e}", flush=True)
                continue
            r |= {"stock": s, "day": d, "config": config[s], "abReplay": sha, "git": git}
            part = done_dir / f"{name}.part"
            part.write_text(json.dumps(r, indent=1))
            os.replace(part, done_dir / f"{name}.json")
            if not args.keep:
                for f in raw.rglob("*.u32"):
                    f.unlink()
            bytes_done += size[(s, d)]
            left = (time.time() - start) / bytes_done * (bytes_all - bytes_done)
            print(f"{what}: {time.time() - t0:.0f} s, about {left / 60:.0f} min left", flush=True)
    except KeyboardInterrupt:
        sys.exit("\nstopped: run the same command again to go on")
    finally:
        stop.set()
    if failed:
        print(f"\n{len(failed)} days failed (run the same command again to retry them):\n  " + "\n  ".join(failed))
    print(f"\nnext: python3 scripts/many_days.py report --book {args.book} --against {args.against}")


# ---------------------------------------------------------------- report
def pct(b, a):
    return (b / a - 1) * 100


def day_row(r):
    """One comparison of one day: B against A. Negative: B is faster."""
    ops, a, b = r["ops"], "A", "B"
    row = {"stock": r["stock"], "day": r["day"], "day_pct": pct(r["day_ns"][b], r["day_ns"][a])}
    for op in ("ADD", "CANCEL", "MATCH"):
        if op in ops:
            o = ops[op]
            row |= {f"{op.lower()}_mean_pct": pct(o[b]["mean"], o[a]["mean"]),
                    f"{op.lower()}_p999_a": o[a]["p99.9"], f"{op.lower()}_p999_b": o[b]["p99.9"],
                    f"{op.lower()}_p999_ns": o[b]["p99.9"] - o[a]["p99.9"]}
    if "MATCH" in ops:
        x, y = ops["MATCH"][a]["max"], ops["MATCH"][b]["max"]
        row |= {"slowest_a": x, "slowest_b": y, "slowest_ns": y - x, "slowest_pct": pct(y, x)}
    if "matches" in r:
        row |= {"largest_match": r["matches"]["largest"], "matches_over_64": r["matches"]["over_64"], "matches": r["matches"]["n"]}
    return row


def ns(x):
    return f"{x / 1000:.2f} us" if abs(x) >= 1000 else f"{x:.0f} ns"


def table(rows, stocks, columns):
    """Median day, [best, worst day] and how many days B won, for every stock."""
    print("  " + f"{'':<6}" + "".join(f"{title:>36}" for title, _, _ in columns))
    for s in stocks:
        mine = [r for r in rows if r["stock"] == s]
        cells = ""
        for _, key, unit in columns:
            v = [r[key] for r in mine if key in r]
            if not v:
                cells += f"{'-':>36}"
                continue
            f = (lambda x: f"{x:+.1f}%") if unit == "%" else (lambda x: f"{x:+.1f}")
            cells += f"{f'{f(statistics.median(v))} [{f(min(v))}, {f(max(v))}] {sum(x < 0 for x in v)}/{len(v)}':>36}"
        print(f"  {s:<6}{cells}")


def spearman(x, y):
    def rank(v):
        order = sorted(range(len(v)), key=v.__getitem__)
        r = [0.0] * len(v)
        i = 0
        while i < len(v):
            j = i
            while j + 1 < len(v) and v[order[j + 1]] == v[order[i]]:
                j += 1
            for k in range(i, j + 1):
                r[order[k]] = (i + j) / 2
            i = j + 1
        return r
    rx, ry = rank(x), rank(y)
    mx, my = statistics.mean(rx), statistics.mean(ry)
    num = sum((p - mx) * (q - my) for p, q in zip(rx, ry))
    den = (sum((p - mx) ** 2 for p in rx) * sum((q - my) ** 2 for q in ry)) ** 0.5
    return num / den if den else float("nan")


def cmd_report(args):
    a, b, rows = args.against, args.book, []
    for f in sorted((args.out / "days").glob("*.json")):
        r = json.loads(f.read_text())
        if (r["A"], r["B"]) == (a, b) and r["stock"] in args.stocks and r["day"] in args.days:
            rows.append(day_row(r))
    planned = len(args.stocks) * len(args.days)
    if not rows:
        sys.exit(f"nothing measured in {args.out}")
    complete = len(rows) == planned
    print(f"{b} against {a}: {len(rows)} of {planned} days measured")
    have = {(r["stock"], r["day"]) for r in rows}
    gone = [f"{s} {d}" for s, d in days_of(args) if (s, d) not in have]
    if gone:
        print("  missing: " + ", ".join(gone))
    if not complete:
        print("\nNOT COMPLETE: the medians below can still change.")

    def med(rows, key, stocks):
        return {s: statistics.median(v) for s in stocks if (v := [r[key] for r in rows if r["stock"] == s and key in r])}

    stocks = [s for s in args.stocks if any(r["stock"] == s for r in rows)]
    print(f"\n   median day [best, worst day], days won by {b}. Negative: {b} is faster.\n")
    table(rows, stocks, [("whole day", "day_pct", "%"), ("average add", "add_mean_pct", "%"),
                         ("average cancel", "cancel_mean_pct", "%"), ("average match", "match_mean_pct", "%")])
    print()
    table(rows, stocks, [("adds 1 in 1,000, ns", "add_p999_ns", "ns"), ("cancels 1 in 1,000, ns", "cancel_p999_ns", "ns"),
                         ("matches 1 in 1,000, ns", "match_p999_ns", "ns"), ("slowest match", "slowest_pct", "%")])
    slow = {s: (statistics.median(r["slowest_a"] for r in rows if r["stock"] == s),
                statistics.median(r["slowest_b"] for r in rows if r["stock"] == s)) for s in stocks}
    print(f"\n   slowest match, median day ({a} -> {b}): " + ", ".join(f"{s} {ns(x)} -> {ns(y)}" for s, (x, y) in slow.items()))

    print("\n== The worst stock, on its median day")
    for key, title, show in (("day_pct", "whole day", lambda x: f"{x:+.1f}%"), ("match_mean_pct", "average match", lambda x: f"{x:+.1f}%"),
                             ("add_p999_ns", "slowest 1 in 1,000 adds", lambda x: f"{x:+.1f} ns"),
                             ("cancel_p999_ns", "slowest 1 in 1,000 cancels", lambda x: f"{x:+.1f} ns"),
                             ("slowest_ns", "slowest match", lambda x: f"{x:+.0f} ns")):
        if m := med(rows, key, stocks):
            worst = max(m, key=m.get)
            print(f"  {title:<28} {show(m[worst]):>10}  ({worst})   faster on {sum(x < 0 for x in m.values())} of {len(m)} stocks")

    print("\n== Does it depend on how deep the matches go?")
    deep = sorted((r for r in rows if "largest_match" in r), key=lambda r: r["largest_match"])
    if len(deep) > 2:
        print(f"   rank correlation of the largest match with A/B of the slowest match (A = {a}, B = {b}): "
              f"{spearman([r['largest_match'] for r in deep], [r['slowest_a'] / r['slowest_b'] for r in deep]):.2f} over {len(deep)} days")
        print(f"   {'largest match':>16} {'days':>5} {'slowest match: A / B, median':>38} {'days won by B':>24}")
        lo = 1
        for hi in (32, 64, 128, 256, 512, 1024, 4096, 1 << 30):
            g = [r for r in deep if lo <= r["largest_match"] <= hi]
            if g:
                label = f"{lo}-{hi}" if hi < 1 << 30 else f"{lo}+"
                print(f"   {label:>16} {len(g):5} {statistics.median(r['slowest_a'] / r['slowest_b'] for r in g):37.2f}x"
                      f" {sum(r['slowest_ns'] < 0 for r in g):17} of {len(g)}")
            lo = hi + 1

    out = args.out / "days.csv"
    keys = list(dict.fromkeys(k for r in rows for k in r))
    with open(out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        w.writerows({k: round(v, 3) if isinstance(v, float) else v for k, v in r.items()} for r in rows)
    print(f"\nevery day: {out}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name, text in (("prepare", "download, convert and profile the days"), ("run", "benchmark them"),
                       ("report", "put the days together")):
        p = sub.add_parser(name, help=text)
        p.add_argument("--data", type=Path, default=Path("data"))
        p.add_argument("--stocks", type=lambda x: x.upper().split(","), default=STOCKS, help="only these, e.g. EXC,MELI (a trial)")
        p.add_argument("--days", type=lambda x: x.split(","), default=DAYS, help="only these, e.g. 2026-09-02")
        if name == "prepare":
            p.add_argument("--jobs", type=int, default=4, help="days converted at the same time (default 4)")
            p.add_argument("--yes", action="store_true", help="do not ask before downloading")
        else:
            p.add_argument("--book", required=True, help="the book to judge, as in catalog.hpp")
            p.add_argument("--against", default="list-ladder", help="the book it is compared with (default list-ladder)")
            p.add_argument("--out", type=Path, help="default results/days-BOOK-vs-AGAINST")
        if name == "run":
            p.add_argument("--build", type=Path, default=Path("build"))
            p.add_argument("--rounds", type=int, default=5)
            p.add_argument("--launch", choices=("bench", "plain"), default="bench", help="as ab_orderbook.sh -l")
            p.add_argument("--keep", action="store_true", help="keep the samples of every run")
    args = ap.parse_args()
    if hasattr(args, "out") and args.out is None:
        args.out = Path(f"results/days-{args.book}-vs-{args.against}")
    for k in ("data", "out", "build"):
        if hasattr(args, k):
            setattr(args, k, getattr(args, k).resolve())
    {"prepare": cmd_prepare, "run": cmd_run, "report": cmd_report}[args.cmd](args)


if __name__ == "__main__":
    main()