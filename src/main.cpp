#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <thread>

#include <ixwebsocket/IXNetSystem.h>

#include "battle/battle_manager.h"
#include "data/dex.h"
#include "net/login.h"
#include "net/login_retry.h"
#include "net/showdown_client.h"
#include "util/config.h"
#include "version.h"

namespace {

std::atomic<bool> g_running{true};

void handleSignal(int) {
    g_running = false;
}

// The randbats sets change with every Showdown update; a bot modelling
// last month's sets mispredicts levels and movepools (the 2026-08-26
// mechanics audit found 6 levels + 6 movepools stale after 25 days).
// scripts/update-data.ps1 refreshes them; this only nags.
constexpr int kDataMaxAgeDays = 45;

// The login state machine (Q14): the socket-thread handler only SCHEDULES
// a re-login here (a |nametaken| or a failed assertion fetch), the main loop
// asks `due()` and performs it (blocking HTTP is fine there -- nothing else
// is happening while we are not logged in). Backoff comes from
// net::LoginRetry; a fresh challstr supersedes any pending retry.
class LoginScheduler {
public:
    LoginScheduler(int maxAttempts, int baseSeconds) {
        retry_.maxAttempts = maxAttempts;
        retry_.baseSeconds = baseSeconds;
    }
    static long long nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    // A challstr arrived: remember it for retries, drop any pending one.
    void onChallstr(const std::string& challstr) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lastChallstr_ = challstr;
        }
        retryAtMs_ = -1;
    }
    void onLoggedIn() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            retry_.reset();
        }
        retryAtMs_ = -1;
    }
    // Assertion fetch failed (login server down, network blip): pace another
    // attempt with the same backoff as a |nametaken|. Returns false when the
    // budget is spent.
    bool schedule(const char* why) {
        std::lock_guard<std::mutex> lock(mutex_);
        const int delay = retry_.nextDelaySeconds();
        if (delay < 0) {
            std::cerr << "[login] " << why << "; giving up after " << retry_.attempts
                      << " retries.\n";
            return false;
        }
        std::cout << "[login] " << why << "; retrying in " << delay << "s (attempt "
                  << retry_.attempts << "/" << retry_.maxAttempts << ")\n";
        retryAtMs_ = nowMs() + 1000LL * delay;
        return true;
    }
    // |nametaken|NAME|MESSAGE: retry with backoff unless the rejection is
    // permanent or the budget is spent (false = give up).
    bool onNameTaken(const std::string& reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        int delay = -1;
        if (!net::LoginRetry::isPermanentRejection(reason)) delay = retry_.nextDelaySeconds();
        if (delay < 0) {
            std::cerr << "[login] Giving up after " << retry_.attempts << " retries.\n";
            return false;
        }
        std::cout << "[login] Retrying login in " << delay << "s (attempt " << retry_.attempts
                  << "/" << retry_.maxAttempts << ")\n";
        retryAtMs_ = nowMs() + 1000LL * delay;
        return true;
    }
    // A scheduled retry is due: consume it and hand back the challstr to
    // re-/trn with.
    std::optional<std::string> due() {
        const long long at = retryAtMs_.load();
        if (at < 0 || nowMs() < at) return std::nullopt;
        retryAtMs_ = -1;
        std::lock_guard<std::mutex> lock(mutex_);
        return lastChallstr_;
    }

private:
    std::mutex mutex_;  // guards retry_ + lastChallstr_
    net::LoginRetry retry_;
    std::string lastChallstr_;
    std::atomic<long long> retryAtMs_{-1};  // steady_clock ms; -1 = nothing pending
};

void warnIfDataStale(const std::string& dataDir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto path = fs::path(dataDir) / "gen9randombattle.json";
    const auto mtime = fs::last_write_time(path, ec);
    if (ec) return;
    const auto age = fs::file_time_type::clock::now() - mtime;
    const auto days = std::chrono::duration_cast<std::chrono::hours>(age).count() / 24;
    if (days > kDataMaxAgeDays) {
        std::cerr << "[data] WARNING: " << path.string() << " is " << days << " days old (limit "
                  << kDataMaxAgeDays << "); run scripts/update-data.ps1\n";
    }
}

}  // namespace

