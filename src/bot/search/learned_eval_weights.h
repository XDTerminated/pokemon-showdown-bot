#pragma once
// Written by tools/ml/fit_eval.py; do not edit by hand.
#include <array>
namespace bot::search {
inline constexpr std::array<double, 36> kLearnedWeights = {
    16.3603,  // alive
    83.4820,  // hp
    -4.3865,  // hp_low_half
    3.6595,  // item
    -16.4777,  // par
    -27.7755,  // brn_physical
    -15.6304,  // brn_other
    -40.5731,  // tox
    -12.3605,  // psn
    -50.3866,  // slp
    -28.5235,  // frz
    0.4387,  // status_wanted
    16.1735,  // boost_atk
    16.7892,  // boost_spa
    12.6398,  // boost_spe
    9.5410,  // boost_def
    10.7647,  // boost_spd
    59.4515,  // substitute
    -30.9594,  // leech_seed
    -11.5162,  // confused
    -8.6935,  // rocks
    -7.0641,  // spikes
    -10.3693,  // tspikes
    -12.6627,  // web
    -14.3904,  // reflect
    23.3476,  // lightscreen
    26.2940,  // auroraveil
    -47.6996,  // tailwind
    -41.8628,  // tera_used
    -16.6945,  // active_hp
    47.6496,  // hit
    -3.6585,  // ko
    6.0925,  // faster
    27.9585,  // faster_ko
    -48.2263,  // last_mon
    3.7372,  // tera_boost
};
}  // namespace bot::search
