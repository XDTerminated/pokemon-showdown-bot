// Runs the C++ value network over recorded positions (selfplay --dump-net) and
// prints one logit per line; tools/ml/export_net.py compares them with PyTorch.
//   net-check NET DUMP ROWS        ... --time repeats and prints us per call
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>
#include <vector>

#include "bot/search/value_net.h"

using namespace bot::search;

namespace {

float fromHalf(int16_t word) {
    uint16_t h;
    std::memcpy(&h, &word, 2);
    const int exp = (h >> 10) & 31;
    const float frac = static_cast<float>(h & 1023) / 1024.0f;
    const float v = exp == 0 ? frac * 6.103515625e-05f
                             : (1.0f + frac) * static_cast<float>(1u << exp) / 32768.0f;
    return (h & 0x8000) ? -v : v;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: net-check NET DUMP ROWS [--time]\n");
        return 2;
    }
    const auto net = ValueNet::load(argv[1]);
    std::ifstream layoutFile(std::string(argv[2]) + ".json");
    const nlohmann::json layout = nlohmann::json::parse(layoutFile);
    std::ifstream dump(argv[2], std::ios::binary);
    std::vector<int16_t> w(layout.at("words").get<size_t>());
    std::vector<NetInput> rows;
    for (int r = 0; r < std::atoi(argv[3]); ++r) {
        if (!dump.read(reinterpret_cast<char*>(w.data()),
                       static_cast<std::streamsize>(w.size() * 2))) {
            break;
        }
        NetInput in;
        const auto at = [&](const char* block) {
            return &w[layout["blocks"][block]["at"].get<size_t>()];
        };
        const int16_t* p = at("ids");
        for (auto& ids : in.ids) {
            for (auto& id : ids) id = *p++;
        }
        p = at("mon");
        for (auto& m : in.mon) {
            for (auto& x : m) x = fromHalf(*p++);
        }
        p = at("pair");
        for (auto& row : in.pair) {
            for (auto& pr : row) {
                for (auto& x : pr) x = fromHalf(*p++);
            }
        }
        p = at("side");
        for (auto& s : in.side) {
            for (auto& x : s) x = fromHalf(*p++);
        }
        p = at("field");
        for (auto& x : in.field) x = fromHalf(*p++);
        rows.push_back(in);
    }
    if (argc > 4) {
        const auto t0 = std::chrono::steady_clock::now();
        double sum = 0;
        for (int k = 0; k < 20; ++k) {
            for (const auto& in : rows) sum += net->logit(in);
        }
        const double us = std::chrono::duration<double, std::micro>(
                              std::chrono::steady_clock::now() - t0).count();
        std::printf("%.3f us per position (%g)\n", us / (20.0 * static_cast<double>(rows.size())), sum);
        return 0;
    }
    for (const auto& in : rows) std::printf("%.6f\n", net->logit(in));
}
