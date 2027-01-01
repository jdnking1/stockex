#!/usr/bin/env python3
"""full_benchmark.py - every number of the order queue post, from one build and one set of runs.

  python3 scripts/full_benchmark.py plan        # what will run; nothing is measured
  python3 scripts/full_benchmark.py prepare     # download (spends credits, asks first), convert, profile
  sudo bench-mode on ab
  python3 scripts/full_benchmark.py trial       # one small day, 2 rounds: does it work, and how long will it all take?
  python3 scripts/full_benchmark.py run         # run it again to go on after a stop
  sudo bench-mode off
  python3 scripts/full_benchmark.py report      # the summary, and one archive with all the results and profiles

There are three sets of queues, each with its own results and archive. The first compares the designs.
--plan sizes, after each command, compares one design at chunks of 32, 64, 128 and 256, and what each
part of it brings. --plan sizes-only is those four sizes again, and a loop that starts sooner.

On each day every book runs once per round, in random order, so they all share the same baseline.
Latencies and counters are measured in separate runs. Each run is reduced as soon as it ends and its
samples are deleted. The groups of days stay apart: the queues were tuned on "first".

It refuses to mix two builds, or to run a build older than the sources. Needs numpy, and databento
for `prepare`.
"""
import argparse
import csv
import dataclasses
import hashlib
import json
import os
import random
import shutil
import statistics
import subprocess
import sys
import tarfile
import threading
import time
from pathlib import Path

sys.dont_write_bytecode = True      # no __pycache__ in the repository
SCRIPTS = Path(__file__).resolve().parent
ROOT = SCRIPTS.parent
sys.path.insert(0, str(SCRIPTS))
import many_days  # noqa: E402

# ---------------------------------------------------------------- the plan
# Drawn before any of them was looked at: random.Random(2026), one from each sixth of the trading
# days from 2 January to 31 August 2026.
NEW_DAYS = ["2026-01-07", "2026-02-26", "2026-04-16", "2026-05-27", "2026-07-13", "2026-08-31"]

GROUPS = {
    # the queues were tuned on these three
    "first": [("NVDA", "2026-11-24"), ("ANT", "2026-11-19"), ("AAPL", "2025-04-09")],
    "main": [(s, d) for d in many_days.DAYS for s in many_days.STOCKS],
    "unusual": [(s, d) for d in ("2026-09-16", "2026-11-24", "2026-11-27") for s in ("PLUG", "TLT", "SQQQ", "JJSF")],
    "ipo": [("SPCX", "2026-06-12")],
    # a test of where the loop pays: nothing was tuned or drawn on these
    "new": [(s, d) for d in NEW_DAYS for s in ("NVDA", "TSLA")],
}
GROUP_OF = {pair: g for g, pairs in GROUPS.items() for pair in pairs}
PAIRS = list(GROUP_OF)
assert len(PAIRS) == sum(map(len, GROUPS.values())), "a day is in two groups"

LIST = "list-ladder"
NOISE = set(GROUPS["first"] + GROUPS["ipo"] + [(s, "2026-10-22") for s in many_days.STOCKS])
NVDA_LONGEST = ("NVDA", "2026-11-12")   # the day of its biggest match
EVENTS = "l3,ram,walk,brn"
BAND = ["n", "cycles", "ins"] + [f"{e}_{x}" for e in EVENTS.split(",") for x in ("mean", "share_with_one")]


@dataclasses.dataclass
class Plan:
    out: str
    books: dict                 # on every day
    counters: list              # the days where the events are counted too
    against: list               # (book, the one it is compared to) for the report
    again: dict                 # a second time under another name on the NOISE days: the noise
    more: dict = dataclasses.field(default_factory=dict)    # on the days of "first" and in the counters

    def all_books(self):
        return self.books | self.more

    def books_of(self, pair, kind):
        books = dict(self.books)
        if kind == "counters" or GROUP_OF[pair] == "first":
            books |= self.more
        if kind == "latency" and pair in NOISE:
            books |= self.again
        return books


