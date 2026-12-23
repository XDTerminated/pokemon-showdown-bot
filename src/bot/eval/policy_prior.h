#pragma once

#include <vector>

#include "bot/search/search.h"
#include "data/dex.h"

namespace bot::policy {

// Imitation-model prior over the OPPONENT's candidate actions: the exported
// im2 policy net (bot/eval/policy_net.h) scored from THEIR perspective (them =
// acting side, us = their opponent), softmaxed over the action set, then
// blended with uniform (0.35/0.65 model/uniform; 0.5/0.5 once >= 15 of
// their decisions are logged) — the model must never zero-out an action, a
// wrong read has to stay recoverable in the search. When s.themProfile is
// set (enough logged decisions), the softmax mass is first reweighted toward
// THIS opponent's observed switch/setup/status tendencies — shrunk toward
// population base rates, clamped, applied before the uniform blend so the
// floor survives. In a threatened context (they are type-threatened by our
// active) with a known conditional threatPivotRate, the switch class uses
// that rate instead, with a clamp that widens on evidence. Whichever switch
// read applies is then scaled by s.themStayStreak — a population-level
// regularity (P(switch) runs 0.26 at a one-turn stay down to 0.036 at 7+),
// needing no per-opponent evidence — and the product clamped. Returns one
// probability per entry of theirActions (sums to 1).
// `modelShare` > 0 replaces the model's share of the blend.
std::vector<double> opponentActionPriors(const search::SimState& s,
                                         const std::vector<search::Action>& theirActions,
                                         const data::Dex& dex, double modelShare = 0);

// "attacker type-threatens defender": the attacker species' randbats
// role-union pool contains a damaging move whose type is >= 2.0x effective
// against the defender species' types. Type pressure only — HP is
// deliberately ignored (the opponent action log never recorded it). Shared
// definition between the agent's conditional threat-pivot derivation (over
// logged species pairs) and the prior's threatened-context reweight (over
// the current sim actives); both sides MUST agree or the conditioning is
// meaningless. Species are display names or ids; unknown species never
// threaten.
bool speciesThreatens(const std::string& attacker, const std::string& defender,
                      const data::Dex& dex);

}  // namespace bot::policy
