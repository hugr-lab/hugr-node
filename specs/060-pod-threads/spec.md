# Spec 060: a node's thread count is its own, not its CPU's

- **Status**: implemented (accepted 2026-12-13)
- **Date**: 2026-12-13

## Summary

A node sets DuckDB's `threads` to its pod's CPU request, rounded up to whole cores (spec 010), and caps a profile
item for `threads` at the same number. A node asking a quarter of a core therefore runs one thread, and no profile
item can raise it.

The orchestrator now may hand the node a thread count of its own, `HUGR_POD_THREADS` (hugr-platform spec 027: a size's
`threads`). It sets the default and the ceiling. Without it, nothing changes.

The owner, 2026-12-13, on the load test's nodes at one thread: "нужно увеличить количество потоков (это не обязательно
количество ядер)"; "Да давай".

## Problem

- **Threads are not cores.** A node waits on its sources (PostgreSQL, S3, Iceberg, SQL Server) much more than it
  computes. With one thread, about 20 concurrent clients queue behind each other.
- **The ceiling.** A profile `threads` item above the CPU is cut to the CPU (`EngineCeiling`). The cut exists because
  memory and spill past a pod's limits get it OOM-killed or evicted. Threads only cost time on a CPU that is shared
  anyway; memory is bounded by `memory_limit`.

## Design

- **`HUGR_POD_THREADS`.** An optional whole number from 1 to 1024, read at start like `HUGR_POD_CPU`. Anything else
  stops the node with a sentence naming the variable.
- **The default.** Step 1's `SET GLOBAL threads` uses `HUGR_POD_THREADS` when it is given, and the CPU otherwise.
- **The ceiling.** A profile `threads` (or `worker_threads`) item is cut to `HUGR_POD_THREADS` when given, and to the
  CPU otherwise. The drift (spec 047) reports the cut the same way.
- **Unchanged:**
  - `HUGR_POD_CPU`'s check against the machine's cores;
  - the memory and spill defaults and ceilings;
  - a node without the variable.

## As built

- **Parsing.** `ParseThreads` (src/hugr_node_agent.cpp) reads the variable from the process environment and from the
  JSON environment of the plan functions. It accepts only digits, 1..1024; `0`, `1025`, `four`, `1.5` and `-2` stop
  the node with "HUGR_POD_THREADS is a whole number of threads from 1 to 1024".
- **The engine.** `PodThreads(pod)` (hugr_node_engine.hpp) is the one rule, used by `EngineDefaults` and
  `EngineCeiling(THREADS)`. Without a CPU, a thread count alone still sets the threads.
- **Tests:**
  - test/cpp/test_hugr_node_engine.cpp: four threads on one core, a profile item of 3 kept and of 100 cut to 4, a
    thread count below the CPU, and the CPU alone as before;
  - test/sql/agent/hugr_node_bootstrap.test: step 6's `threads` from the variable and from the CPU, the bad values, and
    the profile's ceiling at the size's count;
  - test/e2e/bootstrap/run.sh: node b starts with `HUGR_POD_CPU=1 HUGR_POD_THREADS=4`. The profile's `threads = 3`
    is kept there and cut on node a (2 cores), and b's heartbeat reports one setting cut (memory), not two.

## Security

None. A thread count is no credential and widens no access. A larger one costs CPU time, which the pod's request
already bounds for its neighbours, and memory, which `memory_limit` bounds.

## Testing

- **C++** (`test_hugr_node_engine`): defaults and ceilings with and without `HUGR_POD_THREADS`, and threads above the
  CPU.
- **The agent's plan** (sqllogictest): step 1's `threads` from the variable; a bad value refused.
- **The bootstrap e2e:** a node started with `HUGR_POD_THREADS=4` and `HUGR_POD_CPU=1` reports `threads` 4.

## Alternatives considered

- **Read the CPU limit instead of the request:** a size sets no CPU limit on purpose (it would only throttle), and
  "threads are cores" would stay.
- **No ceiling for threads at all:** a profile item could then set 10 000 threads on a small pod. The size's number
  keeps a bound that the platform sets.
