#!/usr/bin/env python3
"""mbo_to_events.py - convert a Databento MBO file (Nasdaq TotalView-ITCH) into the
replay format of abReplay --real (bench/real_event.hpp).

  python3 scripts/mbo_to_events.py data/xnas-itch-nvda-20261124.mbo.dbn.zst
      -> data/xnas-itch-nvda-20261124.events  (+ .events.json with conversion stats)

What it does with each MBO action
  R (clear)       CLEAR
  A (add)         ADD (flagged SNAPSHOT when part of the start-of-day snapshot)
  C (cancel)      CANCEL when it removes the whole remaining size, REDUCE otherwise
  T, F, C         an execution: Nasdaq sends Trade, then Fill (the resting order),
                  then Cancel (the executed size). All executions of one timestamp are
                  looked at together:
                  - resting orders of both sides executed: an auction (opening, closing,
                    IPO cross): EXEC records flagged AUCTION, no MATCH
                  - otherwise consecutive executions with the same aggressor side are one
                    aggressive order sweeping the book. If Nasdaq filled exactly the orders
                    strict price-time priority gives (checked on the converter's own book),
                    they become one MATCH (side, worst book price, total size) followed by
                    one EXEC per resting order. If not (order attributes the feed does not
                    show, e.g. minimum quantity or self-match prevention, or a crossed book),
                    the EXEC records are flagged NONFIFO and the first examples are kept in
                    the .json report.
                    An aggressor side that contradicts the resting orders is corrected (and
                    counted in the .json report).
  T with side N   execution against hidden liquidity or a cross print: no visible
                  book change, dropped
  M (modify)      not sent by Nasdaq (a replace is C + A); handled anyway: a price
                  change or size increase becomes CANCEL + ADD, a decrease REDUCE

abReplay --real --mode book applies CANCEL/REDUCE/EXEC as the exchange reported them;
--mode match runs each MATCH through the engine instead and checks that its fills
are exactly the EXEC records that follow.

Needs: pip install databento
"""
import argparse
import heapq
import json
import struct
import sys
from collections import Counter
from pathlib import Path

import numpy as np

# bench/real_event.hpp
CLEAR, ADD, CANCEL, REDUCE, EXEC, MATCH = range(6)
FLAG_SNAPSHOT, FLAG_AUCTION, FLAG_NONFIFO = 1, 2, 4
BUY, SELL = 1, 2
EVENT = np.dtype([("ts", "<u8"), ("ref", "<u8"), ("price", "<i8"), ("qty", "<u4"),
                  ("type", "u1"), ("side", "u1"), ("flags", "u1"), ("pad", "u1")])
assert EVENT.itemsize == 32
HEADER = struct.Struct("<8sIIQQ")       # magic, version, record size, count, reserved
MAGIC = b"STKXEV01"

F_SNAPSHOT = 1 << 5
MAX_MATCH_EVENTS = 16_384               # BookConfig::maxMatchEvents (src/book/config.hpp)
SIDE = {"B": BUY, "A": SELL}


