#include <cassert>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "lean_pool/uds_server.hpp"

using namespace lean_pool;

int main() {
    PoolConfig cfg;
    cfg.num_workers = 2;
    cfg.repl_executable = MOCK_REPL_PATH;
    cfg.repl_args = {};
    cfg.default_timeout_ms = 500;

    LeanPoolDaemon daemon(cfg);
    assert(daemon.start());

    const auto sock_path = std::filesystem::temp_directory_path() /
        ("lean_pool_uds_test_" + std::to_string(::getpid()) + ".sock");
    UdsServer server(daemon, sock_path);
    assert(server.start());

    const int cfd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    assert(cfd >= 0);

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const auto s = sock_path.string();
    std::memcpy(addr.sun_path, s.c_str(), s.size() + 1);
    assert(::connect(cfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    const std::string req = R"({"id":7,"kind":"cmd","payload":"theorem t : 1+1=2 := by sorry"})" "\n";
    assert(::write(cfd, req.data(), req.size()) == static_cast<ssize_t>(req.size()));

    char buf[1024];
    const ssize_t n = ::read(cfd, buf, sizeof(buf) - 1);
    assert(n > 0);
    buf[n] = '\0';
    const std::string resp(buf, static_cast<size_t>(n));
    assert(resp.find("\"id\":7") != std::string::npos);
    assert(resp.find("\"status\":0") != std::string::npos);

    const std::string stats_req = R"({"kind":"stats"})" "\n";
    assert(::write(cfd, stats_req.data(), stats_req.size()) == static_cast<ssize_t>(stats_req.size()));
    const ssize_t sn = ::read(cfd, buf, sizeof(buf) - 1);
    assert(sn > 0);
    buf[sn] = '\0';
    assert(std::string(buf, static_cast<size_t>(sn)).find("\"dag_nodes\":1") != std::string::npos);

    ::close(cfd);
    server.stop();
    daemon.stop();

    std::cout << "test_uds_server passed!" << std::endl;
    return 0;
}
