#!/bin/bash
# Fault-injection tests. Run with: make test
#
# A failure-free reference run comes first. The scenarios then run in parallel,
# each in its own checkpoint directory. The workloads are deterministic, so a
# recovered run must produce exactly the reference results.

cd "$(dirname "$0")/.." || exit 1
TMP=$(mktemp -d /tmp/fault_recovery_test.XXXXXX) || exit 1
FAST="-i 100 -s 1500"           # checkpoint every 100 ms, short steps
TASKS="primes pi scores"

cleanup() { pkill -KILL -f "^(\./supervisor -d|worker [a-z]+) $TMP/" 2>/dev/null; }
trap cleanup EXIT

fail()       { echo "      FAILED: $*"; FAILED=1; }
results()    { grep -h '^RESULT' "$1" | sort -u; }
worker_pid() { pgrep -f "^worker $2 $1/"; }         # $1=directory $2=task

# Retry the given command until it succeeds or $1 seconds have passed
wait_for() {
    local n=$(( $1 * 50 )); shift
    while (( n-- > 0 )); do "$@" && return 0; sleep 0.02; done
    return 1
}
no_workers()    { ! pgrep -f "^worker [a-z]* $1/" > /dev/null; }
has_lines()     { [ "$(wc -l < "$1")" -ge "$2" ]; }
has_backups()   { local t; for t in $TASKS; do [ -s "$1/$t.ckpt.bak" ] || return 1; done; }

same_as_reference() {
    diff <(results "$TMP/ref.log") <(results "$1") > /dev/null ||
        fail "results differ from the reference run"
}
within_target() {
    ! grep -q ',no$' "$1" || fail "a recovery exceeded the 1 s target"
}
# Restarting from scratch would also yield correct results. Verify separately
# that workers resumed from a checkpoint and never went backwards.
resumed_from_checkpoint() {
    awk -F, 'NR > 1 { if ($7 == "scratch" || $6 + 0 == 0 || $6 + 0 < last[$2] + 0) bad = 1
                      last[$2] = $6 }
             END { exit bad }' "$1" || fail "a worker did not resume from its checkpoint"
}

# --- Scenarios ($1 = checkpoint directory of the test) ---

test_separate_files() {         # every task has its own checkpoint file
    local t
    timeout 120 ./supervisor -d "$1" $FAST > "$1.log" 2>&1
    for t in $TASKS; do
        ./ckptinfo "$1/$t.ckpt" | grep -q "$t .*1500/1500" || fail "$t.ckpt missing or wrong"
    done
    [ "$(ls "$1"/*.ckpt | wc -l)" = 3 ] || fail "expected 3 checkpoint files"
    same_as_reference "$1.log"
}

test_crash_storm() {            # repeated crashes with different signals
    local t s pid t0 t1 n elapsed max=0 count=0 sup
    ./supervisor -d "$1" -i 100 -s 4000 > "$1.log" 2>&1 &
    sup=$!
    wait_for 10 has_backups "$1" || fail "no checkpoints were written"
    for s in KILL SEGV ABRT FPE KILL BUS; do
        for t in $TASKS; do
            pid=$(worker_pid "$1" "$t") || continue
            n=$(wc -l < "$1/recovery.csv")
            t0=$(date +%s%3N)
            kill -$s "$pid" 2>/dev/null || continue
            wait_for 3 has_lines "$1/recovery.csv" $((n + 1)) || { fail "$t did not recover from $s"; continue; }
            # Measured independently of the supervisor: kill -> ready
            t1=$(tail -1 "$1/recovery.csv" | cut -d, -f1 | tr -d .)
            elapsed=$((t1 - t0)); count=$((count + 1))
            (( elapsed > max )) && max=$elapsed
            sleep 0.15
        done
    done
    wait $sup || fail "supervisor returned an error"
    (( count >= 9 )) || fail "only $count crashes were injected"
    (( max <= 1000 )) || fail "kill to ready took $max ms"
    within_target "$1/recovery.csv"
    resumed_from_checkpoint "$1/recovery.csv"
    same_as_reference "$1.log"
    echo "      $count crashes, kill to ready: max $max ms"
}

test_hang_detection() {         # stopped workers are detected by heartbeat
    local t n sup
    ./supervisor -d "$1" -i 100 -s 4000 > "$1.log" 2>&1 &
    sup=$!
    wait_for 10 has_backups "$1" || fail "no checkpoints were written"
    for t in $TASKS; do
        n=$(wc -l < "$1/recovery.csv")
        kill -STOP "$(worker_pid "$1" "$t")" || fail "$t is not running"
        wait_for 5 has_lines "$1/recovery.csv" $((n + 1)) || fail "$t did not recover"
    done
    wait $sup || fail "supervisor returned an error"
    for t in $TASKS; do
        grep -q ",$t,.*,heartbeat timeout," "$1/recovery.csv" || fail "$t: no heartbeat timeout"
    done
    within_target "$1/recovery.csv"
    resumed_from_checkpoint "$1/recovery.csv"
    same_as_reference "$1.log"
    grep 'HANG' "$1.log" | sed 's/^\[[^]]*\]/     /'
}