class Converter:
    def __init__(self, out_file):
        self.f = out_file
        self.buf = []
        self.count = 0
        self.orders = {}                # venue order id -> [side 'B'/'A', price, size, ts added]
        self.levels = {}                # (side, price) -> {order id: None}, in queue order
        self.heaps = {"B": [], "A": []} # best-price heaps (bids negated), stale entries skipped
        self.stats = Counter()
        self.examples = []              # first NONFIFO sweeps, for the report
        self.patterns = Counter()       # features of every NONFIFO sweep
        self.burst = None               # executions of the current timestamp, not yet applied
        self.fill = None                # (order_id, size) of the Fill waiting for its Cancel
        self.trade = None               # (ts, side) of the last Trade

    # ---- output
    def emit(self, ts, typ, ref, price, qty, side, flags=0):
        self.buf.append((ts, ref, price, qty, typ, side, flags, 0))
        self.stats[("out", typ)] += 1
        if len(self.buf) >= 1_000_000:
            self.flush_buf()

    def flush_buf(self):
        if self.buf:
            np.array(self.buf, dtype=EVENT).tofile(self.f)
            self.count += len(self.buf)
            self.buf.clear()

    # ---- book
    def book_add(self, oid, side, price, size, ts):
        self.orders[oid] = [side, price, size, ts]
        key = (side, price)
        level = self.levels.get(key)
        if level is None:
            level = self.levels[key] = {}
            heapq.heappush(self.heaps[side], -price if side == "B" else price)
        level[oid] = None

    def book_take(self, oid, qty):
        o = self.orders[oid]
        o[2] -= qty
        if o[2] <= 0:
            del self.orders[oid]
            key = (o[0], o[1])
            level = self.levels[key]
            del level[oid]
            if not level:
                del self.levels[key]

    def best(self, side):
        h = self.heaps[side]
        while h:
            price = -h[0] if side == "B" else h[0]
            if (side, price) in self.levels:
                return price
            heapq.heappop(h)
        return None

    # ---- executions
    def close_burst(self):
        b = self.burst
        self.burst = None
        if not b:
            return
        execs = b["execs"]
        if len({self.orders[e[0]][0] for e in execs}) > 1:       # both sides: an auction
            self.stats["auction_bursts"] += 1
            self.stats["auction_execs"] += len(execs)
            for oid, qty, _aggr in execs:
                side, price = self.orders[oid][:2]
                self.emit(b["ts"], EXEC, oid, price, qty, SIDE[side], FLAG_AUCTION)
                self.book_take(oid, qty)
            return
        i = 0
        while i < len(execs):                                     # runs of one aggressor side
            j = i
            while j < len(execs) and execs[j][2] == execs[i][2]:
                j += 1
            self.sweep(b["ts"], execs[i][2], execs[i:j])
            i = j

    def sweep(self, ts, aggr, execs):
        rest = self.orders[execs[0][0]][0]
        events = []
        if aggr == rest:
            # The feed names the resting side as the aggressor. Every order it filled rests on
            # that side, so the order that took them came from the other one; whether it is a
            # MATCH is still decided below, by the strict price-time check.
            self.stats["aggressor_side_corrected_groups"] += 1
            self.stats["aggressor_side_corrected_execs"] += len(execs)
            aggr = "A" if rest == "B" else "B"
        if aggr not in SIDE:
            reason = "auction"            # Nasdaq crosses report executions with Trade side N
        elif len(execs) > MAX_MATCH_EVENTS:
            reason = "too_long"
        else:
            reason = None
        remaining = sum(e[1] for e in execs)
        worst = None
        swept = [e[0] for e in execs]
        for k, (oid, qty, _aggr) in enumerate(execs):
            side, price, size, added = self.orders[oid]
            if reason is None:
                best = self.best(rest)
                front = next(iter(self.levels[(rest, best)])) if best is not None else None
                take = min(remaining, self.orders[front][2]) if front is not None else None
                if oid != front or qty != take:
                    reason = "nonfifo"
                    self.describe(ts, aggr, execs, k, oid, qty, price, rest, best, front, take, remaining, swept)
            worst = price if worst is None else (max(worst, price) if aggr == "B" else min(worst, price))
            events.append((oid, price, qty, side))
            remaining -= qty
            self.book_take(oid, qty)
        if reason is None:
            self.stats["match_groups"] += 1
            self.stats["match_execs"] += len(execs)
            self.stats["max_execs_per_match"] = max(self.stats["max_execs_per_match"], len(execs))
            self.emit(ts, MATCH, len(events), worst, sum(e[2] for e in events), SIDE[aggr])
            for oid, price, qty, side in events:
                self.emit(ts, EXEC, oid, price, qty, SIDE[side])
        else:
            self.stats[f"{reason}_groups"] += 1
            self.stats[f"{reason}_execs"] += len(execs)
            flag = FLAG_AUCTION if reason == "auction" else FLAG_NONFIFO
            for oid, price, qty, side in events:
                self.emit(ts, EXEC, oid, price, qty, SIDE[side], flag)

    @staticmethod
    def bucket(x, edges, labels):
        for e, l in zip(edges, labels):
            if x < e:
                return l
        return labels[-1]

    def describe(self, ts, aggr, execs, k, oid, qty, price, rest, best, front, take, remaining, swept):
        """Features of a sweep Nasdaq allocated differently from price-time priority."""
        P = self.patterns
        P["sweeps"] += 1
        P[f"first difference at fill #{self.bucket(k, (1, 2, 5), ('1', '2', '3-5', '6+'))} of the sweep"] += 1
        if price != best:
            P["filled order is not on the best level"] += 1
            if front is not None and front in swept:
                P["...and the best level's front order is filled later in the sweep"] += 1
        elif oid == front:
            P["right order, different size (min(remaining, size) expected)"] += 1
        else:
            queue = list(self.levels[(rest, best)])
            pos = queue.index(oid) if oid in queue else -1
            P[f"filled order is #{self.bucket(pos, (2, 3, 6, 21), ('2', '3', '4-6', '7-21', '22+'))} in the queue"] += 1
            f_side, f_price, f_size, f_added = self.orders[front]
            P["skipped front order is filled later in the same sweep" if front in swept
              else "skipped front order is not filled in this sweep"] += 1
            P["skipped front order is larger than what the sweep still needed" if f_size > remaining
              else "skipped front order fits in what the sweep still needed"] += 1
            age = ts - f_added
            P[f"skipped front order age {self.bucket(age, (1_000, 1_000_000, 1_000_000_000), ('<1us', '<1ms', '<1s', '>=1s'))}"] += 1
            P["filled order was added after the skipped one at the same timestamp" if self.orders[oid][3] == f_added
              else "filled and skipped orders added at different times"] += 1
        if len(self.examples) < 20:
            self.examples.append({
                "ts": ts, "aggressor": aggr, "sweep_qty": sum(e[1] for e in execs), "fill_index": k,
                "exchange_filled": {"order": oid, "qty": qty, "price": price, "added_ts": self.orders[oid][3]},
                "price_time_priority_expects": {"order": front, "qty": take, "price": best,
                                                "size": self.orders[front][2] if front in self.orders else None,
                                                "added_ts": self.orders[front][3] if front in self.orders else None},
                "sweep": [{"order": o, "qty": q} for o, q, _ in execs[:10]],
            })

    # ---- one MBO record
    def apply(self, ts, action, side, oid, price, size, flags):
        st = self.stats
        st[("in", action)] += 1

        if action == "T":
            if side == "N":
                st["hidden_or_cross_trades"] += 1
            if self.burst and ts != self.burst["ts"]:
                self.close_burst()
            self.trade = (ts, side)
            return

        if action == "F":
            if self.fill is not None:
                st["fill_without_cancel"] += 1
            self.fill = (oid, size)
            return

        if action == "C" and self.fill is not None and self.fill[0] == oid:
            self.fill = None
            if self.burst and self.burst["ts"] != ts:
                self.close_burst()
            o = self.orders.get(oid)
            if o is None:
                st["exec_unknown_order"] += 1
                return
            if self.burst is None:
                self.burst = {"ts": ts, "execs": [], "pending": Counter()}
            left = o[2] - self.burst["pending"][oid]
            qty = min(size, left)
            if qty <= 0:
                st["exec_more_than_order"] += 1
                return
            aggr = self.trade[1] if self.trade and self.trade[0] == ts else "N"
            self.burst["execs"].append((oid, qty, aggr))
            self.burst["pending"][oid] += qty
            return

        # anything else ends the executions of this timestamp
        if self.fill is not None:
            st["fill_without_cancel"] += 1
            self.fill = None
        self.close_burst()

        if action == "R":
            self.emit(ts, CLEAR, 0, 0, 0, 0)
            self.orders.clear()
            self.levels.clear()
            self.heaps = {"B": [], "A": []}
        elif action == "A":
            if oid in self.orders:
                st["duplicate_add"] += 1
                return
            if side not in SIDE:
                st["add_without_side"] += 1
                return
            self.book_add(oid, side, price, size, ts)
            self.emit(ts, ADD, oid, price, size, SIDE[side], FLAG_SNAPSHOT if flags & F_SNAPSHOT else 0)
        elif action == "C":
            o = self.orders.get(oid)
            if o is None:
                st["cancel_unknown_order"] += 1
                return
            if size >= o[2]:
                self.emit(ts, CANCEL, oid, o[1], o[2], SIDE[o[0]])
                self.book_take(oid, o[2])
            else:
                self.emit(ts, REDUCE, oid, o[1], size, SIDE[o[0]])
                o[2] -= size
        elif action == "M":
            o = self.orders.get(oid)
            if o is None:
                st["modify_unknown_order"] += 1
                return
            if price != o[1] or size > o[2]:
                s_, p_, q_, _t = o
                self.emit(ts, CANCEL, oid, p_, q_, SIDE[s_])
                self.book_take(oid, q_)
                self.book_add(oid, s_, price, size, ts)
                self.emit(ts, ADD, oid, price, size, SIDE[s_])
            elif size < o[2]:
                self.emit(ts, REDUCE, oid, o[1], o[2] - size, SIDE[o[0]])
                o[2] = size

    def finish(self):
        if self.fill is not None:
            self.stats["fill_without_cancel"] += 1
        self.close_burst()
        self.flush_buf()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file", help="Databento MBO file (.dbn or .dbn.zst)")
    ap.add_argument("-o", "--out", help="output .events file (default: next to the input)")
    args = ap.parse_args()
    try:
        import databento as db
    except ImportError:
        sys.exit("pip install databento")

    src = Path(args.file)
    out = Path(args.out) if args.out else src.parent / (src.name.split(".")[0] + ".events")
    store = db.DBNStore.from_file(str(src))
    print(f"{src} -> {out}  ({store.metadata.dataset}, {store.metadata.symbols})")

    with open(out, "wb") as f:
        f.write(HEADER.pack(MAGIC, 1, EVENT.itemsize, 0, 0))
        conv = Converter(f)
        n = 0
        for chunk in store.to_ndarray(count=1_000_000):
            cols = [chunk[c].tolist() for c in ("ts_event", "action", "side", "order_id", "price", "size", "flags")]
            for ts, action, side, oid, price, size, flags in zip(*cols):
                conv.apply(ts, action.decode() if isinstance(action, bytes) else action,
                           side.decode() if isinstance(side, bytes) else side, oid, price, size, flags)
            n += len(chunk)
            print(f"\r  {n:,} records -> {conv.count + len(conv.buf):,} events", end="", file=sys.stderr, flush=True)
        conv.finish()
        f.seek(0)
        f.write(HEADER.pack(MAGIC, 1, EVENT.itemsize, conv.count, 0))
    print(file=sys.stderr)

    names = {CLEAR: "CLEAR", ADD: "ADD", CANCEL: "CANCEL", REDUCE: "REDUCE", EXEC: "EXEC", MATCH: "MATCH"}
    stats = {"source": str(src), "records_in": n, "events_out": conv.count,
             "in": {k[1]: v for k, v in conv.stats.items() if isinstance(k, tuple) and k[0] == "in"},
             "out": {names[k[1]]: v for k, v in conv.stats.items() if isinstance(k, tuple) and k[0] == "out"},
             **{k: v for k, v in conv.stats.items() if not isinstance(k, tuple)},
             "live_orders_at_end": len(conv.orders),
             "nonfifo_patterns": dict(conv.patterns.most_common()),
             "nonfifo_examples": conv.examples}
    Path(str(out) + ".json").write_text(json.dumps(stats, indent=2))
    for k, v in stats.items():
        if k not in ("nonfifo_examples", "nonfifo_patterns"):
            print(f"  {k:<24} {v}")
    m, nf = stats.get("match_execs", 0), stats.get("nonfifo_execs", 0)
    if m + nf:
        print(f"  {'price-time consistent':<24} {100 * m / (m + nf):.3f}% of aggressive executions"
              f" ({nf} executions in {stats.get('nonfifo_groups', 0)} sweeps differ, examples in the .json)")
    if conv.patterns:
        print("  what the differing sweeps have in common:")
        sweeps = conv.patterns["sweeps"]
        for k, v in conv.patterns.most_common():
            if k != "sweeps":
                print(f"    {100 * v / sweeps:5.1f}%  {k}")
    problems = [k for k in ("fill_without_cancel", "exec_unknown_order", "exec_more_than_order", "cancel_unknown_order",
                            "duplicate_add", "modify_unknown_order", "add_without_side") if stats.get(k)]
    if problems:
        print(f"  warning: feed inconsistencies: {', '.join(problems)}")


if __name__ == "__main__":
    main()
