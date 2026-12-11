#include "lean_pool/replay_log.hpp"

#include <algorithm>

namespace lean_pool {

uint32_t ReplayLog::record_root(
    GlobalStateHandle handle,
    HeaderHash header,
    std::string canonical_imports,
    std::string root_cmd) {
    std::lock_guard lk(mu_);
    const auto id = static_cast<uint32_t>(nodes_.size());
    nodes_.push_back(Node{
        kInvalidNode,
        header,
        std::move(canonical_imports),
        RequestKind::Command,
        std::move(root_cmd)
    });
    if (handle.is_valid()) {
        handle_map_[handle.raw] = id;
    }
    return id;
}

uint32_t ReplayLog::record_tactic(
    GlobalStateHandle parent_handle,
    GlobalStateHandle child_handle,
    std::string tactic) {
    std::lock_guard lk(mu_);
    uint32_t parent_id = kInvalidNode;
    if (auto it = handle_map_.find(parent_handle.raw); it != handle_map_.end()) {
        parent_id = it->second;
    }

    const auto id = static_cast<uint32_t>(nodes_.size());
    nodes_.push_back(Node{
        parent_id,
        HeaderHash{0},
        {},
        RequestKind::Tactic,
        std::move(tactic)
    });
    if (child_handle.is_valid()) {
        handle_map_[child_handle.raw] = id;
    }
    return id;
}

void ReplayLog::bind_handle(GlobalStateHandle handle, uint32_t replay_node_id) {
    if (!handle.is_valid() || replay_node_id == kInvalidNode) {
        return;
    }
    std::lock_guard lk(mu_);
    handle_map_[handle.raw] = replay_node_id;
}

std::optional<uint32_t> ReplayLog::lookup_node(GlobalStateHandle handle) const {
    std::lock_guard lk(mu_);
    if (auto it = handle_map_.find(handle.raw); it != handle_map_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::optional<ReplayChain> ReplayLog::build_chain(GlobalStateHandle handle) const {
    std::lock_guard lk(mu_);
    auto it = handle_map_.find(handle.raw);
    if (it == handle_map_.end()) {
        return std::nullopt;
    }
    uint32_t cur = it->second;
    ReplayChain chain;
    while (cur != kInvalidNode && cur < nodes_.size()) {
        const auto& n = nodes_[cur];
        if (n.parent == kInvalidNode) {
            chain.header = n.header;
            chain.canonical_imports = n.canonical_imports;
        }
        chain.steps.push_back(ReplayStep{n.kind, n.payload});
        cur = n.parent;
    }
    std::reverse(chain.steps.begin(), chain.steps.end());
    return chain;
}

std::optional<ReplayChain> ReplayLog::build_chain_from_node(uint32_t node_id) const {
    std::lock_guard lk(mu_);
    if (node_id == kInvalidNode || node_id >= nodes_.size()) {
        return std::nullopt;
    }
    uint32_t cur = node_id;
    ReplayChain chain;
    while (cur != kInvalidNode && cur < nodes_.size()) {
        const auto& n = nodes_[cur];
        if (n.parent == kInvalidNode) {
            chain.header = n.header;
            chain.canonical_imports = n.canonical_imports;
        }
        chain.steps.push_back(ReplayStep{n.kind, n.payload});
        cur = n.parent;
    }
    std::reverse(chain.steps.begin(), chain.steps.end());
    return chain;
}

} // namespace lean_pool
