#include "bot/search/value_net.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include "bot/search/search_internal.h"

namespace bot::search {

std::shared_ptr<const ValueNet> ValueNet::load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::string head;
    if (!f || !std::getline(f, head)) throw std::runtime_error("cannot read network " + path);
    const nlohmann::json j = nlohmann::json::parse(head);
    const auto same = [&](const char* key, const auto& ours) {
        const auto theirs = j.at(key).get<std::vector<std::string>>();
        if (!std::equal(theirs.begin(), theirs.end(), ours.begin(), ours.end())) {
            throw std::runtime_error(path + " was trained on other features (" + key + ")");
        }
    };
    same("mon_names", kNetMonNames);
    same("pair_names", kNetPairNames);
    same("side_names", kNetSideNames);
    same("field_names", kNetFieldNames);

    auto net = std::make_shared<ValueNet>();
    net->vocab_.species = j.at("species").get<std::vector<std::string>>();
    net->vocab_.abilities = j.at("abilities").get<std::vector<std::string>>();
    net->vocab_.items = j.at("items").get<std::vector<std::string>>();
    net->vocab_.moves = j.at("moves").get<std::vector<std::string>>();
    net->vocab_.index();
    const size_t mon = net->mon_ = j.at("mon").get<size_t>();
    const size_t headWidth = j.at("head").get<size_t>();
    if (mon == 0 || headWidth == 0 || mon > kMaxWidth || headWidth > kMaxWidth) {
        throw std::runtime_error(path + ": unsupported size");
    }
    const auto read = [&](std::vector<float>& v, size_t n) {
        v.resize(n);
        f.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n * sizeof(float)));
        if (!f) throw std::runtime_error(path + " is cut short");
    };
    const auto layer = [&](Layer& l, size_t in, size_t out) {
        l.in = in;
        l.out = out;
        read(l.w, in * out);
        read(l.b, out);
    };
    read(net->species_, net->vocab_.species.size() * mon);
    read(net->ability_, net->vocab_.abilities.size() * mon);
    read(net->item_, net->vocab_.items.size() * mon);
    read(net->move_, net->vocab_.moves.size() * mon);
    layer(net->monIn_, kNetMon + kMatch, mon);
    layer(net->monMid_, mon, mon);
    layer(net->headIn_, 4 * mon + 2 * kNetSide + kNetField, headWidth);
    layer(net->headMid_, headWidth, headWidth);
    layer(net->out_, headWidth, 1);
    if (f.peek() != std::ifstream::traits_type::eof()) {
        throw std::runtime_error(path + " has data left over");
    }
    return net;
}

void ValueNet::apply(const Layer& l, const float* in, float* out) {
    std::memcpy(out, l.b.data(), l.out * sizeof(float));
    for (size_t k = 0; k < l.in; ++k) {
        if (in[k] != 0.0f) add(out, &l.w[k * l.out], in[k], l.out);
    }
    for (size_t i = 0; i < l.out; ++i) out[i] = std::max(0.0f, out[i]);
}

float ValueNet::logit(const NetInput& in) const {
    const size_t n = mon_;
    float h[kNetSlots][kMaxWidth];
    float team[2][kMaxWidth] = {};
    for (size_t i = 0; i < kNetSlots; ++i) {
        const size_t side = i / 6, foe = side == 0 ? 6 : 0;
        if (in.mon[i][0] == 0.0f) {
            std::memset(h[i], 0, n * sizeof(float));
            continue;
        }
        // Matchups: give, faster, take and who comes out ahead, against their
        // active, then mean / best / worst over their living team.
        float match[kMatch] = {};
        float* now = match;
        float* mean = match + 4;
        float* high = match + 8;
        float* low = match + 12;
        int living = 0;
        for (size_t j = 0; j < 6; ++j) {
            if (in.mon[foe + j][0] == 0.0f) continue;
            const float give = in.pair[i][j][0], faster = in.pair[i][j][1];
            const float take = in.pair[foe + j][i - side * 6][0];
            const float x[4] = {give, faster, take,
                                std::min(give, 1.0f) * (faster * 0.5f + 0.5f) - std::min(take, 1.0f)};
            for (size_t k = 0; k < 4; ++k) {
                if (j == 0) now[k] = x[k];
                mean[k] += x[k];
                high[k] = living == 0 ? x[k] : std::max(high[k], x[k]);
                low[k] = living == 0 ? x[k] : std::min(low[k], x[k]);
            }
            ++living;
        }
        for (size_t k = 0; k < 4; ++k) mean[k] /= static_cast<float>(std::max(1, living));

        float a[kMaxWidth];
        std::memcpy(a, monIn_.b.data(), n * sizeof(float));
        const auto name = [&](const std::vector<float>& table, int16_t id) {
            const float* row = &table[static_cast<size_t>(id) * n];
            for (size_t k = 0; k < n; ++k) a[k] += row[k];
        };
        name(species_, in.ids[i][0]);
        name(ability_, in.ids[i][1]);
        name(item_, in.ids[i][2]);
        for (size_t k = 3; k < kNetIds; ++k) name(move_, in.ids[i][k]);
        for (size_t k = 0; k < kNetMon; ++k) {
            if (in.mon[i][k] != 0.0f) add(a, &monIn_.w[k * n], in.mon[i][k], n);
        }
        for (size_t k = 0; k < kMatch; ++k) {
            if (match[k] != 0.0f) add(a, &monIn_.w[(kNetMon + k) * n], match[k], n);
        }
        for (size_t k = 0; k < n; ++k) a[k] = std::max(0.0f, a[k]);
        apply(monMid_, a, h[i]);
        for (size_t k = 0; k < n; ++k) team[side][k] += h[i][k];
    }
    for (auto& t : team) {
        for (size_t k = 0; k < n; ++k) t[k] /= 3.0f;
    }

    float result[2];
    for (size_t i = 0; i < 2; ++i) {
        const size_t j = 1 - i;
        float x[4 * kMaxWidth + 2 * kNetSide + kNetField];
        float* at = x;
        const auto put = [&](const float* v, size_t count) {
            std::memcpy(at, v, count * sizeof(float));
            at += count;
        };
        put(h[i * 6], n);
        put(team[i], n);
        put(h[j * 6], n);
        put(team[j], n);
        put(in.side[i].data(), kNetSide);
        put(in.side[j].data(), kNetSide);
        put(in.field.data(), kNetField);
        float a[kMaxWidth], b[kMaxWidth];
        apply(headIn_, x, a);
        apply(headMid_, a, b);
        float z = out_.b[0];
        for (size_t k = 0; k < out_.in; ++k) z += out_.w[k] * b[k];
        result[i] = z;
    }
    return result[0] - result[1];
}

double ValueNet::score(const SimState& s, const data::Dex& dex) const {
    static thread_local NetInput in;
    netInput(s, dex, vocab_, in);
    return logit(in) / EvalScale::kLeafSigmoid;
}

}  // namespace bot::search
