#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "lean_pool/canonicalizer.hpp"
#include "lean_pool/proof_dag.hpp"

using namespace lean_pool;

int main() {
    // 1. Canonicalizer + XXH3-128 microbenchmark
    {
        GoalCanonicalizer canon;
        const std::vector<std::string> sample_goal = {
            "n : Nat\n"
            "x✝¹ : Nat\n"
            "inst✝² : Add Nat\n"
            "h_1 : n > 0\n"
            "ha : n + x✝¹ = x✝¹ + n\n"
            "hb : True\n"
            "⊢ n + 0 = n"
        };

        constexpr int kIters = 100000;
        const auto t0 = std::chrono::steady_clock::now();
        uint64_t sink = 0;
        for (int i = 0; i < kIters; ++i) {
            const auto out = canon.canonicalize(sample_goal);
            sink ^= out.hash.low;
        }
        const auto dt_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - t0).count();
        const double ns_per_goal = static_cast<double>(dt_ns) / kIters;
        const double goals_per_sec = 1e9 / ns_per_goal;
        std::cout << "[Canonicalizer] " << ns_per_goal << " ns/goal ("
                  << static_cast<uint64_t>(goals_per_sec) << " goals/sec), sink=" << sink << "\n";
    }

    // 2. 8-thread ProofDag insertion microbenchmark
    {
        ProofDag dag;
        const auto root = dag.upsert_transition(
            NodeId::Invalid, "", {1, 2}, "⊢ True", GlobalStateHandle::invalid(), 0);

        constexpr int kThreads = 8;
        constexpr int kOpsPerThread = 25000;
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<std::jthread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                for (int i = 0; i < kOpsPerThread; ++i) {
                    const uint64_t id = static_cast<uint64_t>(t) * kOpsPerThread + i;
                    dag.upsert_transition(
                        root.node_id,
                        "simp",
                        StateHash128{id % 50000, id ^ 0x9E3779B97F4A7C15ULL},
                        "n : Nat\n⊢ n = n",
                        GlobalStateHandle::pack(static_cast<WorkerId>(t), 1, static_cast<uint32_t>(i)),
                        25);
                }
            });
        }
        threads.clear();

        const auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        const double ops_per_sec = (kThreads * kOpsPerThread * 1000.0) / std::max<int64_t>(1, dt_ms);
        std::cout << "[ProofDag 8-thread] " << static_cast<uint64_t>(ops_per_sec)
                  << " ops/sec (" << dt_ms << " ms), nodes=" << dag.node_count()
                  << ", edges=" << dag.edge_count()
                  << ", pruned=" << dag.duplicate_pruned_count() << "\n";
    }

    return 0;
}
