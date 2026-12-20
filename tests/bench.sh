#!/bin/bash
# usage: tests/bench.sh [runs]
RUNS=${1:-100}
WORKER='^/bin/bash tests/fake_worker.sh 1000'
cd "$(dirname "$0")/.."
rm -f state.db; pkill -f "fake_worker.sh 1000"; pkill -f "sleep 1000"

./build/supervisor tests/kill_test.toml > /tmp/bench.log 2>&1 &
SUP=$!
sleep 1
> /tmp/bench_us.txt

for i in $(seq 1 "$RUNS"); do
  pid=$(pgrep -f "$WORKER" | shuf -n 1)
  [ -z "$pid" ] && { sleep 1; continue; }
  t0=$(date +%s%N); kill -9 "$pid"
  sleep 0.3
  t1=$(grep "^REAP $pid " /tmp/bench.log | tail -1 | awk '{print $3}')
  [ -n "$t1" ] && echo $(( (t1 - t0) / 1000 )) >> /tmp/bench_us.txt
done

kill -INT $SUP; wait $SUP
sort -n /tmp/bench_us.txt | awk '{a[NR]=$1} END {
  print "samples:", NR
  print "median: ", a[int(NR*0.5)+1], "us"
  print "p99:    ", a[int(NR*0.99)+1], "us"
  print "max:    ", a[NR], "us"}'
