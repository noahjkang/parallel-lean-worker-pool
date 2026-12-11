#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "lean_pool/header_cache.hpp"
#include "lean_pool/proof_dag.hpp"
#include "lean_pool/replay_log.hpp"
#include "lean_pool/types.hpp"
#include "lean_pool/worker_slot.hpp"

namespace lean_pool {

class EpollReactor {
public:
    explicit EpollReactor(PoolConfig cfg);
    ~EpollReactor();

    EpollReactor(const EpollReactor&) = delete;
    EpollReactor& operator=(const EpollReactor&) = delete;

    bool start();
    void stop();

    void submit(TacticRequest req, std::function<void(TacticResult)> callback);

    [[nodiscard]] size_t num_workers() const noexcept { return workers_.size(); }
    [[nodiscard]] const HeaderCache& header_cache() const noexcept { return header_cache_; }
    [[nodiscard]] const ReplayLog& replay_log() const noexcept { return replay_log_; }
    [[nodiscard]] const ProofDag& proof_dag() const noexcept { return proof_dag_; }

private:
    struct PendingSubmission {
        TacticRequest req;
        std::function<void(TacticResult)> callback;
    };

    enum class PipelineRole : uint8_t {
        LoadHeader,
        UnpickleHeader,
        PickleHeader,
        ReplayStep,
        UserRequest
    };

    struct PipelineStep {
        PipelineRole role{PipelineRole::UserRequest};
        WorkerState  worker_state{WorkerState::Executing};
        HeaderHash   header{};
        std::string  canonical_imports;
        TacticRequest req;
        bool         record_in_replay{false};
        bool         is_root_cmd{false};
        GlobalStateHandle replay_parent_handle{GlobalStateHandle::invalid()};
        std::function<void(TacticResult)> user_callback;
    };

    struct WorkerPipeline {
        std::deque<PipelineStep> steps;
        uint32_t active_env_id{0};
        bool     has_active_env{false};
        uint32_t last_replay_ps{0};
        bool     has_replay_ps{false};
    };

    struct ParseJob {
        WorkerId worker_id;
        uint32_t epoch;
        InFlightRequest req;
        std::string frame_json;
    };

    void reactor_loop(std::stop_token stoken);
    void parse_loop(std::stop_token stoken);
    void drain_wakeup();
    void dispatch_pending();
    void enqueue_command_pipeline(uint32_t wid, PendingSubmission&& item);
    void enqueue_replay_pipeline(uint32_t wid, ReplayChain&& chain, PendingSubmission&& item);
    void advance_worker_pipeline(uint32_t wid);
    void fail_worker_pipeline(uint32_t wid, ExecStatus status, std::string msg);
    void respawn_dead_workers();

    PoolConfig cfg_;
    int epoll_fd_{-1};
    int wakeup_fd_{-1};
    std::atomic<bool> running_{false};

    HeaderCache header_cache_;
    ReplayLog   replay_log_;
    ProofDag    proof_dag_;
    std::vector<std::unique_ptr<WorkerSlot>> workers_;
    std::vector<WorkerPipeline> worker_pipelines_;

    std::mutex sub_mu_;
    std::deque<PendingSubmission> pending_unpinned_;
    std::vector<std::deque<PendingSubmission>> pending_per_worker_;

    std::mutex parse_mu_;
    std::condition_variable_any parse_cv_;
    std::deque<ParseJob> parse_queue_;

    std::mutex done_mu_;
    std::deque<std::function<void()>> reactor_tasks_;

    std::jthread reactor_thread_;
    std::vector<std::jthread> parse_threads_;
};

} // namespace lean_pool
