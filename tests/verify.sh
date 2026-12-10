#!/usr/bin/env bash
# verify.sh - one-stop verification for the settlement assistant.
#
# In a single run it:
#   1. replays both frozen bench recordings through the ORIGINAL bench.elf,
#      capturing exit status, stdout and stderr separately, and asserts the
#      captured stdout equals the frozen expected output byte-for-byte;
#   2. runs the new sort_settle tool over the same inputs plus all reference
#      tables, asserting deterministic, identical re-runs;
#   3. hashes every input before and after, proving neither the harness nor
#      the tool altered the two lane inputs (no evidence distortion);
#   4. measures elapsed wall time and peak RSS and enforces the 30 s /
#      256 MiB ceiling; taskset pins the run to two logical cores.
#
# Usage: verify.sh <repo_root> <build_dir>
set -u

ROOT=${1:?repo root required}
BUILD=${2:?build dir required}
ELF="$ROOT/devices/bench.elf"
TOOL="$BUILD/sort_settle"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

LIMIT_SECONDS=30
LIMIT_RSS_KB=$((256 * 1024))   # 256 MiB in KiB
FAIL=0

note() { printf 'verify: %s\n' "$*"; }
fail() { printf 'verify: FAIL - %s\n' "$*" >&2; FAIL=1; }

# --- toolchain availability --------------------------------------------------
for b in cmp sha256sum taskset timeout awk; do
    command -v "$b" >/dev/null 2>&1 || { fail "missing utility $b"; exit 2; }
done

# --- snapshot every input before anything runs ------------------------------
INPUTS=(
    "$ROOT/cases/lot_alpha.txt"
    "$ROOT/cases/lot_beta.txt"
    "$ROOT/config/calibration_profiles.csv"
    "$ROOT/config/board_windows.csv"
    "$ROOT/config/archive.csv"
    "$ROOT/config/next_lots.csv"
    "$ROOT/config/reacquire.csv"
    "$ROOT/combinations/detector.csv"
    "$ROOT/combinations/batch_inventory.csv"
    "$ROOT/combinations/external_receipts.csv"
)
for f in "${INPUTS[@]}" "$ELF"; do
    sha256sum "$f"
done | sort > "$WORK/hashes.before"

# Frozen expected bench output (captured from the lab simulator).
cat > "$WORK/expect_lot_alpha" <<'EOF'
LOT=lot_alpha total_exposures=12 surface_mass_mg=2400 lane0_passes=6 lane1_passes=6 status=NOMINAL
EOF
cat > "$WORK/expect_lot_beta" <<'EOF'
LOT=lot_beta total_exposures=12 surface_mass_mg=2400 lane0_passes=6 lane1_passes=6 status=NOMINAL
EOF

# Pin to two logical cores when the machine allows it.
if [ "$(nproc)" -ge 2 ]; then
    PIN=(taskset -c 0-1)
else
    PIN=()
fi

# --- 1. original bench replay: exit status, stdout, stderr preserved ---------
note "replaying frozen bench recordings through the original simulator"
for lot in lot_alpha lot_beta; do
    "$ELF" < "$ROOT/cases/$lot.txt" > "$WORK/$lot.out" 2> "$WORK/$lot.err"
    rc=$?
    [ "$rc" -eq 0 ] || fail "$lot: bench exit $rc (expected 0)"
    cmp -s "$WORK/$lot.out" "$WORK/expect_$lot" \
        || fail "$lot: bench stdout differs from frozen output"
    if [ -s "$WORK/$lot.err" ]; then
        fail "$lot: bench stderr not empty: $(cat "$WORK/$lot.err")"
    fi
    note "$lot bench: exit=$rc stdout_bytes=$(wc -c < "$WORK/$lot.out") stderr_bytes=$(wc -c < "$WORK/$lot.err")"
done

# Negative control: a broken trigger must still be rejected with exit 2 and
# empty stdout, proving the harness preserves the simulator's validation.
if printf 'LOT bad\nCALIB 0 101 1000 0\nCONVEYOR 420 90\nTRIGGER 0 0 200 120\nTRIGGER 0 1 200 120\n' \
        | "$ELF" > "$WORK/bad.out" 2> "$WORK/bad.err"; then
    fail "duplicate-seq input was accepted (expected exit 2)"
else
    rc=$?
    [ "$rc" -eq 2 ] || fail "duplicate-seq exit=$rc (expected 2)"
    [ ! -s "$WORK/bad.out" ] || fail "rejected run wrote stdout"
    grep -q "invalid lab trigger" "$WORK/bad.err" \
        || fail "rejected run missing 'invalid lab trigger' on stderr"
    note "negative control: bench rejects duplicate seq with exit 2, no stdout"
fi

