#include "lean_pool/reactor.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <simdjson.h>

#include "lean_pool/canonicalizer.hpp"
#include "lean_pool/framing.hpp"

namespace lean_pool {

namespace {
constexpr uint32_t kWakeupIdx = 0xFFFFFFU;
constexpr int kMaxEpollEvents = 64;
} // namespace

EpollReactor::EpollReactor(PoolConfig cfg)
    : cfg_(std::move(cfg))
    , header_cache_(cfg_.num_workers, cfg_.shm_dir)
    , worker_pipelines_(cfg_.num_workers)
    , pending_per_worker_(cfg_.num_workers) {}

EpollReactor::~EpollReactor() {
    stop();
}

bool EpollReactor::start() {
    if (running_.exchange(true)) {
        return true;
    }

    std::signal(SIGPIPE, SIG_IGN);

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        running_ = false;
        return false;
    }

    wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ < 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
        running_ = false;
        return false;
    }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = pack_epoll_tag(kWakeupIdx, FdTag::Wakeup);
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wakeup_fd_, &ev) != 0) {
        ::close(wakeup_fd_);
        ::close(epoll_fd_);
        wakeup_fd_ = -1;
        epoll_fd_ = -1;
        running_ = false;
        return false;
    }

    workers_.reserve(cfg_.num_workers);
    for (uint32_t i = 0; i < cfg_.num_workers; ++i) {
        auto slot = std::make_unique<WorkerSlot>(static_cast<WorkerId>(i), cfg_);
        if (!slot->spawn(epoll_fd_)) {
            stop();
            return false;
        }
        workers_.push_back(std::move(slot));
    }

    const size_t num_parse_threads = std::min<size_t>(std::max<size_t>(2, cfg_.num_workers / 2), 4);
    parse_threads_.reserve(num_parse_threads);
    for (size_t i = 0; i < num_parse_threads; ++i) {
        parse_threads_.emplace_back([this](std::stop_token st) { parse_loop(st); });
    }

    reactor_thread_ = std::jthread([this](std::stop_token st) { reactor_loop(st); });
    return true;
}

void EpollReactor::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    if (reactor_thread_.joinable()) {
        reactor_thread_.request_stop();
        if (wakeup_fd_ >= 0) {
            uint64_t one = 1;
            (void)::write(wakeup_fd_, &one, sizeof(one));
        }
        reactor_thread_.join();
    }

    for (auto& pt : parse_threads_) {
        pt.request_stop();
    }
    parse_cv_.notify_all();
    parse_threads_.clear();

    workers_.clear();
    header_cache_.cleanup_shm_files();

    if (wakeup_fd_ >= 0) {
        ::close(wakeup_fd_);
        wakeup_fd_ = -1;
    }
    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }
}

void EpollReactor::submit(TacticRequest req, std::function<void(TacticResult)> callback) {
    {
        std::lock_guard lk(sub_mu_);
        if (req.kind == RequestKind::Tactic && req.parent_state.is_valid()) {
            const auto wid = static_cast<uint32_t>(req.parent_state.worker_id());
            if (wid < pending_per_worker_.size()) {
                pending_per_worker_[wid].push_back({std::move(req), std::move(callback)});
            } else {
                TacticResult res;
                res.request_id = req.request_id;
                res.status = ExecStatus::ProtocolError;
                res.error_message = "Invalid worker_id in GlobalStateHandle";
                if (callback) callback(std::move(res));
                return;
            }
        } else {
            pending_unpinned_.push_back({std::move(req), std::move(callback)});
        }
    }

    if (wakeup_fd_ >= 0) {
        uint64_t one = 1;
        (void)::write(wakeup_fd_, &one, sizeof(one));
    }
}

