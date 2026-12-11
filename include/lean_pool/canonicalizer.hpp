#pragma once

#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lean_pool/types.hpp"

namespace lean_pool {

/**
 * @brief Canonicalizes Lean 4 goal strings via dependency-aware hypothesis
 *        sorting and deterministic alpha-renaming of auto-generated hygiene
 *        identifiers, then hashes the canonical form with XXH3-128.
 */
class GoalCanonicalizer {
public:
    struct CanonicalOutput {
        StateHash128     hash;
        std::string_view canonical_text; // valid until next canonicalize() call
    };

    CanonicalOutput canonicalize(std::span<const std::string> raw_goals);
    CanonicalOutput canonicalize(std::span<const std::string_view> raw_goals);

    [[nodiscard]] static bool is_hygiene_ident(std::string_view ident) noexcept;

private:
    struct Hypothesis {
        std::string_view name;
        std::string_view type;
        uint32_t         orig_idx{0};
    };

    void canonicalize_single_goal(std::string_view goal, std::string& out);
    void alpha_rename_pass(
        std::string_view input,
        std::unordered_map<std::string_view, std::string>& rename_map,
        uint32_t& next_alpha_id,
        std::string& out);

    std::string scratch_;
    std::string sorted_buf_;
    std::vector<Hypothesis> hyps_;
};

} // namespace lean_pool
