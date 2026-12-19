#!/bin/bash
# usage: tests/kill_test.sh [rounds]
ROUNDS=${1:-20}
EXPECTED=3
cd "$(dirname "$0")/.."
rm -f state.db

./build/supervisor tests/kill_test.conf > /tmp/kill_test.log 2>&1 &
SUP=$!
sleep 1

for i in $(seq 1 "$ROUNDS"); do
  pid=$(pgrep -f "fake_worker.sh 1000" | shuf -n 1)
  [ -n "$pid" ] && kill -9 "$pid"
  sleep 0.5
done

# wait for all to come back (backoff can reach 30s)
for t in $(seq 1 40); do
  n=$(pgrep -fc "fake_worker.sh 1000")
  [ "$n" -eq "$EXPECTED" ] && break
  sleep 1
done

kill -INT $SUP; wait $SUP
left=$(pgrep -fc "fake_worker.sh 1000")
pkill -f "sleep 1000"   # cleanup, explained below

if [ "$n" -eq "$EXPECTED" ] && [ "$left" -eq 0 ]; then
  echo "PASS: $ROUNDS kills, all $EXPECTED back within ${t}s, 0 orphans"; exit 0
else
  echo "FAIL: running=$n/$EXPECTED, orphans=$left (see /tmp/kill_test.log)"; exit 1
fi