PLANS = {
    "queues": Plan(
        out="results/full",
        books={"list": LIST, "improved": "chunk13-61-sweep-ladder", "bitmap64": "bitmap64-ladder",
               "bitmap64-loop": "bitmap64-sweep-ladder"},
        more={"first-chunks": "chunk64-ladder"},
        again={"list-again": LIST},
        counters=GROUPS["first"] + GROUPS["ipo"] + [NVDA_LONGEST],
        against=[(x, "list") for x in ("improved", "bitmap64", "bitmap64-loop", "first-chunks", "list-again")]),
    # The size.. queues share their code, size64 included, so that nothing but the size differs. size64 against
    # bitmap64-loop, the queue of the engine, is what that shared code costs.
    "sizes": Plan(
        out="results/sizes",
        books={"list": LIST, "first-chunks": "chunk64-ladder", "bitmap64": "bitmap64-ladder",
               "bitmap64-loop": "bitmap64-sweep-ladder", "loop-from-256": "bitmap64-sweep256-ladder",
               "size32": "bitmap32-sweep-ladder", "size64": "bitmap64-generic-ladder",
               "size128": "bitmap128-sweep-ladder", "size256": "bitmap256-sweep-ladder"},
        again={"list-again": LIST, "size64-again": "bitmap64-generic-ladder"},
        counters=list(dict.fromkeys(
            GROUPS["first"] + GROUPS["ipo"] + [NVDA_LONGEST] + [(s, "2026-10-22") for s in many_days.STOCKS]
            + [(s, "2026-11-24") for s in ("PLUG", "TLT", "SQQQ", "JJSF")])),
        against=[("size32", "size64"), ("size128", "size64"), ("size256", "size64"), ("size64-again", "size64"),
                 ("size64", "bitmap64-loop"), ("bitmap64", "first-chunks"), ("bitmap64-loop", "bitmap64"),
                 ("loop-from-256", "bitmap64-loop")]
                + [(x, "list") for x in ("bitmap64-loop", "size32", "size64", "size128", "size256", "list-again")]),
}

# In the first runs of "sizes", the code for more than one word of bitmap made each order of a match wait
# for the one before: 128 and 256 were slower for that, not for their size. This is them again, and a
# loop that starts after 64 orders, which "sizes" does not have.
SIZES = {k: v for k, v in PLANS["sizes"].books.items() if k.startswith("size")}
PLANS["sizes-only"] = Plan(
    out="results/sizes-only",
    books={"bitmap64-loop": PLANS["sizes"].books["bitmap64-loop"], "loop-from-64": "bitmap64-sweep64-ladder"} | SIZES,
    again={"size64-again": SIZES["size64"]},
    counters=PLANS["sizes"].counters,
    against=[(x, "size64") for x in ("size32", "size128", "size256", "size64-again")]
            + [(x, "bitmap64-loop") for x in ("size64", "loop-from-64")])

BEST_CASE = ["7381", "9016"]        # the biggest matches of SPCX 2026-06-12 and NVDA 2026-11-12

ISO = "1-7,17-23"                   # as in ab_orderbook.sh
MAX_CLOCK_DRIFT = 0.005


def jobs_of(args):
    """(pair, kind, rounds) for all there is to measure."""
    return ([(p, "latency", args.rounds) for p in PAIRS] + [(p, "counters", args.counter_rounds) for p in args.plan.counters])


def result_file(out, pair, kind):
    return out / ("days" if kind == "latency" else "counters") / f"{many_days.stem(*pair)}.json"


def cmd_plan(args):
    for g, pairs in GROUPS.items():
        stocks = list(dict.fromkeys(s for s, _ in pairs))
        days = list(dict.fromkeys(d for _, d in pairs))
        print(f"{g:<8} {len(pairs):3} days   {', '.join(stocks)}\n{'':<8} {'':3}        {', '.join(days)}")
    runs = sum(len(args.plan.books_of(p, k)) * r for p, k, r in jobs_of(args))
    print(f"\n{len({s for s, _ in PAIRS})} stocks and funds, {len(PAIRS)} days in all, {runs:,} runs")
    print("books:    " + ", ".join(f"{k} = {v}" for k, v in args.plan.all_books().items()))
    print(f"noise:    {', '.join(args.plan.again)} on {len(NOISE)} days")
    print(f"counters: {EVENTS} on {len(args.plan.counters)} days")


