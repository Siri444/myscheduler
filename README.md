# Two-class CPU scheduler with sched_ext

A learning project: a Linux CPU scheduler, written in BPF, that separates
interactive tasks from batch tasks.

## How it works
- A task that runs under 2 ms between sleeps is interactive, otherwise batch.
- Interactive tasks are served first (20 ms slice). Batch gets a 3 ms slice.
- After a budget of interactive run time (4 ms), a waiting batch task gets a turn.

## Results

| Version | 99th wakeup latency | Requests/s |
|---|---|---|
| Linux default | about 2.4 ms | 220-264 |
| Global FIFO | about 21 ms | about 47 |
| Two queues, 20 ms batch slice | 21-25 ms | 61-100 |
| Two queues, 3 ms batch slice | 6.3-6.8 ms | 169-243 |
| 4 ms time budget | 6.5-7.7 ms | 126-154 |

Stress test (2 CPU hogs, 4 switch stressors, 30 s), average operations:

| Version | switch | cpu (hogs) |
|---|---|---|
| Linux default | 8,050,000 | 27,500 |
| 4:1 turn ratio | 28,000 | 89,200 |
| 12 ms time budget | 7,150,000 | 13,600 |
| 4 ms time budget | 5,220,000 | 28,800 |

## What I learned
- Queue order alone did not lower latency. A shorter batch slice did.
- Counting turns starved short tasks of CPU time. Counting time fixed much of it.
- The kernel safely unloaded my scheduler when it had bugs.

## Limitations
- The Linux default still has lower latency and higher request throughput.
- A waking task cannot preempt a running one.
- Tested only on a 2 CPU, 2 GB virtual machine, 3 runs per test.

## Build
Copy the files in `src/` into `scheds/c/` of
[scx-c-examples](https://github.com/sched-ext/scx-c-examples), run `make`,
then `sudo ./build/scheds/c/scx_simple`. Needs a kernel with sched_ext.

## Credits
Based on scx_simple from scx-c-examples (GPL-2.0).
