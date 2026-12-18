#!/bin/bash
echo "worker $$ alive"
sleep "$1"
exit "$2"
