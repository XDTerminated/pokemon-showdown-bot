#pragma once

// Shared plumbing for the replay-reading tools (replay_extract,
// sim_fidelity, turn_fidelity; Step 4 Q19): expanding CLI inputs to a
// sorted list of replay files, loading one replay's JSON, and reading the
// |player| lines that name each side.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace replay {

// Every *.json under a directory input (sorted for reproducibility) plus
// every file input as given.
inline std::vector<std::filesystem::path> collectFiles(
    const std::vector<std::filesystem::path>& inputs) {
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    for (const fs::path& p : inputs) {
        if (fs::is_directory(p)) {
            std::vector<fs::path> dirFiles;
            for (const auto& e : fs::directory_iterator(p)) {
                if (e.is_regular_file() && e.path().extension() == ".json") {
                    dirFiles.push_back(e.path());
                }
            }
            std::sort(dirFiles.begin(), dirFiles.end());
            files.insert(files.end(), dirFiles.begin(), dirFiles.end());
        } else {
            files.push_back(p);
        }
    }
    return files;
}

// Parses one replay file; throws std::runtime_error naming the file.
inline nlohmann::json load(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open " + path.string());
    nlohmann::json j;
    try {
        in >> j;
    } catch (const std::exception& e) {
        throw std::runtime_error(path.string() + ": " + e.what());
    }
    return j;
}

// The replay's |log| text, whichever field carries it.
inline std::string logOf(const nlohmann::json& replay) {
    if (replay.contains("log") && replay["log"].is_string())
        return replay["log"].get<std::string>();
    return std::string();
}

// "p1" / "p2" from a |player| line's first arg, or -1.
inline int playerIndex(const std::vector<std::string>& args) {
    if (args.empty() || args[0].size() != 2 || args[0][0] != 'p') return -1;
    if (args[0][1] == '1') return 0;
    if (args[0][1] == '2') return 1;
    return -1;
}

}  // namespace replay
