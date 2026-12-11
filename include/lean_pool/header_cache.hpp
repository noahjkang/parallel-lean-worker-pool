#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lean_pool/types.hpp"

namespace lean_pool {

struct ParsedHeader {
    HeaderHash       hash{};
    std::string      canonical_imports; // sorted, deduplicated "import ..." lines
    std::string_view body;              // remainder of file after imports
};

/**
 * @brief Parses leading `import ...` statements (skipping comments/whitespace),
 *        sorts & deduplicates them, and hashes with XXH3-64.
 */
[[nodiscard]] ParsedHeader parse_and_hash_header(std::string_view lean_source);

enum class PickleStatus : uint8_t {
    None,
    InProgress,
    Ready
};

/**
 * @brief Coordinates canonical import header hashing, /dev/shm .olean pickle
 *        lifecycle, and LRU worker affinity routing.
 */
class HeaderCache {
public:
    explicit HeaderCache(
        size_t num_workers,
        std::filesystem::path shm_dir = "/dev/shm");
    ~HeaderCache();

    HeaderCache(const HeaderCache&) = delete;
    HeaderCache& operator=(const HeaderCache&) = delete;

    // Worker affinity & LRU tracking
    void mark_used(WorkerId id, HeaderHash loaded_header) noexcept;
    void clear_worker(WorkerId id) noexcept;

    /**
     * @brief Selects an idle worker from `candidates` (pair of WorkerId, is_idle).
     *        Preference: (1) matching header, (2) unloaded worker, (3) LRU idle worker.
     */
    [[nodiscard]] std::optional<WorkerId> select_worker(
        HeaderHash target_header,
        const std::vector<bool>& is_idle) const noexcept;

    // /dev/shm pickle lifecycle
    [[nodiscard]] PickleStatus pickle_status(HeaderHash hash) const;
    [[nodiscard]] std::filesystem::path final_pickle_path(HeaderHash hash) const;
    [[nodiscard]] std::filesystem::path temp_pickle_path(HeaderHash hash, WorkerId wid) const;

    bool try_begin_pickle(HeaderHash hash, WorkerId wid, std::string canonical_imports);
    bool finish_pickle(HeaderHash hash, WorkerId wid);
    void abort_pickle(HeaderHash hash, WorkerId wid);
    [[nodiscard]] std::string get_imports(HeaderHash hash) const;

    void cleanup_shm_files() noexcept;

private:
    struct Entry {
        std::string canonical_imports;
        PickleStatus status{PickleStatus::None};
        WorkerId owner{static_cast<WorkerId>(0)};
    };

    std::filesystem::path shm_dir_;
    mutable std::mutex mu_;
    uint64_t tick_{0};
    std::vector<HeaderHash> worker_headers_;
    std::vector<uint64_t> worker_last_used_;
    std::unordered_map<uint64_t, Entry> entries_;
};

} // namespace lean_pool
