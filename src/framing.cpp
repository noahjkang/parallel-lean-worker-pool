#include "lean_pool/framing.hpp"

#include <cstdio>

namespace lean_pool {

FrameScanResult scan_blank_line_frame(
    std::string_view data,
    size_t max_frame_bytes) noexcept {
    // Skip any leading blank lines / whitespace between frames
    size_t start = 0;
    while (start < data.size() && (data[start] == '\n' || data[start] == '\r')) {
        ++start;
    }
    if (start == data.size()) {
        return {FrameScanResult::Status::Incomplete, 0, 0, start};
    }

    // Search for "\n\n" or "\r\n\r\n" starting at `start`
    for (size_t i = start; i + 1 < data.size(); ++i) {
        if (data[i] == '\n' && data[i + 1] == '\n') {
            const size_t len = i - start;
            if (len > max_frame_bytes) {
                return {FrameScanResult::Status::Overflow, start, len, i + 2};
            }
            return {FrameScanResult::Status::Complete, start, len, i + 2};
        }
        if (i + 3 < data.size() &&
            data[i] == '\r' && data[i + 1] == '\n' &&
            data[i + 2] == '\r' && data[i + 3] == '\n') {
            const size_t len = i - start;
            if (len > max_frame_bytes) {
                return {FrameScanResult::Status::Overflow, start, len, i + 4};
            }
            return {FrameScanResult::Status::Complete, start, len, i + 4};
        }
    }

    if (data.size() - start > max_frame_bytes) {
        return {FrameScanResult::Status::Overflow, start, data.size() - start, data.size()};
    }
    return {FrameScanResult::Status::Incomplete, start, 0, start};
}

void append_json_escaped(std::string_view raw, std::string& out) {
    out.reserve(out.size() + raw.size() + 8);
    for (unsigned char c : raw) {
        switch (c) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b");  break;
            case '\f': out.append("\\f");  break;
            case '\n': out.append("\\n");  break;
            case '\r': out.append("\\r");  break;
            case '\t': out.append("\\t");  break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out.append(buf, 6);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
}

void serialize_repl_request(const TacticRequest& req, std::string& out) {
    out.push_back('{');
    switch (req.kind) {
        case RequestKind::Command:
            out.append("\"cmd\":\"");
            append_json_escaped(req.payload, out);
            out.push_back('"');
            if (req.has_parent_env) {
                out.append(",\"env\":");
                out.append(std::to_string(req.local_env_id));
            }
            break;

        case RequestKind::Tactic:
            out.append("\"tactic\":\"");
            append_json_escaped(req.payload, out);
            out.append("\",\"proofState\":");
            out.append(std::to_string(req.parent_state.local_id()));
            break;

        case RequestKind::PickleEnv:
            out.append("\"pickleTo\":\"");
            append_json_escaped(req.payload, out);
            out.append("\",\"env\":");
            out.append(std::to_string(req.local_env_id));
            break;

        case RequestKind::UnpickleEnv:
            out.append("\"unpickleEnvFrom\":\"");
            append_json_escaped(req.payload, out);
            out.push_back('"');
            break;
    }
    out.append("}\n\n");
}

void parse_repl_response(
    simdjson::ondemand::parser& parser,
    simdjson::padded_string_view json_frame,
    WorkerId worker_id,
    uint32_t epoch,
    TacticResult& out) noexcept {
    simdjson::ondemand::document doc;
    auto err = parser.iterate(json_frame).get(doc);
    if (err != simdjson::SUCCESS) {
        out.status = ExecStatus::ProtocolError;
        out.error_message = simdjson::error_message(err);
        return;
    }

    simdjson::ondemand::object obj;
    if (doc.get_object().get(obj) != simdjson::SUCCESS) {
        out.status = ExecStatus::ProtocolError;
        out.error_message = "Expected top-level JSON object from repl";
        return;
    }

    bool has_error = false;
    out.goals.clear();
    out.error_message.clear();
    out.has_env_id = false;
    out.has_proof_state_id = false;

    for (auto field : obj) {
        std::string_view key;
        if (field.unescaped_key().get(key) != simdjson::SUCCESS) {
            continue;
        }

        if (key == "env") {
            uint64_t v = 0;
            if (field.value().get_uint64().get(v) == simdjson::SUCCESS) {
                out.env_id = static_cast<uint32_t>(v);
                out.has_env_id = true;
            }
        } else if (key == "proofState") {
            uint64_t v = 0;
            if (field.value().get_uint64().get(v) == simdjson::SUCCESS) {
                out.proof_state_id = static_cast<uint32_t>(v);
                out.has_proof_state_id = true;
            }
        } else if (key == "goals") {
            simdjson::ondemand::array arr;
            if (field.value().get_array().get(arr) == simdjson::SUCCESS) {
                for (auto elem : arr) {
                    std::string_view g;
                    if (elem.get_string().get(g) == simdjson::SUCCESS) {
                        out.goals.emplace_back(g);
                    }
                }
            }
        } else if (key == "message") {
            std::string_view msg;
            if (field.value().get_string().get(msg) == simdjson::SUCCESS) {
                has_error = true;
                out.error_message.assign(msg);
            }
        } else if (key == "messages") {
            simdjson::ondemand::array msgs;
            if (field.value().get_array().get(msgs) == simdjson::SUCCESS) {
                for (auto m : msgs) {
                    simdjson::ondemand::object mobj;
                    if (m.get_object().get(mobj) != simdjson::SUCCESS) {
                        continue;
                    }
                    std::string_view sev;
                    std::string_view data;
                    for (auto mf : mobj) {
                        std::string_view mkey;
                        if (mf.unescaped_key().get(mkey) != simdjson::SUCCESS) {
                            continue;
                        }
                        if (mkey == "severity") {
                            if (mf.value().get_string().get(sev) != simdjson::SUCCESS) {
                                sev = {};
                            }
                        } else if (mkey == "data") {
                            if (mf.value().get_string().get(data) != simdjson::SUCCESS) {
                                data = {};
                            }
                        }
                    }
                    if (sev == "error") {
                        has_error = true;
                        if (!out.error_message.empty()) {
                            out.error_message.push_back('\n');
                        }
                        out.error_message.append(data);
                    }
                }
            }
        }
    }

    if (has_error) {
        out.status = ExecStatus::LeanError;
        out.next_state = GlobalStateHandle::invalid();
        return;
    }

    if (out.has_proof_state_id) {
        out.next_state = GlobalStateHandle::pack(worker_id, epoch, out.proof_state_id);
        out.status = out.goals.empty() ? ExecStatus::ProofComplete : ExecStatus::Ok;
    } else if (out.has_env_id) {
        out.next_state = GlobalStateHandle::pack(worker_id, epoch, out.env_id);
        out.status = ExecStatus::Ok;
    } else {
        out.next_state = GlobalStateHandle::invalid();
        out.status = ExecStatus::Ok;
    }
}

} // namespace lean_pool