def cmd_prepare(args):
    many_days.cmd_prepare(argparse.Namespace(
        data=args.data, pairs=PAIRS, stocks=list(dict.fromkeys(s for s, _ in PAIRS)), jobs=args.jobs, yes=args.yes,
        ready="sudo bench-mode on ab; python3 scripts/full_benchmark.py trial" + args.flags))


# ---------------------------------------------------------------- one run
class Failed(RuntimeError):
    pass


def launcher(args):
    if args.launch == "plain":
        return ["taskset", "-c", str(args.cpu)]
    return ["sudo", "systemd-run", "--quiet", "--scope", "--slice=bench.slice", "-p", f"AllowedCPUs={ISO}", "--",
            "prlimit", "--memlock=unlimited:unlimited", "--",
            "setpriv", f"--reuid={os.getuid()}", f"--regid={os.getgid()}", "--init-groups", "--",
            "taskset", "-c", str(args.cpu)]


def replay(args, cmd, log):
    with open(log, "w") as f:
        return subprocess.run([str(c) for c in cmd], stdout=f, stderr=subprocess.STDOUT, cwd=ROOT).returncode


def layout(log):
    """What abReplay says about where the orders lie: how full the chunks are through the day, and in the
    biggest matches."""
    return [x.strip() for x in Path(log).read_text().splitlines()
            if x.startswith(("  live book", "  big match", "    chunks by orders"))]


def follow_feed(args, books, pair, config, logs):
    """Each book against the feed, untimed. Returns what layout() finds for each."""
    out = {}
    for label, book in books.items():
        log = logs / f"check_{label}.log"
        if rc := replay(args, [args.replay, many_days.files(args.data, *pair)["events"], book, "--mode", "match", "--config",
                               config, "--timer", "none", "--check-every", 1_000_000, "--no-mlock"], log):
            raise Failed(f"{book} does not follow the feed (exit code {rc}), see {log}")
        out[label] = layout(log)
    return out


def one_run(args, events, book, config, prefix, counters):
    """Runs one book once and reduces its samples. Latencies in ns, matches in cycles."""
    import numpy as np
    import abstat

    cmd = launcher(args) + [args.replay, events, book, "--out", prefix, "--warmup", 1, "--timer", "pmc",
                            "--mode", "match", "--config", config] + (["--events", EVENTS] if counters else [])
    log = f"{prefix}.log"
    rc = replay(args, cmd, log)
    if rc == 3:
        sys.exit(f"the counters cannot be read, see {log}")
    if rc != 0:
        raise Failed(f"{book} exited with {rc}, see {log}")
    meta = abstat.read_meta(f"{prefix}.meta")
    if args.launch == "bench" and meta.get("mlock") != "1":
        raise Failed(f"memory was not locked, see {log}")
    ghz = float(meta["core_ghz"])
    out = {"meta": meta, "ghz": ghz, "ops": {}, "day_ns": 0.0}
    for op in abstat.OPS:
        if not abstat.sample_file(prefix, op):
            continue
        m = abstat.run_metrics(abstat.load_samples(prefix, op))
        n = m.pop("n")
        if not n:
            continue
        out["ops"][op] = {"n": n} | {k: v / ghz for k, v in m.items()}
        out["ops"][op] |= {k: float(meta[f"{k}.{op}"]) for k in ("ins_mean", "ins_slow1", "ipc", "ipc_slow1") if f"{k}.{op}" in meta}
        out["day_ns"] += out["ops"][op]["mean"] * n
        if counters:
            out["ops"][op]["bands"] = {k.removeprefix(f"band.{op}."): [float(x) for x in v.split(",")]
                                       for k, v in meta.items() if k.startswith(f"band.{op}.")}
    if m := abstat.load_matches([prefix], "cycles"):
        out["matches"] = {"lat": m["lat"][0].astype(np.float32), "orders": m["orders"], "levels": m["levels"],
                          "extras": {k: v[0].astype(np.float32) for k, v in m["extras"].items()}}
    for f in Path(prefix).parent.glob(f"{Path(prefix).name}_*.u32"):
        f.unlink()
    return out


