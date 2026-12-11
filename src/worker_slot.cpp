#include "lean_pool/worker_slot.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include "lean_pool/framing.hpp"

extern char** environ;

namespace lean_pool {

namespace {

int create_pidfd(pid_t pid) noexcept {
#ifdef SYS_pidfd_open
    return static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

bool epoll_add(int epoll_fd, int fd, uint32_t events, uint32_t worker_idx, FdTag tag) noexcept {
    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = pack_epoll_tag(worker_idx, tag);
    return ::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev) == 0;
}

} // namespace

WorkerSlot::WorkerSlot(WorkerId id, const PoolConfig& cfg)
    : id_(id)
    , cfg_(cfg)
    , cgroup_(cfg.cgroup_root.empty()
        ? std::filesystem::path{}
        : std::filesystem::path(cfg.cgroup_root) / ("worker_" + std::to_string(static_cast<uint32_t>(id))))
    , stdout_buf_(cfg.read_buffer_initial_bytes)
    , stderr_buf_(8192) {}

WorkerSlot::~WorkerSlot() {
    if (cgroup_.is_active()) {
        (void)cgroup_.kill_all();
    }
    if (pid_ > 0 && !pid_reaped_) {
        ::kill(-pid_, SIGKILL);
        int status = 0;
        ::waitpid(pid_, &status, 0);
    }
    if (stdin_fd_ >= 0) ::close(stdin_fd_);
    if (stdout_fd_ >= 0) ::close(stdout_fd_);
    if (stderr_fd_ >= 0) ::close(stderr_fd_);
    if (timer_fd_ >= 0) ::close(timer_fd_);
    if (pid_fd_ >= 0) ::close(pid_fd_);
}

bool WorkerSlot::spawn(int epoll_fd) {
    if (state_ != WorkerState::Uninitialized) {
        return false;
    }
    state_ = WorkerState::Spawning;

    if (!cfg_.cgroup_root.empty()) {
        const auto cg_err = cgroup_.create(cfg_.worker_mem_max_bytes, cfg_.worker_cpu_quota_us);
        if (cg_err && cfg_.require_cgroups) {
            state_ = WorkerState::Dead;
            return false;
        }
    }

    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    int err_pipe[2]{-1, -1};

    if (::pipe2(in_pipe, O_CLOEXEC) != 0 ||
        ::pipe2(out_pipe, O_CLOEXEC) != 0 ||
        ::pipe2(err_pipe, O_CLOEXEC) != 0) {
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1]}) {
            if (fd >= 0) ::close(fd);
        }
        return false;
    }

    // Parent ends must be non-blocking
    ::fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
    ::fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    ::fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

    // Optionally enlarge stdout pipe to 1 MiB for large Mathlib goals
    ::fcntl(out_pipe[0], F_SETPIPE_SZ, 1048576);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in_pipe[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);

    if (!cfg_.working_dir.empty()) {
        posix_spawn_file_actions_addchdir_np(&actions, cfg_.working_dir.c_str());
    }

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);

    std::vector<char*> argv;
    argv.reserve(cfg_.repl_args.size() + 2);
    argv.push_back(const_cast<char*>(cfg_.repl_executable.c_str()));
    for (const auto& arg : cfg_.repl_args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    pid_t child_pid = -1;
    const int rc = ::posix_spawnp(
        &child_pid,
        cfg_.repl_executable.c_str(),
        &actions,
        &attr,
        argv.data(),
        environ);

    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);

    // Close child ends in parent immediately
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    if (rc != 0) {
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        return false;
    }

    pid_ = child_pid;
    pid_reaped_ = false;
    if (cgroup_.is_active()) {
        const auto attach_err = cgroup_.attach_pid(pid_);
        if (attach_err && cfg_.require_cgroups) {
            ::kill(-pid_, SIGKILL);
            int st = 0;
            ::waitpid(pid_, &st, 0);
            pid_ = -1;
            ::close(in_pipe[1]);
            ::close(out_pipe[0]);
            ::close(err_pipe[0]);
            cgroup_.destroy();
            state_ = WorkerState::Dead;
            return false;
        }
        last_oom_kill_count_ = cgroup_.read_oom_kill_count();
    }

    stdin_fd_ = in_pipe[1];
    stdout_fd_ = out_pipe[0];
    stderr_fd_ = err_pipe[0];
    timer_fd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    pid_fd_ = create_pidfd(pid_);

    const auto idx = static_cast<uint32_t>(id_);
    bool ok = true;
    ok &= epoll_add(epoll_fd, stdin_fd_, 0, idx, FdTag::Stdin);
    ok &= epoll_add(epoll_fd, stdout_fd_, EPOLLIN, idx, FdTag::Stdout);
    ok &= epoll_add(epoll_fd, stderr_fd_, EPOLLIN, idx, FdTag::Stderr);
    if (timer_fd_ >= 0) {
        ok &= epoll_add(epoll_fd, timer_fd_, EPOLLIN, idx, FdTag::Timer);
    }
    if (pid_fd_ >= 0) {
        ok &= epoll_add(epoll_fd, pid_fd_, EPOLLIN, idx, FdTag::Pid);
    }

    if (!ok) {
        kill_worker(epoll_fd, ExecStatus::WorkerCrash);
        return false;
    }

    stdout_buf_.clear();
    stderr_buf_.clear();
    stdin_queue_.clear();
    stdin_epollout_armed_ = false;
    ++epoch_;
    state_ = WorkerState::Idle;
    return true;
}

