#pragma once

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace lean_pool {

enum class WorkerId : uint32_t {};
enum class NodeId : uint32_t { Invalid = std::numeric_limits<uint32_t>::max() };
enum class HeaderHash : uint64_t {};

struct StateHash128 {
    uint64_t low{0};
    uint64_t high{0};

    bool operator==(const StateHash128&) const noexcept = default;
};

/**
 * @brief Epoch-tagged 64-bit handle packing:
 *        [12-bit WorkerId | 20-bit WorkerEpoch | 32-bit process-local ID].
 *
 * Prevents cross-worker ID collisions and detects stale handles after
 * worker crash/respawn.
 */
struct GlobalStateHandle {
    uint64_t raw{0};

    static constexpr GlobalStateHandle invalid() noexcept { return {0}; }

    static constexpr GlobalStateHandle pack(
        WorkerId worker,
        uint32_t epoch,
        uint32_t local_id) noexcept {
        return {
            (static_cast<uint64_t>(static_cast<uint32_t>(worker) & 0xFFFU) << 52) |
            (static_cast<uint64_t>(epoch & 0xFFFFFU) << 32) |
            static_cast<uint64_t>(local_id)
        };
    }

    [[nodiscard]] constexpr bool is_valid() const noexcept { return raw != 0; }
    [[nodiscard]] constexpr WorkerId worker_id() const noexcept {
        return static_cast<WorkerId>(static_cast<uint32_t>(raw >> 52));
    }
    [[nodiscard]] constexpr uint32_t epoch() const noexcept {
        return static_cast<uint32_t>((raw >> 32) & 0xFFFFFU);
    }
    [[nodiscard]] constexpr uint32_t local_id() const noexcept {
        return static_cast<uint32_t>(raw & 0xFFFFFFFFULL);
    }
};

enum class ExecStatus : uint8_t {
    Ok,
    ProofComplete,
    LeanError,
    Timeout,
    OomKilled,
    WorkerCrash,
    ProtocolError,
    DuplicatePruned
};

enum class RequestKind : uint8_t {
    Command,     // {"cmd": "...", "env": ...}
    Tactic,      // {"tactic": "...", "proofState": ...}
    PickleEnv,   // {"pickleTo": "...", "env": ...}
    UnpickleEnv  // {"unpickleEnvFrom": "..."}
};

struct TacticRequest {
    uint64_t          request_id{0};
    RequestKind       kind{RequestKind::Tactic};
    GlobalStateHandle parent_state{GlobalStateHandle::invalid()};
    bool              has_parent_env{false};
    uint32_t          local_env_id{0};
    NodeId            parent_node{NodeId::Invalid};
    std::string       payload; // command text, tactic string, or pickle path
    uint32_t          timeout_ms{2000};
};

struct TacticResult {
    uint64_t                 request_id{0};
    ExecStatus               status{ExecStatus::Ok};
    GlobalStateHandle        next_state{GlobalStateHandle::invalid()};
    uint32_t                 env_id{0};
    bool                     has_env_id{false};
    uint32_t                 proof_state_id{0};
    bool                     has_proof_state_id{false};
    NodeId                   child_node{NodeId::Invalid};
    StateHash128             state_hash{};
    uint64_t                 latency_us{0};
    std::vector<std::string> goals;
    std::string              error_message;
};

struct PoolConfig {
    uint32_t                 num_workers{4};
    std::string              repl_executable{"lake"};
    std::vector<std::string> repl_args{"env", "repl"};
    std::string              working_dir{};
    uint32_t                 default_timeout_ms{2000};
    size_t                   read_buffer_initial_bytes{65536};
    size_t                   max_frame_bytes{16 * 1024 * 1024};

    // Phase 2: Cgroup v2 & supervisor controls
    std::string              cgroup_root{}; // e.g. "/sys/fs/cgroup/lean_pool" (empty = disabled)
    bool                     require_cgroups{false};
    uint64_t                 worker_mem_max_bytes{2ULL * 1024 * 1024 * 1024}; // 2 GiB
    uint64_t                 worker_cpu_quota_us{0}; // 0 = unlimited
    uint32_t                 max_consecutive_crashes{5};

    // Phase 3: Header cache & /dev/shm .olean pickling
    bool                     enable_shm_pickling{true};
    std::string              shm_dir{"/dev/shm"};
};

} // namespace lean_pool