void EpollReactor::reactor_loop(std::stop_token stoken) {
    epoll_event events[kMaxEpollEvents];

    auto on_frame = [this](WorkerId wid, uint32_t epoch, InFlightRequest&& req, std::string&& frame) {
        {
            std::lock_guard lk(parse_mu_);
            parse_queue_.push_back(ParseJob{wid, epoch, std::move(req), std::move(frame)});
        }
        parse_cv_.notify_one();
    };

    while (!stoken.stop_requested()) {
        const int nfds = ::epoll_wait(epoll_fd_, events, kMaxEpollEvents, 50);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            break;
        }

        // Pass 1: Wakeup + Stdout/Stderr/Stdin FIRST
        for (int i = 0; i < nfds; ++i) {
            const uint32_t idx = unpack_worker_idx(events[i].data.u64);
            const FdTag tag = unpack_fd_tag(events[i].data.u64);

            if (tag == FdTag::Wakeup) {
                drain_wakeup();
                continue;
            }
            if (idx >= workers_.size()) continue;
            auto& slot = *workers_[idx];

            switch (tag) {
                case FdTag::Stdout:
                    slot.on_stdout_readable(epoll_fd_, on_frame);
                    break;
                case FdTag::Stderr:
                    slot.on_stderr_readable(epoll_fd_);
                    break;
                case FdTag::Stdin:
                    slot.on_stdin_writable(epoll_fd_);
                    break;
                default:
                    break;
            }
        }

        // Pass 2: Timer and Pid exits
        for (int i = 0; i < nfds; ++i) {
            const uint32_t idx = unpack_worker_idx(events[i].data.u64);
            const FdTag tag = unpack_fd_tag(events[i].data.u64);
            if (idx >= workers_.size()) continue;
            auto& slot = *workers_[idx];

            if (tag == FdTag::Timer) {
                slot.on_timer_expired(epoll_fd_);
            } else if (tag == FdTag::Pid) {
                slot.on_pid_exit(epoll_fd_);
            }
        }

        // Drain reactor continuations posted by parse_threads_
        {
            std::deque<std::function<void()>> tasks;
            {
                std::lock_guard lk(done_mu_);
                tasks.swap(reactor_tasks_);
            }
            for (auto& fn : tasks) {
                fn();
            }
        }

        respawn_dead_workers();
        dispatch_pending();
    }
}

void EpollReactor::parse_loop(std::stop_token stoken) {
    simdjson::ondemand::parser parser;
    GoalCanonicalizer canonicalizer;

    while (!stoken.stop_requested()) {
        ParseJob job;
        {
            std::unique_lock lk(parse_mu_);
            parse_cv_.wait(lk, stoken, [this] { return !parse_queue_.empty(); });
            if (stoken.stop_requested() && parse_queue_.empty()) {
                return;
            }
            if (parse_queue_.empty()) {
                continue;
            }
            job = std::move(parse_queue_.front());
            parse_queue_.pop_front();
        }

        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - job.req.start_time).count();

        TacticResult res;
        res.request_id = job.req.req.request_id;
        res.latency_us = static_cast<uint64_t>(elapsed);

        simdjson::padded_string padded(job.frame_json);
        parse_repl_response(parser, padded, job.worker_id, job.epoch, res);

        if (job.req.record_in_dag &&
            (res.status == ExecStatus::Ok || res.status == ExecStatus::ProofComplete) &&
            !res.goals.empty()) {
            const auto canon = canonicalizer.canonicalize(res.goals);
            res.state_hash = canon.hash;
            const auto ins = proof_dag_.upsert_transition(
                job.req.req.parent_node,
                job.req.req.payload,
                canon.hash,
                canon.canonical_text,
                res.next_state,
                res.latency_us);
            res.child_node = ins.node_id;
            if (ins.was_duplicate && job.req.req.parent_node != NodeId::Invalid) {
                res.status = ExecStatus::DuplicatePruned;
            }
        }

        if (job.req.callback) {
            job.req.callback(std::move(res));
        }
    }
}

void EpollReactor::drain_wakeup() {
    uint64_t val = 0;
    while (::read(wakeup_fd_, &val, sizeof(val)) > 0) {}
}

void EpollReactor::respawn_dead_workers() {
    for (uint32_t i = 0; i < workers_.size(); ++i) {
        auto& slot = workers_[i];
        if (slot->state() == WorkerState::Uninitialized) {
            header_cache_.clear_worker(static_cast<WorkerId>(i));
            worker_pipelines_[i].steps.clear();
            worker_pipelines_[i].has_active_env = false;
            worker_pipelines_[i].has_replay_ps = false;
            (void)slot->spawn(epoll_fd_);
        }
    }
}

void EpollReactor::fail_worker_pipeline(uint32_t wid, ExecStatus status, std::string msg) {
    auto& pipe = worker_pipelines_[wid];
    for (auto& step : pipe.steps) {
        if (step.role == PipelineRole::UserRequest && step.user_callback) {
            TacticResult res;
            res.request_id = step.req.request_id;
            res.status = status;
            res.error_message = msg;
            step.user_callback(std::move(res));
        }
    }
    pipe.steps.clear();
}

