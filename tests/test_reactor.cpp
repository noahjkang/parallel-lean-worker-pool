#include <cassert>
#include <iostream>
#include <vector>

#include "lean_pool/daemon.hpp"

using namespace lean_pool;

int main() {
    PoolConfig cfg;
    cfg.num_workers = 4;
    cfg.repl_executable = MOCK_REPL_PATH;
    cfg.repl_args = {};
    cfg.default_timeout_ms = 500;

    LeanPoolDaemon daemon(cfg);
    assert(daemon.start());

    // 1. Parallel batch of root commands across 4 workers
    std::vector<TacticRequest> init_reqs;
    for (uint64_t i = 0; i < 8; ++i) {
        TacticRequest r;
        r.request_id = i;
        r.kind = RequestKind::Command;
        r.payload = "theorem t : 1 + 1 = 2 := by sorry";
        init_reqs.push_back(std::move(r));
    }

    auto init_res = daemon.eval_batch(std::move(init_reqs));
    assert(init_res.size() == 8);
    for (const auto& r : init_res) {
        assert(r.status == ExecStatus::Ok);
        assert(r.next_state.is_valid());
    }

    // 2. Follow-up tactic batch: mix of ProofComplete, LeanError, Timeout, and Crash
    std::vector<TacticRequest> tac_reqs;
    {
        TacticRequest r;
        r.request_id = 100;
        r.kind = RequestKind::Tactic;
        r.parent_state = init_res[0].next_state;
        r.payload = "rfl";
        tac_reqs.push_back(std::move(r));
    }
    {
        TacticRequest r;
        r.request_id = 101;
        r.kind = RequestKind::Tactic;
        r.parent_state = init_res[1].next_state;
        r.payload = "fail";
        tac_reqs.push_back(std::move(r));
    }
    {
        TacticRequest r;
        r.request_id = 102;
        r.kind = RequestKind::Tactic;
        r.parent_state = init_res[2].next_state;
        r.payload = "hang";
        r.timeout_ms = 120;
        tac_reqs.push_back(std::move(r));
    }
    {
        TacticRequest r;
        r.request_id = 103;
        r.kind = RequestKind::Tactic;
        r.parent_state = init_res[3].next_state;
        r.payload = "crash";
        tac_reqs.push_back(std::move(r));
    }

    auto tac_res = daemon.eval_batch(std::move(tac_reqs));
    assert(tac_res[0].status == ExecStatus::ProofComplete);
    assert(tac_res[1].status == ExecStatus::LeanError);
    assert(tac_res[2].status == ExecStatus::Timeout);
    assert(tac_res[3].status == ExecStatus::WorkerCrash);

    // 3. Verify crashed/timed-out workers respawned and can serve fresh requests
    std::vector<TacticRequest> recovery_reqs;
    for (uint64_t i = 0; i < 4; ++i) {
        TacticRequest r;
        r.request_id = 200 + i;
        r.kind = RequestKind::Command;
        r.payload = "example : True := by sorry";
        recovery_reqs.push_back(std::move(r));
    }
    auto rec_res = daemon.eval_batch(std::move(recovery_reqs));
    for (const auto& r : rec_res) {
        assert(r.status == ExecStatus::Ok);
        assert(r.next_state.is_valid());
    }

    daemon.stop();
    std::cout << "test_reactor passed!" << std::endl;
    return 0;
}
