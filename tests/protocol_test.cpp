// Direct tests for the small plumbing that every other suite only exercised
// indirectly (Step 4, Q18): the |line| parser (protocol/message), the config
// loader (util/config) and the |nametaken| backoff (net/login_retry). Written
// against the named-case registry in check.h:
//   protocol-test [data-dir] [case-name-filter]
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "check.h"
#include "net/login_retry.h"
#include "net/reconnect.h"
#include "protocol/message.h"
#include "util/config.h"

namespace {

std::string stamp() {
    return std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
}

}  // namespace

TEST_CASE(parseFrame_roomHeaderAndArgs) {
    const auto msgs = protocol::parseFrame(
        ">battle-gen9randombattle-42\n"
        "|init|battle\n"
        "|move|p2a: Foe|Earthquake|p1a: Us|[from]ability: Dancer\n"
        "plain text line\n"
        "|challstr|4|abc|def\n");
    CHECK(msgs.size() == 4);
    CHECK(msgs[0].room == "battle-gen9randombattle-42" && msgs[0].type == "init");
    CHECK(msgs[1].type == "move" && msgs[1].args.size() == 4 && msgs[1].args[0] == "p2a: Foe");
    CHECK(msgs[1].raw == "|move|p2a: Foe|Earthquake|p1a: Us|[from]ability: Dancer");
    // A plain-text line has no type; the room header still applies.
    CHECK(msgs[2].type.empty() && msgs[2].room == "battle-gen9randombattle-42");
    // joinArgs rebuilds a value that itself contains pipes (the challstr).
    CHECK(protocol::joinArgs(msgs[3].args) == "4|abc|def");
    CHECK(protocol::joinArgs(msgs[3].args, 1) == "abc|def");
    // fromTag: the first arg carrying "[from]" at/after the index.
    CHECK(protocol::fromTag(msgs[1].args) != nullptr);
    CHECK(*protocol::fromTag(msgs[1].args) == "[from]ability: Dancer");
    CHECK(protocol::fromTag(msgs[1].args, 4) == nullptr);
    CHECK(protocol::fromTag(msgs[0].args) == nullptr);
}

TEST_CASE(parseFrame_globalAndEmpty) {
    const auto msgs = protocol::parseFrame("|updateuser| Guest 1|0|1|{}\n");
    CHECK(msgs.size() == 1 && msgs[0].room.empty() && msgs[0].type == "updateuser");
    CHECK(protocol::parseFrame("").empty());
    CHECK(protocol::parseFrame(std::string_view("|init|battle")).size() == 1);  // no newline
}

TEST_CASE(config_defaultsOverridesAndGates) {
    namespace fs = std::filesystem;
    const fs::path good = fs::temp_directory_path() / ("bot-config-test-" + stamp() + ".json");
    {
        std::ofstream out(good);
        out << R"({"username": "Tester", "search_time_ms": 1234, "sample_worlds": 3,
                   "ladder": false, "gate_priority_finisher": false, "gate_gko": true,
                   "seed": 9, "search_threads": 0})";
    }
    const Config cfg = Config::load(good.string());
    CHECK(cfg.username == "Tester");
    CHECK(cfg.search_time_ms == 1234 && cfg.sample_worlds == 3);
    CHECK(!cfg.ladder);
    // One default-on gate off, one default-off gate on, the rest default
    // (docs/gates.md flag table: gko / finish rules OFF since fix36).
    CHECK(!cfg.gates.priorityFinisher && cfg.gates.gko);
    CHECK(!cfg.gates.finishRule && !cfg.gates.finishDiscipline);
    CHECK(cfg.gates.leanEval && cfg.gates.learnedEval && cfg.gates.ourPuct);
    CHECK(cfg.gates.trustSearch && cfg.gates.firmPick && cfg.gates.searchReplacement);
    CHECK(cfg.gates.rootSwitchVeto && cfg.gates.antiChurn && !cfg.gates.belief);
    CHECK(cfg.seed == 9u && cfg.search_threads == 0);
    // Defaults survive an empty object.
    CHECK(cfg.format == "gen9randombattle" && cfg.agent == "mcts");
    CHECK(Config().sample_worlds == 16);
    CHECK(cfg.login_retry_max == 24 && cfg.login_retry_base_s == 60);
    std::error_code ec;
    fs::remove(good, ec);
}

