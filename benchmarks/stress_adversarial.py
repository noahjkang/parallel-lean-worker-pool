"""Adversarial 10,000-branch stress test via UDS or nanobind lean_pool."""

import json
import socket
import sys
import time


def run_uds_stress(sock_path: str, total_branches: int = 10000) -> None:
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(sock_path)
    f = sock.makefile("rw", encoding="utf-8")

    # Initialize root theorem
    f.write(json.dumps({"id": 0, "kind": "cmd", "payload": "theorem t : 1 + 1 = 2 := by sorry"}) + "\n")
    f.flush()
    root = json.loads(f.readline())
    root_state = root["next_state"]
    root_node = root["child_node"]

    counts = {}
    latencies = []
    t0 = time.perf_counter()

    for i in range(1, total_branches + 1):
        mod = i % 20
        if mod == 0:
            tactic, timeout_ms = "hang", 50
        elif mod == 19:
            tactic, timeout_ms = "crash", 500
        elif mod == 18:
            tactic, timeout_ms = "fail", 500
        else:
            tactic, timeout_ms = "rfl", 500

        req = {
            "id": i,
            "kind": "tactic",
            "parent_state": root_state,
            "parent_node": root_node,
            "payload": tactic,
            "timeout_ms": timeout_ms,
        }
        f.write(json.dumps(req) + "\n")
        f.flush()
        resp = json.loads(f.readline())
        st = resp["status"]
        counts[st] = counts.get(st, 0) + 1
        latencies.append(resp["latency_us"])

    elapsed = time.perf_counter() - t0
    latencies.sort()
    p50 = latencies[len(latencies) // 2]
    p99 = latencies[int(len(latencies) * 0.99)]

    f.write(json.dumps({"kind": "stats"}) + "\n")
    f.flush()
    stats = json.loads(f.readline())

    print(f"Completed {total_branches} branches in {elapsed:.2f}s ({total_branches / elapsed:.1f} branches/sec)")
    print(f"Latency p50={p50}us, p99={p99}us")
    print(f"Status distribution: {counts}")
    print(f"DAG stats: {stats}")
    f.close()
    sock.close()


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: python3 stress_adversarial.py <uds_socket_path> [num_branches]")
        sys.exit(1)
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 10000
    run_uds_stress(sys.argv[1], n)
