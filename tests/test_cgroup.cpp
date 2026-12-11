#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

#include "lean_pool/cgroup.hpp"

using namespace lean_pool;

namespace {

std::string read_text(const std::filesystem::path& p) {
    std::ifstream ifs(p);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

void write_text(const std::filesystem::path& p, const std::string& s) {
    std::ofstream ofs(p);
    ofs << s;
}

} // namespace

int main() {
    // 1. Test key-value parser on realistic cgroup v2 memory.events & cpu.stat
    const std::string mem_events =
        "low 0\n"
        "high 0\n"
        "max 14\n"
        "oom 3\n"
        "oom_kill 2\n"
        "oom_group_kill 0\n";
    assert(CgroupSlot::parse_kv_uint64(mem_events, "oom_kill") == 2);
    assert(CgroupSlot::parse_kv_uint64(mem_events, "max") == 14);
    assert(CgroupSlot::parse_kv_uint64(mem_events, "nonexistent") == 0);

    const std::string cpu_stat =
        "usage_usec 987654\n"
        "user_usec 800000\n"
        "system_usec 187654\n";
    assert(CgroupSlot::parse_kv_uint64(cpu_stat, "usage_usec") == 987654);

    // 2. Test CgroupSlot create / read / kill_all / destroy against a simulated slice dir
    const auto tmp_root = std::filesystem::temp_directory_path() /
        ("lean_pool_cg_test_" + std::to_string(::getpid()));
    const auto slice_dir = tmp_root / "worker_0";

    std::filesystem::create_directories(slice_dir);
    write_text(slice_dir / "cgroup.procs", "");
    write_text(slice_dir / "cgroup.kill", "");
    write_text(slice_dir / "memory.max", "");
    write_text(slice_dir / "memory.swap.max", "");
    write_text(slice_dir / "cpu.max", "");
    write_text(slice_dir / "memory.events", "low 0\noom_kill 4\n");
    write_text(slice_dir / "memory.current", "1048576\n");
    write_text(slice_dir / "cpu.stat", "usage_usec 42000\n");

    {
        CgroupSlot cg(slice_dir);
        const auto ec = cg.create(256ULL * 1024 * 1024, 50000, 100000);
        assert(!ec);
        assert(cg.is_active());
        assert(read_text(slice_dir / "memory.max") == "268435456");
        assert(read_text(slice_dir / "memory.swap.max") == "0");
        assert(read_text(slice_dir / "cpu.max") == "50000 100000");

        assert(cg.read_oom_kill_count() == 4);
        assert(cg.read_memory_current() == 1048576);
        assert(cg.read_cpu_usage_usec() == 42000);

        assert(!cg.kill_all());
        assert(read_text(slice_dir / "cgroup.kill") == "1");
    }

    std::filesystem::remove_all(tmp_root);
    std::cout << "test_cgroup passed!" << std::endl;
    return 0;
}