TEST_CASE(config_errorPaths) {
    namespace fs = std::filesystem;
    std::error_code ec;
    bool threwMissing = false;
    try {
        (void)Config::load((fs::temp_directory_path() / ("nope-" + stamp() + ".json")).string());
    } catch (const std::exception&) {
        threwMissing = true;
    }
    CHECK(threwMissing);

    const fs::path bad = fs::temp_directory_path() / ("bot-config-bad-" + stamp() + ".json");
    {
        std::ofstream out(bad);
        out << "{not json";
    }
    bool threwBad = false;
    try {
        (void)Config::load(bad.string());
    } catch (const std::exception& e) {
        threwBad = std::string(e.what()).find("not valid JSON") != std::string::npos;
    }
    CHECK(threwBad);
    fs::remove(bad, ec);

    // Validation: an out-of-range value throws naming the key; an unknown
    // key only warns (the config still loads).
    const fs::path range = fs::temp_directory_path() / ("bot-config-range-" + stamp() + ".json");
    {
        std::ofstream out(range);
        out << R"({"username": "Tester", "sample_worlds": 0})";
    }
    bool threwRange = false;
    try {
        (void)Config::load(range.string());
    } catch (const std::exception& e) {
        threwRange = std::string(e.what()).find("sample_worlds") != std::string::npos;
    }
    CHECK(threwRange);
    fs::remove(range, ec);
    const fs::path typo = fs::temp_directory_path() / ("bot-config-typo-" + stamp() + ".json");
    {
        std::ofstream out(typo);
        out << R"({"username": "Tester", "search_time": 5})";
    }
    bool loaded = false;
    try {
        loaded = Config::load(typo.string()).username == "Tester";
    } catch (const std::exception&) {
    }
    CHECK(loaded);
    fs::remove(typo, ec);
}

TEST_CASE(loginRetry_backoffAndRejections) {
    net::LoginRetry r;
    r.maxAttempts = 5;
    r.baseSeconds = 60;
    r.capSeconds = 600;
    std::vector<int> delays;
    for (int i = 0; i < 6; ++i) delays.push_back(r.nextDelaySeconds());
    CHECK(delays == std::vector<int>({60, 120, 240, 480, 600, -1}));
    CHECK(r.attempts == 5);
    r.reset();
    CHECK(r.attempts == 0 && r.nextDelaySeconds() == 60);
    // A long run must not overflow the shift.
    // With games running the first retries beat the server's 60 s forfeit.
    net::LoginRetry urgent;
    urgent.urgent = true;
    CHECK(urgent.nextDelaySeconds() == 2 && urgent.nextDelaySeconds() == 5);
    CHECK(urgent.nextDelaySeconds() == 10 && urgent.nextDelaySeconds() == 20);
    CHECK(urgent.nextDelaySeconds() == 60);
    net::LoginRetry big;
    big.maxAttempts = 40;
    int last = 0;
    for (int i = 0; i < 40; ++i) last = big.nextDelaySeconds();
    CHECK(last == 600);
    // Permanent rejections: registered / banned; a namelock is not.
    CHECK(net::LoginRetry::isPermanentRejection("This name is REGISTERED."));
    CHECK(net::LoginRetry::isPermanentRejection("You are banned"));
    CHECK(!net::LoginRetry::isPermanentRejection("This name is locked"));
    CHECK(!net::LoginRetry::isPermanentRejection("Someone is already using that name"));
}

// The socket-level tracker behind "[net] Reconnected (attempt N)": ixwebsocket
// feeds it Error (failed connect), Open and Close in the order they happen;
// it counts the run of failures, tells a recovery from the first connection
// and spends the reconnect_max budget.
TEST_CASE(reconnectTracker_countsRetriesAndGivesUp) {
    net::ReconnectTracker t;
    t.maxRetries = 3;
    net::ReconnectTracker::Open o = t.onOpen();
    CHECK(!o.reconnected && o.attempt == 1);
    CHECK(t.everConnected && !t.dropped);
    // The 2026-08-28 sequence: Close 1006, two DNS failures, then Open.
    t.onClose();
    CHECK(t.dropped);
    CHECK(!t.onError());
    CHECK(!t.onError());
    CHECK(t.failures == 2);
    o = t.onOpen();
    CHECK(o.reconnected && o.attempt == 3);
    CHECK(t.reconnects == 1 && t.failures == 0 && !t.dropped);
    // The budget counts CONSECUTIVE failures: the run above reset it.
    t.onClose();
    CHECK(!t.onError());
    CHECK(!t.onError());
    CHECK(t.onError());  // third in a row = spent
    // 0 = retry forever.
    net::ReconnectTracker forever;
    forever.maxRetries = 0;
    for (int i = 0; i < 1000; ++i) CHECK(!forever.onError());
    // A close before the first open is not a drop, and the open that follows
    // is the first connection, not a recovery.
    net::ReconnectTracker fresh;
    fresh.onClose();
    CHECK(!fresh.dropped);
    CHECK(!fresh.onOpen().reconnected);
}

int main(int argc, char** argv) {
    return runRegisteredCases("protocol", argc, argv);
}
