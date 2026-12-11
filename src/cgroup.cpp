#include "lean_pool/cgroup.hpp"

#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace lean_pool {

CgroupSlot::CgroupSlot(std::filesystem::path slice_dir)
    : dir_(std::move(slice_dir)) {}

CgroupSlot::~CgroupSlot() {
    destroy();
}

std::error_code CgroupSlot::write_file_str(const std::filesystem::path& p, std::string_view content) noexcept {
    const int fd = ::open(p.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::error_code(errno, std::system_category());
    }
    const ssize_t n = ::write(fd, content.data(), content.size());
    const int saved_errno = (n < 0) ? errno : 0;
    ::close(fd);
    if (n < 0) {
        return std::error_code(saved_errno, std::system_category());
    }
    return {};
}

bool CgroupSlot::read_fd_into(int fd, char* buf, size_t cap, size_t& out_len) noexcept {
    if (fd < 0 || cap == 0) {
        return false;
    }
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        return false;
    }
    const ssize_t n = ::read(fd, buf, cap - 1);
    if (n <= 0) {
        return false;
    }
    buf[n] = '\0';
    out_len = static_cast<size_t>(n);
    return true;
}

uint64_t CgroupSlot::parse_kv_uint64(std::string_view text, std::string_view key) noexcept {
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t eol = text.find('\n', pos);
        const std::string_view line = (eol == std::string_view::npos)
            ? text.substr(pos)
            : text.substr(pos, eol - pos);

        if (line.size() > key.size() + 1 &&
            line.compare(0, key.size(), key) == 0 &&
            (line[key.size()] == ' ' || line[key.size()] == '\t')) {
            std::string_view val_sv = line.substr(key.size() + 1);
            while (!val_sv.empty() && (val_sv.front() == ' ' || val_sv.front() == '\t')) {
                val_sv.remove_prefix(1);
            }
            uint64_t val = 0;
            const auto [ptr, ec] = std::from_chars(val_sv.data(), val_sv.data() + val_sv.size(), val);
            if (ec == std::errc()) {
                return val;
            }
        }

        if (eol == std::string_view::npos) {
            break;
        }
        pos = eol + 1;
    }
    return 0;
}

std::error_code CgroupSlot::create(
    uint64_t mem_max_bytes,
    uint64_t cpu_quota_us,
    uint64_t cpu_period_us) {
    destroy();
    if (dir_.empty()) {
        return std::make_error_code(std::errc::invalid_argument);
    }

    std::error_code ec;
    const auto parent = dir_.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return ec;
        }
        // Best-effort enable memory + cpu controllers in parent's subtree_control
        (void)write_file_str(parent / "cgroup.subtree_control", "+memory +cpu");
    }

    std::filesystem::create_directory(dir_, ec);
    if (ec && ec != std::errc::file_exists) {
        return ec;
    }

    if (mem_max_bytes > 0) {
        ec = write_file_str(dir_ / "memory.max", std::to_string(mem_max_bytes));
        if (ec) {
            destroy();
            return ec;
        }
        // Best-effort disable swap for this worker slice
        (void)write_file_str(dir_ / "memory.swap.max", "0");
    }

    if (cpu_quota_us > 0 && cpu_period_us > 0) {
        const std::string quota = std::to_string(cpu_quota_us) + " " + std::to_string(cpu_period_us);
        (void)write_file_str(dir_ / "cpu.max", quota);
    }

    procs_fd_ = ::open((dir_ / "cgroup.procs").c_str(), O_WRONLY | O_CLOEXEC);
    if (procs_fd_ < 0) {
        const int saved = errno;
        destroy();
        return std::error_code(saved, std::system_category());
    }

    kill_fd_ = ::open((dir_ / "cgroup.kill").c_str(), O_WRONLY | O_CLOEXEC);
    mem_events_fd_ = ::open((dir_ / "memory.events").c_str(), O_RDONLY | O_CLOEXEC);
    mem_current_fd_ = ::open((dir_ / "memory.current").c_str(), O_RDONLY | O_CLOEXEC);
    cpu_stat_fd_ = ::open((dir_ / "cpu.stat").c_str(), O_RDONLY | O_CLOEXEC);

    active_ = true;
    return {};
}

std::error_code CgroupSlot::attach_pid(pid_t pid) noexcept {
    if (!active_ || procs_fd_ < 0 || pid <= 0) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), pid);
    if (ec != std::errc()) {
        return std::make_error_code(ec);
    }
    const ssize_t n = ::write(procs_fd_, buf, static_cast<size_t>(ptr - buf));
    if (n < 0) {
        return std::error_code(errno, std::system_category());
    }
    return {};
}

std::error_code CgroupSlot::kill_all() noexcept {
    if (!active_ || kill_fd_ < 0) {
        return std::make_error_code(std::errc::not_supported);
    }
    const char one = '1';
    const ssize_t n = ::write(kill_fd_, &one, 1);
    if (n < 0) {
        return std::error_code(errno, std::system_category());
    }
    return {};
}

void CgroupSlot::destroy() noexcept {
    if (active_ && kill_fd_ >= 0) {
        (void)kill_all();
    }
    if (procs_fd_ >= 0) { ::close(procs_fd_); procs_fd_ = -1; }
    if (kill_fd_ >= 0) { ::close(kill_fd_); kill_fd_ = -1; }
    if (mem_events_fd_ >= 0) { ::close(mem_events_fd_); mem_events_fd_ = -1; }
    if (mem_current_fd_ >= 0) { ::close(mem_current_fd_); mem_current_fd_ = -1; }
    if (cpu_stat_fd_ >= 0) { ::close(cpu_stat_fd_); cpu_stat_fd_ = -1; }

    if (active_ && !dir_.empty()) {
        std::error_code ec;
        std::filesystem::remove(dir_, ec);
    }
    active_ = false;
}

uint64_t CgroupSlot::read_memory_current() const noexcept {
    char buf[64];
    size_t len = 0;
    if (!read_fd_into(mem_current_fd_, buf, sizeof(buf), len)) {
        return 0;
    }
    uint64_t val = 0;
    (void)std::from_chars(buf, buf + len, val);
    return val;
}

uint64_t CgroupSlot::read_oom_kill_count() const noexcept {
    char buf[512];
    size_t len = 0;
    if (!read_fd_into(mem_events_fd_, buf, sizeof(buf), len)) {
        return 0;
    }
    return parse_kv_uint64({buf, len}, "oom_kill");
}

uint64_t CgroupSlot::read_cpu_usage_usec() const noexcept {
    char buf[512];
    size_t len = 0;
    if (!read_fd_into(cpu_stat_fd_, buf, sizeof(buf), len)) {
        return 0;
    }
    return parse_kv_uint64({buf, len}, "usage_usec");
}

} // namespace lean_pool
