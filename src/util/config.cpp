#include "util/config.h"

#include <fstream>
#include <iostream>
#include <stdexcept>

#include <nlohmann/json.hpp>

// Warns on unknown keys (typos) and throws on out-of-range values (below).
static void validateConfig(const Config& cfg, const std::string& path, const nlohmann::json& j);

Config Config::load(const std::string& path) {
    std::ifstream file(path);
    if (!file) {
        throw std::runtime_error("Could not open config file '" + path +
                                 "'. Copy config/config.example.json to config/config.json and "
                                 "fill in your credentials.");
    }

    nlohmann::json j;
    try {
        file >> j;
    } catch (const nlohmann::json::parse_error& e) {
        throw std::runtime_error("Config file '" + path + "' is not valid JSON: " + e.what());
    }

    Config cfg;
    cfg.server_url = j.value("server_url", "wss://sim3.psim.us/showdown/websocket");
    cfg.login_url = j.value("login_url", "https://play.pokemonshowdown.com/api/login");
    cfg.username = j.value("username", "");
    cfg.password = j.value("password", "");
    cfg.format = j.value("format", "gen9randombattle");
    cfg.avatar = j.value("avatar", "");
    cfg.agent = j.value("agent", "mcts");
    cfg.search_depth = j.value("search_depth", 2);
    cfg.search_time_ms = j.value("search_time_ms", 6000);
    cfg.sample_worlds = j.value("sample_worlds", 16);
    cfg.search_iterations = j.value("search_iterations", 0);
    cfg.seed = j.value("seed", 0u);
    cfg.search_threads = j.value("search_threads", 1);
    // Defaults mirror bot::Gates (gates.h); gko / finish rules are OFF since
    // fix36 (docs/gates.md results ledger).
    cfg.gates.gko = j.value("gate_gko", false);
    cfg.gates.priorityFinisher = j.value("gate_priority_finisher", true);
    cfg.gates.finishRule = j.value("gate_finish_rule", false);
    cfg.gates.finishDiscipline = j.value("gate_finish_discipline", false);
    cfg.gates.rootSwitchVeto = j.value("gate_root_switch_veto", true);
    cfg.gates.scoredSack = j.value("gate_scored_sack", true);
    cfg.gates.antiChurn = j.value("gate_anti_churn", true);
    cfg.gates.teraRewrite = j.value("gate_tera_rewrite", true);
    cfg.gates.withdrawBlock = j.value("gate_withdraw_block", true);
    cfg.gates.belief = j.value("gate_belief", false);
    cfg.gates.treeReplacement = j.value("gate_tree_replacement", false);
    cfg.gates.sharedTree = j.value("gate_shared_tree", false);
    cfg.gates.sharedInformed = j.value("gate_shared_informed", false);
    cfg.gates.jointRoot = j.value("gate_joint_root", false);
    cfg.gates.interiorRm = j.value("gate_interior_rm", false);
    cfg.gates.solverHidden = j.value("gate_solver_hidden", false);
    cfg.gates.leanEval = j.value("gate_lean_eval", true);
    cfg.gates.oppTera = j.value("gate_opp_tera", false);
    cfg.gates.uniformPrior = j.value("gate_uniform_prior", false);
    cfg.gates.trustSearch = j.value("gate_trust_search", true);
    cfg.gates.ourPuct = j.value("gate_our_puct", true);
    cfg.gates.learnedEval = j.value("gate_learned_eval", true);
    cfg.gates.rootCentre = j.value("gate_root_centre", 1.0);
    cfg.gates.rootExplore = j.value("gate_root_explore", false);
    cfg.gates.sleepOdds = j.value("gate_sleep_odds", false);
    if (const std::string net = j.value("gate_net_eval", ""); !net.empty()) {
        cfg.gates.net = bot::search::ValueNet::load(net);
    }
    cfg.gates.planEval = j.value("gate_plan_eval", false);
    cfg.gates.puct = j.value("gate_puct", 1.25);
    cfg.gates.fpu = j.value("gate_fpu", -1.0);
    cfg.gates.ourPrior = j.value("gate_our_prior", 0.0);
    cfg.gates.theirPrior = j.value("gate_their_prior", 0.0);
    cfg.gates.leafScale = j.value("gate_leaf_scale", 1.0);
    cfg.gates.solverDepth = j.value("gate_solver_depth", 0);
    cfg.gates.teraDear = j.value("gate_tera_dear", false);
    cfg.gates.firmPick = j.value("gate_firm_pick", true);
    cfg.gates.visitPick = j.value("gate_visit_pick", false);
    cfg.gates.searchReplacement = j.value("gate_search_replacement", true);
    cfg.data_dir = j.value("data_dir", "data");
    cfg.challenge_user = j.value("challenge_user", "");
    if (j.contains("accept_from")) {
        if (j["accept_from"].is_array()) {
            for (const auto& u : j["accept_from"]) {
                if (!u.is_string()) throw std::runtime_error("accept_from: names must be strings");
                cfg.accept_from.push_back(u.get<std::string>());
            }
        } else if (j["accept_from"].is_string() && !j["accept_from"].get<std::string>().empty()) {
            cfg.accept_from.push_back(j["accept_from"].get<std::string>());
        }
    }
    cfg.max_battles = j.value("max_battles", 1);
    cfg.concurrent_battles = j.value("concurrent_battles", 1);
    cfg.ladder = j.value("ladder", true);
    cfg.set_timer = j.value("set_timer", true);
    cfg.log_protocol = j.value("log_protocol", false);
    cfg.insecure_tls = j.value("insecure_tls", false);
    cfg.local = j.value("local", false);
    cfg.login_retry_max = j.value("login_retry_max", 24);
    cfg.login_retry_base_s = j.value("login_retry_base_s", 60);
    cfg.reconnect_max = j.value("reconnect_max", 360);

    if (cfg.username.empty() || cfg.username == "YOUR_USERNAME") {
        throw std::runtime_error("Config '" + path + "' has no username set.");
    }
    validateConfig(cfg, path, j);
    return cfg;
}

