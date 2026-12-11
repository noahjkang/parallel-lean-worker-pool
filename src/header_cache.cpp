#include "lean_pool/header_cache.hpp"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <xxhash.h>

namespace lean_pool {

namespace {

std::string_view trim_ws(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string hex64(HeaderHash h) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return std::string(buf, 16);
}

} // namespace

ParsedHeader parse_and_hash_header(std::string_view lean_source) {
    std::vector<std::string> imports;
    size_t pos = 0;
    bool in_block_comment = false;

    while (pos < lean_source.size()) {
        const size_t line_start = pos;
        const size_t eol = lean_source.find('\n', pos);
        const std::string_view raw_line = (eol == std::string_view::npos)
            ? lean_source.substr(pos)
            : lean_source.substr(pos, eol - pos);
        const size_t next_pos = (eol == std::string_view::npos) ? lean_source.size() : eol + 1;

        std::string_view line = trim_ws(raw_line);

        if (in_block_comment) {
            const size_t end_comment = line.find("-/");
            if (end_comment != std::string_view::npos) {
                in_block_comment = false;
            }
            pos = next_pos;
            continue;
        }

        if (line.empty() || line.starts_with("--")) {
            pos = next_pos;
            continue;
        }

        if (line.starts_with("/-")) {
            if (line.find("-/", 2) == std::string_view::npos) {
                in_block_comment = true;
            }
            pos = next_pos;
            continue;
        }

        if (line.starts_with("import ") || line.starts_with("import\t")) {
            // Strip trailing line comment if present
            const size_t cmt = line.find("--");
            if (cmt != std::string_view::npos) {
                line = trim_ws(line.substr(0, cmt));
            }
            std::string_view mod = trim_ws(line.substr(6));
            if (!mod.empty()) {
                imports.emplace_back("import " + std::string(mod));
            }
            pos = next_pos;
            continue;
        }

        // First non-import token reached
        pos = line_start;
        break;
    }

    ParsedHeader out;
    out.body = lean_source.substr(pos);

    if (imports.empty()) {
        out.hash = HeaderHash{0};
        return out;
    }

    std::sort(imports.begin(), imports.end());
    imports.erase(std::unique(imports.begin(), imports.end()), imports.end());

    for (size_t i = 0; i < imports.size(); ++i) {
        if (i > 0) out.canonical_imports.push_back('\n');
        out.canonical_imports.append(imports[i]);
    }

    out.hash = static_cast<HeaderHash>(
        XXH3_64bits(out.canonical_imports.data(), out.canonical_imports.size()));
    return out;
}

HeaderCache::HeaderCache(size_t num_workers, std::filesystem::path shm_dir)
    : shm_dir_(std::move(shm_dir))
    , worker_headers_(num_workers, HeaderHash{0})
    , worker_last_used_(num_workers, 0) {}

HeaderCache::~HeaderCache() {
    cleanup_shm_files();
}

void HeaderCache::mark_used(WorkerId id, HeaderHash loaded_header) noexcept {
    std::lock_guard lk(mu_);
    const auto idx = static_cast<size_t>(id);
    if (idx < worker_headers_.size()) {
        worker_headers_[idx] = loaded_header;
        worker_last_used_[idx] = ++tick_;
    }
}

void HeaderCache::clear_worker(WorkerId id) noexcept {
    std::lock_guard lk(mu_);
    const auto idx = static_cast<size_t>(id);
    if (idx < worker_headers_.size()) {
        worker_headers_[idx] = HeaderHash{0};
        worker_last_used_[idx] = 0;
    }
}

std::optional<WorkerId> HeaderCache::select_worker(
    HeaderHash target_header,
    const std::vector<bool>& is_idle) const noexcept {
    std::lock_guard lk(mu_);
    const size_t n = std::min(is_idle.size(), worker_headers_.size());

    // 1. Exact header match
    for (size_t i = 0; i < n; ++i) {
        if (is_idle[i] && worker_headers_[i] == target_header) {
            return static_cast<WorkerId>(i);
        }
    }

    // 2. Unloaded idle worker
    for (size_t i = 0; i < n; ++i) {
        if (is_idle[i] && worker_headers_[i] == HeaderHash{0}) {
            return static_cast<WorkerId>(i);
        }
    }

    // 3. LRU idle worker with a different header
    size_t best_idx = std::numeric_limits<size_t>::max();
    uint64_t oldest_tick = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < n; ++i) {
        if (is_idle[i] && worker_last_used_[i] < oldest_tick) {
            oldest_tick = worker_last_used_[i];
            best_idx = i;
        }
    }

