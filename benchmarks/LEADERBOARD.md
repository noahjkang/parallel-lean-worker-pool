# Parallel Lean Worker Pool — Ablation Leaderboard

- **Host:** `Linux 6.6.87.2-microsoft-standard-WSL2 (aarch64)`, CPUs: `10`
- **Workload:** `18` theorems, `3` import headers, `16` leaf branches/theorem (`288` total), `W=4` workers
- **Simulated `repl` Timings:** `--import-ms=150`, `--unpickle-ms=5`, `--tactic-ms=1`

| Tier | Elapsed (s) | Speedup vs Tier 0 | Branches/s | REPL Execs | Pruned (%) | Faults Survived | p50 (ms) | p99 (ms) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0. Naive Subprocess | 20.489 | **1.00x** | 14.1 | 288 | 0.0% | 72 | 165.31 | 644.65 |
| 1. Persistent Pool (Cold Imports) | 10.440 | **1.96x** | 27.6 | 378 | 0.0% | 72 | 1.53 | 12.21 |
| 2. + Header LRU Affinity | 10.379 | **1.97x** | 27.7 | 378 | 0.0% | 72 | 1.48 | 11.57 |
| 3. + /dev/shm Pickling & Replay | 1.625 | **12.60x** | 177.2 | 378 | 0.0% | 72 | 1.43 | 2.32 |
| 4. + ProofDag Canonical Dedup | 0.633 | **32.37x** | 455.0 | 94 | 98.6% | 1 | 1.45 | 2.02 |
| 5. Full Engine (Batch + GIL-Free) | 0.213 | **96.28x** | 1353.3 | 94 | 98.6% | 1 | 1.72 | 2.50 |
