#include "lean_pool/uds_server.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>

#include <simdjson.h>

#include "lean_pool/framing.hpp"

namespace lean_pool {

namespace {
constexpr int kMaxEvents = 32;
} // namespace

UdsServer::UdsServer(LeanPoolDaemon& daemon, std::filesystem::path socket_path)
    : daemon_(daemon)
    , socket_path_(std::move(socket_path)) {}

UdsServer::~UdsServer() {
    stop();
}

bool UdsServer::start() {
    if (running_.exchange(true)) {
        return true;
    }

    std::error_code ec;
    std::filesystem::remove(socket_path_, ec);

    listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        running_ = false;
        return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const auto path_str = socket_path_.string();
    if (path_str.size() >= sizeof(addr.sun_path)) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        running_ = false;
        return false;
    }
    std::memcpy(addr.sun_path, path_str.c_str(), path_str.size() + 1);

    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 64) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        running_ = false;
        return false;
    }

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (epoll_fd_ < 0 || wakeup_fd_ < 0) {
        stop();
        return false;
    }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd_;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &ev);

    ev.data.fd = wakeup_fd_;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wakeup_fd_, &ev);

    thread_ = std::jthread([this](std::stop_token st) { serve_loop(st); });
    return true;
}

void UdsServer::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (thread_.joinable()) {
        thread_.request_stop();
        if (wakeup_fd_ >= 0) {
            uint64_t one = 1;
            (void)::write(wakeup_fd_, &one, sizeof(one));
        }
        thread_.join();
    }
    if (wakeup_fd_ >= 0) { ::close(wakeup_fd_); wakeup_fd_ = -1; }
    if (epoll_fd_ >= 0) { ::close(epoll_fd_); epoll_fd_ = -1; }
    if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }

    std::error_code ec;
    std::filesystem::remove(socket_path_, ec);
}

void UdsServer::serve_loop(std::stop_token stoken) {
    epoll_event events[kMaxEvents];
    std::unordered_map<int, std::string> client_bufs;

    while (!stoken.stop_requested()) {
        const int nfds = ::epoll_wait(epoll_fd_, events, kMaxEvents, 50);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (int i = 0; i < nfds; ++i) {
            const int fd = events[i].data.fd;
            if (fd == wakeup_fd_) {
                uint64_t val = 0;
                while (::read(wakeup_fd_, &val, sizeof(val)) > 0) {}
                continue;
            }
            if (fd == listen_fd_) {
                while (true) {
                    const int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (cfd < 0) break;
                    epoll_event cev{};
                    cev.events = EPOLLIN;
                    cev.data.fd = cfd;
                    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, cfd, &cev);
                    client_bufs.emplace(cfd, std::string{});
                }
                continue;
            }

            // Client fd readable
            char tmp[4096];
            bool close_client = false;
            while (true) {
                const ssize_t n = ::read(fd, tmp, sizeof(tmp));
                if (n > 0) {
                    client_bufs[fd].append(tmp, static_cast<size_t>(n));
                } else if (n == 0) {
                    close_client = true;
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else {
                    close_client = true;
                    break;
                }
            }

            auto& buf = client_bufs[fd];
            size_t pos = 0;
            while (true) {
                const size_t eol = buf.find('\n', pos);
                if (eol == std::string::npos) break;
                const std::string line = buf.substr(pos, eol - pos);
                pos = eol + 1;
                if (!line.empty()) {
                    handle_client_line(fd, line);
                }
            }
            if (pos > 0) {
                buf.erase(0, pos);
            }

            if (close_client) {
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
                ::close(fd);
                client_bufs.erase(fd);
            }
        }
    }

    for (auto& [cfd, _] : client_bufs) {
        ::close(cfd);
    }
}

void UdsServer::handle_client_line(int client_fd, const std::string& line) {
    thread_local simdjson::ondemand::parser parser;
    simdjson::padded_string padded(line);
    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) {
        const std::string err = "{\"status\":\"ProtocolError\",\"error\":\"Invalid JSON\"}\n";
        (void)::write(client_fd, err.data(), err.size());
        return;
    }

    std::string_view kind_sv = "tactic";
    uint64_t req_id = 0;
    uint64_t parent_state_raw = 0;
    uint64_t parent_node_raw = static_cast<uint64_t>(NodeId::Invalid);
    uint64_t timeout_ms = 2000;
    std::string_view payload;

    simdjson::ondemand::object obj;
    if (doc.get_object().get(obj) == simdjson::SUCCESS) {
        for (auto f : obj) {
            std::string_view k;
            if (f.unescaped_key().get(k) != simdjson::SUCCESS) continue;
            if (k == "kind") {
                if (f.value().get_string().get(kind_sv) != simdjson::SUCCESS) kind_sv = "tactic";
            } else if (k == "id") {
                if (f.value().get_uint64().get(req_id) != simdjson::SUCCESS) req_id = 0;
            } else if (k == "parent_state") {
                if (f.value().get_uint64().get(parent_state_raw) != simdjson::SUCCESS) parent_state_raw = 0;
            } else if (k == "parent_node") {
                if (f.value().get_uint64().get(parent_node_raw) != simdjson::SUCCESS) {
                    parent_node_raw = static_cast<uint64_t>(NodeId::Invalid);
                }
            } else if (k == "timeout_ms") {
                if (f.value().get_uint64().get(timeout_ms) != simdjson::SUCCESS) timeout_ms = 2000;
            } else if (k == "payload") {
                if (f.value().get_string().get(payload) != simdjson::SUCCESS) payload = {};
            }
        }
    }

    if (kind_sv == "stats") {
        const auto& dag = daemon_.proof_dag();
        const std::string resp = "{\"dag_nodes\":" + std::to_string(dag.node_count()) +
                                 ",\"dag_edges\":" + std::to_string(dag.edge_count()) +
                                 ",\"duplicates_pruned\":" + std::to_string(dag.duplicate_pruned_count()) +
                                 "}\n";
        (void)::write(client_fd, resp.data(), resp.size());
        return;
    }

    TacticRequest req;
    req.request_id = req_id;
    req.kind = (kind_sv == "cmd") ? RequestKind::Command : RequestKind::Tactic;
    req.parent_state = GlobalStateHandle{parent_state_raw};
    req.parent_node = static_cast<NodeId>(static_cast<uint32_t>(parent_node_raw));
    req.timeout_ms = static_cast<uint32_t>(timeout_ms);
    req.payload.assign(payload);

    const auto res = daemon_.eval_one(std::move(req));
    std::string out = "{\"id\":" + std::to_string(res.request_id) +
                      ",\"status\":" + std::to_string(static_cast<int>(res.status)) +
                      ",\"next_state\":" + std::to_string(res.next_state.raw) +
                      ",\"child_node\":" + std::to_string(static_cast<uint32_t>(res.child_node)) +
                      ",\"latency_us\":" + std::to_string(res.latency_us) +
                      ",\"error\":\"";
    append_json_escaped(res.error_message, out);
    out.append("\"}\n");
    (void)::write(client_fd, out.data(), out.size());
}

} // namespace lean_pool
