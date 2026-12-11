#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <sys/types.h>

#include "lean_pool/cgroup.hpp"
#include "lean_pool/io_buffer.hpp"
#include "lean_pool/types.hpp"

namespace lean_pool {

enum class WorkerState : uint8_t {
    Uninitialized,
    Spawning,
    LoadingEnv,
    Pickling,
    Idle,
    Executing,
    Replaying,
    Terminating,
    Dead
};

enum class FdTag : uint8_t {
    Stdin = 0,
    Stdout = 1,
    Stderr = 2,
    Timer = 3,
    Pid = 4,
    Wakeup = 5
};

[[nodiscard]] constexpr uint64_t pack_epoll_tag(uint32_t worker_idx, FdTag tag) noexcept {
    return (static_cast<uint64_t>(worker_idx) << 8) | static_cast<uint64_t>(tag);
}

[[nodiscard]] constexpr uint32_t unpack_worker_idx(uint64_t data) noexcept {
    return static_cast<uint32_t>(data >> 8);
}

[[nodiscard]] constexpr FdTag unpack_fd_tag(uint64_t data) noexcept {
    return static_cast<FdTag>(data & 0xFFU);
}

struct InFlightRequest {
    TacticRequest req;
    std::chrono::steady_clock::time_point start_time;
    std::function<void(TacticResult)> callback;
    bool record_in_dag{false};
};

/**
 * @brief Manages a single persistent `repl` child process, its non-blocking
 *        stdio pipes, per-request timerfd, and pidfd lifecycle.
 */
class WorkerSlot {
public:
    WorkerSlot(WorkerId id, const PoolConfig& cfg);
    ~WorkerSlot();

    WorkerSlot(const WorkerSlot&) = delete;
    WorkerSlot& operator=(const WorkerSlot&) = delete;

    // Spawns child process via posix_spawn and registers fds with `epoll_fd`.
    bool spawn(int epoll_fd);

    // Submits a single request when state() is Idle (or LoadingEnv/Pickling/Replaying).
    bool submit(
        int epoll_fd,
        TacticRequest req,
        std::function<void(TacticResult)> on_complete,
        WorkerState target_state = WorkerState::Executing,
        bool record_in_dag = false);

    // Epoll event handlers
    void on_stdin_writable(int epoll_fd);
    void on_stdout_readable(
        int epoll_fd,
        const std::function<void(WorkerId, uint32_t, InFlightRequest&&, std::string&&)>& on_frame);
    void on_stderr_readable(int epoll_fd);
    void on_timer_expired(int epoll_fd);
    void on_pid_exit(int epoll_fd);

    // Initiates cgroup.kill / SIGKILL termination of the worker process group.
    void kill_worker(int epoll_fd, ExecStatus reason);

    [[nodiscard]] WorkerId id() const noexcept { return id_; }
    [[nodiscard]] uint32_t epoch() const noexcept { return epoch_; }
    [[nodiscard]] WorkerState state() const noexcept { return state_; }
    [[nodiscard]] pid_t pid() const noexcept { return pid_; }
    [[nodiscard]] HeaderHash loaded_header() const noexcept { return loaded_header_; }
    void set_loaded_header(HeaderHash h) noexcept { loaded_header_ = h; }
    [[nodiscard]] uint32_t consecutive_crashes() const noexcept { return consecutive_crashes_; }
    [[nodiscard]] const CgroupSlot& cgroup() const noexcept { return cgroup_; }

private:
    void arm_timer(uint32_t timeout_ms) noexcept;
    void disarm_timer() noexcept;
    void set_stdin_epollout(int epoll_fd, bool enable);
    void close_fd(int epoll_fd, int& fd) noexcept;
    void try_finish_teardown(int epoll_fd);
    void complete_with_error(ExecStatus status, std::string msg);
    [[nodiscard]] ExecStatus classify_termination_reason() noexcept;

    WorkerId    id_;
    uint32_t    epoch_{1};
    WorkerState state_{WorkerState::Uninitialized};
    HeaderHash  loaded_header_{};
    const PoolConfig& cfg_;
    CgroupSlot  cgroup_;

    pid_t pid_{-1};
    int   pid_fd_{-1};
    int   stdin_fd_{-1};
    int   stdout_fd_{-1};
    int   stderr_fd_{-1};
    int   timer_fd_{-1};
    bool  stdin_epollout_armed_{false};
    bool  pid_reaped_{false};
    uint64_t last_oom_kill_count_{0};
    uint32_t consecutive_crashes_{0};
    ExecStatus kill_reason_{ExecStatus::WorkerCrash};

    IoReadBuffer stdout_buf_;
    IoReadBuffer stderr_buf_;
    IoWriteQueue stdin_queue_;
    std::string  serialize_scratch_;

    std::optional<InFlightRequest> current_req_;
};

} // namespace lean_pool