bool WorkerSlot::submit(
    int epoll_fd,
    TacticRequest req,
    std::function<void(TacticResult)> on_complete,
    WorkerState target_state,
    bool record_in_dag) {
    if (state_ != WorkerState::Idle) {
        return false;
    }

    serialize_scratch_.clear();
    serialize_repl_request(req, serialize_scratch_);

    if (cgroup_.is_active()) {
        last_oom_kill_count_ = cgroup_.read_oom_kill_count();
    }

    const uint32_t timeout_ms = req.timeout_ms > 0 ? req.timeout_ms : cfg_.default_timeout_ms;
    current_req_ = InFlightRequest{
        std::move(req),
        std::chrono::steady_clock::now(),
        std::move(on_complete),
        record_in_dag
    };
    state_ = target_state;

    stdin_queue_.append(serialize_scratch_);
    arm_timer(timeout_ms);
    on_stdin_writable(epoll_fd);
    return true;
}

void WorkerSlot::on_stdin_writable(int epoll_fd) {
    if (stdin_fd_ < 0 || stdin_queue_.empty()) {
        set_stdin_epollout(epoll_fd, false);
        return;
    }

    while (!stdin_queue_.empty()) {
        const auto chunk = stdin_queue_.pending();
        const ssize_t n = ::write(stdin_fd_, chunk.data(), chunk.size());
        if (n > 0) {
            stdin_queue_.consume(static_cast<size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            set_stdin_epollout(epoll_fd, true);
            return;
        } else {
            // EPIPE or fatal write error -> worker died
            kill_worker(epoll_fd, ExecStatus::WorkerCrash);
            return;
        }
    }
    set_stdin_epollout(epoll_fd, false);
}

void WorkerSlot::on_stdout_readable(
    int epoll_fd,
    const std::function<void(WorkerId, uint32_t, InFlightRequest&&, std::string&&)>& on_frame) {
    if (stdout_fd_ < 0) {
        return;
    }

    bool saw_eof = false;
    while (true) {
        auto span = stdout_buf_.prepare_write(8192);
        const ssize_t n = ::read(stdout_fd_, span.data(), span.size());
        if (n > 0) {
            stdout_buf_.commit_write(static_cast<size_t>(n));
        } else if (n == 0) {
            saw_eof = true;
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            saw_eof = true;
            break;
        }
    }

    // Drain any complete `\n\n` frames
    while (true) {
        const auto scan = scan_blank_line_frame(stdout_buf_.unread_view(), cfg_.max_frame_bytes);
        if (scan.status == FrameScanResult::Status::Incomplete) {
            stdout_buf_.consume(scan.total_consumed);
            break;
        }
        if (scan.status == FrameScanResult::Status::Overflow) {
            stdout_buf_.clear();
            kill_worker(epoll_fd, ExecStatus::ProtocolError);
            return;
        }

        // Complete JSON frame
        const auto view = stdout_buf_.unread_view().substr(scan.frame_start, scan.frame_len);
        std::string frame_copy(view);
        stdout_buf_.consume(scan.total_consumed);

        const bool is_active_req =
            (state_ == WorkerState::Executing ||
             state_ == WorkerState::LoadingEnv ||
             state_ == WorkerState::Pickling ||
             state_ == WorkerState::Replaying);
        if (is_active_req && current_req_.has_value()) {
            disarm_timer();
            consecutive_crashes_ = 0;
            auto req = std::move(*current_req_);
            current_req_.reset();
            state_ = WorkerState::Idle;
            on_frame(id_, epoch_, std::move(req), std::move(frame_copy));
        }
    }

    if (saw_eof) {
        close_fd(epoll_fd, stdout_fd_);
        if (state_ != WorkerState::Terminating) {
            kill_worker(epoll_fd, ExecStatus::WorkerCrash);
        } else {
            try_finish_teardown(epoll_fd);
        }
    }
}

void WorkerSlot::on_stderr_readable(int epoll_fd) {
    if (stderr_fd_ < 0) {
        return;
    }
    while (true) {
        auto span = stderr_buf_.prepare_write(4096);
        const ssize_t n = ::read(stderr_fd_, span.data(), span.size());
        if (n > 0) {
            stderr_buf_.commit_write(static_cast<size_t>(n));
            stderr_buf_.consume(static_cast<size_t>(n)); // keep draining so pipe never fills
        } else if (n == 0) {
            close_fd(epoll_fd, stderr_fd_);
            try_finish_teardown(epoll_fd);
            return;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        } else {
            close_fd(epoll_fd, stderr_fd_);
            try_finish_teardown(epoll_fd);
            return;
        }
    }
}

void WorkerSlot::on_timer_expired(int epoll_fd) {
    if (timer_fd_ >= 0) {
        uint64_t expirations = 0;
        (void)::read(timer_fd_, &expirations, sizeof(expirations));
    }
    if (state_ == WorkerState::Executing ||
        state_ == WorkerState::LoadingEnv ||
        state_ == WorkerState::Pickling ||
        state_ == WorkerState::Replaying) {
        kill_worker(epoll_fd, ExecStatus::Timeout);
    }
}

void WorkerSlot::on_pid_exit(int epoll_fd) {
    if (pid_fd_ >= 0 && !pid_reaped_) {
        siginfo_t si{};
        if (::waitid(P_PIDFD, static_cast<id_t>(pid_fd_), &si, WEXITED | WNOHANG) == 0 &&
            si.si_pid > 0) {
            pid_reaped_ = true;
            close_fd(epoll_fd, pid_fd_);
        }
    }
    if (state_ != WorkerState::Terminating) {
        kill_worker(epoll_fd, ExecStatus::WorkerCrash);
    } else {
        try_finish_teardown(epoll_fd);
    }
}

ExecStatus WorkerSlot::classify_termination_reason() noexcept {
    if (kill_reason_ == ExecStatus::Timeout || kill_reason_ == ExecStatus::ProtocolError) {
        return kill_reason_;
    }
    if (cgroup_.is_active()) {
        const uint64_t oom_now = cgroup_.read_oom_kill_count();
        if (oom_now > last_oom_kill_count_) {
            last_oom_kill_count_ = oom_now;
            return ExecStatus::OomKilled;
        }
    }
    return kill_reason_;
}

void WorkerSlot::kill_worker(int epoll_fd, ExecStatus reason) {
    if (state_ == WorkerState::Terminating ||
        state_ == WorkerState::Uninitialized ||
        state_ == WorkerState::Dead) {
        return;
    }

    kill_reason_ = reason;
    state_ = WorkerState::Terminating;
    disarm_timer();
    stdin_queue_.clear();
    close_fd(epoll_fd, stdin_fd_);

    if (cgroup_.is_active()) {
        (void)cgroup_.kill_all();
    }
    if (pid_ > 0 && !pid_reaped_) {
        ::kill(-pid_, SIGKILL);
    }

    if (reason != ExecStatus::Timeout) {
        ++consecutive_crashes_;
    } else {
        consecutive_crashes_ = 0;
    }

    if (current_req_.has_value()) {
        const ExecStatus final_status = classify_termination_reason();
        std::string msg = "Worker terminated";
        if (final_status == ExecStatus::Timeout) {
            msg = "Tactic timed out";
        } else if (final_status == ExecStatus::OomKilled) {
            msg = "Worker killed by Cgroup v2 OOM limit";
        }
        complete_with_error(final_status, std::move(msg));
    }

    try_finish_teardown(epoll_fd);
}

void WorkerSlot::try_finish_teardown(int epoll_fd) {
    if (state_ != WorkerState::Terminating) {
        return;
    }
    if (pid_ > 0 && !pid_reaped_) {
        if (pid_fd_ >= 0) {
            siginfo_t si{};
            if (::waitid(P_PIDFD, static_cast<id_t>(pid_fd_), &si, WEXITED | WNOHANG) == 0 &&
                si.si_pid > 0) {
                pid_reaped_ = true;
                close_fd(epoll_fd, pid_fd_);
            }
        } else {
            int st = 0;
            if (::waitpid(pid_, &st, WNOHANG) > 0) {
                pid_reaped_ = true;
            }
        }
    }

    if (pid_reaped_ && stdout_fd_ < 0 && stderr_fd_ < 0) {
        close_fd(epoll_fd, timer_fd_);
        pid_ = -1;
        loaded_header_ = HeaderHash{};
        state_ = (consecutive_crashes_ >= cfg_.max_consecutive_crashes)
            ? WorkerState::Dead
            : WorkerState::Uninitialized;
    }
}

void WorkerSlot::arm_timer(uint32_t timeout_ms) noexcept {
    if (timer_fd_ < 0) return;
    itimerspec its{};
    its.it_value.tv_sec = static_cast<time_t>(timeout_ms / 1000);
    its.it_value.tv_nsec = static_cast<long>((timeout_ms % 1000) * 1000000L);
    ::timerfd_settime(timer_fd_, 0, &its, nullptr);
}

void WorkerSlot::disarm_timer() noexcept {
    if (timer_fd_ < 0) return;
    itimerspec its{};
    ::timerfd_settime(timer_fd_, 0, &its, nullptr);
}

void WorkerSlot::set_stdin_epollout(int epoll_fd, bool enable) {
    if (stdin_fd_ < 0 || stdin_epollout_armed_ == enable) {
        return;
    }
    epoll_event ev{};
    ev.events = enable ? static_cast<uint32_t>(EPOLLOUT) : 0U;
    ev.data.u64 = pack_epoll_tag(static_cast<uint32_t>(id_), FdTag::Stdin);
    if (::epoll_ctl(epoll_fd, EPOLL_CTL_MOD, stdin_fd_, &ev) == 0) {
        stdin_epollout_armed_ = enable;
    }
}

void WorkerSlot::close_fd(int epoll_fd, int& fd) noexcept {
    if (fd >= 0) {
        ::epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
        ::close(fd);
        fd = -1;
    }
}

void WorkerSlot::complete_with_error(ExecStatus status, std::string msg) {
    if (!current_req_.has_value()) return;
    auto req = std::move(*current_req_);
    current_req_.reset();

    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - req.start_time).count();

    TacticResult res;
    res.request_id = req.req.request_id;
    res.status = status;
    res.latency_us = static_cast<uint64_t>(elapsed);
    res.error_message = std::move(msg);
    if (req.callback) {
        req.callback(std::move(res));
    }
}

} // namespace lean_pool