    if (best_idx != std::numeric_limits<size_t>::max()) {
        return static_cast<WorkerId>(best_idx);
    }
    return std::nullopt;
}

PickleStatus HeaderCache::pickle_status(HeaderHash hash) const {
    if (hash == HeaderHash{0}) return PickleStatus::None;
    std::lock_guard lk(mu_);
    auto it = entries_.find(static_cast<uint64_t>(hash));
    return (it != entries_.end()) ? it->second.status : PickleStatus::None;
}

std::filesystem::path HeaderCache::final_pickle_path(HeaderHash hash) const {
    return shm_dir_ / ("lean_pool_env_" + hex64(hash) + ".olean");
}

std::filesystem::path HeaderCache::temp_pickle_path(HeaderHash hash, WorkerId wid) const {
    return shm_dir_ / ("lean_pool_env_" + hex64(hash) + ".olean.tmp." +
                       std::to_string(static_cast<uint32_t>(wid)));
}

bool HeaderCache::try_begin_pickle(HeaderHash hash, WorkerId wid, std::string canonical_imports) {
    if (hash == HeaderHash{0}) return false;
    std::lock_guard lk(mu_);
    auto& entry = entries_[static_cast<uint64_t>(hash)];
    if (entry.canonical_imports.empty()) {
        entry.canonical_imports = std::move(canonical_imports);
    }
    if (entry.status != PickleStatus::None) {
        return false;
    }
    entry.status = PickleStatus::InProgress;
    entry.owner = wid;
    return true;
}

bool HeaderCache::finish_pickle(HeaderHash hash, WorkerId wid) {
    std::lock_guard lk(mu_);
    auto it = entries_.find(static_cast<uint64_t>(hash));
    if (it == entries_.end() || it->second.status != PickleStatus::InProgress || it->second.owner != wid) {
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(temp_pickle_path(hash, wid), final_pickle_path(hash), ec);
    if (ec) {
        it->second.status = PickleStatus::None;
        return false;
    }
    it->second.status = PickleStatus::Ready;
    return true;
}

void HeaderCache::abort_pickle(HeaderHash hash, WorkerId wid) {
    std::lock_guard lk(mu_);
    auto it = entries_.find(static_cast<uint64_t>(hash));
    if (it != entries_.end() && it->second.status == PickleStatus::InProgress && it->second.owner == wid) {
        std::error_code ec;
        std::filesystem::remove(temp_pickle_path(hash, wid), ec);
        it->second.status = PickleStatus::None;
    }
}

std::string HeaderCache::get_imports(HeaderHash hash) const {
    std::lock_guard lk(mu_);
    auto it = entries_.find(static_cast<uint64_t>(hash));
    return (it != entries_.end()) ? it->second.canonical_imports : std::string{};
}

void HeaderCache::cleanup_shm_files() noexcept {
    std::lock_guard lk(mu_);
    std::error_code ec;
    for (const auto& [h, entry] : entries_) {
        const auto hh = static_cast<HeaderHash>(h);
        std::filesystem::remove(final_pickle_path(hh), ec);
        if (entry.status == PickleStatus::InProgress) {
            std::filesystem::remove(temp_pickle_path(hh, entry.owner), ec);
        }
    }
    entries_.clear();
}

} // namespace lean_pool
