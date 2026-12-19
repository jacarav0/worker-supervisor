#!/bin/bash
# usage: tests/kill_test.sh [rounds]
ROUNDS=${1:-20}
EXPECTED=3
WORKER='^/bin/bash tests/fake_worker.sh 1000'   # count the script only, not the sh -c wrapper
cd "$(dirname "$0")/.."

# start from a clean state
rm -f state.db
pkill -f "sleep 1000"
pkill -f "fake_worker.sh 1000"

./build/supervisor tests/kill_test.toml > /tmp/kill_test.log 2>&1 &
SUP=$!
sleep 1

for i in $(seq 1 "$ROUNDS"); do
  pid=$(pgrep -f "$WORKER" | shuf -n 1)
  [ -n "$pid" ] && kill -9 "$pid"
  sleep 0.5
done

# wait for all to come back (backoff can reach 30s)
for t in $(seq 1 40); do
  n=$(pgrep -fc "$WORKER")
  [ "$n" -eq "$EXPECTED" ] && break
  sleep 1
done

kill -INT $SUP; wait $SUP
left=$(pgrep -fc "fake_worker.sh 1000")
stray=$(pgrep -fc "sleep 1000")

if [ "$n" -eq "$EXPECTED" ] && [ "$left" -eq 0 ] && [ "$stray" -eq 0 ]; then
  echo "PASS: $ROUNDS kills, all $EXPECTED back within ${t}s, 0 orphans, 0 stray children"; exit 0
else
  echo "FAIL: running=$n/$EXPECTED, orphans=$left, stray=$stray (see /tmp/kill_test.log)"
  pkill -f "sleep 1000"; pkill -f "fake_worker.sh 1000"; exit 1
fi