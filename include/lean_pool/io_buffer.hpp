#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <simdjson.h>

namespace lean_pool {

/**
 * @brief Contiguous read buffer that preserves >= SIMDJSON_PADDING (64B)
 *        zeroed trailing bytes past write_pos_ for zero-copy simdjson parsing.
 */
class IoReadBuffer {
public:
    static constexpr size_t kPadding = simdjson::SIMDJSON_PADDING;

    explicit IoReadBuffer(size_t initial_capacity = 65536) {
        buf_.resize(std::max(initial_capacity, size_t{4096}) + kPadding, '\0');
    }

    [[nodiscard]] std::span<char> prepare_write(size_t min_bytes = 8192) {
        if (read_pos_ == write_pos_) {
            read_pos_ = 0;
            write_pos_ = 0;
        } else if (read_pos_ > 0 && (buf_.size() - write_pos_ < min_bytes + kPadding)) {
            const size_t unread = write_pos_ - read_pos_;
            std::memmove(buf_.data(), buf_.data() + read_pos_, unread);
            read_pos_ = 0;
            write_pos_ = unread;
        }

        if (buf_.size() - write_pos_ < min_bytes + kPadding) {
            const size_t new_cap = std::max(buf_.size() * 2, write_pos_ + min_bytes + kPadding);
            buf_.resize(new_cap, '\0');
        }
        return {buf_.data() + write_pos_, buf_.size() - write_pos_ - kPadding};
    }

    void commit_write(size_t n) noexcept {
        write_pos_ += n;
        std::memset(buf_.data() + write_pos_, 0, kPadding);
    }

    [[nodiscard]] std::string_view unread_view() const noexcept {
        return {buf_.data() + read_pos_, write_pos_ - read_pos_};
    }

    [[nodiscard]] simdjson::padded_string_view padded_slice(size_t rel_offset, size_t len) const noexcept {
        const size_t abs_start = read_pos_ + rel_offset;
        return simdjson::padded_string_view(buf_.data() + abs_start, len, buf_.size() - abs_start);
    }

    void consume(size_t n) noexcept {
        read_pos_ += n;
        if (read_pos_ >= write_pos_) {
            read_pos_ = 0;
            write_pos_ = 0;
        }
    }

    void clear() noexcept {
        read_pos_ = 0;
        write_pos_ = 0;
    }

    [[nodiscard]] size_t unread_bytes() const noexcept { return write_pos_ - read_pos_; }

private:
    std::vector<char> buf_;
    size_t read_pos_{0};
    size_t write_pos_{0};
};

/**
 * @brief Non-blocking write buffer for outgoing stdin pipe data.
 */
class IoWriteQueue {
public:
    void append(std::string_view data) {
        if (offset_ == data_.size()) {
            data_.clear();
            offset_ = 0;
        }
        data_.append(data);
    }

    [[nodiscard]] std::string_view pending() const noexcept {
        return std::string_view(data_).substr(offset_);
    }

    void consume(size_t n) noexcept {
        offset_ += n;
        if (offset_ >= data_.size()) {
            data_.clear();
            offset_ = 0;
        } else if (offset_ > 65536 && offset_ > data_.size() / 2) {
            data_.erase(0, offset_);
            offset_ = 0;
        }
    }

    [[nodiscard]] bool empty() const noexcept { return offset_ >= data_.size(); }

    void clear() noexcept {
        data_.clear();
        offset_ = 0;
    }

private:
    std::string data_;
    size_t offset_{0};
};

} // namespace lean_pool
