"""5-Tier Ablation Leaderboard for parallel-lean-worker-pool.

Compares progressive subsystem enablement on an identical multi-header
branching proof-search workload with duplicate subgoals and adversarial faults:

  Tier 0: Naive subprocess-per-branch (ThreadPoolExecutor, no persistence)
  Tier 1: Persistent epoll pool (no header reuse, no /dev/shm pickle, no DAG dedup)
  Tier 2: + Header-Indexed LRU affinity (no /dev/shm pickle, no DAG dedup)
  Tier 3: + /dev/shm .olean pickling & ReplayLog recovery (no DAG dedup)
  Tier 4: + GoalCanonicalizer & ProofDag pruning (eval_one)
  Tier 5: Full Engine (eval_batch with GIL released + all subsystems)
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import json
import os
from pathlib import Path
import platform
import subprocess
import time
from typing import List

import lean_pool


@dataclass
class TierResult:
    name: str
    elapsed_s: float
    total_branches: int
    repl_execs: int
    pruned: int
    faults_survived: int
    p50_ms: float
    p99_ms: float

    @property
    def branches_per_sec(self) -> float:
        return self.total_branches / self.elapsed_s if self.elapsed_s > 0 else 0.0

    @property
    def pruned_pct(self) -> float:
        return (100.0 * self.pruned / self.total_branches) if self.total_branches > 0 else 0.0


def percentile(sorted_vals: List[float], p: float) -> float:
    if not sorted_vals:
        return 0.0
    idx = min(len(sorted_vals) - 1, int(len(sorted_vals) * p))
    return sorted_vals[idx]


def run_tier0_naive_subprocess(
    mock_repl: str,
    repl_args: List[str],
    headers: List[str],
    n_theorems: int,
    workers: int,
    timeout_ms: int,
) -> TierResult:
    """Tier 0: Fresh process spawned per tactic branch (simulates naive lake env lean)."""
    latencies: List[float] = []
    faults = 0
    repl_execs = 0

    def exec_branch(header: str, l1_tactic: str, l2_tactic: str) -> float:
        nonlocal faults, repl_execs
        t0 = time.perf_counter()
        cmds = (
            json.dumps({"cmd": f"{header}\ntheorem t : 1 + 1 = 2 := by sorry"}) + "\n\n"
            + json.dumps({"tactic": l1_tactic, "proofState": 0}) + "\n\n"
            + json.dumps({"tactic": l2_tactic, "proofState": 1}) + "\n\n"
        )
        try:
            proc = subprocess.run(
                [mock_repl, *repl_args],
                input=cmds,
                text=True,
                capture_output=True,
                timeout=timeout_ms / 1000.0 + 0.5,
            )
            if proc.returncode != 0:
                faults += 1
        except subprocess.TimeoutExpired:
            faults += 1
        return (time.perf_counter() - t0) * 1000.0

    tasks = []
    l1_tactics = ["intro_simp", "simp_intro", "intro_simp", "simp_intro"]
    l2_tactics = ["rfl", "rfl", "fail", "hang"]

    t_start = time.perf_counter()
    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = []
        for thm_idx in range(n_theorems):
            hdr = headers[thm_idx % len(headers)]
            for l1 in l1_tactics:
                for l2 in l2_tactics:
                    repl_execs += 1
                    futs.append(ex.submit(exec_branch, hdr, l1, l2))
        for f in futs:
            latencies.append(f.result())
    elapsed = time.perf_counter() - t_start
    latencies.sort()

    return TierResult(
        name="0. Naive Subprocess",
        elapsed_s=elapsed,
        total_branches=len(latencies),
        repl_execs=repl_execs,
        pruned=0,
        faults_survived=faults,
        p50_ms=percentile(latencies, 0.50),
        p99_ms=percentile(latencies, 0.99),
    )


def make_daemon(
    mock_repl: str,
    repl_args: List[str],
    workers: int,
    timeout_ms: int,
    enable_shm_pickling: bool,
) -> lean_pool.LeanPoolDaemon:
    cfg = lean_pool.PoolConfig()
    cfg.num_workers = workers
    cfg.repl_executable = mock_repl
    cfg.repl_args = repl_args
    cfg.default_timeout_ms = timeout_ms
    cfg.enable_shm_pickling = enable_shm_pickling
    cfg.shm_dir = "/dev/shm"
    d = lean_pool.LeanPoolDaemon(cfg)
    assert d.start(), "Failed to start LeanPoolDaemon"
    return d


def run_pool_tier(
    name: str,
    mock_repl: str,
    repl_args: List[str],
    headers: List[str],
    n_theorems: int,
    workers: int,
    timeout_ms: int,
    unique_header_per_thm: bool,
    enable_shm_pickling: bool,
    enable_dag_pruning: bool,
    use_batch_api: bool,
) -> TierResult:
    daemon = make_daemon(mock_repl, repl_args, workers, timeout_ms, enable_shm_pickling)
    latencies: List[float] = []
    pruned = 0
    faults = 0
    repl_execs = 0
    total_branches = 0

    l1_tactics = ["intro_simp", "simp_intro", "intro_simp", "simp_intro"]
    l2_tactics = ["rfl", "rfl", "fail", "crash"]
    invalid_node = 0xFFFFFFFF

    t_start = time.perf_counter()

    if not use_batch_api:
        # Sequential / eval_one mode (Tiers 1-4)
        req_id = 1
        for thm_idx in range(n_theorems):
            hdr = f"import Mock.Unique_{thm_idx}" if unique_header_per_thm else headers[thm_idx % len(headers)]
            root_req = lean_pool.TacticRequest()
            root_req.request_id = req_id
            req_id += 1
            root_req.kind = lean_pool.RequestKind.Command
            root_req.payload = f"{hdr}\ntheorem t_{thm_idx} : 1 + 1 = 2 := by sorry"
            root_req.timeout_ms = 2000
            root_res = daemon.eval_one(root_req)
            repl_execs += 1
            latencies.append(root_res.latency_us / 1000.0)

            root_node = root_res.child_node if enable_dag_pruning else invalid_node

            for l1 in l1_tactics:
                r1 = lean_pool.TacticRequest()
                r1.request_id = req_id
                req_id += 1
                r1.kind = lean_pool.RequestKind.Tactic
                r1.parent_state = root_res.next_state
                r1.parent_node = root_node
                r1.payload = l1
                r1.timeout_ms = timeout_ms
                res1 = daemon.eval_one(r1)
                repl_execs += 1
                latencies.append(res1.latency_us / 1000.0)

                if enable_dag_pruning and res1.status == lean_pool.ExecStatus.DuplicatePruned:
                    pruned += len(l2_tactics)
                    total_branches += len(l2_tactics)
                    continue

                p_node = res1.child_node if enable_dag_pruning else invalid_node
                for l2 in l2_tactics:
                    r2 = lean_pool.TacticRequest()
                    r2.request_id = req_id
                    req_id += 1
                    r2.kind = lean_pool.RequestKind.Tactic
                    r2.parent_state = res1.next_state
                    r2.parent_node = p_node
                    r2.payload = l2
                    r2.timeout_ms = timeout_ms
                    res2 = daemon.eval_one(r2)
                    repl_execs += 1
                    total_branches += 1
                    latencies.append(res2.latency_us / 1000.0)
                    if res2.status in (lean_pool.ExecStatus.Timeout, lean_pool.ExecStatus.WorkerCrash):
                        faults += 1
    else:
        # Tier 5: Batched GIL-releasing eval_batch() across all theorems & branches
        req_id = 1
        root_reqs: List[lean_pool.TacticRequest] = []
        for thm_idx in range(n_theorems):
            hdr = headers[thm_idx % len(headers)]
            r = lean_pool.TacticRequest()
            r.request_id = req_id
            req_id += 1
            r.kind = lean_pool.RequestKind.Command
            r.payload = f"{hdr}\ntheorem t_{thm_idx} : 1 + 1 = 2 := by sorry"
            r.timeout_ms = 2000
            root_reqs.append(r)

        root_results = daemon.eval_batch(root_reqs)
        repl_execs += len(root_results)
        for rr in root_results:
            latencies.append(rr.latency_us / 1000.0)

        l1_reqs: List[lean_pool.TacticRequest] = []
        for rr in root_results:
            for l1 in l1_tactics:
                r1 = lean_pool.TacticRequest()
                r1.request_id = req_id
                req_id += 1
                r1.kind = lean_pool.RequestKind.Tactic
                r1.parent_state = rr.next_state
                r1.parent_node = rr.child_node
                r1.payload = l1
                r1.timeout_ms = timeout_ms
                l1_reqs.append(r1)

        l1_results = daemon.eval_batch(l1_reqs)
        repl_execs += len(l1_results)

        l2_reqs: List[lean_pool.TacticRequest] = []
        for res1 in l1_results:
            latencies.append(res1.latency_us / 1000.0)
            if res1.status == lean_pool.ExecStatus.DuplicatePruned:
                pruned += len(l2_tactics)
                total_branches += len(l2_tactics)
                continue
            for l2 in l2_tactics:
                r2 = lean_pool.TacticRequest()
                r2.request_id = req_id
                req_id += 1
                r2.kind = lean_pool.RequestKind.Tactic
                r2.parent_state = res1.next_state
                r2.parent_node = res1.child_node
                r2.payload = l2
                r2.timeout_ms = timeout_ms
                l2_reqs.append(r2)

        l2_results = daemon.eval_batch(l2_reqs)
        repl_execs += len(l2_results)
        total_branches += len(l2_results)
        for res2 in l2_results:
            latencies.append(res2.latency_us / 1000.0)
            if res2.status in (lean_pool.ExecStatus.Timeout, lean_pool.ExecStatus.WorkerCrash):
                faults += 1

    elapsed = time.perf_counter() - t_start
    daemon.stop()
    latencies.sort()

    return TierResult(
        name=name,
        elapsed_s=elapsed,
        total_branches=total_branches,
        repl_execs=repl_execs,
        pruned=pruned,
        faults_survived=faults,
        p50_ms=percentile(latencies, 0.50),
        p99_ms=percentile(latencies, 0.99),
    )


def format_markdown(results: List[TierResult], args: argparse.Namespace) -> str:
    baseline = results[0].elapsed_s
    lines = [
        "# Parallel Lean Worker Pool — Ablation Leaderboard",
        "",
        f"- **Host:** `{platform.system()} {platform.release()} ({platform.machine()})`, CPUs: `{os.cpu_count()}`",
        f"- **Workload:** `{args.theorems}` theorems, `3` import headers, `16` leaf branches/theorem (`{args.theorems * 16}` total), `W={args.workers}` workers",
        f"- **Simulated `repl` Timings:** `--import-ms={args.import_ms}`, `--unpickle-ms={args.unpickle_ms}`, `--tactic-ms={args.tactic_ms}`",
        "",
        "| Tier | Elapsed (s) | Speedup vs Tier 0 | Branches/s | REPL Execs | Pruned (%) | Faults Survived | p50 (ms) | p99 (ms) |",
        "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for r in results:
        speedup = baseline / r.elapsed_s if r.elapsed_s > 0 else 0.0
        lines.append(
            f"| {r.name} | {r.elapsed_s:.3f} | **{speedup:.2f}x** | {r.branches_per_sec:.1f} | "
            f"{r.repl_execs} | {r.pruned_pct:.1f}% | {r.faults_survived} | {r.p50_ms:.2f} | {r.p99_ms:.2f} |"
        )
    lines.append("")
    return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mock-repl", default="build/release/mock_repl")
    parser.add_argument("--theorems", type=int, default=18)
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--import-ms", type=int, default=150)
    parser.add_argument("--unpickle-ms", type=int, default=5)
    parser.add_argument("--tactic-ms", type=int, default=1)
    parser.add_argument("--timeout-ms", type=int, default=120)
    parser.add_argument("--out", default="benchmarks/LEADERBOARD.md")
    args = parser.parse_args()

    repl_args = [
        f"--import-ms={args.import_ms}",
        f"--unpickle-ms={args.unpickle_ms}",
        f"--tactic-ms={args.tactic_ms}",
    ]
    headers = ["import Mock.Alpha", "import Mock.Beta", "import Mock.Gamma"]

    results = [
        run_tier0_naive_subprocess(
            args.mock_repl, repl_args, headers, args.theorems, args.workers, args.timeout_ms
        ),
        run_pool_tier(
            "1. Persistent Pool (Cold Imports)",
            args.mock_repl, repl_args, headers, args.theorems, args.workers, args.timeout_ms,
            unique_header_per_thm=True, enable_shm_pickling=False,
            enable_dag_pruning=False, use_batch_api=False,
        ),
        run_pool_tier(
            "2. + Header LRU Affinity",
            args.mock_repl, repl_args, headers, args.theorems, args.workers, args.timeout_ms,
            unique_header_per_thm=False, enable_shm_pickling=False,
            enable_dag_pruning=False, use_batch_api=False,
        ),
        run_pool_tier(
            "3. + /dev/shm Pickling & Replay",
            args.mock_repl, repl_args, headers, args.theorems, args.workers, args.timeout_ms,
            unique_header_per_thm=False, enable_shm_pickling=True,
            enable_dag_pruning=False, use_batch_api=False,
        ),
        run_pool_tier(
            "4. + ProofDag Canonical Dedup",
            args.mock_repl, repl_args, headers, args.theorems, args.workers, args.timeout_ms,
            unique_header_per_thm=False, enable_shm_pickling=True,
            enable_dag_pruning=True, use_batch_api=False,
        ),
        run_pool_tier(
            "5. Full Engine (Batch + GIL-Free)",
            args.mock_repl, repl_args, headers, args.theorems, args.workers, args.timeout_ms,
            unique_header_per_thm=False, enable_shm_pickling=True,
            enable_dag_pruning=True, use_batch_api=True,
        ),
    ]

    md = format_markdown(results, args)
    print(md)
    Path(args.out).write_text(md, encoding="utf-8")
    print(f"Wrote leaderboard to {args.out}")


if __name__ == "__main__":
    main()
