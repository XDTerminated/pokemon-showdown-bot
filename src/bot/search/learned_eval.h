#pragma once

// Position score whose weights are fitted to finished self-play games
// (gate_learned_eval; tools/ml/fit_eval.py writes learned_eval_weights.h).
// Linear: score = sum of weight x (our feature - their feature), in the same
// units as evaluate(), so sigmoid(kLeafSigmoid * score) is the win chance.

#include <array>
#include <cstddef>

#include "bot/search/search.h"

namespace bot::search {

// Order is the weight order: append only, then refit.
inline constexpr std::array kEvalFeatureNames = {
    "alive",      "hp",          "hp_low_half",  "item",         "par",       "brn_physical",
    "brn_other",  "tox",         "psn",          "slp",          "frz",       "status_wanted",
    "boost_atk",  "boost_spa",   "boost_spe",    "boost_def",    "boost_spd", "substitute",
    "leech_seed", "confused",    "rocks",        "spikes",       "tspikes",   "web",
    "reflect",    "lightscreen", "auroraveil",   "tailwind",     "tera_used", "active_hp",
    "hit",        "ko",          "faster",       "faster_ko",    "last_mon",  "tera_boost",
};
inline constexpr size_t kEvalFeatures = kEvalFeatureNames.size();
using EvalFeatures = std::array<float, kEvalFeatures>;

// Our side's features minus theirs.
[[nodiscard]] EvalFeatures evalFeatures(const SimState& s, const data::Dex& dex);
[[nodiscard]] double learnedEval(const SimState& s, const data::Dex& dex);

}  // namespace bot::search
