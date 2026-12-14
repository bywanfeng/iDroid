# Workqueue return and admission

The [notification shade traces](README.md#notification-shade) contain gaps without
recorded GPU work. They do not establish whether dispatch workers were waiting.
[OneiOS](https://github.com/akshaynexus/OneiOS/blob/c801314e0f97ca7f1fbd4cc4446667c5462ecf19/runtime/xnuhost/src/cpu.rs#L358-L380)
and [ASoftware](https://github.com/alpersamur3/asoft-hosted/blob/1fdda34971a6e85e234e20c5048365165d9d9fed/engine/runtime/xnuhost/src/cpu.c#L62-L110)
manage hosted XNU CPUs. Maple runs a host pthread per guest worker, so the
changes here target Maple's existing workqueue and preserve its scheduling limits.

- A returning worker uses its host thread-local pointer. Checking the port and
  pool generation avoids a separate lock and up to 512 worker comparisons.
  Fork and exec reset the binding. Admission still takes the workqueue lock.
- [Pending requests](../../kernel/workqueue.h) share a 1,024-entry limit.
  An event or overcommit request records the constrained queue's tail when
  enqueued. Once the constrained head reaches that position the request is
  first in global order. When all 64 constrained slots are busy the oldest
  unrestricted request may still run immediately. Neither path scans or
  shifts the backlog. The two rings and fences use 36,880 bytes on arm64,
  replacing a 16 KiB pending array and a 32 KiB worker pointer array.

## Offline comparison

Run from the checkout on a host with a C++17 compiler.

```sh
mkdir -p build/host
c++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread tests/host/workqueue_pending.cpp -o build/host/workqueue_pending
build/host/workqueue_pending --bench
```

The test runs 500,000 seeded operations against the linear model from
`772a0e1` and checks worker identity across threads and resets. The optional
benchmark runs three ABBA repetitions of 100,000 operations per batch.
Lookup models a hit at the **last** worker with an uncontended lock on the
baseline. FIFO pairs an enqueue with a dequeue at the indicated peak depth.
Bypass pairs an event enqueue with a dequeue behind constrained work.
Both queue models exclude the admission lock. CI checks correctness only.

On x86-64 macOS with Apple Clang 17 the numbers below are the median and
slowest of six batch means in ns/op. The single-request FIFO case was
slightly slower. These timings cannot predict a frame-rate change.

| Operation | Depth | Baseline median / max | New median / max |
| --- | ---: | ---: | ---: |
| Lookup | 1 | 11.56 / 13.18 | 1.73 / 1.78 |
| Lookup | 64 | 29.49 / 30.87 | 1.68 / 1.68 |
| Lookup | 512 | 134.67 / 140.49 | 1.69 / 1.74 |
| FIFO | 1 | 2.17 / 2.54 | 2.34 / 2.62 |
| FIFO | 64 | 38.66 / 40.34 | 2.49 / 3.71 |
| FIFO | 1024 | 494.81 / 578.96 | 2.19 / 2.39 |
| Bypass | 1 | 2.36 / 2.41 | 2.30 / 2.56 |
| Bypass | 64 | 31.55 / 32.02 | 2.30 / 2.42 |
| Bypass | 1024 | 465.16 / 515.63 | 2.39 / 2.57 |

On a 120 Hz device compare unrooted builds in ABBA order with the same
wallpaper, resolution and thermal state. During repeated shade pulls and
warm Settings launches, correlate worker counts, pending depths, wake to
run, first GPU submission and unique presentation intervals. Report the
fraction of admissions that actually queue, P99 frame intervals and gaps
above 50 ms. Process creation and futex handoff costs remain unmeasured.