// Every key the loader reads. An unknown key is almost always a typo of one
// of these (a silently ignored "search_time" cost a whole session once).
static const char* const kKnownKeys[] = {
    "server_url",
    "login_url",
    "username",
    "password",
    "format",
    "avatar",
    "agent",
    "search_depth",
    "search_time_ms",
    "sample_worlds",
    "search_iterations",
    "seed",
    "search_threads",
    "gate_gko",
    "gate_priority_finisher",
    "gate_finish_rule",
    "gate_finish_discipline",
    "gate_root_switch_veto",
    "gate_scored_sack",
    "gate_anti_churn",
    "gate_tera_rewrite",
    "gate_withdraw_block",
    "gate_belief",
    "gate_tree_replacement",
    "gate_shared_tree",
    "gate_shared_informed",
    "gate_joint_root",
    "gate_interior_rm",
    "gate_solver_hidden",
    "gate_lean_eval",
    "gate_opp_tera",
    "gate_uniform_prior",
    "gate_search_replacement",
    "gate_visit_pick",
    "gate_solver_depth",
    "gate_net_eval",
    "gate_plan_eval",
    "gate_puct",
    "gate_fpu",
    "gate_leaf_scale",
    "gate_our_prior",
    "gate_their_prior",
    "gate_tera_dear",
    "gate_our_puct",
    "gate_firm_pick",
    "gate_trust_search",
    "gate_learned_eval",
    "gate_root_centre",
    "gate_root_explore",
    "gate_sleep_odds",
    "data_dir",
    "challenge_user",
    "accept_from",
    "max_battles",
    "concurrent_battles",
    "ladder",
    "set_timer",
    "log_protocol",
    "insecure_tls",
    "local",
    "login_retry_max",
    "login_retry_base_s",
    "reconnect_max",
};

void validateConfig(const Config& cfg, const std::string& path, const nlohmann::json& j) {
    for (const auto& [key, value] : j.items()) {
        bool known = false;
        for (const char* k : kKnownKeys) known = known || key == k;
        if (!known) std::cerr << "[config] " << path << ": unknown key \"" << key << "\" ignored\n";
    }
    const auto require = [&](bool ok, const char* what) {
        if (!ok) throw std::runtime_error("Config '" + path + "': " + what);
    };
    require(cfg.agent == "mcts" || cfg.agent == "smart" || cfg.agent == "effective" ||
                cfg.agent == "random",
            "agent must be mcts, smart, effective or random");
    require(cfg.search_depth >= 1 && cfg.search_depth <= 6, "search_depth must be 1..6");
    require(cfg.search_time_ms >= 0 && cfg.search_time_ms <= 120000,
            "search_time_ms must be 0..120000");
    require(cfg.sample_worlds >= 1 && cfg.sample_worlds <= 64, "sample_worlds must be 1..64");
    require(cfg.search_iterations >= 0, "search_iterations must be >= 0");
    require(cfg.search_time_ms > 0 || cfg.search_iterations > 0,
            "search_time_ms or search_iterations must be > 0");
    require(cfg.search_threads >= 0 && cfg.search_threads <= 256, "search_threads must be 0..256");
    require(cfg.max_battles >= 0, "max_battles must be >= 0");
    require(cfg.concurrent_battles >= 1 && cfg.concurrent_battles <= 12,
            "concurrent_battles must be 1..12");
    require(cfg.login_retry_max >= 0, "login_retry_max must be >= 0");
    require(cfg.login_retry_base_s >= 1, "login_retry_base_s must be >= 1");
    require(cfg.reconnect_max >= 0, "reconnect_max must be >= 0");
}
