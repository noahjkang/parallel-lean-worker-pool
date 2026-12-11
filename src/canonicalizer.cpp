#include "lean_pool/canonicalizer.hpp"

#include <algorithm>
#include <cctype>
#include <queue>
#include <xxhash.h>

namespace lean_pool {

namespace {

constexpr std::string_view kTurnstile = "\n⊢ ";
constexpr std::string_view kTurnstileLead = "⊢ ";
constexpr std::string_view kDaggerUtf8 = "\xE2\x9C\x9D"; // ✝

bool is_ident_start(unsigned char c) noexcept {
    return std::isalpha(c) || c == '_' || c >= 0x80;
}

bool is_ident_char(unsigned char c) noexcept {
    return std::isalnum(c) || c == '_' || c == '\'' || c == '.' || c >= 0x80;
}

std::string_view trim_ws(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool contains_ident(std::string_view haystack, std::string_view ident) noexcept {
    if (ident.empty() || haystack.size() < ident.size()) return false;
    size_t pos = 0;
    while ((pos = haystack.find(ident, pos)) != std::string_view::npos) {
        const bool left_ok = (pos == 0) || !is_ident_char(static_cast<unsigned char>(haystack[pos - 1]));
        const size_t end = pos + ident.size();
        const bool right_ok = (end == haystack.size()) || !is_ident_char(static_cast<unsigned char>(haystack[end]));
        if (left_ok && right_ok) {
            return true;
        }
        pos += ident.size();
    }
    return false;
}

} // namespace

bool GoalCanonicalizer::is_hygiene_ident(std::string_view ident) noexcept {
    if (ident.empty()) return false;
    if (ident.find(kDaggerUtf8) != std::string_view::npos) {
        return true;
    }
    if (ident.starts_with("_uniq.")) {
        return true;
    }
    // Match auto-generated suffixes like h_1, inst_2, x_3
    const size_t us = ident.rfind('_');
    if (us != std::string_view::npos && us + 1 < ident.size()) {
        bool all_digits = true;
        for (size_t i = us + 1; i < ident.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(ident[i]))) {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            return true;
        }
    }
    return false;
}

void GoalCanonicalizer::alpha_rename_pass(
    std::string_view input,
    std::unordered_map<std::string_view, std::string>& rename_map,
    uint32_t& next_alpha_id,
    std::string& out) {
    size_t i = 0;
    while (i < input.size()) {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        if (is_ident_start(c)) {
            size_t j = i + 1;
            while (j < input.size() && is_ident_char(static_cast<unsigned char>(input[j]))) {
                ++j;
            }
            const std::string_view ident = input.substr(i, j - i);
            if (is_hygiene_ident(ident)) {
                auto [it, inserted] = rename_map.try_emplace(ident);
                if (inserted) {
                    it->second = "_a" + std::to_string(next_alpha_id++);
                }
                out.append(it->second);
            } else {
                out.append(ident);
            }
            i = j;
        } else {
            out.push_back(static_cast<char>(c));
            ++i;
        }
    }
}

void GoalCanonicalizer::canonicalize_single_goal(std::string_view goal, std::string& out) {
    hyps_.clear();

    std::string_view ctx_part;
    std::string_view target_part;
    const size_t ts_pos = goal.find(kTurnstile);
    if (ts_pos != std::string_view::npos) {
        ctx_part = goal.substr(0, ts_pos);
        target_part = trim_ws(goal.substr(ts_pos + 1));
    } else if (goal.starts_with(kTurnstileLead)) {
        target_part = trim_ws(goal);
    } else {
        target_part = trim_ws(goal);
    }

    // Parse hypotheses (lines of `name : type`)
    size_t pos = 0;
    uint32_t idx = 0;
    while (pos < ctx_part.size()) {
        const size_t eol = ctx_part.find('\n', pos);
        const std::string_view line = trim_ws(
            (eol == std::string_view::npos) ? ctx_part.substr(pos) : ctx_part.substr(pos, eol - pos));
        pos = (eol == std::string_view::npos) ? ctx_part.size() : eol + 1;
        if (line.empty()) continue;

        const size_t colon = line.find(" : ");
        if (colon != std::string_view::npos) {
            hyps_.push_back(Hypothesis{
                trim_ws(line.substr(0, colon)),
                trim_ws(line.substr(colon + 3)),
                idx++
            });
        } else {
            hyps_.push_back(Hypothesis{{}, line, idx++});
        }
    }

    // Dependency-aware topological + lexicographic sort (Kahn's algorithm)
    const size_t n = hyps_.size();
    sorted_buf_.clear();
    if (n > 0) {
        std::vector<std::vector<uint32_t>> adj(n);
        std::vector<uint32_t> indeg(n, 0);
        for (size_t i = 0; i < n; ++i) {
            if (hyps_[i].name.empty()) continue;
            for (size_t j = i + 1; j < n; ++j) {
                if (contains_ident(hyps_[j].type, hyps_[i].name)) {
                    adj[i].push_back(static_cast<uint32_t>(j));
                    ++indeg[j];
                }
            }
        }

        auto cmp = [this](uint32_t a, uint32_t b) {
            if (hyps_[a].type != hyps_[b].type) {
                return hyps_[a].type > hyps_[b].type; // min-heap by type
            }
            return hyps_[a].orig_idx > hyps_[b].orig_idx;
        };
        std::priority_queue<uint32_t, std::vector<uint32_t>, decltype(cmp)> pq(cmp);
        for (uint32_t i = 0; i < n; ++i) {
            if (indeg[i] == 0) pq.push(i);
        }

        while (!pq.empty()) {
            const uint32_t u = pq.top();
            pq.pop();
            if (!hyps_[u].name.empty()) {
                sorted_buf_.append(hyps_[u].name);
                sorted_buf_.append(" : ");
            }
            sorted_buf_.append(hyps_[u].type);
            sorted_buf_.push_back('\n');

            for (uint32_t v : adj[u]) {
                if (--indeg[v] == 0) {
                    pq.push(v);
                }
            }
        }
    }
    sorted_buf_.append(target_part);

    std::unordered_map<std::string_view, std::string> rename_map;
    uint32_t next_alpha_id = 0;
    alpha_rename_pass(sorted_buf_, rename_map, next_alpha_id, out);
}

GoalCanonicalizer::CanonicalOutput GoalCanonicalizer::canonicalize(
    std::span<const std::string> raw_goals) {
    scratch_.clear();
    for (size_t i = 0; i < raw_goals.size(); ++i) {
        if (i > 0) scratch_.append("\n---\n");
        canonicalize_single_goal(raw_goals[i], scratch_);
    }
    const XXH128_hash_t h = XXH3_128bits(scratch_.data(), scratch_.size());
    return {{h.low64, h.high64}, scratch_};
}

GoalCanonicalizer::CanonicalOutput GoalCanonicalizer::canonicalize(
    std::span<const std::string_view> raw_goals) {
    scratch_.clear();
    for (size_t i = 0; i < raw_goals.size(); ++i) {
        if (i > 0) scratch_.append("\n---\n");
        canonicalize_single_goal(raw_goals[i], scratch_);
    }
    const XXH128_hash_t h = XXH3_128bits(scratch_.data(), scratch_.size());
    return {{h.low64, h.high64}, scratch_};
}

} // namespace lean_pool
