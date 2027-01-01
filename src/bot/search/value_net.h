#pragma once

// The value network (tools/ml/train_net.py), evaluated on the CPU inside the
// search. Same arithmetic as the trainer's ValueNet; tools/cpp/net_check.cpp
// compares the two on recorded positions.

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "bot/search/net_features.h"

namespace bot::search {

class ValueNet {
public:
    // Reads an exported network. Throws std::runtime_error when the file is
    // missing, damaged or was trained on other features.
    static std::shared_ptr<const ValueNet> load(const std::string& path);

    // Log odds that we win.
    [[nodiscard]] float logit(const NetInput& in) const;
    // The same in evaluate()'s units: sigmoid(kLeafSigmoid * score) = win chance.
    [[nodiscard]] double score(const SimState& s, const data::Dex& dex) const;
    [[nodiscard]] const NetVocab& vocab() const { return vocab_; }

private:
    // Weights by input column: outputs for input k at [k * out].
    struct Layer {
        size_t in = 0, out = 0;
        std::vector<float> w, b;
    };
    static constexpr size_t kMaxWidth = 256;
    static constexpr size_t kMatch = 16;  // matchup numbers per mon

    static void add(float* out, const float* column, float x, size_t n) {
        for (size_t i = 0; i < n; ++i) out[i] += x * column[i];
    }
    static void apply(const Layer& l, const float* in, float* out);  // out = ReLU(Wx + b)

    NetVocab vocab_;
    size_t mon_ = 0;  // width of a mon's encoding
    // First layer, split: what each name adds (its embedding already multiplied
    // through), then the numeric inputs.
    std::vector<float> species_, ability_, item_, move_;
    Layer monIn_, monMid_, headIn_, headMid_, out_;
};

}  // namespace bot::search
