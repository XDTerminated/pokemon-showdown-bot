#pragma once
// Written by tools/ml/fit_eval.py; do not edit by hand.
#include <array>
namespace bot::search {
inline constexpr std::array<double, 50> kPlanWeights = {
    18.6889,  // alive
    41.1150,  // hp
    -0.6997,  // hp_low_half
    4.8756,  // item
    -17.5510,  // par
    -21.2910,  // brn_physical
    -13.1471,  // brn_other
    -46.1418,  // tox
    -24.4526,  // psn
    -74.9197,  // slp
    -27.9621,  // frz
    -3.4007,  // status_wanted
    14.5311,  // boost_atk
    13.1566,  // boost_spa
    7.7716,  // boost_spe
    9.0509,  // boost_def
    5.1565,  // boost_spd
    62.4092,  // substitute
    -51.6744,  // leech_seed
    -14.2177,  // confused
    -9.2001,  // rocks
    -4.8644,  // spikes
    -11.8183,  // tspikes
    -11.5837,  // web
    -17.1486,  // reflect
    5.9178,  // lightscreen
    1.9185,  // auroraveil
    -16.4509,  // tailwind
    -48.2347,  // tera_used
    -0.7412,  // active_hp
    25.2705,  // hit
    -5.5664,  // ko
    -0.1327,  // faster
    25.1206,  // faster_ko
    -15.2913,  // last_mon
    5.4434,  // tera_boost
    7.9569,  // race_share
    35.0034,  // race_cover
    2.9531,  // race_best
    -13.0779,  // race_margin
    147.0116,  // hit_mean
    4.0844,  // ko_share
    23.7623,  // fast_share
    155.6242,  // alive_share
    49.2196,  // hp_share
    -4.2358,  // recovery
    5.5891,  // setup
    -5.0801,  // removal_needed
    8.7979,  // regenerator
    49.6669,  // recovery_share
};
}  // namespace bot::search
