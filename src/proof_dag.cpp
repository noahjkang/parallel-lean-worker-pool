#include "lean_pool/proof_dag.hpp"

#include <cstring>
#include <new>

namespace lean_pool {

ProofDag::ProofDag(size_t arena_bytes_per_shard) {
    for (auto& shard : shards_) {
        shard.arena = std::make_unique<std::pmr::monotonic_buffer_resource>(arena_bytes_per_shard);
    }
}

ProofDag::~ProofDag() {
    const uint64_t n = node_count_.load(std::memory_order_relaxed);
    const size_t num_slabs = static_cast<size_t>((n + kSlabSize - 1) / kSlabSize);
    for (size_t s = 0; s < num_slabs && s < kMaxSlabs; ++s) {
        DagNode* slab = slabs_[s].load(std::memory_order_relaxed);
        delete[] slab;
    }
}

std::string_view ProofDag::arena_copy_sv(
    std::pmr::monotonic_buffer_resource& arena,
    std::string_view sv) {
    if (sv.empty()) {
        return {};
    }
    char* mem = static_cast<char*>(arena.allocate(sv.size(), alignof(char)));
    std::memcpy(mem, sv.data(), sv.size());
    return {mem, sv.size()};
}

NodeId ProofDag::allocate_node(
    StateHash128 hash,
    GlobalStateHandle handle,
    std::string_view arena_goals) {
    std::lock_guard lk(slab_mu_);
    const uint64_t idx = node_count_.load(std::memory_order_relaxed);
    const size_t slab_idx = static_cast<size_t>(idx / kSlabSize);
    const size_t offset = static_cast<size_t>(idx % kSlabSize);

    if (slab_idx >= kMaxSlabs) {
        return NodeId::Invalid;
    }

    DagNode* slab = slabs_[slab_idx].load(std::memory_order_relaxed);
    if (!slab) {
        slab = new DagNode[kSlabSize];
        slabs_[slab_idx].store(slab, std::memory_order_release);
    }

    const auto id = static_cast<NodeId>(static_cast<uint32_t>(idx));
    DagNode& node = slab[offset];
    node.id = id;
    node.hash = hash;
    node.representative_handle = handle;
    node.canonical_goals = arena_goals;
    node.visit_count.store(1, std::memory_order_relaxed);
    node.out_edges.store(nullptr, std::memory_order_relaxed);

    node_count_.store(idx + 1, std::memory_order_release);
    return id;
}

DagNode* ProofDag::get_node_mut(NodeId id) noexcept {
    if (id == NodeId::Invalid) return nullptr;
    const uint64_t idx = static_cast<uint64_t>(static_cast<uint32_t>(id));
    if (idx >= node_count_.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const size_t slab_idx = static_cast<size_t>(idx / kSlabSize);
    const size_t offset = static_cast<size_t>(idx % kSlabSize);
    DagNode* slab = slabs_[slab_idx].load(std::memory_order_acquire);
    return slab ? &slab[offset] : nullptr;
}

const DagNode* ProofDag::get_node(NodeId id) const noexcept {
    if (id == NodeId::Invalid) return nullptr;
    const uint64_t idx = static_cast<uint64_t>(static_cast<uint32_t>(id));
    if (idx >= node_count_.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const size_t slab_idx = static_cast<size_t>(idx / kSlabSize);
    const size_t offset = static_cast<size_t>(idx % kSlabSize);
    DagNode* slab = slabs_[slab_idx].load(std::memory_order_acquire);
    return slab ? &slab[offset] : nullptr;
}

ProofDag::InsertResult ProofDag::upsert_transition(
    NodeId            parent_id,
    std::string_view  tactic,
    StateHash128      child_hash,
    std::string_view  canonical_goals,
    GlobalStateHandle handle,
    uint64_t          latency_us) {
    const size_t shard_idx = static_cast<size_t>(child_hash.low) & (kNumShards - 1);
    auto& shard = shards_[shard_idx];

    InsertResult res;
    DagNode::EdgeNode* new_edge = nullptr;

    {
        std::lock_guard lk(shard.mutex);
        auto it = shard.index.find(child_hash);
        if (it != shard.index.end()) {
            res.node_id = it->second;
            res.was_duplicate = true;
            duplicate_count_.fetch_add(1, std::memory_order_relaxed);
            if (DagNode* existing = get_node_mut(res.node_id)) {
                existing->visit_count.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            const auto arena_goals = arena_copy_sv(*shard.arena, canonical_goals);
            res.node_id = allocate_node(child_hash, handle, arena_goals);
            res.was_duplicate = false;
            if (res.node_id != NodeId::Invalid) {
                shard.index.emplace(child_hash, res.node_id);
            }
        }

        if (parent_id != NodeId::Invalid && res.node_id != NodeId::Invalid) {
            const auto arena_tactic = arena_copy_sv(*shard.arena, tactic);
            void* mem = shard.arena->allocate(sizeof(DagNode::EdgeNode), alignof(DagNode::EdgeNode));
            new_edge = new (mem) DagNode::EdgeNode{
                DagEdge{res.node_id, latency_us, arena_tactic},
                nullptr
            };
        }
    }

    // Lock-free CAS push onto parent's outgoing edge list
    if (new_edge) {
        if (DagNode* parent = get_node_mut(parent_id)) {
            DagNode::EdgeNode* head = parent->out_edges.load(std::memory_order_relaxed);
            do {
                new_edge->next = head;
            } while (!parent->out_edges.compare_exchange_weak(
                head, new_edge,
                std::memory_order_release,
                std::memory_order_relaxed));
            edge_count_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    return res;
}

std::vector<DagEdge> ProofDag::get_edges(NodeId id) const {
    std::vector<DagEdge> out;
    const DagNode* node = get_node(id);
    if (!node) return out;
    for (DagNode::EdgeNode* e = node->out_edges.load(std::memory_order_acquire);
         e != nullptr;
         e = e->next) {
        out.push_back(e->edge);
    }
    return out;
}

} // namespace lean_pool