# ---------------------------------------------------------------- one day
def put_together(runs):
    """The runs of every book on one day: medians over the runs, and the matches by size."""
    import numpy as np
    import abstat

    med = lambda v: float(np.median(v))  # noqa: E731
    everything = [r for rs in runs.values() for r in rs]
    if len({r["meta"].get("checksum") for r in everything}) != 1:
        raise Failed("the books did not do the same work: checksums differ")
    clocks = [r["ghz"] for r in everything]
    if max(clocks) / min(clocks) - 1 > MAX_CLOCK_DRIFT:
        raise Failed(f"the core clock moved between {min(clocks):.3f} and {max(clocks):.3f} GHz: is bench-mode on?")

    meta = everything[0]["meta"]
    out = {"ghz": med(clocks), "checksum": meta["checksum"], "books": {},
           "feed": {k: int(meta[k]) for k in ("matched_execs", "auction_execs", "nonfifo_execs", "max_live_orders",
                                              "snapshot_adds") if k in meta}}
    for label, rs in runs.items():
        ops = {}
        for op, first in rs[0]["ops"].items():
            ops[op] = {k: med([r["ops"][op][k] for r in rs]) for k in first if k not in ("n", "bands")} | {"n": first["n"]}
            if "bands" in first:        # from the fastest operations to the slowest: BAND
                ops[op]["bands"] = {k: [round(med(v), 5) for v in zip(*(r["ops"][op]["bands"][k] for r in rs))] for k in first["bands"]}
            ops[op]["runs"] = {k: [round(r["ops"][op][k], 3) for r in rs] for k in ("mean", "p99.9", "max")}
        out["books"][label] = {"ops": ops, "day_ns": med([r["day_ns"] for r in rs]),
                               "day_ns_runs": [round(r["day_ns"]) for r in rs]}

    if not all("matches" in r for r in everything):
        return out
    orders, levels = everything[0]["matches"]["orders"], everything[0]["matches"]["levels"]
    if any(not np.array_equal(r["matches"]["orders"], orders) for r in everything):
        raise Failed("the books did not make the same matches")
    n = int(orders.size)
    m = out["matches"] = {"n": n, "orders": int(orders.sum()), "largest": int(orders.max()),
                          "fill_1": int((orders == 1).sum()), "fill_8_or_fewer": int((orders <= 8).sum()),
                          "fill_over_32": int((orders > 32).sum()), "by_orders": [], "slowest": {}}
    for label, rs in runs.items():
        lat = np.array([r["matches"]["lat"] for r in rs])
        typical = np.median(lat, axis=0)
        i = int(typical.argmax())           # the match that is slowest over the runs, not one unlucky sample
        m["slowest"][label] = {"orders": int(orders[i]), "levels": int(levels[i]), "ns": float(typical[i]) / out["ghz"],
                               "slowest_in_runs": int((lat.argmax(axis=1) == i).sum()), "is_largest": bool(orders[i] == orders.max()),
                               **{k: med([r["matches"]["extras"][k][i] for r in rs]) for k in rs[0]["matches"]["extras"]}}
    for name, lo, hi in abstat.size_groups(orders):
        g = (orders >= lo) & (orders <= hi)
        if not g.any():
            continue
        row = {"orders": name, "n": int(g.sum()), "filled": int(orders[g].sum()), "books": {}}
        for label, rs in runs.items():
            lat = [r["matches"]["lat"][g] for r in rs]
            row["books"][label] = {"cycles_mean": med([x.mean() for x in lat]), "cycles_p50": med([np.median(x) for x in lat]),
                                   "cycles_per_order": med([x.sum() for x in lat]) / row["filled"],
                                   **{k: med([r["matches"]["extras"][k][g].mean() for r in rs]) for k in rs[0]["matches"]["extras"]}}
        m["by_orders"].append(row)
    return out


