#include "util/config.h"

#include <fstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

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
    cfg.sample_worlds = j.value("sample_worlds", 8);
    cfg.search_iterations = j.value("search_iterations", 0);
    cfg.seed = j.value("seed", 0u);
    cfg.search_threads = j.value("search_threads", 1);
    cfg.gates.gko = j.value("gate_gko", true);
    cfg.gates.priorityFinisher = j.value("gate_priority_finisher", true);
    cfg.gates.finishRule = j.value("gate_finish_rule", true);
    cfg.gates.finishDiscipline = j.value("gate_finish_discipline", true);
    cfg.gates.rootSwitchVeto = j.value("gate_root_switch_veto", true);
    cfg.gates.scoredSack = j.value("gate_scored_sack", true);
    cfg.gates.antiChurn = j.value("gate_anti_churn", true);
    cfg.gates.teraRewrite = j.value("gate_tera_rewrite", true);
    cfg.gates.withdrawBlock = j.value("gate_withdraw_block", true);
    cfg.data_dir = j.value("data_dir", "data");
    cfg.challenge_user = j.value("challenge_user", "");
    if (j.contains("accept_from")) {
        if (j["accept_from"].is_array()) {
            for (const auto& u : j["accept_from"]) {
                if (u.is_string()) cfg.accept_from.push_back(u.get<std::string>());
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

    if (cfg.username.empty() || cfg.username == "YOUR_USERNAME") {
        throw std::runtime_error("Config '" + path + "' has no username set.");
    }
    return cfg;
}
