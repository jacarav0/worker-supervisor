#!/usr/bin/env bash
# usage: bench/latency.sh <supervisor binary>
# measures: kill -9 -> supervisor notices the death
set -euo pipefail
bin=$(realpath "$1")
n=100
dir=$(mktemp -d)   # own folder, so it gets its own state.db
cd "$dir"

for i in $(seq "$n"); do
    printf '[[worker]]\nname = "w%d"\ncommand = "sleep 1000"\n\n' "$i"
done > bench.toml

"$bin" bench.toml > out.log 2>&1 &
sup=$!
trap 'kill -TERM "$sup" 2>/dev/null || true' EXIT

for _ in $(seq 100); do   # wait up to 10s for all workers
    [ "$(grep -c started out.log || true)" -ge "$n" ] && break
    sleep 0.1
done

for pid in $(grep started out.log | sed 's/.*pid=//'); do
    t=${EPOCHREALTIME/[.,]/}          # microseconds, no extra process
    kill -9 "$pid"
    echo "$pid $t" >> kills.txt
    sleep "0.$((RANDOM % 20 + 10))"   # random gap, so we don't sync with polling
done

sleep 1
kill -TERM "$sup"; wait "$sup" || true

awk 'NR==FNR { k[$1]=$2; next }
     $1=="REAP" && ($2 in k) { printf "%.0f\n", $3/1000 - k[$2] }' \
    kills.txt out.log | sort -n > lat.txt

c=$(wc -l < lat.txt)
echo "samples=$c median=$(sed -n "$(( (c+1)/2 ))p" lat.txt)us p95=$(sed -n "$(( (c*95+99)/100 ))p" lat.txt)us max=$(tail -1 lat.txt)us"
echo "raw data: $dir"