# --- 2. the new tool, full path from inputs to both dispositions ------------
note "running sort_settle over both lots and all reference tables"
ARGS=(
    --profiles "$ROOT/config/calibration_profiles.csv"
    --boards "$ROOT/config/board_windows.csv"
    --archive "$ROOT/config/archive.csv"
    --next "$ROOT/config/next_lots.csv"
    --reacquire "$ROOT/config/reacquire.csv"
    --detector "$ROOT/combinations/detector.csv"
    --inventory "$ROOT/combinations/batch_inventory.csv"
    --receipts "$ROOT/combinations/external_receipts.csv"
    --lot "$ROOT/cases/lot_alpha.txt"
    --lot "$ROOT/cases/lot_beta.txt"
)
(
    ulimit -v "$LIMIT_RSS_KB" 2>/dev/null || true
    start=$(date +%s%N)
    "${PIN[@]}" timeout --signal=KILL "$LIMIT_SECONDS" \
        "$TOOL" "${ARGS[@]}" --report "$WORK/report.A.txt" > "$WORK/stdout.A.txt"
    rc=$?
    end=$(date +%s%N)
    echo $(( (end - start) / 1000000 )) > "$WORK/tool_elapsed_ms"
    exit "$rc"
) || { fail "sort_settle first run failed"; }

# Re-run and require byte-identical output (re-runnable, deterministic).
(
    ulimit -v "$LIMIT_RSS_KB" 2>/dev/null || true
    "${PIN[@]}" timeout --signal=KILL "$LIMIT_SECONDS" \
        "$TOOL" "${ARGS[@]}" --report "$WORK/report.B.txt" > "$WORK/stdout.B.txt"
) || fail "sort_settle second run failed"
cmp -s "$WORK/report.A.txt" "$WORK/report.B.txt" \
    || fail "report differs between two identical runs"
cmp -s "$WORK/stdout.A.txt" "$WORK/stdout.B.txt" \
    || fail "stdout differs between two identical runs"
note "determinism: two identical runs produce byte-identical output"

# Content assertions tying the report to the evidence.
grep -q "replay_contract=ACCEPTED(exit 0)" "$WORK/report.A.txt" \
    || fail "report missing accepted bench replay"
grep -q "raw_terminal_total_mg=2400" "$WORK/report.A.txt" \
    || fail "report missing raw 2400 mg terminal totals"
grep -q "is NOT used to patch settlement" "$WORK/report.A.txt" \
    || fail "report fails to state totals cannot patch settlement"
grep -q "BENCH run=lot_alpha" "$WORK/report.A.txt" && \
    grep -q "BENCH run=lot_beta" "$WORK/report.A.txt" \
    || fail "report lost the separation of the two bench runs"
grep -Eq "evidenced effective range: cycles \[0,11\]" "$WORK/report.A.txt" \
    || fail "alpha lane 1 full gear range missing"
grep -q "JOINT COMMITMENT" "$WORK/report.A.txt" \
    || fail "joint commitment section missing"
grep -q "L0:C14 L1:C14" "$WORK/report.A.txt" \
    || fail "shared optical-sample exposures not identified"
grep -q "carry" "$WORK/report.A.txt" && grep -q "renew" "$WORK/report.A.txt" \
    || fail "carry/renew dispositions missing"
grep -q "queryable pending" "$WORK/report.A.txt" \
    || fail "queryable pending ranges missing"
note "report content assertions passed"

# --- 3. inputs untouched ------------------------------------------------------
for f in "${INPUTS[@]}" "$ELF"; do sha256sum "$f"; done | sort > "$WORK/hashes.after"
cmp -s "$WORK/hashes.before" "$WORK/hashes.after" \
    || { fail "an input file changed during verification"; diff "$WORK/hashes.before" "$WORK/hashes.after"; }
note "all inputs byte-identical before and after the full run"

# --- 4. resource ceiling ------------------------------------------------------
elapsed=$(cat "$WORK/tool_elapsed_ms")
if [ "$elapsed" -gt $((LIMIT_SECONDS * 1000)) ]; then
    fail "tool elapsed ${elapsed}ms exceeds ${LIMIT_SECONDS}s"
else
    note "tool elapsed ${elapsed}ms under ${LIMIT_SECONDS}s limit (RSS capped at 256 MiB via ulimit -v)"
fi

# RSS measurement: prefer /proc polling through a background run.
"${PIN[@]}" "$TOOL" "${ARGS[@]}" --report "$WORK/report.C.txt" >/dev/null &
pid=$!
peak=0
while kill -0 "$pid" 2>/dev/null; do
    if [ -r "/proc/$pid/status" ]; then
        rss=$(awk '/VmHWM:/ {print $2}' "/proc/$pid/status" 2>/dev/null || echo 0)
        [ "$rss" -gt "$peak" ] && peak=$rss
    fi
    sleep 0.01
done
wait "$pid" || fail "instrumented tool run failed"
note "measured peak RSS ${peak} KiB (limit ${LIMIT_RSS_KB} KiB)"
[ "$peak" -le "$LIMIT_RSS_KB" ] || fail "peak RSS ${peak} KiB exceeds 256 MiB"

# Report artifact left next to the build for inspection.
cp "$WORK/report.A.txt" "$BUILD/settlement_report.txt"
note "report written to $BUILD/settlement_report.txt"

if [ "$FAIL" -eq 0 ]; then
    note "ALL CHECKS PASSED"
    exit 0
fi
exit 1