void EpollReactor::advance_worker_pipeline(uint32_t wid) {
    auto& slot = *workers_[wid];
    auto& pipe = worker_pipelines_[wid];
    if (pipe.steps.empty() || slot.state() != WorkerState::Idle) {
        return;
    }

    auto step = std::move(pipe.steps.front());
    pipe.steps.pop_front();

    if (step.role == PipelineRole::UserRequest) {
        if (step.req.kind == RequestKind::Command && pipe.has_active_env && !step.req.has_parent_env) {
            step.req.has_parent_env = true;
            step.req.local_env_id = pipe.active_env_id;
        } else if (step.req.kind == RequestKind::Tactic && pipe.has_replay_ps) {
            step.req.parent_state = GlobalStateHandle::pack(
                static_cast<WorkerId>(wid), slot.epoch(), pipe.last_replay_ps);
        }
        pipe.has_replay_ps = false;
    } else if (step.role == PipelineRole::PickleHeader) {
        step.req.local_env_id = pipe.active_env_id;
        step.req.has_parent_env = true;
    } else if (step.role == PipelineRole::ReplayStep) {
        if (step.req.kind == RequestKind::Command && pipe.has_active_env) {
            step.req.has_parent_env = true;
            step.req.local_env_id = pipe.active_env_id;
        } else if (step.req.kind == RequestKind::Tactic && pipe.has_replay_ps) {
            step.req.parent_state = GlobalStateHandle::pack(
                static_cast<WorkerId>(wid), slot.epoch(), pipe.last_replay_ps);
        }
    }

    const WorkerState target_wstate = step.worker_state;
    const bool record_in_dag = (step.role == PipelineRole::UserRequest);
    TacticRequest req_copy = step.req;
    auto step_ptr = std::make_shared<PipelineStep>(std::move(step));

    slot.submit(epoll_fd_, std::move(req_copy), [this, wid, step_ptr](TacticResult res) {
        {
            std::lock_guard lk(done_mu_);
            reactor_tasks_.push_back([this, wid, step_ptr, res = std::move(res)]() mutable {
                auto& slot = *workers_[wid];
                auto& pipe = worker_pipelines_[wid];

                if (step_ptr->role == PipelineRole::LoadHeader ||
                    step_ptr->role == PipelineRole::UnpickleHeader) {
                    if (res.status == ExecStatus::Ok || res.status == ExecStatus::ProofComplete) {
                        slot.set_loaded_header(step_ptr->header);
                        header_cache_.mark_used(static_cast<WorkerId>(wid), step_ptr->header);
                        if (res.has_env_id) {
                            pipe.active_env_id = res.env_id;
                            pipe.has_active_env = true;
                        }
                        advance_worker_pipeline(wid);
                    } else {
                        fail_worker_pipeline(wid, res.status, std::move(res.error_message));
                    }
                    return;
                }

                if (step_ptr->role == PipelineRole::PickleHeader) {
                    if (res.status == ExecStatus::Ok || res.status == ExecStatus::ProofComplete) {
                        (void)header_cache_.finish_pickle(step_ptr->header, static_cast<WorkerId>(wid));
                    } else {
                        header_cache_.abort_pickle(step_ptr->header, static_cast<WorkerId>(wid));
                    }
                    // Non-fatal if pickling fails; proceed with user request
                    advance_worker_pipeline(wid);
                    return;
                }

                if (step_ptr->role == PipelineRole::ReplayStep) {
                    if (res.status == ExecStatus::Ok || res.status == ExecStatus::ProofComplete) {
                        if (res.has_env_id) {
                            pipe.active_env_id = res.env_id;
                            pipe.has_active_env = true;
                        }
                        if (res.has_proof_state_id) {
                            pipe.last_replay_ps = res.proof_state_id;
                            pipe.has_replay_ps = true;
                        }
                        advance_worker_pipeline(wid);
                    } else {
                        pipe.has_replay_ps = false;
                        fail_worker_pipeline(wid, res.status, std::move(res.error_message));
                    }
                    return;
                }

                // PipelineRole::UserRequest
                if (res.status == ExecStatus::Ok || res.status == ExecStatus::ProofComplete) {
                    header_cache_.mark_used(static_cast<WorkerId>(wid), slot.loaded_header());
                    if (step_ptr->record_in_replay && res.next_state.is_valid()) {
                        if (step_ptr->is_root_cmd) {
                            replay_log_.record_root(
                                res.next_state,
                                step_ptr->header,
                                step_ptr->canonical_imports,
                                step_ptr->req.payload);
                        } else {
                            replay_log_.record_tactic(
                                step_ptr->replay_parent_handle,
                                res.next_state,
                                step_ptr->req.payload);
                        }
                    }
                }
                if (step_ptr->user_callback) {
                    step_ptr->user_callback(std::move(res));
                }
                advance_worker_pipeline(wid);
            });
        }
        if (wakeup_fd_ >= 0) {
            uint64_t one = 1;
            (void)::write(wakeup_fd_, &one, sizeof(one));
        }
    }, target_wstate, record_in_dag);
}

