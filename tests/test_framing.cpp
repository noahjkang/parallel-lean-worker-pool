#include <cassert>
#include <cstring>
#include <iostream>
#include <string>

#include "lean_pool/framing.hpp"
#include "lean_pool/io_buffer.hpp"

using namespace lean_pool;

int main() {
    // 1. Test GlobalStateHandle packing
    const auto h = GlobalStateHandle::pack(static_cast<WorkerId>(7), 42, 123456);
    assert(h.is_valid());
    assert(static_cast<uint32_t>(h.worker_id()) == 7);
    assert(h.epoch() == 42);
    assert(h.local_id() == 123456);

    // 2. Test IoReadBuffer + partial frame scanning
    IoReadBuffer buf(128);
    const std::string part1 = R"({"proofState": 3, )";
    const std::string part2 = R"("goals": ["⊢ True"]})" "\n\n";

    auto s1 = buf.prepare_write(part1.size());
    std::memcpy(s1.data(), part1.data(), part1.size());
    buf.commit_write(part1.size());

    auto scan1 = scan_blank_line_frame(buf.unread_view(), 1024 * 1024);
    assert(scan1.status == FrameScanResult::Status::Incomplete);

    auto s2 = buf.prepare_write(part2.size());
    std::memcpy(s2.data(), part2.data(), part2.size());
    buf.commit_write(part2.size());

    auto scan2 = scan_blank_line_frame(buf.unread_view(), 1024 * 1024);
    assert(scan2.status == FrameScanResult::Status::Complete);

    // 3. Test simdjson zero-copy parse
    simdjson::ondemand::parser parser;
    TacticResult res;
    parse_repl_response(
        parser,
        buf.padded_slice(scan2.frame_start, scan2.frame_len),
        static_cast<WorkerId>(2),
        5,
        res);
    buf.consume(scan2.total_consumed);

    assert(res.status == ExecStatus::Ok);
    assert(res.has_proof_state_id);
    assert(res.proof_state_id == 3);
    assert(res.goals.size() == 1);
    assert(res.goals[0] == "⊢ True");
    assert(static_cast<uint32_t>(res.next_state.worker_id()) == 2);
    assert(res.next_state.epoch() == 5);
    assert(res.next_state.local_id() == 3);
    assert(buf.unread_bytes() == 0);

    // 4. Test request serialization escaping
    TacticRequest req;
    req.kind = RequestKind::Tactic;
    req.parent_state = h;
    req.payload = "have h : \"a\" = \"a\" := rfl\nsimp";
    std::string out;
    serialize_repl_request(req, out);
    assert(out.find("\\\"a\\\"") != std::string::npos);
    assert(out.find("\\nsimp") != std::string::npos);
    assert(out.ends_with("\n\n"));

    std::cout << "test_framing passed!" << std::endl;
    return 0;
}
