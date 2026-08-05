#pragma once

#include <vector>

#include "bot/search.h"
#include "data/dex.h"

namespace bot::policy {

// Imitation-model prior over the OPPONENT's candidate actions: the exported
// im2 policy net (bot/policy_net.h) scored from THEIR perspective (them =
// acting side, us = their opponent), softmaxed over the action set, then
// blended 50/50 with uniform — the model must never zero-out an action, a
// wrong read has to stay recoverable in the search. When s.themProfile is
// set (enough logged decisions), the softmax mass is first reweighted toward
// THIS opponent's observed switch/setup/status tendencies — shrunk toward
// population base rates, clamped, applied before the uniform blend so the
// floor survives. Returns one probability per entry of theirActions (sums
// to 1).
std::vector<double> opponentActionPriors(const search::SimState& s,
                                         const std::vector<search::Action>& theirActions,
                                         const data::Dex& dex);

}  // namespace bot::policy
