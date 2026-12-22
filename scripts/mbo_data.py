#!/usr/bin/env python3
"""mbo_data.py - get Databento MBO (L3) data for stockex and check it fits the engine.

The API key is read from the DATABENTO_API_KEY environment variable (never pass it on the
command line, where it would land in your shell history).

  python3 scripts/mbo_data.py range                                   # available dates (free)
  python3 scripts/mbo_data.py cost NVDA 2026-10-14 2026-11-03          # price of given days (free)
  python3 scripts/mbo_data.py cost NVDA --random 5 --from 2026-09-01   # 5 random weekdays (free)
  python3 scripts/mbo_data.py download NVDA 2026-10-14                 # asks before spending credits
  python3 scripts/mbo_data.py profile data/xnas-itch-nvda-20261014.mbo.dbn.zst

Each day is requested as one full UTC day, [D 00:00, D+1 00:00) UTC, because Databento's
historical MBO starts every UTC day with a synthetic snapshot of the book: the replay can
build the opening book from it. US equities trade 04:00-20:00 ET, so in winter the last hour
of after-hours falls on the next UTC day and is not included; the regular session always is.

Needs: pip install databento   (numpy comes with it)
"""
import argparse
import datetime as dt
import json
import random
import sys
from collections import Counter, defaultdict
from pathlib import Path

DATASET = "XNAS.ITCH"
SCHEMA = "mbo"
UNDEF_PRICE = (1 << 63) - 1
PRICE_SCALE = 1_000_000_000          # Databento prices are int64 in units of 1e-9
F_SNAPSHOT = 1 << 5
F_LAST = 1 << 7

# The named BookConfigs (src/book/config.hpp): (name, maxOrders, maxLevelsPerSide).
# The profile names the smallest one that holds the day with HEADROOM to spare.
BOOK_CONFIGS = [
    ("small", 65_536, 4_096),
    ("standard", 262_144, 16_384),
    ("large", 1_048_576, 32_768),
    ("ipo", 2_097_152, 32_768),
]
HEADROOM = 2
MAX_QUANTITY = (1 << 32) - 1    # Quantity = uint32


def client():
    try:
        import databento as db
    except ImportError:
        sys.exit("pip install databento")
    try:
        return db.Historical()       # reads DATABENTO_API_KEY
    except Exception as e:  # noqa: BLE001
        sys.exit(f"cannot create the Databento client ({e}); export DATABENTO_API_KEY first")


def day_range(day: str):
    d = dt.date.fromisoformat(day)
    return d.isoformat(), (d + dt.timedelta(days=1)).isoformat()


def out_name(symbol: str, day: str) -> str:
    return f"{DATASET.replace('.', '-').lower()}-{symbol.lower()}-{day.replace('-', '')}.{SCHEMA}.dbn.zst"


# ---------------------------------------------------------------- range / cost / download
def cmd_range(_args):
    r = client().metadata.get_dataset_range(dataset=DATASET)
    print(f"{DATASET}: {r}")


def random_weekdays(n, start, end, seed):
    rng = random.Random(seed)
    days = []
    d = dt.date.fromisoformat(start)
    stop = dt.date.fromisoformat(end)
    while d <= stop:
        if d.weekday() < 5:
            days.append(d.isoformat())
        d += dt.timedelta(days=1)
    return sorted(rng.sample(days, min(n, len(days))))


def cmd_cost(args):
    c = client()
    days = list(args.days)
    if args.random:
        end = args.to or (dt.date.today() - dt.timedelta(days=2)).isoformat()
        days += random_weekdays(args.random, getattr(args, "from"), end, args.seed)
    if not days:
        sys.exit("give dates or --random N")
    print(f"{'date':<12} {'records':>14} {'size (GB)':>10} {'cost (USD)':>11}")
    total = 0.0
    for day in days:
        start, end = day_range(day)
        q = dict(dataset=DATASET, symbols=[args.symbol], schema=SCHEMA, start=start, end=end)
        try:
            cost = c.metadata.get_cost(**q)
            size = c.metadata.get_billable_size(**q)
            count = c.metadata.get_record_count(**q)
        except Exception as e:  # noqa: BLE001
            print(f"{day:<12} error: {e}")
            continue
        total += cost
        note = "   (no data: holiday or weekend?)" if count == 0 else ""
        print(f"{day:<12} {count:>14,} {size / 1e9:>10.3f} {cost:>11.2f}{note}")
    print(f"{'total':<12} {'':>14} {'':>10} {total:>11.2f}")


