#include "lean_pool/daemon.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>

namespace lean_pool {

LeanPoolDaemon::LeanPoolDaemon(PoolConfig cfg)
    : reactor_(std::move(cfg)) {}

LeanPoolDaemon::~LeanPoolDaemon() {
    stop();
}

bool LeanPoolDaemon::start() {
    return reactor_.start();
}

void LeanPoolDaemon::stop() {
    reactor_.stop();
}

TacticResult LeanPoolDaemon::eval_one(TacticRequest req) {
    std::vector<TacticRequest> batch;
    batch.push_back(std::move(req));
    auto results = eval_batch(std::move(batch));
    return std::move(results[0]);
}

std::vector<TacticResult> LeanPoolDaemon::eval_batch(std::vector<TacticRequest> requests) {
    const size_t n = requests.size();
    std::vector<TacticResult> results(n);
    if (n == 0) {
        return results;
    }

    std::mutex mu;
    std::condition_variable cv;
    std::atomic<size_t> remaining{n};

    for (size_t i = 0; i < n; ++i) {
        reactor_.submit(std::move(requests[i]), [i, &results, &remaining, &mu, &cv](TacticResult res) {
            results[i] = std::move(res);
            if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard lk(mu);
                cv.notify_one();
            }
        });
    }

    std::unique_lock lk(mu);
    cv.wait(lk, [&remaining] { return remaining.load(std::memory_order_acquire) == 0; });
    return results;
}

} // namespace lean_pool
