#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>

#include "lean_pool/daemon.hpp"

namespace lean_pool {

/**
 * @brief Non-blocking AF_UNIX SOCK_STREAM server exposing LeanPoolDaemon
 *        over newline-delimited JSON requests/responses.
 */
class UdsServer {
public:
    UdsServer(LeanPoolDaemon& daemon, std::filesystem::path socket_path);
    ~UdsServer();

    UdsServer(const UdsServer&) = delete;
    UdsServer& operator=(const UdsServer&) = delete;

    bool start();
    void stop();

    [[nodiscard]] const std::filesystem::path& socket_path() const noexcept { return socket_path_; }

private:
    void serve_loop(std::stop_token stoken);
    void handle_client_line(int client_fd, const std::string& line);

    LeanPoolDaemon& daemon_;
    std::filesystem::path socket_path_;
    int listen_fd_{-1};
    int epoll_fd_{-1};
    int wakeup_fd_{-1};
    std::atomic<bool> running_{false};
    std::jthread thread_;
};

} // namespace lean_pool
