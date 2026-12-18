# Results

Measured December 2026 with smash master 8b7c737:
- **Machine:** an AMD EPYC 9R14 host (192 cores), Amazon Linux 2023, Linux 6.12.
- **Baseline:** glibc `malloc`.
- **Runs:** at least 3 per configuration (4 for Unbound), interleaved; each cell is the median.
- **Load:** every run started with the machine's 1-minute load below 4.
- **Health checks:** each harness checks that the workload actually worked. For example, every DNS query must resolve, and every LSP request must get a response.
- **Settings:** smash runs with its default settings, except where noted.

## Databases and caches

### The paper workloads

Each workload fills its data, sits idle, then serves queries that touch only the newest 5% of it (`bench/run_paper_experiments.py`). This harness sets `SMASH_COLD_TIMEOUT_SEC=1` so the runs stay short. With the default 10 s, expect the same idle numbers about 10 s later.

| Workload | Idle RSS (glibc → smash) | RSS while serving | Peak RSS | Throughput |
|---|---|---|---|---|
| SQLite (in-memory) | 355 → 110 MB (−69%) | 491 → 180 MB (−63%) | −18% | 0.93× |
| RocksDB (block cache) | 275 → 40 MB (−85%) | 281 → 62 MB (−78%) | +14% | 0.95× |
| memcached | 290 → 29 MB (−90%) | 290 → 70 MB (−76%) | +2% | 0.99× |
| Redis | — | 263 → 114 MB (−57%) | +7% | GET 0.84×, SET 1.00× |
| Redis, half the keys deleted | — | 263 → 90 MB (−66%) | +7% | GET 0.95×, SET 1.02× |

What the table shows:
- **Hot queries are unaffected.** Hot-query p99 is within 3–7% of glibc (SQLite 49.6 → 53.0 µs, RocksDB 1.96 → 2.04 µs).
- **Cold queries are slower.** The first touch of a compressed page pays a decompression. Cold-query p99 rises from 1.9 to 80 µs on SQLite and from 18 to 47 µs on RocksDB.
- **Peak RSS is higher on most workloads.** During a fast fill everything is hot, so there is little to compress yet. SQLite's peak is lower because smash's size classes fit its ~4.4 KB pages tightly. For ways to lower the peak, see [PEAK.md](PEAK.md).
- **Redis gains the least.** `redis-benchmark` fills values with random text, which compresses to only about 40%.

### Larger datasets, default settings

`memtier_benchmark` loads about 1.2 GiB, then serves a hot subset. smash runs with its default 10 s cold timeout.

| Workload | RSS while serving (glibc → smash) | RSS after 30 s idle | Throughput | p50 | p99 |
|---|---|---|---|---|---|
| Redis | 1,253 → 293 MiB (−77%) | −93% | 0.82× | 0.18 → 0.22 ms | 0.30 → 0.43 ms |
| memcached | 1,321 → 523 MiB (−60%) | −92% | 1.09× | 0.095 → 0.087 ms | 0.135 → 0.159 ms |

## DNS: Unbound 1.17 resolver

The resolver fills its cache with 2M names from a local authoritative server. It is then queried at 2,000 queries/s with a Zipfian (skewed) mix.

| Metric | glibc | smash |
|---|---|---|
| RSS under load | 1,617 MiB | 833 MiB (−49%) |
| Queries answered | 1,989/s | 1,990/s |
| DNS p50 | 0.73 ms | 2.0 ms |
| DNS p99 | 0.88 ms | 5.2 ms |
| DNS p99.9 | 1.1 ms | 6.3 ms |

Unbound keeps querying entries soon after smash compresses them, so smash decompresses about 834K pages during the run. That costs resolver CPU (about 10× glibc's during the query phase) and shows up in the latency. If tail latency matters more than memory, try `SMASH_PROFILE=latency`, which waits 30 s before compressing.

## Developer tools and notebooks

| App | Hot RSS (glibc → smash) | Start-up | Typical request latency (p50 / p99) |
|---|---|---|---|
| clangd 15, indexing LLVM | 2,952 → 1,393 MiB (−53%) | index 53 → 121 s | completion 52 / 176 → 106 / 272 ms |
| rust-analyzer (glibc build) | 3,900 → 918 MiB (−76%) | 23 → 32 s to quiescence | hover 23 / 67 → 35 / 112 ms |
| Jupyter kernel (pandas/NumPy) | 3,732 → 1,591 MiB (−57%) | data-load cells 1.6–1.9× slower | small cells 5.2 / 5.7 → 8.3 / 18.2 ms |

Notes:
- **rust-analyzer** release binaries bundle jemalloc. smash still compresses jemalloc's memory on Linux 6.8+, but these numbers are for a build from source that uses glibc `malloc`.
- **Jupyter:** smash is preloaded into the kernel only.
- **clangd** peak RSS drops 43% (19.1 → 10.9 GiB). Definition requests stay under 3 ms at p99.

## Inside a memory-capped container, against zswap

[ZSWAP.md](ZSWAP.md) covers this: smash against Linux's zswap under a cgroup memory cap, and against zswap at equal memory.

## Estimates against real runs

`smash-estimate` and observe mode, compared with real smash runs, are in [agents/estimator.md](../agents/estimator.md).

## Reproducing

[DEVELOPING.md](DEVELOPING.md) has the benchmark harnesses and how to run the paper experiments.