def measure(args, pair, kind, rounds, config):
    stock, day = pair
    events = many_days.files(args.data, stock, day)["events"]
    books = args.plan.books_of(pair, kind)
    raw = args.out / "raw" / f"{many_days.stem(stock, day)}-{kind}"
    shutil.rmtree(raw, ignore_errors=True)
    raw.mkdir(parents=True)

    where = {}
    if kind == "latency":       # `counters` days were checked there
        where = follow_feed(args, {k: v for k, v in books.items() if k not in args.plan.again}, pair, config, raw)

    runs = {label: [] for label in books}
    for r in range(1, rounds + 1):
        for label in random.sample(list(books), len(books)):
            runs[label].append(one_run(args, events, books[label], config, str(raw / f"{r:03d}_{label}"), kind == "counters"))
            time.sleep(args.pause)
    out = {"stock": stock, "day": day, "group": GROUP_OF[pair], "kind": kind, "config": config, "rounds": rounds,
           "names": books, "abReplay": args.sha, "git": args.git}
    out |= put_together(runs)
    if kind == "counters":
        out["band"] = BAND
    if where:
        out["layout"] = where
    return out


# ---------------------------------------------------------------- run
def check_build(args):
    args.replay = args.build / "bench" / "abReplay"
    args.best_case = args.build / "bench" / "bestCaseMatch"
    for x in (args.replay, args.best_case):
        if not x.exists():
            sys.exit(f"{x} not found: cmake --build {args.build} -j")
    newest = max((f for d in ("src", "bench") for f in (ROOT / d).rglob("*.[ch]pp")), key=lambda f: f.stat().st_mtime)
    if args.replay.stat().st_mtime < newest.stat().st_mtime:
        sys.exit(f"{newest.relative_to(ROOT)} is newer than the build: cmake --build {args.build} -j")
    git = lambda *x: subprocess.run(["git", "-C", str(ROOT), *x], capture_output=True, text=True).stdout.strip()  # noqa: E731
    if git("status", "--porcelain", "--untracked-files=no") and not args.allow_dirty:
        sys.exit("there are changes that are not committed: commit them first, so that the results name the code they measured")
    args.git = git("rev-parse", "HEAD")
    args.sha = hashlib.sha256(args.replay.read_bytes()).hexdigest()
    known = set(subprocess.run([str(args.replay), "--list"], capture_output=True, text=True).stdout.split())
    if missing := set((args.plan.all_books() | args.plan.again).values()) - known:
        sys.exit(f"{args.replay} has no book {', '.join(sorted(missing))}")


def configs_of(args):
    """One config per stock, the largest that one of its days needs, so that its days differ by the day only."""
    names = {}
    for s, d in PAIRS:
        f = many_days.files(args.data, s, d)
        if not many_days.ready(f):
            sys.exit(f"{s} {d} is not ready: python3 scripts/full_benchmark.py prepare")
        names.setdefault(s, []).append(many_days.book_config(f) or "ipo")
    return {s: max(v, key=many_days.CONFIGS.index) for s, v in names.items()}


def work(args, pair, kind, rounds):
    """What a job costs, about: bytes of events replayed."""
    return many_days.files(args.data, *pair)["events"].stat().st_size * len(args.plan.books_of(pair, kind)) * rounds


def start(args):
    check_build(args)
    config = configs_of(args)
    args.out.mkdir(parents=True, exist_ok=True)
    if shutil.disk_usage(args.out).free < 5e9:
        sys.exit(f"needs 5 GB free in {args.out}")
    stop = threading.Event()
    status = ""
    if args.launch == "bench":
        subprocess.run(["sudo", "-v"], check=True)
        threading.Thread(target=many_days.keep_sudo, args=(stop,), daemon=True).start()
        if shutil.which("bench-mode"):
            status = subprocess.run(["sudo", "bench-mode", "status"], capture_output=True, text=True).stdout
    cache = args.build / "CMakeCache.txt"
    flags = [x for x in cache.read_text().splitlines() if x.startswith(("CMAKE_CXX_COMPILER:", "CMAKE_BUILD_TYPE:", "CMAKE_CXX_FLAGS"))] if cache.exists() else []
    with open(args.out / "env.txt", "a") as f:
        print(time.strftime("%Y-%m-%d %H:%M:%S"), "git", args.git, "abReplay", args.sha, "launch", args.launch, "cpu", args.cpu,
              *flags, status, sep="\n", file=f)
    return config, stop


