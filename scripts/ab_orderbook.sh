#!/usr/bin/env bash
# ab_orderbook.sh - interleaved A/B benchmark of the order book implementations.
#
#   scripts/ab_orderbook.sh [options]
#
#   -a BOOK      variant A (default list-ladder)   BOOK = a name from `abReplay --list`: a book
#   -b BOOK      variant B (default chunk128-ladder) of the catalog (queue, level structure,
#                order index), e.g. chunk64-ladder, list-walk, chunk128-ladder-umap.
#                Use the same book twice for an A/A noise check.
#   -s LIST      scenarios "scenario:std_dev:events" separated by spaces
#                (default "balanced:20:2000000" when no -r is given)
#   -r FILES     real market data: .events files from scripts/mbo_to_events.py,
#                separated by spaces. Each is first replayed once per book with full
#                checks against the feed; the A/B rounds only start if both pass.
#   -m MODE      for -r: match = aggressive orders go through match() and must fill
#                exactly as on the exchange (default); book = executions are applied
#                as the exchange reported them (use if match mode diverges)
#   -n ROUNDS    rounds per scenario (default 20); each round runs A and B once, random order
#   -c CPU       CPU to run on (default 3, an isolated V-Cache core)
#   -w N         untimed warm-up passes per run (default 1)
#                Latencies are core cycles read with rdpmc (no conversion to ns), so the
#                core clock must stay fixed: "bench-mode on ab".
#   -p SECONDS   pause between runs (default 1)
#   -l MODE      bench = isolated cores via bench.slice (default, needs sudo)
#                plain = plain taskset, for machines without the bench setup
#   -o DIR       results directory (default results/ab-<date>)
#   -B DIR       build directory (default build)
#   -X DIR       build directory for variant A only (default: -B)
#   -Y DIR       build directory for variant B only (default: -B). With -X/-Y the same
#                book can be compared across two builds (compiler, flags, an older commit).
#                Two books of one build need no -X/-Y: -a chunk128-ladder -b chunk64-ladder
#   -D DIR       dataset cache (default datasets)
#   -L A,B       names for the two variants in every report, e.g. -L "chunk 128,chunk 64".
#                Default: the book names when both use the same build, else the
#                build directory names, else both.
#
# Example (A/B on real data, then an A/A check):
#   sudo bench-mode on ab
#   scripts/ab_orderbook.sh -a chunk128-ladder -b chunk64-ladder -r "data/nvda.events" -n 10
#   scripts/ab_orderbook.sh -a chunk64-ladder -b chunk64-ladder -r "data/nvda.events" -n 10 -o results/aa
#   sudo bench-mode off
set -euo pipefail

A=list-ladder B=chunk128-ladder SCENARIOS="" REAL="" MODE=match ROUNDS=20 CPU_=3 WARMUP=1 PAUSE=1 LAUNCH=bench
OUT="results/ab-$(date +%Y%m%d-%H%M%S)" BUILD=build BUILD_A="" BUILD_B="" DATA=datasets
ISO="1-7,17-23"

usage() { sed -n '2,41p' "$0" | sed 's/^# \{0,1\}//'; exit 1; }
LABELS=""
while getopts a:b:s:r:m:n:c:w:p:l:o:B:X:Y:D:L:h opt; do
  case $opt in
    a) A=$OPTARG ;; b) B=$OPTARG ;; s) SCENARIOS=$OPTARG ;; r) REAL=$OPTARG ;; m) MODE=$OPTARG ;; n) ROUNDS=$OPTARG ;;
    c) CPU_=$OPTARG ;; w) WARMUP=$OPTARG ;; p) PAUSE=$OPTARG ;; l) LAUNCH=$OPTARG ;;
    o) OUT=$OPTARG ;; B) BUILD=$OPTARG ;; X) BUILD_A=$OPTARG ;; Y) BUILD_B=$OPTARG ;; D) DATA=$OPTARG ;;
    L) LABELS=$OPTARG ;; *) usage ;;
  esac
