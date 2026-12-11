#include <cassert>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "lean_pool/canonicalizer.hpp"
#include "lean_pool/proof_dag.hpp"

using namespace lean_pool;

int main() {
    GoalCanonicalizer canon;

    // 1. Alpha-renaming of Lean hygiene identifiers + independent hyp sorting
    const std::vector<std::string> g1 = {
        "hb : Q\nha : P\nx✝¹ : Nat\n⊢ x✝¹ = x✝¹"
    };
    const std::vector<std::string> g2 = {
        "x✝² : Nat\nha : P\nhb : Q\n⊢ x✝² = x✝²"
    };
    const auto c1 = canon.canonicalize(g1);
    const std::string c1_str(c1.canonical_text);
    const auto c2 = canon.canonicalize(g2);
    const std::string c2_str(c2.canonical_text);

    assert(c1.hash == c2.hash);
    assert(c1_str == c2_str);
    assert(c1_str.find("_a0 : Nat") != std::string::npos);

    // 2. Dependent hypothesis ordering must be preserved (n : Nat before h : n > 0)
    const std::vector<std::string> g_dep = {
        "n : Nat\nh : n > 0\n⊢ n ≥ 1"
    };
    const auto cd = canon.canonicalize(g_dep);
    const auto pos_n = cd.canonical_text.find("n : Nat");
    const auto pos_h = cd.canonical_text.find("h : n > 0");
    assert(pos_n != std::string_view::npos);
    assert(pos_h != std::string_view::npos);
    assert(pos_n < pos_h);

    // 3. ProofDag deduplication & edge merging
    ProofDag dag;
    const auto root = dag.upsert_transition(
        NodeId::Invalid,
        "",
        {111, 222},
        "⊢ True",
        GlobalStateHandle::pack(static_cast<WorkerId>(0), 1, 0),
        50);
    assert(!root.was_duplicate);
    assert(root.node_id != NodeId::Invalid);

    const auto b1 = dag.upsert_transition(
        root.node_id,
        "intro h; simp",
        c1.hash,
        c1_str,
        GlobalStateHandle::pack(static_cast<WorkerId>(0), 1, 1),
        120);
    assert(!b1.was_duplicate);

    const auto b2 = dag.upsert_transition(
        root.node_id,
        "simp; intro h",
        c2.hash,
        c2_str,
        GlobalStateHandle::pack(static_cast<WorkerId>(1), 1, 1),
        90);
    assert(b2.was_duplicate);
    assert(b2.node_id == b1.node_id);
    assert(dag.node_count() == 2);
    assert(dag.edge_count() == 2);
    assert(dag.duplicate_pruned_count() == 1);

    const auto edges = dag.get_edges(root.node_id);
    assert(edges.size() == 2);

    // 4. 16-thread concurrent upsert stress
    constexpr int kThreads = 16;
    constexpr int kPerThread = 250;
    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < kPerThread; ++i) {
                const uint64_t key = static_cast<uint64_t>(i % 50); // high contention on 50 states
                dag.upsert_transition(
                    root.node_id,
                    "tactic_" + std::to_string(t),
                    StateHash128{key + 1000, key ^ 0xABCDEFULL},
                    "goal_" + std::to_string(key),
                    GlobalStateHandle::pack(static_cast<WorkerId>(t % 4), 1, static_cast<uint32_t>(i)),
                    10);
            }
        });
    }
    threads.clear();

    // 2 initial nodes + 50 unique concurrent states = 52
    assert(dag.node_count() == 52);
    // 2 initial edges + 16 * 250 = 4002
    assert(dag.edge_count() == 2 + kThreads * kPerThread);

    std::cout << "test_canonicalizer_dag passed!" << std::endl;
    return 0;
}