int main(int argc, char** argv) {
    // Flush every line so logs survive redirection and abrupt shutdown.
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;

    if (argc > 1 && std::string(argv[1]) == "--version") {
        std::cout << "showdown-bot " << BOT_VERSION << " (" << BOT_GIT_HASH << ", "
                  << BOT_BUILD_TYPE << ")\n";
        return 0;
    }
    const std::string configPath = argc > 1 ? argv[1] : "config/config.json";

    Config cfg;
    try {
        cfg = Config::load(configPath);
    } catch (const std::exception& e) {
        std::cerr << "[config] " << e.what() << "\n";
        return 1;
    }

    data::Dex dex;
    try {
        dex = data::Dex::load(cfg.data_dir);
    } catch (const std::exception& e) {
        std::cerr << "[data] " << e.what() << "\n";
        return 1;
    }
    std::cout << "[data] Loaded " << dex.speciesCount() << " species, " << dex.moveCount()
              << " moves, " << dex.randbatsCount() << " randbats sets, " << dex.itemCount()
              << " items, " << dex.abilityCount() << " abilities\n";
    std::cout << "[data] build " << BOT_GIT_HASH << " (" << BOT_BUILD_TYPE << ")\n";
    warnIfDataStale(cfg.data_dir);

    ix::initNetSystem();  // WSAStartup on Windows

    // Everything the socket-thread handler captures is declared BEFORE the
    // client (and the manager): locals are destroyed in reverse order, and
    // the socket thread only stops in the client's destructor, so anything
    // declared after it would be dead while the handler could still run.

    // The server re-sends |updateuser| on idle-status changes, renames, etc.,
    // so post-login actions must only run once per login handshake.
    bool loggedIn = false;

    LoginScheduler login(cfg.login_retry_max, cfg.login_retry_base_s);

    net::ShowdownClient client(cfg.server_url, cfg.insecure_tls);

    battle::BattleManager battles(client, cfg, dex);

    const auto sendTrn = [&](const std::string& challstr) -> bool {
        if (cfg.local) {
            // Local server started with --no-security: names are trusted
            // without an assertion, so skip the login-server round trip.
            client.sendRaw("|/trn " + cfg.username + ",0");
            return true;
        }
        auto assertion = net::fetchAssertion(cfg, challstr);
        if (!assertion) return false;
        client.sendRaw("|/trn " + cfg.username + ",0," + *assertion);
        return true;
    };

    client.setMessageHandler([&](const protocol::Message& msg) {
        if (cfg.log_protocol) {
            std::cout << (msg.room.empty() ? "" : "[" + msg.room + "] ") << msg.raw << "\n";
        }
        if (msg.type == "popup") {
            // Server-side rejections (bad challenge, rate limit, ...) arrive as popups.
            std::cerr << "[server] " << protocol::joinArgs(msg.args) << "\n";
        } else if (msg.type == "pm" && msg.args.size() > 2 && msg.args[2].rfind("/error", 0) == 0) {
            // Command failures are delivered as PMs from the server user (~).
            std::cerr << "[server] " << protocol::joinArgs(msg.args, 2) << "\n";
        }

        battles.handleMessage(msg);

        if (msg.type == "challstr") {
            loggedIn = false;  // a challstr means a fresh connection/handshake
            // The challstr itself contains '|', so rejoin the args.
            const std::string challstr = protocol::joinArgs(msg.args);
            std::cout << "[login] Received challstr, logging in as " << cfg.username << "...\n";
            login.onChallstr(challstr);  // a fresh handshake supersedes any pending retry
            if (!sendTrn(challstr)) {
                // On a RECONNECT challstr this used to set g_running=false —
                // with live battles that forfeited all of them over one
                // failed HTTP round trip. Schedule a retry instead; only an
                // exhausted budget gives up.
                if (!login.schedule("Could not obtain a login assertion")) {
                    g_running = false;
                }
            }
        } else if (msg.type == "updateuser") {
            // |updateuser|USER|NAMED|AVATAR|SETTINGS — NAMED is "1" once we're logged in.
            const bool named = msg.args.size() > 1 && msg.args[1] == "1";
            if (named && !loggedIn) {
                loggedIn = true;
                login.onLoggedIn();
                std::cout << "[login] Logged in. Connection is fully up.\n";
                if (!cfg.avatar.empty()) {
                    client.sendGlobal("/avatar " + cfg.avatar);
                }
                battles.onLoggedIn();
            }
        } else if (msg.type == "nametaken") {
            // |nametaken|NAME|MESSAGE. A ghost session from a previous process
            // keeps the name taken for minutes; retry with backoff unless the
            // rejection is permanent or the budget is spent.
            const std::string reason = protocol::joinArgs(msg.args, 1);
            std::cerr << "[login] Name rejected: " << msg.raw << "\n";
            if (!login.onNameTaken(reason)) g_running = false;
        }
    });

    std::signal(SIGINT, handleSignal);
    client.connect();

    while (g_running && !battles.done()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        battles.tick();  // choice watchdog: resend a throttled-away /choose
        if (const std::optional<std::string> challstr = login.due()) {
            std::cout << "[login] Retrying /trn as " << cfg.username << "...\n";
            if (!sendTrn(*challstr)) {
                // Assertion fetch failed (network blip): treat as another
                // rejection so the backoff keeps pacing us.
                if (!login.schedule("Assertion fetch failed")) break;
            }
        }
        // Graceful stop: once stop.grind exists and all battles have finished,
        // exit without abandoning anyone mid-game.
        if (battles.idle() && std::ifstream("stop.grind").good()) {
            std::cout << "[battle] stop.grind honored; exiting after live games finished\n";
            break;
        }
    }
    if (battles.done()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));  // let /leave flush
    }

    std::cout << "Shutting down...\n";
    client.close();
    ix::uninitNetSystem();
    return 0;
}