done
[[ $LAUNCH == bench || $LAUNCH == plain ]] || usage
[[ $MODE == match || $MODE == book ]] || usage
[[ -z $SCENARIOS && -z $REAL ]] && SCENARIOS="balanced:20:2000000"
EXTRA=()   # extra abReplay arguments for the current dataset (--real --mode ...)

BUILD_A=${BUILD_A:-$BUILD} BUILD_B=${BUILD_B:-$BUILD}
REPLAY_A=$(realpath "$BUILD_A/bench/abReplay" 2>/dev/null || true)
REPLAY_B=$(realpath "$BUILD_B/bench/abReplay" 2>/dev/null || true)
REPLAY=$REPLAY_A
GEN=$(realpath "$BUILD_A/bench/simulation_generator" 2>/dev/null || true)
for x in "$REPLAY_A" "$REPLAY_B" "$GEN"; do
  [[ -x $x ]] || { echo "error: build first: cmake --build $BUILD_A -j and $BUILD_B (missing abReplay or simulation_generator)" >&2; exit 1; }
done
has_book() { "$1" --list 2>/dev/null | awk '{print $1}' | grep -qxF -- "$2"; }
for v in A B; do
  if [[ $v == A ]]; then bin=$REPLAY_A book=$A; else bin=$REPLAY_B book=$B; fi
  has_book "$bin" "$book" || { echo "error: $bin has no book '$book'; it has:" >&2; "$bin" --list >&2 || true; exit 1; }
done

# ---------------------------------------------------------------- variant names
build_flags() { grep -E '^CMAKE_CXX_FLAGS:' "$1/CMakeCache.txt" 2>/dev/null | cut -d= -f2- || true; }
BNAME_A=$(basename "$(realpath "$BUILD_A")") BNAME_B=$(basename "$(realpath "$BUILD_B")")
if [[ -n $LABELS ]]; then
  [[ $LABELS == *,* && $LABELS != *,*,* ]] || { echo "error: -L wants two names separated by one comma" >&2; exit 1; }
  IFS=, read -r LABEL_A LABEL_B <<< "$LABELS"
elif [[ $(realpath "$BUILD_A") == "$(realpath "$BUILD_B")" ]]; then
  LABEL_A=$A LABEL_B=$B
elif [[ $A == "$B" ]]; then
  LABEL_A=$BNAME_A LABEL_B=$BNAME_B
else
  LABEL_A="$A $BNAME_A" LABEL_B="$B $BNAME_B"
fi
[[ -n $LABEL_A && -n $LABEL_B ]] || { echo "error: empty variant name" >&2; exit 1; }
[[ $LABEL_A == "$LABEL_B" ]] && { LABEL_A+=" (A)"; LABEL_B+=" (B)"; }   # A/A run
label_of() { if [[ $1 == A ]]; then echo "$LABEL_A"; else echo "$LABEL_B"; fi; }

mkdir -p "$OUT" "$DATA"
OUT=$(realpath "$OUT"); DATA=$(realpath "$DATA")
[[ $LAUNCH == bench ]] && sudo -v