def cmd_download(args):
    c = client()
    start, end = day_range(args.day)
    q = dict(dataset=DATASET, symbols=[args.symbol], schema=SCHEMA, start=start, end=end)
    cost = c.metadata.get_cost(**q)
    count = c.metadata.get_record_count(**q)
    out = Path(args.out) / out_name(args.symbol, args.day)
    if out.exists():
        sys.exit(f"{out} already exists (delete it to download again)")
    print(f"{args.symbol} {args.day}: {count:,} records, cost ${cost:.2f} -> {out}")
    if count == 0:
        sys.exit("no data for that day")
    if not args.yes:
        if input("Download and spend these credits? [y/N] ").strip().lower() != "y":
            sys.exit("cancelled")
    out.parent.mkdir(parents=True, exist_ok=True)
    c.timeseries.get_range(**q, path=str(out))
    print(f"saved {out} ({out.stat().st_size / 1e6:.1f} MB compressed)")


# ---------------------------------------------------------------- profile
class Profile:
    """One pass over the file: counts, bursts, and a full order-book reconstruction."""

    def __init__(self, tick):
        self.tick_units = round(tick * PRICE_SCALE)
        self.actions = Counter()
        self.trade_sides = Counter()
        self.snapshot_records = 0
        self.clears = 0
        self.per_second = Counter()
        self.per_ms = Counter()
        self.first_ts = None
        self.last_ts = None
        self.first_trade_ts = None          # any trade (an auction cross counts)
        self.first_exec_ts = None           # first execution against a displayed order
        self.max_size = 0
        self.sizes_over_u16 = 0
        self.price_min = None
        self.price_max = None
        self.off_tick = 0                   # prices that are not a multiple of the tick
        self.max_order_id = 0
        # book state
        self.orders = {}                    # order_id -> [side, price, size]
        self.levels = defaultdict(int)      # (side, price) -> orders at that level
        self.max_live_orders = 0
        self.max_levels = 0
        self.max_levels_side = {"B": 0, "A": 0}
        self.max_span_ticks = 0             # widest distance between two live levels on one side
        self.crossed_samples = 0
        self.samples = 0
        self.partial_cancels = 0
        self.full_cancels = 0
        self.exec_cancels = 0               # Cancel that removes executed size (after T/F)
        self.unknown_cancels = 0
        self.duplicate_adds = 0
        self.modifies_price = 0
        self.modifies_size_down = 0
        self.modifies_size_up = 0
        self.unknown_modifies = 0
        self._fill_order = None          # order id of the Fill just before (execution cancel)

    # ---- book helpers
    def _remove_level_ref(self, side, price):
        key = (side, price)
        self.levels[key] -= 1
        if self.levels[key] == 0:
            del self.levels[key]

    def _sample(self):
        self.samples += 1
        bids = [p for (s, p) in self.levels if s == "B"]
        asks = [p for (s, p) in self.levels if s == "A"]
        self.max_levels_side["B"] = max(self.max_levels_side["B"], len(bids))
        self.max_levels_side["A"] = max(self.max_levels_side["A"], len(asks))
        for side in (bids, asks):
            if len(side) > 1:
                span = (max(side) - min(side)) // self.tick_units
                self.max_span_ticks = max(self.max_span_ticks, span)
        if bids and asks and max(bids) >= min(asks):
            self.crossed_samples += 1

    def apply(self, ts, action, side, order_id, price, size, flags):
        if self.first_ts is None:
            self.first_ts = ts
        self.last_ts = ts
        self.actions[action] += 1
        self.per_second[ts // 1_000_000_000] += 1
        self.per_ms[ts // 1_000_000] += 1
        if flags & F_SNAPSHOT:
            self.snapshot_records += 1
        self.max_order_id = max(self.max_order_id, order_id)
        if price != UNDEF_PRICE and action in "AM":     # prices of orders entering the book
            self.price_min = price if self.price_min is None else min(self.price_min, price)
            self.price_max = price if self.price_max is None else max(self.price_max, price)
            if price % self.tick_units:
                self.off_tick += 1
        if size > self.max_size:
            self.max_size = size
        if size > 65535:
            self.sizes_over_u16 += 1

        if action == "R":
            self.clears += 1
            self.orders.clear()
            self.levels.clear()
        elif action == "A":
            if order_id in self.orders:
                self.duplicate_adds += 1
            else:
                self.orders[order_id] = [side, price, size]
                self.levels[(side, price)] += 1
        elif action == "C":
            o = self.orders.get(order_id)
            if o is None:
                self.unknown_cancels += 1
            else:
                if order_id == self._fill_order:
                    self.exec_cancels += 1
                if size >= o[2]:
                    self.full_cancels += 1
                    self._remove_level_ref(o[0], o[1])
                    del self.orders[order_id]
                else:
                    self.partial_cancels += 1
                    o[2] -= size
        elif action == "M":
            o = self.orders.get(order_id)
            if o is None:
                self.unknown_modifies += 1
            else:
                if price != o[1]:
                    self.modifies_price += 1
                    self._remove_level_ref(o[0], o[1])
                    self.levels[(o[0], price)] += 1
                    o[1] = price
                elif size < o[2]:
                    self.modifies_size_down += 1
                elif size > o[2]:
                    self.modifies_size_up += 1
                o[2] = size
        elif action == "T":
            self.trade_sides[side] += 1
            if self.first_trade_ts is None:
                self.first_trade_ts = ts
        elif action == "F":
            if self.first_exec_ts is None:
                self.first_exec_ts = ts

        # Nasdaq executions arrive as Trade, Fill, then Cancel of the same order
        self._fill_order = order_id if action == "F" else None

        n = len(self.orders)
        if n > self.max_live_orders:
            self.max_live_orders = n
        if len(self.levels) > self.max_levels:
            self.max_levels = len(self.levels)

    # ---- report
    def report(self):
        def et(ns):
            if ns is None:
                return "-"
            try:
                from zoneinfo import ZoneInfo
                tz = ZoneInfo("America/New_York")
            except Exception:  # noqa: BLE001
                tz = dt.timezone.utc
            return dt.datetime.fromtimestamp(ns / 1e9, tz).strftime("%Y-%m-%d %H:%M:%S.%f %Z")

        total = sum(self.actions.values())
        secs = sorted(self.per_second.values())
        busiest_ms = max(self.per_ms.values()) if self.per_ms else 0
        p = lambda q: secs[min(len(secs) - 1, int(q * len(secs)))] if secs else 0  # noqa: E731
        span = (self.price_max - self.price_min) // self.tick_units if self.price_min is not None else 0
        r = {
            "records": total,
            "actions": dict(self.actions),
            "trade_sides": dict(self.trade_sides),
            "snapshot_records": self.snapshot_records,
            "clears": self.clears,
            "first_record_et": et(self.first_ts),
            "last_record_et": et(self.last_ts),
            "first_trade_et": et(self.first_trade_ts),
            "first_execution_et": et(self.first_exec_ts),
            "msgs_per_second": {"active_seconds": len(secs), "p50": p(0.5), "p99": p(0.99), "max": secs[-1] if secs else 0},
            "busiest_millisecond": busiest_ms,
            "price_range": [self.price_min / PRICE_SCALE if self.price_min is not None else None,
                            self.price_max / PRICE_SCALE if self.price_max is not None else None],
            "price_range_ticks": span,
            "off_tick_prices": self.off_tick,
            "max_size": self.max_size,
            "sizes_over_uint16": self.sizes_over_u16,
            "max_order_id": self.max_order_id,
            "max_live_orders": self.max_live_orders,
            "max_price_levels_total": self.max_levels,
            "max_price_levels_per_side": self.max_levels_side,
            "max_level_span_ticks_one_side": self.max_span_ticks,
            "crossed_book_samples": f"{self.crossed_samples}/{self.samples}",
            "cancels": {"full": self.full_cancels, "partial": self.partial_cancels,
                        "of_executions": self.exec_cancels, "unknown_order": self.unknown_cancels},
            "modifies": {"price": self.modifies_price, "size_down": self.modifies_size_down,
                         "size_up": self.modifies_size_up, "unknown_order": self.unknown_modifies},
            "duplicate_adds": self.duplicate_adds,
        }
        levels = max(self.max_levels_side.values())
        config = next((c for c in BOOK_CONFIGS
                       if self.max_live_orders * HEADROOM <= c[1] and levels * HEADROOM <= c[2]), None)
        fits = {
            f"sizes <= {MAX_QUANTITY:,} (uint32)": self.max_size <= MAX_QUANTITY,
            "prices: int64 in 1e-9 units, any value fits": True,
        }
        if config:
            name, orders, per_side = config
            fits[f"book config: {name} (live orders {self.max_live_orders:,} of {orders:,}, "
                 f"levels per side {levels:,} of {per_side:,}, {HEADROOM}x headroom)"] = True
        else:
            fits[f"book config: none with {HEADROOM}x headroom (live orders {self.max_live_orders:,}, "
                 f"levels per side {levels:,}): set BookConfig limits by hand"] = False
        r["book_config"] = config[0] if config else None
        r["fits_current_engine"] = fits
        return r


def cmd_profile(args):
    try:
        import databento as db
    except ImportError:
        sys.exit("pip install databento")
    store = db.DBNStore.from_file(args.file)
    md = store.metadata
    print(f"{args.file}: dataset {md.dataset}, schema {md.schema}, symbols {md.symbols}")
    prof = Profile(args.tick)
    sample_every = args.sample_every
    n = 0
    for chunk in store.to_ndarray(count=1_000_000):
        cols = [chunk[f].tolist() for f in ("ts_event", "action", "side", "order_id", "price", "size", "flags")]
        for ts, action, side, oid, price, size, flags in zip(*cols):
            prof.apply(ts, action.decode() if isinstance(action, bytes) else action,
                       side.decode() if isinstance(side, bytes) else side, oid, price, size, flags)
            n += 1
            if n % sample_every == 0:
                prof._sample()
        print(f"\r  {n:,} records", end="", file=sys.stderr, flush=True)
    prof._sample()
    print(file=sys.stderr)

    r = prof.report()
    out = Path(args.file).with_suffix("").with_suffix("").with_suffix(".profile.json")
    if args.json:
        out = Path(args.json)
    out.write_text(json.dumps(r, indent=2))
    w = max(len(k) for k in r)
    for k, v in r.items():
        if k in ("fits_current_engine", "book_config"):
            continue
        print(f"  {k:<{w}}  {v}")
    print("\n  fits the current engine:")
    for k, ok in r["fits_current_engine"].items():
        print(f"    [{'ok' if ok else 'NO'}] {k}")
    print(f"\n  written to {out}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("range", help="show the dates available for XNAS.ITCH (free)")

    c = sub.add_parser("cost", help="records, size and cost per day (free)")
    c.add_argument("symbol")
    c.add_argument("days", nargs="*", help="YYYY-MM-DD")
    c.add_argument("--random", type=int, default=0, help="also price N random weekdays")
    c.add_argument("--from", default="2026-06-01", help="first day for --random")
    c.add_argument("--to", help="last day for --random (default: two days ago)")
    c.add_argument("--seed", type=int, default=1)

    d = sub.add_parser("download", help="download one UTC day of MBO (asks first)")
    d.add_argument("symbol")
    d.add_argument("day")
    d.add_argument("--out", default="data")
    d.add_argument("--yes", action="store_true", help="do not ask for confirmation")

    p = sub.add_parser("profile", help="statistics and engine-fit report for a downloaded file")
    p.add_argument("file")
    p.add_argument("--tick", type=float, default=0.01, help="tick size in dollars (default 0.01)")
    p.add_argument("--sample-every", type=int, default=50_000, help="book depth sampled every N records")
    p.add_argument("--json", help="where to write the JSON report")

    args = ap.parse_args()
    {"range": cmd_range, "cost": cmd_cost, "download": cmd_download, "profile": cmd_profile}[args.cmd](args)


if __name__ == "__main__":
    main()