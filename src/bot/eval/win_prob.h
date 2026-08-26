#pragma once

#include <algorithm>
#include <cmath>

#include "battle/battle_state.h"

namespace bot {

// Fitted logistic win-probability calibration (ml/calibration.json: 15150
// decisions across 632 battles from decisions.jsonl; held-out AUC 0.769 /
// logloss 0.5606 vs 0.7307 / 0.5909 for raw v alone).
//
//   P(win) = sigmoid(b0 + w·x) with
//     vc      = clamp(v, -400, 400)      (the search's root value)
//     matDiff = ourAlive - oppAlive      (oppAlive INCLUDES hidden mons)
//     ourHp   = our active's HP %  (0-100)
//     oppHp   = their active's HP % (0-100)
//     turn    = battle turn number
//     vXturn  = vc * turn / 100
//     hidden  = unrevealed opponent slots (6 - revealed)
//     hazOur / hazOpp = 2*SR + spikes + tspikes + web on each side
//
// Coefficients are the exact fitted values; do not round or re-derive them
// here — refit via tools/ml/calibrate_winprob.py --decisions <file> and
// update both files together.

namespace winprob {
inline constexpr double kVClip = 400.0;
inline constexpr double kIntercept = 0.4133605165239005;
inline constexpr double kVc = 0.0023096232316169927;
inline constexpr double kMatDiff = 0.5708263204066273;
inline constexpr double kOurHp = 0.0027375173885494596;
inline constexpr double kOppHp = -0.004691739746185291;
inline constexpr double kTurn = -0.033200519272874415;
inline constexpr double kVxTurn = 0.013618669122094165;
inline constexpr double kHidden = -0.09809436331459835;
inline constexpr double kHazOur = -0.11850214050437725;
inline constexpr double kHazOpp = 0.09590951912819767;
}  // namespace winprob

// haz = 2*SR + spikes + tspikes + web (the calibration's hazard scoring).
inline double hazardScore(const battle::SideConditions& c) {
    return 2.0 * (c.stealthRock ? 1 : 0) + c.spikes + c.toxicSpikes +
           (c.stickyWeb ? 1 : 0);
}

inline double winProbability(double v, int ourAlive, int oppAlive, double ourHpPct,
                             double oppHpPct, int turn, int hiddenCount,
                             double hazOur, double hazOpp) {
    using namespace winprob;
    const double vc = std::clamp(v, -kVClip, kVClip);
    const double z = kIntercept + kVc * vc + kMatDiff * (ourAlive - oppAlive) +
                     kOurHp * ourHpPct + kOppHp * oppHpPct + kTurn * turn +
                     kVxTurn * (vc * turn / 100.0) + kHidden * hiddenCount +
                     kHazOur * hazOur + kHazOpp * hazOpp;
    return 1.0 / (1.0 + std::exp(-z));
}

}  // namespace bot