# ---------------------------------------------------------------- environment record
{
  echo "A=$A B=$B rounds=$ROUNDS cpu=$CPU_ warmup=$WARMUP timer=pmc unit=cycles launch=$LAUNCH date=$(date -Is)"
  echo "scenarios: ${SCENARIOS:-none}   real: ${REAL:-none} (mode $MODE)"
  echo "git: $(git -C "$(dirname "$REPLAY")" rev-parse --short HEAD 2>/dev/null || echo n/a) $(git -C "$(dirname "$REPLAY")" status --porcelain 2>/dev/null | grep -q . && echo '(dirty)')"
  for bd in "$BUILD_A" "$BUILD_B"; do
    echo "build $bd: $(grep -E '^CMAKE_CXX_COMPILER:' "$bd/CMakeCache.txt" 2>/dev/null | cut -d= -f2) $(grep -E '^CMAKE_BUILD_TYPE:' "$bd/CMakeCache.txt" 2>/dev/null | cut -d= -f2) flags: $(grep -E '^CMAKE_CXX_FLAGS:' "$bd/CMakeCache.txt" 2>/dev/null | cut -d= -f2-)"
  done | sort -u
  if [[ $LAUNCH == bench ]] && command -v bench-mode >/dev/null; then sudo bench-mode status 2>&1 || true; fi
} > "$OUT/env.txt"
echo "dataset,round,variant,impl,prefix,exit,wall_s" > "$OUT/manifest.csv"
{
  echo "variant,label,impl,build,flags"
  echo "A,$LABEL_A,$A,$BNAME_A,$(build_flags "$BUILD_A" | tr ',' ';')"
  echo "B,$LABEL_B,$B,$BNAME_B,$(build_flags "$BUILD_B" | tr ',' ';')"
} > "$OUT/variants.csv"
echo "A = $LABEL_A  ($A, $BNAME_A $(build_flags "$BUILD_A"))"
echo "B = $LABEL_B  ($B, $BNAME_B $(build_flags "$BUILD_B"))"

# ---------------------------------------------------------------- run one replay
run_one() {   # dataset_path dataset_name round variant impl
  local ds=$1 name=$2 r=$3 v=$4 impl=$5 prefix t0 t1 rc=0 REPLAY
  if [[ $v == A ]]; then REPLAY=$REPLAY_A; else REPLAY=$REPLAY_B; fi
  prefix="$OUT/$name/$(printf '%03d' "$r")_${v}_${impl}"
  t0=$(date +%s.%N)
  if [[ $LAUNCH == bench ]]; then
    sudo systemd-run --quiet --scope --slice=bench.slice -p AllowedCPUs="$ISO" -- \
      prlimit --memlock=unlimited:unlimited -- \
      setpriv --reuid="$(id -u)" --regid="$(id -g)" --init-groups -- \
      taskset -c "$CPU_" "$REPLAY" "$ds" "$impl" --out "$prefix" --warmup "$WARMUP" --timer pmc "${EXTRA[@]}" \
      > "$prefix.log" 2>&1 || rc=$?
  else
    taskset -c "$CPU_" "$REPLAY" "$ds" "$impl" --out "$prefix" --warmup "$WARMUP" --timer pmc "${EXTRA[@]}" \
      > "$prefix.log" 2>&1 || rc=$?
  fi
  t1=$(date +%s.%N)
  echo "$name,$r,$v,$impl,$(basename "$prefix"),$rc,$(awk -v a="$t0" -v b="$t1" 'BEGIN{printf "%.3f", b-a}')" >> "$OUT/manifest.csv"
  if [[ $rc -eq 3 ]]; then
    cat "$prefix.log" >&2
    echo "error: the rdpmc counters are not available (see above): check kernel.perf_event_paranoid" >&2
    echo "       and /sys/bus/event_source/devices/cpu/rdpmc; a virtual machine may have no counter at all" >&2
    exit 3
  elif [[ $rc -ne 0 ]]; then
    echo "  warning: $name round $r $(label_of "$v") ($impl) exited with $rc, see $prefix.log" >&2
  elif grep -q 'mlock NO' "$prefix.log"; then
    echo "  warning: mlockall failed in $name round $r $v: page faults may hit timed ops" >&2
  fi
}

