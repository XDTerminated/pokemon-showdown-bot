#pragma once

#include <string>
#include <vector>

#include "bot/agent/gates.h"

struct Config {
    std::string server_url;
    std::string login_url;
    std::string username;
    std::string password;  // empty = play as unregistered name (guest assertion)
    std::string format;
    std::string avatar;
    std::string agent = "mcts";            // "mcts", "smart" (maximin), "effective", "random"
    int search_depth = 2;                  // simulated turns the maximin agent looks ahead
    int search_time_ms = 6000;             // MCTS wall-clock budget per decision
    int sample_worlds = 32;                // opponent-set samples per decision (MCTS)
    int search_iterations = 0;             // > 0: fixed MCTS iterations per world, no clocks
                                           // (golden replays); 0 = search_time_ms
    unsigned seed = 0;                     // 0 = random; else every agent RNG derives from it
    int search_threads = 1;                // threads for the K sampled worlds; 0 = logical CPUs.
                                           // Default 1 (serial): 8 threads measured ~58% of the
                                           // serial node count per decision (contention) — an
                                           // experiment to pre-register, not a shipped change.
    bot::Gates gates;                      // gate_* keys: heuristic stages on/off (docs/gates.md)
    std::string data_dir = "data";         // pokedex/moves/randbats/typechart JSONs
    std::string challenge_user;            // if set, challenge this user instead of laddering
    std::vector<std::string> accept_from;  // if non-empty, only accept challenges from these users
    int max_battles = 1;                   // exit after this many battles
    int concurrent_battles = 1;            // keep this many ladder games running at once
    bool ladder = true;                    // search the ladder; false = idle and accept challenges
    bool set_timer = true;                 // send /timer on at battle start (off for friendlies)
    bool log_protocol = false;    // print every raw protocol line (noisy, great for debugging)
    bool insecure_tls = false;    // last-resort escape hatch if cert verification fails
    bool local = false;           // local server (--no-security): log in without an assertion
    int login_retry_max = 24;     // |nametaken| retries before giving up (0 = exit on first)
    int login_retry_base_s = 60;  // first retry delay; doubles per attempt, capped at 600s
    // Consecutive failed connects (DNS down, refused; ixwebsocket retries at
    // 1..10 s) before the process exits; 0 = retry forever. 360 ~ 1 h outage.
    int reconnect_max = 360;

    // Throws std::runtime_error with a human-readable message on failure.
    static Config load(const std::string& path);
};
