#include <nanobind/nanobind.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/string_view.h>
#include <nanobind/stl/vector.h>

#include "lean_pool/daemon.hpp"

namespace nb = nanobind;
using namespace lean_pool;

NB_MODULE(_lean_pool_ext, m) {
    m.doc() = "C++20 parallel Lean 4 worker pool & proof-state DAG";

    nb::enum_<ExecStatus>(m, "ExecStatus")
        .value("Ok", ExecStatus::Ok)
        .value("ProofComplete", ExecStatus::ProofComplete)
        .value("LeanError", ExecStatus::LeanError)
        .value("Timeout", ExecStatus::Timeout)
        .value("OomKilled", ExecStatus::OomKilled)
        .value("WorkerCrash", ExecStatus::WorkerCrash)
        .value("ProtocolError", ExecStatus::ProtocolError)
        .value("DuplicatePruned", ExecStatus::DuplicatePruned);

    nb::enum_<RequestKind>(m, "RequestKind")
        .value("Command", RequestKind::Command)
        .value("Tactic", RequestKind::Tactic)
        .value("PickleEnv", RequestKind::PickleEnv)
        .value("UnpickleEnv", RequestKind::UnpickleEnv);

    nb::class_<PoolConfig>(m, "PoolConfig")
        .def(nb::init<>())
        .def_rw("num_workers", &PoolConfig::num_workers)
        .def_rw("repl_executable", &PoolConfig::repl_executable)
        .def_rw("repl_args", &PoolConfig::repl_args)
        .def_rw("working_dir", &PoolConfig::working_dir)
        .def_rw("default_timeout_ms", &PoolConfig::default_timeout_ms)
        .def_rw("cgroup_root", &PoolConfig::cgroup_root)
        .def_rw("require_cgroups", &PoolConfig::require_cgroups)
        .def_rw("worker_mem_max_bytes", &PoolConfig::worker_mem_max_bytes)
        .def_rw("enable_shm_pickling", &PoolConfig::enable_shm_pickling)
        .def_rw("shm_dir", &PoolConfig::shm_dir);

    nb::class_<TacticRequest>(m, "TacticRequest")
        .def(nb::init<>())
        .def_rw("request_id", &TacticRequest::request_id)
        .def_rw("kind", &TacticRequest::kind)
        .def_prop_rw(
            "parent_state",
            [](const TacticRequest& r) { return r.parent_state.raw; },
            [](TacticRequest& r, uint64_t raw) { r.parent_state = GlobalStateHandle{raw}; })
        .def_prop_rw(
            "parent_node",
            [](const TacticRequest& r) { return static_cast<uint32_t>(r.parent_node); },
            [](TacticRequest& r, uint32_t id) { r.parent_node = static_cast<NodeId>(id); })
        .def_rw("payload", &TacticRequest::payload)
        .def_rw("timeout_ms", &TacticRequest::timeout_ms);

    nb::class_<TacticResult>(m, "TacticResult")
        .def_ro("request_id", &TacticResult::request_id)
        .def_ro("status", &TacticResult::status)
        .def_prop_ro("next_state", [](const TacticResult& r) { return r.next_state.raw; })
        .def_prop_ro("child_node", [](const TacticResult& r) { return static_cast<uint32_t>(r.child_node); })
        .def_ro("latency_us", &TacticResult::latency_us)
        .def_ro("goals", &TacticResult::goals)
        .def_ro("error_message", &TacticResult::error_message);

    nb::class_<LeanPoolDaemon>(m, "LeanPoolDaemon")
        .def(nb::init<PoolConfig>())
        .def("start", &LeanPoolDaemon::start)
        .def("stop", &LeanPoolDaemon::stop)
        .def(
            "eval_one",
            [](LeanPoolDaemon& d, TacticRequest req) {
                nb::gil_scoped_release release;
                return d.eval_one(std::move(req));
            })
        .def(
            "eval_batch",
            [](LeanPoolDaemon& d, std::vector<TacticRequest> reqs) {
                nb::gil_scoped_release release;
                return d.eval_batch(std::move(reqs));
            })
        .def("dag_node_count", [](const LeanPoolDaemon& d) { return d.proof_dag().node_count(); })
        .def("dag_edge_count", [](const LeanPoolDaemon& d) { return d.proof_dag().edge_count(); })
        .def("dag_duplicates_pruned", [](const LeanPoolDaemon& d) {
            return d.proof_dag().duplicate_pruned_count();
        })
        .def("get_node_goals", [](const LeanPoolDaemon& d, uint32_t node_id) -> std::string_view {
            const DagNode* n = d.proof_dag().get_node(static_cast<NodeId>(node_id));
            return n ? n->canonical_goals : std::string_view{};
        });
}