void EpollReactor::enqueue_command_pipeline(uint32_t wid, PendingSubmission&& item) {
    auto& slot = *workers_[wid];
    auto& pipe = worker_pipelines_[wid];
    const auto parsed = parse_and_hash_header(item.req.payload);

    if (parsed.hash != HeaderHash{0} && slot.loaded_header() != parsed.hash) {
        if (header_cache_.pickle_status(parsed.hash) == PickleStatus::Ready) {
            PipelineStep unpickle_step;
            unpickle_step.role = PipelineRole::UnpickleHeader;
            unpickle_step.worker_state = WorkerState::LoadingEnv;
            unpickle_step.header = parsed.hash;
            unpickle_step.req.kind = RequestKind::UnpickleEnv;
            unpickle_step.req.payload = header_cache_.final_pickle_path(parsed.hash).string();
            unpickle_step.req.timeout_ms = item.req.timeout_ms;
            pipe.steps.push_back(std::move(unpickle_step));
        } else {
            PipelineStep load_step;
            load_step.role = PipelineRole::LoadHeader;
            load_step.worker_state = WorkerState::LoadingEnv;
            load_step.header = parsed.hash;
            load_step.canonical_imports = parsed.canonical_imports;
            load_step.req.kind = RequestKind::Command;
            load_step.req.payload = parsed.canonical_imports;
            load_step.req.timeout_ms = item.req.timeout_ms;
            pipe.steps.push_back(std::move(load_step));

            if (cfg_.enable_shm_pickling &&
                header_cache_.try_begin_pickle(
                    parsed.hash, static_cast<WorkerId>(wid), parsed.canonical_imports)) {
                PipelineStep pickle_step;
                pickle_step.role = PipelineRole::PickleHeader;
                pickle_step.worker_state = WorkerState::Pickling;
                pickle_step.header = parsed.hash;
                pickle_step.req.kind = RequestKind::PickleEnv;
                pickle_step.req.payload =
                    header_cache_.temp_pickle_path(parsed.hash, static_cast<WorkerId>(wid)).string();
                pickle_step.req.timeout_ms = item.req.timeout_ms;
                pipe.steps.push_back(std::move(pickle_step));
            }
        }
    }

    PipelineStep user_step;
    user_step.role = PipelineRole::UserRequest;
    user_step.worker_state = WorkerState::Executing;
    user_step.header = parsed.hash;
    user_step.canonical_imports = parsed.canonical_imports;
    user_step.record_in_replay = true;
    user_step.is_root_cmd = true;
    user_step.req = std::move(item.req);
    if (parsed.hash != HeaderHash{0}) {
        user_step.req.payload = std::string(parsed.body);
    }
    user_step.user_callback = std::move(item.callback);
    pipe.steps.push_back(std::move(user_step));

    advance_worker_pipeline(wid);
}

