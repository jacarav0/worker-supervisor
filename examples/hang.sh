#!/usr/bin/env bash
# works for 5 seconds, then freezes without exiting
for i in 1 2 3 4 5; do
    touch "$HEARTBEAT_FILE"
    echo "working $i"
    sleep 1
done
echo "frozen"
sleep 1000
