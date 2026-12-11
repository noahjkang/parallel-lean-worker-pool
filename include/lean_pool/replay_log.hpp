#pragma once

#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "lean_pool/types.hpp"

namespace lean_pool {

struct ReplayStep {
    RequestKind kind;
    std::string payload;
};

struct ReplayChain {
    HeaderHash              header{};
    std::string             canonical_imports;
    std::vector<ReplayStep> steps; // chronological order: root cmd -> tactics...
};

/**
 * @brief Thread-safe parent-linked tree of commands & tactics that produced
 *        each GlobalStateHandle, enabling fast prefix replay after worker crash/eviction.
 */
class ReplayLog {
public:
    static constexpr uint32_t kInvalidNode = std::numeric_limits<uint32_t>::max();

    uint32_t record_root(
        GlobalStateHandle handle,
        HeaderHash header,
        std::string canonical_imports,
        std::string root_cmd);

    uint32_t record_tactic(
        GlobalStateHandle parent_handle,
        GlobalStateHandle child_handle,
        std::string tactic);

    void bind_handle(GlobalStateHandle handle, uint32_t replay_node_id);

    [[nodiscard]] std::optional<uint32_t> lookup_node(GlobalStateHandle handle) const;
    [[nodiscard]] std::optional<ReplayChain> build_chain(GlobalStateHandle handle) const;
    [[nodiscard]] std::optional<ReplayChain> build_chain_from_node(uint32_t node_id) const;

private:
    struct Node {
        uint32_t    parent{kInvalidNode};
        HeaderHash  header{};
        std::string canonical_imports;
        RequestKind kind{RequestKind::Command};
        std::string payload;
    };

    mutable std::mutex mu_;
    std::vector<Node> nodes_;
    std::unordered_map<uint64_t, uint32_t> handle_map_;
};

} // namespace lean_pool
