#include <iostream>

#include "lean_pool/daemon.hpp"

int main() {
    lean_pool::PoolConfig cfg;
    cfg.num_workers = 2;

    lean_pool::LeanPoolDaemon daemon(cfg);
    std::cout << "lean_pool_cli initialized (Phase 1 core). Configure repl_executable to run." << std::endl;
    return 0;
}
