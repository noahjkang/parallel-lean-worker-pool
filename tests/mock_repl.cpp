#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>

int main() {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);

    std::string line;
    std::string frame;
    int next_ps = 0;

    auto extract_string_field = [](const std::string& req, const std::string& key) -> std::string {
        const std::string pat = "\"" + key + "\":\"";
        const size_t pos = req.find(pat);
        if (pos == std::string::npos) return {};
        const size_t start = pos + pat.size();
        const size_t end = req.find('"', start);
        if (end == std::string::npos) return {};
        return req.substr(start, end - start);
    };

    auto handle_frame = [&](const std::string& req) {
        if (req.find("\"pickleTo\"") != std::string::npos) {
            const auto path = extract_string_field(req, "pickleTo");
            if (!path.empty()) {
                std::ofstream ofs(path, std::ios::binary);
                ofs << "MOCK_OLEAN_PICKLE";
            }
            std::cout << R"({"env": 0})" << "\n\n" << std::flush;
            return;
        }
        if (req.find("\"unpickleEnvFrom\"") != std::string::npos) {
            std::cout << R"({"env": 0})" << "\n\n" << std::flush;
            return;
        }
        if (req.find("\"hang\"") != std::string::npos) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            return;
        }
        if (req.find("\"crash\"") != std::string::npos) {
            std::_Exit(137);
        }
        if (req.find("\"fail\"") != std::string::npos) {
            std::cout << R"({"message": "tactic 'fail' failed"})" << "\n\n" << std::flush;
            return;
        }
        if (req.find("\"rfl\"") != std::string::npos) {
            std::cout << R"({"proofState": )" << next_ps++ << R"(, "goals": []})" << "\n\n" << std::flush;
            return;
        }
        if (req.find("\"cmd\"") != std::string::npos) {
            std::cout << R"({"env": 0, "proofState": )" << next_ps++
                      << R"(, "goals": ["⊢ 1 + 1 = 2"]})" << "\n\n" << std::flush;
            return;
        }
        std::cout << R"({"proofState": )" << next_ps++
                  << R"(, "goals": ["h : Nat\n⊢ h = h"]})" << "\n\n" << std::flush;
    };

    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            if (!frame.empty()) {
                handle_frame(frame);
                frame.clear();
            }
        } else {
            frame.append(line);
            frame.push_back('\n');
        }
    }
    return 0;
}
