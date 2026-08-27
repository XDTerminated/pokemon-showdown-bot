#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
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

void warnIfDataStale(const std::string& dataDir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto path = fs::path(dataDir) / "gen9randombattle.json";
    const auto mtime = fs::last_write_time(path, ec);
    if (ec) return;
    const auto age = fs::file_time_type::clock::now() - mtime;
    const auto days = std::chrono::duration_cast<std::chrono::hours>(age).count() / 24;
    if (days > kDataMaxAgeDays) {
        std::cerr << "[data] WARNING: " << path.string() << " is " << days
                  << " days old (limit " << kDataMaxAgeDays
                  << "); run scripts/update-data.ps1\n";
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

    // |nametaken| retry: the handler runs on the socket thread, so it only
    // schedules; the main loop performs the re-login (blocking HTTP is fine
    // there -- nothing else is happening while we are not logged in).
    std::mutex retryMutex;  // guards retry + lastChallstr
    net::LoginRetry retry;
    retry.maxAttempts = cfg.login_retry_max;
    retry.baseSeconds = cfg.login_retry_base_s;
    std::string lastChallstr;
    std::atomic<long long> retryAtMs{-1};  // steady_clock ms; -1 = nothing pending
    const auto nowMs = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    // Assertion fetch failed (login server down, network blip): pace another
    // attempt with the same backoff as a |nametaken|. Returns false when the
    // budget is spent. Caller must NOT hold retryMutex.
    const auto scheduleLoginRetry = [&](const char* why) -> bool {
        std::lock_guard<std::mutex> lock(retryMutex);
        const int delay = retry.nextDelaySeconds();
        if (delay < 0) {
            std::cerr << "[login] " << why << "; giving up after " << retry.attempts
                      << " retries.\n";
            return false;
        }
        std::cout << "[login] " << why << "; retrying in " << delay << "s (attempt "
                  << retry.attempts << "/" << retry.maxAttempts << ")\n";
        retryAtMs = nowMs() + 1000LL * delay;
        return true;
    };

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
            {
                std::lock_guard<std::mutex> lock(retryMutex);
                lastChallstr = challstr;
            }
            retryAtMs = -1;  // a fresh handshake supersedes any pending retry
            if (!sendTrn(challstr)) {
                // On a RECONNECT challstr this used to set g_running=false —
                // with live battles that forfeited all of them over one
                // failed HTTP round trip. Schedule a retry instead; only an
                // exhausted budget gives up.
                if (!scheduleLoginRetry("Could not obtain a login assertion")) {
                    g_running = false;
                }
            }
        } else if (msg.type == "updateuser") {
            // |updateuser|USER|NAMED|AVATAR|SETTINGS — NAMED is "1" once we're logged in.
            const bool named = msg.args.size() > 1 && msg.args[1] == "1";
            if (named && !loggedIn) {
                loggedIn = true;
                {
                    std::lock_guard<std::mutex> lock(retryMutex);
                    retry.reset();
                }
                retryAtMs = -1;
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
            std::lock_guard<std::mutex> lock(retryMutex);
            int delay = -1;
            if (!net::LoginRetry::isPermanentRejection(reason)) delay = retry.nextDelaySeconds();
            if (delay < 0) {
                std::cerr << "[login] Giving up after " << retry.attempts << " retries.\n";
                g_running = false;
                return;
            }
            std::cout << "[login] Retrying login in " << delay << "s (attempt " << retry.attempts
                      << "/" << retry.maxAttempts << ")\n";
            retryAtMs = nowMs() + 1000LL * delay;
        }
    });

    std::signal(SIGINT, handleSignal);
    client.connect();

    while (g_running && !battles.done()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        battles.tick();  // choice watchdog: resend a throttled-away /choose
        if (const long long at = retryAtMs.load(); at >= 0 && nowMs() >= at) {
            retryAtMs = -1;
            std::string challstr;
            {
                std::lock_guard<std::mutex> lock(retryMutex);
                challstr = lastChallstr;
            }
            std::cout << "[login] Retrying /trn as " << cfg.username << "...\n";
            if (!sendTrn(challstr)) {
                // Assertion fetch failed (network blip): treat as another
                // rejection so the backoff keeps pacing us. The retry state
                // is shared with the socket-thread handler: take its lock.
                if (!scheduleLoginRetry("Assertion fetch failed")) break;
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
