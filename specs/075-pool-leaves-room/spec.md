# Spec 075: the pool leaves room for what it does not count

- **Status**: implemented
- **Date**: 2026-12-25
- **Author**: Claude, from the load runs of 2026-12-24 (Azure) and 2026-12-25 (minikube)
- **Amends**: spec 010 (the engine's defaults)

## Problem

On the Azure stand one Flight client read a large DuckLake table on a node of 10 GiB. After 90 seconds the node hung
for good: the kernel counted no OOM kill, the readiness probe still connected, and every process of the pod waited for
memory 92% of the time.

- duckdb keeps the files it reads (its external file cache) until its pool is full, and the pool was 80% of the pod:
  8 GiB.
- A node also holds memory the pool does not count: the extensions, the policy, connections, gRPC, the allocator's
  slack. It was 1.2 to 1.75 GB at rest and 2.4 to 2.5 GB under big reads, with a catalog of 20,000 objects.
- Together they reached the pod's limit. The kernel could free nothing but the pages of the node's own binaries, and
  read them back at once, without end.

## Design

`memory_limit` defaults to 90% of the pod's memory less 2.5 GiB, at most 80% of the pod and at least half of it
(`PoolDefault`, `hugr_node_engine.hpp`):

| pod | was | is |
| --- | --- | --- |
| 2 GiB | 1.6 GiB | 1 GiB |
| 4 GiB | 3.2 GiB | 2 GiB |
| 8 GiB | 6.4 GiB | 4.7 GiB |
| 10 GiB | 8 GiB | 6.5 GiB |
| 16 GiB | 12.8 GiB | 11.9 GiB |
| 32 GiB and more | 80% | 80% |

- The room is an amount, not a share: what lives outside the pool hardly grows with the pod.
- A profile's own `memory_limit` still wins, cut to 90% of the pod as before.
- What a query needs past the pool it spills, as before.
- **A pod under about 6 GiB** gets half of its memory, which is less room than was measured on a large catalog. Such a node
  is for small catalogs.

This removes the cause that was seen. It does not notice a node that hangs for another reason: the pod has no liveness
probe, and its readiness is a TCP connect.

## Tests

- `test/cpp/test_hugr_node_engine.cpp`: the rule at 2 to 64 GiB.

## Alternatives

- **A share for every size (65%).** It wastes 10 GiB of a 64 GiB node, and is still too much for a small one.
- **duckdb's external file cache off.** DuckLake and Iceberg live by it.
- **`memory.high`.** Kubernetes does not set it without the MemoryQoS feature gate, and it slows a node instead of
  keeping it from the limit.
