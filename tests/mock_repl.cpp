#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);

    int import_ms = 0;
    int unpickle_ms = 0;
    int tactic_ms = 0;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg.starts_with("--import-ms=")) {
            import_ms = std::atoi(arg.substr(12).data());
        } else if (arg.starts_with("--unpickle-ms=")) {
            unpickle_ms = std::atoi(arg.substr(14).data());
        } else if (arg.starts_with("--tactic-ms=")) {
            tactic_ms = std::atoi(arg.substr(12).data());
        }
    }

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
            if (unpickle_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(unpickle_ms));
            }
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
            if (tactic_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(tactic_ms));
            }
            std::cout << R"({"message": "tactic 'fail' failed"})" << "\n\n" << std::flush;
            return;
        }
        if (req.find("\"rfl\"") != std::string::npos) {
            if (tactic_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(tactic_ms));
            }
            std::cout << R"({"proofState": )" << next_ps++ << R"(, "goals": []})" << "\n\n" << std::flush;
            return;
        }
        if (req.find("\"intro_simp\"") != std::string::npos) {
            if (tactic_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(tactic_ms));
            }
            std::cout << R"({"proofState": )" << next_ps++
                      << R"(, "goals": ["hb : Q\nha : P\nx✝¹ : Nat\n⊢ x✝¹ = x✝¹"]})"
                      << "\n\n" << std::flush;
            return;
        }
        if (req.find("\"simp_intro\"") != std::string::npos) {
            if (tactic_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(tactic_ms));
            }
            std::cout << R"({"proofState": )" << next_ps++
                      << R"(, "goals": ["x✝² : Nat\nha : P\nhb : Q\n⊢ x✝² = x✝²"]})"
                      << "\n\n" << std::flush;
            return;
        }
        if (req.find("\"cmd\"") != std::string::npos) {
            if (import_ms > 0 && req.find("import ") != std::string::npos) {
                std::this_thread::sleep_for(std::chrono::milliseconds(import_ms));
            }
            std::cout << R"({"env": 0, "proofState": )" << next_ps++
                      << R"(, "goals": ["⊢ 1 + 1 = 2"]})" << "\n\n" << std::flush;
            return;
        }
        if (tactic_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(tactic_ms));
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