void EpollReactor::enqueue_replay_pipeline(
    uint32_t wid,
    ReplayChain&& chain,
    PendingSubmission&& item) {
    auto& slot = *workers_[wid];
    auto& pipe = worker_pipelines_[wid];

    if (chain.header != HeaderHash{0} && slot.loaded_header() != chain.header) {
        if (header_cache_.pickle_status(chain.header) == PickleStatus::Ready) {
            PipelineStep unpickle_step;
            unpickle_step.role = PipelineRole::UnpickleHeader;
            unpickle_step.worker_state = WorkerState::LoadingEnv;
            unpickle_step.header = chain.header;
            unpickle_step.req.kind = RequestKind::UnpickleEnv;
            unpickle_step.req.payload = header_cache_.final_pickle_path(chain.header).string();
            unpickle_step.req.timeout_ms = item.req.timeout_ms;
            pipe.steps.push_back(std::move(unpickle_step));
        } else {
            PipelineStep load_step;
            load_step.role = PipelineRole::LoadHeader;
            load_step.worker_state = WorkerState::LoadingEnv;
            load_step.header = chain.header;
            load_step.canonical_imports = chain.canonical_imports;
            load_step.req.kind = RequestKind::Command;
            load_step.req.payload = chain.canonical_imports;
            load_step.req.timeout_ms = item.req.timeout_ms;
            pipe.steps.push_back(std::move(load_step));
        }
    }

    for (auto& rs : chain.steps) {
        PipelineStep rstep;
        rstep.role = PipelineRole::ReplayStep;
        rstep.worker_state = WorkerState::Replaying;
        rstep.req.kind = rs.kind;
        rstep.req.payload = std::move(rs.payload);
        rstep.req.timeout_ms = item.req.timeout_ms;
        pipe.steps.push_back(std::move(rstep));
    }

    PipelineStep user_step;
    user_step.role = PipelineRole::UserRequest;
    user_step.worker_state = WorkerState::Executing;
    user_step.record_in_replay = true;
    user_step.is_root_cmd = false;
    user_step.replay_parent_handle = item.req.parent_state;
    user_step.req = std::move(item.req);
    user_step.user_callback = std::move(item.callback);
    pipe.steps.push_back(std::move(user_step));

    advance_worker_pipeline(wid);
}

void EpollReactor::dispatch_pending() {
    std::lock_guard lk(sub_mu_);

    std::vector<bool> is_idle(workers_.size(), false);
    for (size_t i = 0; i < workers_.size(); ++i) {
        is_idle[i] = (workers_[i]->state() == WorkerState::Idle &&
                      worker_pipelines_[i].steps.empty());
    }

    // 1. Dispatch pinned requests (target specific WorkerId + epoch)
    for (uint32_t i = 0; i < workers_.size(); ++i) {
        auto& q = pending_per_worker_[i];
        auto& slot = *workers_[i];
        while (!q.empty()) {
            auto& front = q.front();
            if (front.req.parent_state.epoch() != slot.epoch()) {
                // Worker died/respawned -> attempt transparent ReplayLog recovery on any idle worker
                auto chain_opt = replay_log_.build_chain(front.req.parent_state);
                if (chain_opt.has_value()) {
                    const auto target_wid = header_cache_.select_worker(chain_opt->header, is_idle);
                    if (!target_wid.has_value()) {
                        break; // wait for an idle worker
                    }
                    const auto widx = static_cast<uint32_t>(*target_wid);
                    is_idle[widx] = false;
                    auto item = std::move(front);
                    q.pop_front();
                    enqueue_replay_pipeline(widx, std::move(*chain_opt), std::move(item));
                    continue;
                }

                TacticResult res;
                res.request_id = front.req.request_id;
                res.status = ExecStatus::WorkerCrash;
                res.error_message = "Target worker epoch mismatch and no replay chain found";
                auto cb = std::move(front.callback);
                q.pop_front();
                if (cb) cb(std::move(res));
                continue;
            }
            if (is_idle[i]) {
                is_idle[i] = false;
                auto item = std::move(front);
                q.pop_front();
                PipelineStep user_step;
                user_step.role = PipelineRole::UserRequest;
                user_step.worker_state = WorkerState::Executing;
                user_step.record_in_replay = true;
                user_step.is_root_cmd = false;
                user_step.replay_parent_handle = item.req.parent_state;
                user_step.req = std::move(item.req);
                user_step.user_callback = std::move(item.callback);
                worker_pipelines_[i].steps.push_back(std::move(user_step));
                advance_worker_pipeline(i);
            } else {
                break;
            }
        }
    }

    // 2. Dispatch unpinned requests via HeaderCache LRU affinity
    while (!pending_unpinned_.empty()) {
        auto& front = pending_unpinned_.front();
        HeaderHash target_hash{0};
        if (front.req.kind == RequestKind::Command) {
            target_hash = parse_and_hash_header(front.req.payload).hash;
        }
        const auto target_wid = header_cache_.select_worker(target_hash, is_idle);
        if (!target_wid.has_value()) {
            break;
        }
        const auto widx = static_cast<uint32_t>(*target_wid);
        is_idle[widx] = false;
        auto item = std::move(pending_unpinned_.front());
        pending_unpinned_.pop_front();
        enqueue_command_pipeline(widx, std::move(item));
    }
}

} // namespace lean_pool
