#include <cassert>
#include <filesystem>
#include <iostream>
#include <vector>

#include "lean_pool/daemon.hpp"
#include "lean_pool/header_cache.hpp"

using namespace lean_pool;

int main() {
    // 1. Canonical import hashing: order- & comment-invariant
    const auto h1 = parse_and_hash_header(
        "-- leading comment\n"
        "import Mathlib.Tactic\n"
        "import Mathlib.Data.Nat.Basic\n"
        "import Mathlib.Tactic\n\n"
        "theorem foo : 1 + 1 = 2 := by sorry\n");
    const auto h2 = parse_and_hash_header(
        "/- block\ncomment -/\n"
        "import Mathlib.Data.Nat.Basic\n"
        "import Mathlib.Tactic -- inline comment\n"
        "theorem bar : True := by sorry\n");
    assert(h1.hash != HeaderHash{0});
    assert(h1.hash == h2.hash);
    assert(h1.canonical_imports == "import Mathlib.Data.Nat.Basic\nimport Mathlib.Tactic");
    assert(h1.body.starts_with("theorem foo"));

    // 2. End-to-end /dev/shm pickling + transparent ReplayLog recovery after worker crash
    PoolConfig cfg;
    cfg.num_workers = 2;
    cfg.repl_executable = MOCK_REPL_PATH;
    cfg.repl_args = {};
    cfg.default_timeout_ms = 500;
    cfg.enable_shm_pickling = true;
    cfg.shm_dir = "/dev/shm";

    LeanPoolDaemon daemon(cfg);
    assert(daemon.start());

    // Submit root theorem with imports -> triggers LoadHeader + PickleHeader + UserRequest
    TacticRequest root;
    root.request_id = 1;
    root.kind = RequestKind::Command;
    root.payload = "import Mock.Init\ntheorem t : 1 + 1 = 2 := by sorry";
    auto r_root = daemon.eval_one(std::move(root));
    assert(r_root.status == ExecStatus::Ok);
    assert(r_root.next_state.is_valid());

    // Verify /dev/shm pickle file was created
    const auto expected_hash = parse_and_hash_header("import Mock.Init\n").hash;
    const auto pickle_file = std::filesystem::path("/dev/shm") /
        ([&] {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "lean_pool_env_%016llx.olean",
                          static_cast<unsigned long long>(expected_hash));
            return std::string(buf);
        }());
    assert(std::filesystem::exists(pickle_file));

    // Advance one tactic step
    TacticRequest t1;
    t1.request_id = 2;
    t1.kind = RequestKind::Tactic;
    t1.parent_state = r_root.next_state;
    t1.payload = "intro h";
    auto r_t1 = daemon.eval_one(std::move(t1));
    assert(r_t1.status == ExecStatus::Ok);
    assert(r_t1.next_state.is_valid());

    // Crash that worker using another tactic on the same worker
    TacticRequest t_crash;
    t_crash.request_id = 3;
    t_crash.kind = RequestKind::Tactic;
    t_crash.parent_state = r_t1.next_state;
    t_crash.payload = "crash";
    auto r_crash = daemon.eval_one(std::move(t_crash));
    assert(r_crash.status == ExecStatus::WorkerCrash);

    // Now use the ORPHANED handle r_t1.next_state (stale epoch)!
    // Reactor should transparently unpickle from /dev/shm, replay [root, "intro h"], and run "rfl"
    TacticRequest t_recover;
    t_recover.request_id = 4;
    t_recover.kind = RequestKind::Tactic;
    t_recover.parent_state = r_t1.next_state;
    t_recover.payload = "rfl";
    auto r_recover = daemon.eval_one(std::move(t_recover));
    assert(r_recover.status == ExecStatus::ProofComplete);

    daemon.stop();
    // Cleanup verified on stop()
    assert(!std::filesystem::exists(pickle_file));

    std::cout << "test_header_replay passed!" << std::endl;
    return 0;
}
