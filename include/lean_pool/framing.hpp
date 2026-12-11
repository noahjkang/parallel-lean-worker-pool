#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include <simdjson.h>

#include "lean_pool/types.hpp"

namespace lean_pool {

struct FrameScanResult {
    enum class Status : uint8_t {
        Incomplete,
        Complete,
        Overflow
    };

    Status status{Status::Incomplete};
    size_t frame_start{0};   // relative offset to start of JSON payload (skips leading blanks)
    size_t frame_len{0};     // byte length of JSON payload
    size_t total_consumed{0}; // bytes to advance past delimiter
};

/**
 * @brief Scans blank-line-delimited (`\n\n` or `\r\n\r\n`) JSON frames.
 */
[[nodiscard]] FrameScanResult scan_blank_line_frame(
    std::string_view data,
    size_t max_frame_bytes) noexcept;

/**
 * @brief Appends a JSON-escaped string (without surrounding quotes) to `out`.
 */
void append_json_escaped(std::string_view raw, std::string& out);

/**
 * @brief Serializes a TacticRequest as a `repl` JSON command terminated by `\n\n`.
 */
void serialize_repl_request(const TacticRequest& req, std::string& out);

/**
 * @brief Parses a single `repl` JSON response frame using simdjson On-Demand.
 */
void parse_repl_response(
    simdjson::ondemand::parser& parser,
    simdjson::padded_string_view json_frame,
    WorkerId worker_id,
    uint32_t epoch,
    TacticResult& out) noexcept;

} // namespace lean_pool
