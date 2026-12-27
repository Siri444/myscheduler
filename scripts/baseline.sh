#!/bin/bash
echo "scheduler: $(cat /sys/kernel/sched_ext/state)"
stress-ng --cpu 2 --timeout 40s &
sleep 5
~/schbench/schbench -m 1 -t 2 -r 30
wait
