#!/bin/bash
# Measures failure detection and recovery latency. Run with: make bench
#
# total     = signal sent by this script -> replacement worker ready
# recovery  = failure detected by the supervisor -> replacement worker ready
# detection = total - recovery
#
# Crashes are injected with SIGKILL, hangs with SIGSTOP. Timestamps in
# recovery.csv have millisecond resolution.

cd "$(dirname "$0")/.." || exit 1
ROUNDS=${1:-50}                 # injections per failure type
DIR=$(mktemp -d ./benchmark.XXXXXX) || exit 1
SAMPLES=$DIR/samples
SUP=

cleanup() { [ -n "$SUP" ] && kill -TERM "$SUP" 2>/dev/null && wait "$SUP"; rm -rf "$DIR"; }
trap cleanup EXIT

start() {                       # default checkpoint interval, long-running job
    ./supervisor -d "$DIR" -r -s 100000 > "$DIR/log" 2>&1 &
    SUP=$!
    sleep 2.5
}

inject() {                      # $1=signal $2=label
    local task=pi pid lines t0 t1 recovery
    pid=$(pgrep -f "^worker $task $DIR/") || return 1
    lines=$(wc -l < "$DIR/recovery.csv")
    t0=$(date +%s%3N)
    kill "-$1" "$pid" || return 1
    for _ in $(seq 300); do
        [ "$(wc -l < "$DIR/recovery.csv")" -gt "$lines" ] && break
        sleep 0.01
    done
    [ "$(wc -l < "$DIR/recovery.csv")" -gt "$lines" ] || return 1
    t1=$(tail -1 "$DIR/recovery.csv" | cut -d, -f1 | tr -d .)
    recovery=$(tail -1 "$DIR/recovery.csv" | cut -d, -f8)
    echo "$2 $((t1 - t0)) $recovery" >> "$SAMPLES"
}

stats() {                       # $1=label $2=column expression $3=title
    grep "^$1 " "$SAMPLES" | awk "{ v = $2; printf \"%.1f\\n\", v < 0 ? 0 : v }" | sort -n |
        awk -v t="$3" '{ v[NR] = $1 }
            END { printf "  %-10s median %6.1f   p95 %6.1f   max %6.1f ms\n", t,
                  v[int((NR + 1) / 2)], v[int(NR * 0.95 + 0.999)], v[NR] }'
}

echo "$(uname -sr), $(nproc) CPU(s), checkpoint directory on $(stat -f -c %T "$DIR")"
start
for kind in KILL:crash STOP:hang; do
    for _ in $(seq "$ROUNDS"); do
        inject "${kind%%:*}" "${kind##*:}" || { echo "injection failed"; cat "$DIR/log"; exit 1; }
        sleep "1.$((RANDOM % 9))"       # let a checkpoint complete
    done
    label=${kind##*:}
    echo "$label ($(grep -c "^$label " "$SAMPLES") samples)"
    stats "$label" '$2 - $3' detection
    stats "$label" '$3'      recovery
    stats "$label" '$2'      total
done
