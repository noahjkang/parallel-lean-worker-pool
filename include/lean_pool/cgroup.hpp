#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include <sys/types.h>

namespace lean_pool {

/**
 * @brief RAII manager for a per-worker Cgroup v2 slice
 *        (e.g. /sys/fs/cgroup/lean_pool/worker_0).
 *
 * Enforces memory.max and memory.swap.max = 0, attaches child PIDs,
 * provides fast O(1) OOM-kill detection via pre-opened memory.events,
 * and supports atomic cgroup.kill termination.
 */
class CgroupSlot {
public:
    explicit CgroupSlot(std::filesystem::path slice_dir);
    ~CgroupSlot();

    CgroupSlot(const CgroupSlot&) = delete;
    CgroupSlot& operator=(const CgroupSlot&) = delete;

    /**
     * @brief Ensures parent subtree_control has "+memory +cpu" (best-effort),
     *        creates `slice_dir_`, and sets memory.max / memory.swap.max = 0.
     */
    std::error_code create(uint64_t mem_max_bytes, uint64_t cpu_quota_us = 0, uint64_t cpu_period_us = 100000);

    std::error_code attach_pid(pid_t pid) noexcept;
    std::error_code kill_all() noexcept;
    void destroy() noexcept;

    [[nodiscard]] bool is_active() const noexcept { return active_; }
    [[nodiscard]] const std::filesystem::path& dir() const noexcept { return dir_; }

    [[nodiscard]] uint64_t read_memory_current() const noexcept;
    [[nodiscard]] uint64_t read_oom_kill_count() const noexcept;
    [[nodiscard]] uint64_t read_cpu_usage_usec() const noexcept;

    // Helpers exposed for unit testing
    [[nodiscard]] static uint64_t parse_kv_uint64(std::string_view text, std::string_view key) noexcept;

private:
    static std::error_code write_file_str(const std::filesystem::path& p, std::string_view content) noexcept;
    static bool read_fd_into(int fd, char* buf, size_t cap, size_t& out_len) noexcept;

    std::filesystem::path dir_;
    bool active_{false};
    int procs_fd_{-1};
    int kill_fd_{-1};
    int mem_events_fd_{-1};
    int mem_current_fd_{-1};
    int cpu_stat_fd_{-1};
};

} // namespace lean_pool