def minutes(s):
    return f"{s / 3600:.1f} hours" if s >= 5400 else f"{s / 60:.0f} minutes"


def cmd_trial(args):
    args.out = args.out.parent / f"{args.out.name}-trial"
    shutil.rmtree(args.out, ignore_errors=True)
    config, stop = start(args)
    by_size = sorted(PAIRS, key=lambda p: many_days.files(args.data, *p)["events"].stat().st_size)
    pair = by_size[len(by_size) // 2]       # neither tiny, which would mostly time the pauses, nor long
    full = GROUPS["ipo"][0]                 # the most live orders: does every pool have room for them?
    print(f"trial: {pair[0]} {pair[1]}, 2 rounds of {len(args.plan.books_of(pair, 'latency'))} books", flush=True)
    t = time.time()
    try:
        r = measure(args, pair, "latency", 2, config[pair[0]])
        took = time.time() - t
        print(f"and every book once on {full[0]} {full[1]}, not timed ...", flush=True)
        where = follow_feed(args, args.plan.all_books(), full, config[full[0]], args.out)
    except Failed as e:
        sys.exit(f"FAILED: {e}")
    finally:
        stop.set()
    n = 2 * len(args.plan.books_of(pair, "latency"))
    per_byte = max(took - n * args.pause, 0) / work(args, pair, "latency", 2)
    todo = jobs_of(args)
    total = sum(work(args, *j) * per_byte + len(args.plan.books_of(j[0], j[1])) * j[2] * args.pause for j in todo)
    for label, b in r["books"].items():
        print(f"  {label:<14} whole day {b['day_ns'] / 1e6:8.1f} ms   average match {b['ops'].get('MATCH', {}).get('mean', 0):6.1f} ns   slowest match {b['ops'].get('MATCH', {}).get('max', 0):8.0f} ns")
    for label, lines in where.items():
        print(f"  {label:<14} {full[0]} {next((x for x in lines if x.startswith('live book, fullest')), 'ok')}")
    print(f"it works ({took:.0f} s). All of it, with {args.rounds} rounds: very roughly {minutes(total)}.\n"
          f"next: python3 scripts/full_benchmark.py run{args.flags}")


def cmd_run(args):
    config, stop = start(args)
    for d in ("days", "counters", "raw"):
        (args.out / d).mkdir(exist_ok=True)
    todo = []
    for pair, kind, rounds in jobs_of(args):
        f = result_file(args.out, pair, kind)
        if f.exists():
            r = json.loads(f.read_text())
            if r["abReplay"] != args.sha:
                sys.exit(f"{f} was measured with another build of abReplay: go back to that build, or start over with another --out")
            if r["rounds"] != rounds:
                sys.exit(f"{f} has {r['rounds']} rounds, not {rounds}: use the same number, or another --out")
            continue
        todo.append((pair, kind, rounds))
    left = sum(work(args, *j) for j in todo)
    print(f"{len(todo)} of {len(jobs_of(args))} jobs to do", flush=True)
    failed, done, t0 = [], 0, time.time()
    try:
        for i, (pair, kind, rounds) in enumerate(todo, 1):
            t, what = time.time(), f"[{i}/{len(todo)}] {pair[0]:<4} {pair[1]} {kind:<8}"
            try:
                r = measure(args, pair, kind, rounds, config[pair[0]])
            except (Failed, OSError) as e:
                failed.append(f"{pair[0]} {pair[1]} {kind}: {e}")
                print(f"{what} FAILED: {e}", flush=True)
                continue
            f = result_file(args.out, pair, kind)
            part = f.with_suffix(".part")
            part.write_text(json.dumps(r, indent=1))
            os.replace(part, f)
            w = work(args, pair, kind, rounds)
            done, left = done + w, left - w
            print(f"{what} {time.time() - t:5.0f} s, about {minutes((time.time() - t0) / done * left)} left", flush=True)
        best = args.out / "best-case.txt"
        if not failed and not best.exists():
            ghz = statistics.median(json.loads(f.read_text())["ghz"] for f in (args.out / "days").glob("*.json"))
            print("the best case for a long match ...", flush=True)
            if replay(args, launcher(args) + [args.best_case, "--ghz", f"{ghz:.3f}", *BEST_CASE], best.with_suffix(".part")):
                failed.append(f"bestCaseMatch, see {best.with_suffix('.part')}")
            else:
                os.replace(best.with_suffix(".part"), best)
    except KeyboardInterrupt:
        sys.exit("\nstopped: run the same command again to go on")
    finally:
        stop.set()
    if failed:
        sys.exit(f"\n{len(failed)} failed (run the same command again to retry them):\n  " + "\n  ".join(failed))
    print("\nall done: sudo bench-mode off; python3 scripts/full_benchmark.py report" + args.flags)


# ---------------------------------------------------------------- report
def against(r, label, other):
    """One book against another on one day, in the shape many_days.day_row takes."""
    a, b = r["books"][other], r["books"][label]
    x = {"stock": r["stock"], "day": r["day"], "day_ns": {"A": a["day_ns"], "B": b["day_ns"]},
         "ops": {op: {"A": a["ops"][op], "B": b["ops"][op]} for op in a["ops"]}}
    row = many_days.day_row(x)
    if "matches" in r:
        m = r["matches"]
        row |= {"largest_match": m["largest"], "matches": m["n"], "slowest_fills_a": m["slowest"][other]["orders"],
                "slowest_fills_b": m["slowest"][label]["orders"]}
    return row


def write_days(args):
    """One line about each day, whatever the book: what the feed holds and what its matches look like."""
    rows, gone = [], []
    for s, d in PAIRS:
        f, r = many_days.files(args.data, s, d), result_file(args.out, (s, d), "latency")
        if not (f["profile"].exists() and f["json"].exists()):
            gone.append(f"{s} {d}")
            continue
        p = json.loads(f["profile"].read_text())
        row = {"group": GROUP_OF[(s, d)], "stock": s, "day": d, "records": p.get("records")}
        row |= {f"action_{k}": v for k, v in sorted(p.get("actions", {}).items())}
        row |= {k: p.get(k) for k in ("max_live_orders", "max_price_levels_total", "price_range_ticks", "off_tick_prices",
                                      "busiest_millisecond", "first_trade_et", "last_record_et")}
        row |= {f"max_levels_{k}": v for k, v in p.get("max_price_levels_per_side", {}).items()}
        row |= {f"msgs_per_second_{k}": v for k, v in p.get("msgs_per_second", {}).items()}
        row["price_low"], row["price_high"] = p.get("price_range") or (None, None)
        if r.exists():
            x = json.loads(r.read_text())
            row |= {"config": x["config"]} | {f"ops_{op}": v["n"] for op, v in next(iter(x["books"].values()))["ops"].items()}
            row |= {k: x["feed"].get(k) for k in ("matched_execs", "auction_execs", "nonfifo_execs")}
            row |= {f"matches_{k}": v for k, v in x.get("matches", {}).items() if isinstance(v, int)}
        rows.append(row)
    if gone:
        print(f"no profile in {args.data} for {len(gone)} days: " + ", ".join(gone[:8]) + (" ..." if len(gone) > 8 else ""))
    if rows:
        write_csv(args.out / "days.csv", rows)


def write_csv(path, rows):
    keys = list(dict.fromkeys(k for r in rows for k in r))
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        w.writerows({k: round(v, 3) if isinstance(v, float) else v for k, v in r.items()} for r in rows)


def cmd_report(args):
    results = [json.loads(f.read_text()) for f in sorted((args.out / "days").glob("*.json"))]
    if not results:
        sys.exit(f"nothing measured in {args.out}")
    missing = [f"{p[0]} {p[1]} {k}" for p, k, _ in jobs_of(args) if not result_file(args.out, p, k).exists()]
    if missing:
        print(f"NOT COMPLETE, {len(missing)} missing: " + ", ".join(missing[:8]) + (" ..." if len(missing) > 8 else ""))
    if len({r["abReplay"] for r in results}) > 1:
        sys.exit("these results come from more than one build")
    rows = []
    for g, pairs in GROUPS.items():
        for label, other in args.plan.against:
            mine = [against(r, label, other) for r in results if r["group"] == g and {label, other} <= r["books"].keys()]
            if not mine:
                continue
            rows += [{"group": g, "book": label, "against": other} | x for x in mine]
            stocks = [s for s in dict.fromkeys(s for s, _ in pairs) if any(x["stock"] == s for x in mine)]
            print(f"\n== {g}: {label} against {other}, median day [best, worst day], days won. Negative: {label} is faster.\n")
            many_days.table(mine, stocks, [("whole day", "day_pct", "%"), ("average add", "add_mean_pct", "%"),
                                           ("average cancel", "cancel_mean_pct", "%"), ("average match", "match_mean_pct", "%")])
            print()
            many_days.table(mine, stocks, [("adds 1 in 1,000, ns", "add_p999_ns", "ns"), ("cancels 1 in 1,000, ns", "cancel_p999_ns", "ns"),
                                           ("slowest match, ns", "slowest_ns", "ns"), ("slowest match", "slowest_pct", "%")])
    write_csv(args.out / "summary.csv", rows)
    write_days(args)
    archive = args.out.parent / f"{args.out.name}.tar.gz"
    with tarfile.open(archive, "w:gz") as t:
        for name in ("days", "counters", "summary.csv", "days.csv", "env.txt", "best-case.txt"):
            if (args.out / name).exists():
                t.add(args.out / name, arcname=f"{args.out.name}/{name}")
        for pair in PAIRS:      # the full profile of each day, and what its conversion counted
            f = many_days.files(args.data, *pair)
            for x in (f["profile"], f["json"]):
                if x.exists():
                    t.add(x, arcname=f"{args.out.name}/profiles/{x.name}")
    print(f"\neverything in one file ({archive.stat().st_size / 1e6:.1f} MB): {archive}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    commands = {"plan": cmd_plan, "prepare": cmd_prepare, "trial": cmd_trial, "run": cmd_run, "report": cmd_report}
    for name in commands:
        p = sub.add_parser(name)
        p.add_argument("--data", type=Path, default=Path("data"))
        p.add_argument("--plan", choices=PLANS, default="queues", help="which queues, see above (default queues)")
        p.add_argument("--out", type=Path, help="default: " + " or ".join(f"{x.out} ({k})" for k, x in PLANS.items()))
        p.add_argument("--rounds", type=int, default=10, help="runs of every book on every day (default 10)")
        p.add_argument("--counter-rounds", type=int, default=5, help="the same for the counters (default 5)")
        if name == "prepare":
            p.add_argument("--jobs", type=int, default=4, help="days converted at the same time (default 4)")
            p.add_argument("--yes", action="store_true", help="do not ask before downloading")
        if name in ("trial", "run"):
            p.add_argument("--build", type=Path, default=Path("build"))
            p.add_argument("--cpu", type=int, default=3)
            p.add_argument("--pause", type=float, default=1.0, help="seconds between two runs (default 1)")
            p.add_argument("--launch", choices=("bench", "plain"), default="bench", help="as ab_orderbook.sh -l")
            p.add_argument("--allow-dirty", action="store_true", help="measure code that is not committed")
    args = ap.parse_args()
    args.flags = "" if args.plan == "queues" else f" --plan {args.plan}"
    args.plan = PLANS[args.plan]
    args.out = args.out or Path(args.plan.out)
    for k in ("data", "out", "build"):
        if hasattr(args, k):
            setattr(args, k, getattr(args, k).resolve())
    commands[args.cmd](args)


if __name__ == "__main__":
    main()