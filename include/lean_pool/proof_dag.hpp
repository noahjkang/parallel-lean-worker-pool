#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lean_pool/types.hpp"

namespace lean_pool {

struct StateHash128Hasher {
    size_t operator()(const StateHash128& h) const noexcept {
        return static_cast<size_t>(h.low ^ (h.high * 0x9e3779b97f4a7c15ULL));
    }
};

struct DagEdge {
    NodeId           child{NodeId::Invalid};
    uint64_t         latency_us{0};
    std::string_view tactic;
};

struct DagNode {
    struct EdgeNode {
        DagEdge   edge;
        EdgeNode* next{nullptr};
    };

    NodeId                   id{NodeId::Invalid};
    StateHash128             hash{};
    GlobalStateHandle        representative_handle{GlobalStateHandle::invalid()};
    std::string_view         canonical_goals;
    std::atomic<uint32_t>    visit_count{1};
    std::atomic<EdgeNode*>   out_edges{nullptr};
};

/**
 * @brief Thread-safe, sharded, arena-allocated Proof-State DAG.
 *        NodeId -> DagNode* lookups are lock-free O(1) via SegmentedNodeTable.
 */
class ProofDag {
public:
    explicit ProofDag(size_t arena_bytes_per_shard = 4 * 1024 * 1024);
    ~ProofDag();

    ProofDag(const ProofDag&) = delete;
    ProofDag& operator=(const ProofDag&) = delete;

    struct InsertResult {
        NodeId node_id{NodeId::Invalid};
        bool   was_duplicate{false};
    };

    InsertResult upsert_transition(
        NodeId            parent_id,
        std::string_view  tactic,
        StateHash128      child_hash,
        std::string_view  canonical_goals,
        GlobalStateHandle handle,
        uint64_t          latency_us);

    [[nodiscard]] const DagNode* get_node(NodeId id) const noexcept;
    [[nodiscard]] std::vector<DagEdge> get_edges(NodeId id) const;

    [[nodiscard]] uint64_t node_count() const noexcept {
        return node_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t edge_count() const noexcept {
        return edge_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t duplicate_pruned_count() const noexcept {
        return duplicate_count_.load(std::memory_order_acquire);
    }

private:
    static constexpr size_t kNumShards = 64;
    static constexpr size_t kSlabSize = 4096;
    static constexpr size_t kMaxSlabs = 4096; // up to ~16.7M nodes

    struct alignas(64) Shard {
        std::mutex mutex;
        std::unique_ptr<std::pmr::monotonic_buffer_resource> arena;
        std::unordered_map<StateHash128, NodeId, StateHash128Hasher> index;
    };

    NodeId allocate_node(
        StateHash128 hash,
        GlobalStateHandle handle,
        std::string_view arena_goals);

    DagNode* get_node_mut(NodeId id) noexcept;
    static std::string_view arena_copy_sv(std::pmr::monotonic_buffer_resource& arena, std::string_view sv);

    std::array<Shard, kNumShards> shards_;

    std::mutex slab_mu_;
    std::array<std::atomic<DagNode*>, kMaxSlabs> slabs_{};
    std::atomic<uint64_t> node_count_{0};
    std::atomic<uint64_t> edge_count_{0};
    std::atomic<uint64_t> duplicate_count_{0};
};

} // namespace lean_pool