run_rounds() {   # dataset_path dataset_name
  local ds=$1 name=$2 r v order
  for ((r = 1; r <= ROUNDS; r++)); do
    if (( RANDOM % 2 )); then order="A B"; else order="B A"; fi
    printf '%s  round %d/%d: %s, then %s\n' "$name" "$r" "$ROUNDS" "$(label_of "${order%% *}")" "$(label_of "${order##* }")"
    for v in $order; do
      if [[ $v == A ]]; then run_one "$ds" "$name" "$r" A "$A"; else run_one "$ds" "$name" "$r" B "$B"; fi
      sleep "$PAUSE"
    done
  done
}

# ---------------------------------------------------------------- main loop
for spec in $SCENARIOS; do
  IFS=: read -r scen std n <<< "$spec"
  [[ -n $scen && -n $std && -n $n ]] || { echo "error: bad scenario spec '$spec' (want scenario:std_dev:events)" >&2; exit 1; }
  name="simulation_${scen}_${std}_${n}"
  ds="$DATA/$name.bin"
  if [[ ! -f $ds ]]; then
    echo "generating $name ..."
    (cd "$DATA" && "$GEN" "$scen" "$std" "$n" > "$DATA/$name.gen.log")
    # the generator formats std_dev with std::format; find what it wrote
    [[ -f $ds ]] || ds=$(ls -t "$DATA"/simulation_"${scen}"_*_"${n}".bin | head -1)
  fi
  mkdir -p "$OUT/$name"

  echo "verifying $A and $B against the reference book on $name ..."
  if [[ $REPLAY_B == "$REPLAY_A" ]]; then
    verify_cmd=("$REPLAY_A" "$ds" --verify "$A" "$B" --no-mlock)
  else
    verify_cmd=(sh -c '"$1" "$2" --verify "$3" --no-mlock && "$4" "$2" --verify "$5" --no-mlock' _ "$REPLAY_A" "$ds" "$A" "$REPLAY_B" "$B")
  fi
  if ! "${verify_cmd[@]}" > "$OUT/$name/verify.log" 2>&1; then
    cat "$OUT/$name/verify.log" >&2
    echo "error: a book disagrees with the reference book on $name: latency comparison would be meaningless" >&2
    exit 2
  fi
  tail -1 "$OUT/$name/verify.log"

  EXTRA=()
  run_rounds "$ds" "$name"
done

# ---------------------------------------------------------------- real market data
for ds in $REAL; do
  [[ -f $ds ]] || { echo "error: $ds not found (make it with scripts/mbo_to_events.py)" >&2; exit 1; }
  ds=$(realpath "$ds")
  name="$(basename "${ds%.events}")_$MODE"
  mkdir -p "$OUT/$name"
  echo "checking $(label_of A) and $(label_of B) against the feed on $name ..."
  for v in A B; do
    if [[ $v == A ]]; then impl=$A bin=$REPLAY_A; else impl=$B bin=$REPLAY_B; fi
    [[ $v == B && $impl == "$A" && $bin == "$REPLAY_A" ]] && continue   # A/A: checked once
    log="$OUT/$name/check_${v}_${impl}.log"
    if ! "$bin" "$ds" "$impl" --real --mode "$MODE" --timer none --check-every 1000000 --no-mlock > "$log" 2>&1; then
      cat "$log" >&2
      echo "error: $impl ($bin) does not follow the feed in $MODE mode; the comparison would be meaningless" >&2
      [[ $MODE == match ]] && echo "       (try -m book, which applies executions as the exchange reported them)" >&2
      exit 2
    fi
    echo "$(label_of "$v"): $(head -1 "$log" | cut -c1-140)"
  done
  # how long orders live in venue ids: a property of the data, the same for every book
  grep -E '^  (order ids|order lifetime|orders living)' "$OUT/$name/check_A_${A}.log" || true
  EXTRA=(--real --mode "$MODE")
  run_rounds "$ds" "$name"
done

echo "done: $OUT"
STAT="$(dirname "$(realpath "$0")")/abstat.py"
if command -v python3 >/dev/null && [[ -f $STAT ]]; then
  PLOT=(); python3 -c 'import matplotlib' 2>/dev/null && PLOT=(--plot)
  python3 "$STAT" "$OUT" "${PLOT[@]}" | tee "$OUT/report.txt"
else
  echo "next: python3 scripts/abstat.py $OUT"
fi
