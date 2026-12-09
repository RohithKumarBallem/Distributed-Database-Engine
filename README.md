# Distributed Database Engine

A small SQL database engine written from scratch in C++: columnar storage, SIMD filter kernels,
LLVM code generation, a cost-based query optimizer, multithreaded execution, and a sharded,
Raft-replicated write path.

## Components

| Area | What it does | Source |
|---|---|---|
| SQL front end | `SELECT` with joins, conjunctive `WHERE`, `COUNT/SUM/MIN/MAX`, `GROUP BY`, `LIMIT`; `INSERT` | `src/sql.cpp` |
| Storage | Columnar integer tables, hash indexes, per-column statistics | `include/ddb/table.hpp` |
| Cost model | Selectivity estimates from statistics; cost of sequential scan vs. index lookup; hash build / probe / output costs | `src/optimizer.cpp` |
| Plan search | Access-path selection, most-selective-first predicate ordering, dynamic-programming join ordering | `src/optimizer.cpp` |
| SIMD | NEON (arm64) and AVX2 (x86-64, detected at run time) filter kernels with a scalar fallback | `src/simd.cpp` |
| Code generation | LLVM ORC JIT compiles each predicate conjunction to a branch-free native loop, optimized at O2 and cached | `src/jit.cpp` |
| Multithreading | Morsel-driven thread pool for parallel scans and partial aggregation | `include/ddb/threadpool.hpp` |
| Fault tolerance | CRC-framed, fsynced write-ahead log; Raft leader election and log replication; crash recovery | `src/wal.cpp`, `src/raft.cpp` |
| Distribution | Hash-partitioned tables, one Raft group per shard, majority-committed writes, scatter-gather reads | `src/cluster.cpp` |

## Build and run

Needs a C++17 compiler and LLVM (18 or newer; `brew install llvm` or `apt install llvm-18-dev`).

```bash
make -j8          # engine, tests, benchmark
make test         # unit and integration tests
make asan         # the same tests under AddressSanitizer + UBSan
make bench        # scalar vs. SIMD vs. LLVM JIT, thread scaling, point reads
```

```bash
./build/ddb --data ./data            # SQL shell on stdin
CREATE kv k,v k
INSERT INTO kv VALUES (1, 10)
SELECT COUNT(*), SUM(v) FROM kv

./build/ddb --data ./data --listen 7000    # TCP server, one statement per line
```

`Dockerfile` and `deploy/k8s.yaml` run the server in a container with a persistent volume.

## Real dataset: AASLD guidelines

`data-sets/aasld.sql` loads the metadata of 12,788 AASLD practice-guideline chunks into two tables,
`guidelines(gid, n_chunks)` and `chunks(cid, gid, section, level, chars, words)`.
`scripts/aasld_to_sql.py` regenerates it from the chunk metadata JSON.

```bash
./build/ddb --data ./data < data-sets/aasld.sql        # replicated, fsynced writes
echo "SELECT level, COUNT(*), SUM(words) FROM chunks GROUP BY level" | ./build/ddb --data ./data
```

## How a query runs

1. Parse into a `Select`.
2. The optimizer pushes predicates to their tables, estimates selectivity, picks sequential scan or
   index lookup per table, and searches join orders by cost (`Engine::explain` prints the plan).
3. Scans run morsel by morsel on the pool, filtering with SIMD kernels or a JIT-compiled loop.
4. Hash joins combine row-id tuples; aggregation computes partial results in parallel and merges them.

## Replication and recovery

Each write is routed to a shard by its first column, appended to the shard leader's log, and
acknowledged only after a majority of replicas has persisted it. A crashed leader is replaced by
election; an isolated minority cannot commit; a restarted replica rebuilds its tables by replaying
its log, discarding any torn tail record.

## Design notes

- Replicas and shards run inside one server process and exchange Raft messages over a deterministic
  in-memory network, which lets tests crash and partition them reproducibly.
- Values are 64-bit integers; the join graph must be a tree; distributed queries read one table,
  while joins run on the single-node engine.
