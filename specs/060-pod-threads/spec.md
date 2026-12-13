# Spec 060: a node's thread count is its own, not its CPU's

- **Status**: accepted (2026-12-13)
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
