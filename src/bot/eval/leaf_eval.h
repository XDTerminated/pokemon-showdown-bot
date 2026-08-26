#pragma once

#include "bot/search/search.h"
#include "data/dex.h"

namespace bot::leafeval {

// Distilled leaf value in eval units: the exported residual net's prediction of
// what a full MCTS search would conclude about this position. The net takes 42
// features, the last of which is search::evaluate(s) itself — it CORRECTS the
// hand-crafted eval (held-out residual sd 60 pts vs the raw eval's 93), it does
// not replace it. Feature construction here must stay in exact lockstep with
// tools/ml/distill_leaf.py (weights exported by tools/ml/export_leaf_net.py);
// the parity test in agent_test pins the net forward pass to reference vectors
// exported alongside the weights.
//
// This is a fix10-class change (learned recalibration at MCTS leaves): it ships
// config-gated (leaf_net, default OFF) and only after clean pool legs.
double leafNetValue(const search::SimState& s, const data::Dex& dex);

// Feature builder exposed for tests.
void buildFeatures(const search::SimState& s, const data::Dex& dex, double* f);

}  // namespace bot::leafeval
