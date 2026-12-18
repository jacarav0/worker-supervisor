#!/bin/bash
# usage: fake_worker.sh <seconds_to_live> <exit_code>
echo "worker $$ alive"
sleep "$1"
exit "$2"