#pragma once

#include <future>
#include <vector>

#include "lean_pool/reactor.hpp"
#include "lean_pool/types.hpp"

namespace lean_pool {

class LeanPoolDaemon {
public:
    explicit LeanPoolDaemon(PoolConfig cfg);
    ~LeanPoolDaemon();

    bool start();
    void stop();

    [[nodiscard]] TacticResult eval_one(TacticRequest req);
    [[nodiscard]] std::vector<TacticResult> eval_batch(std::vector<TacticRequest> requests);

    [[nodiscard]] const ProofDag& proof_dag() const noexcept { return reactor_.proof_dag(); }
    [[nodiscard]] const HeaderCache& header_cache() const noexcept { return reactor_.header_cache(); }

private:
    EpollReactor reactor_;
};

} // namespace lean_pool