test_corrupt_files() {          # bad primary -> backup, both bad -> scratch
    local sup
    ./supervisor -d "$1" $FAST > "$1.log" 2>&1 &
    sup=$!
    wait_for 10 has_backups "$1" || fail "no checkpoints were written"
    kill -TERM $sup; wait $sup
    printf 'WRONG' | dd of="$1/primes.ckpt" bs=1 seek=60 conv=notrunc 2>/dev/null
    truncate -s 50 "$1/pi.ckpt"
    : > "$1/scores.ckpt"; printf 'bad' > "$1/scores.ckpt.bak"
    timeout 120 ./supervisor -d "$1" $FAST > "$1.log" 2>&1
    grep -q "START    primes .*(backup)"  "$1.log" || fail "primes did not use the backup"
    grep -q "START    pi .*(backup)"      "$1.log" || fail "pi did not use the backup"
    grep -q "START    scores .*(scratch)" "$1.log" || fail "scores did not start from scratch"
    same_as_reference "$1.log"
    grep '^\[checkpoint\]' "$1.log" | sed "s|$1/|      |; s|\[checkpoint\] ||"
}

test_supervisor_crash() {       # workers exit with the supervisor, then resume
    local sup
    ./supervisor -d "$1" $FAST > "$1.log" 2>&1 &
    sup=$!
    wait_for 10 has_backups "$1" || fail "no checkpoints were written"
    ./supervisor -d "$1" $FAST > /dev/null 2>&1 && fail "a second supervisor was allowed to start"
    kill -KILL $sup; wait $sup 2>/dev/null
    wait_for 3 no_workers "$1" || fail "orphaned workers are still running"
    timeout 120 ./supervisor -d "$1" $FAST > "$1.log" 2>&1
    [ "$(grep -c 'START .*(checkpoint)' "$1.log")" = 3 ] || fail "workers did not resume"
    same_as_reference "$1.log"
}

test_persistent_fault() {       # a task that always crashes is abandoned
    FAULT_INJECT=primes:300 timeout 120 ./supervisor -d "$1" $FAST > "$1.log" 2>&1 &&
        fail "exit status should not be 0"
    grep -q "GAVE UP  primes" "$1.log" || fail "primes was not abandoned"
    grep -q "^RESULT pi"      "$1.log" || fail "pi was affected"
    grep -q "^RESULT scores"  "$1.log" || fail "scores was affected"
}

test_invalid_arguments() {      # malformed values are rejected, not truncated
    local args
    for args in "-i 100x" "-i 0" "-s 49" "-s 300001" "-i" "extra"; do
        # shellcheck disable=SC2086
        timeout 5 ./supervisor -d "$1" $args > /dev/null 2>&1
        [ $? = 1 ] || fail "accepted: $args"
    done
}

# --- Runner ---

echo "Reference run (no failures)..."
timeout 300 ./supervisor -d "$TMP/ref" -i 1000 -s 100 > "$TMP/ref.log" 2>&1
results "$TMP/ref.log" | sed 's/^/      /'
[ "$(results "$TMP/ref.log" | wc -l)" = 3 ] || { echo "Reference run failed:"; cat "$TMP/ref.log"; exit 1; }
# Check the reference itself: there are 216816 primes below 3,000,000
results "$TMP/ref.log" | grep -q "count=216816," || { echo "wrong prime count"; exit 1; }
sum=$(awk -F';' '{ t += $2 + $3 } END { print t }' examples/scores.txt)
results "$TMP/ref.log" | grep -q "sum=$sum," || { echo "wrong score sum"; exit 1; }

TESTS="separate_files crash_storm hang_detection corrupt_files supervisor_crash persistent_fault invalid_arguments"
echo "Running scenarios..."
pids=()
for t in $TESTS; do
    ( trap - EXIT; FAILED=0; "test_$t" "$TMP/$t"; exit $FAILED ) > "$TMP/$t.out" 2>&1 &
    pids+=($!)
done
i=0; failures=0
for t in $TESTS; do
    if wait "${pids[$i]}"; then
        echo "[PASS] $t"; cat "$TMP/$t.out"
    else
        echo "[FAIL] $t"; cat "$TMP/$t.out"
        [ -f "$TMP/$t.log" ] && grep -v 'checkpoint #' "$TMP/$t.log" | tail -40
        failures=$((failures + 1))
    fi
    i=$((i + 1))
done

if [ $failures = 0 ]; then
    echo "All tests passed."; rm -rf "$TMP"
else
    echo "$failures test(s) failed. Logs: $TMP"; exit 1
fi
