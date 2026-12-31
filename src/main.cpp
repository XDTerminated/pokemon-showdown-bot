#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#include <ixwebsocket/IXNetSystem.h>

#include "battle/battle_manager.h"
#include "data/dex.h"
#include "net/login.h"
#include "net/login_session.h"
#include "net/showdown_client.h"
#include "util/config.h"
#include "version.h"

namespace {

std::atomic<bool> g_running{true};

volatile std::sig_atomic_t g_interrupts = 0;

// The first Ctrl-C finishes the live games, the second one leaves them.
void handleSignal(int) {
    g_interrupts = g_interrupts + 1;
    if (g_interrupts > 1) g_running = false;
}

// The randbats sets change with every Showdown update; a bot modelling
// last month's sets mispredicts levels and movepools (the 2026-08-26
// mechanics audit found 6 levels + 6 movepools stale after 25 days).
// tools/data/update_data.py refreshes them; this only nags.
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
        std::cerr << "[data] WARNING: " << path.string() << " is " << days << " days old (limit "
                  << kDataMaxAgeDays << "); run tools/data/update_data.py\n";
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

    // The socket thread runs the handlers below until client.close() at the
    // bottom of main; nothing they capture may be destroyed before that.
    net::ShowdownClient client(cfg.server_url, cfg.insecure_tls, cfg.reconnect_max);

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

    // Every challstr -- first connection or a reconnect -- runs the full
    // handshake; the manager resumes its search / accept mode on each login.
    net::LoginSession login(cfg.login_retry_max, cfg.login_retry_base_s, cfg.username, sendTrn,
                            [&] {
                                if (!cfg.avatar.empty()) {
                                    client.sendGlobal("/avatar " + cfg.avatar);
                                }
                                battles.onLoggedIn();
                            });

    client.setConnectionHandler([&](const net::ConnectionEvent& ev) {
        switch (ev.kind) {
            case net::ConnectionEvent::Kind::Lost:
                login.onConnectionLost();
                battles.onConnectionLost();
                break;
            case net::ConnectionEvent::Kind::GaveUp:
                std::cerr << "[net] Giving up on the connection after " << ev.attempt
                          << " failed attempts (reconnect_max); exiting\n";
                g_running = false;
                break;
            case net::ConnectionEvent::Kind::Open:
            case net::ConnectionEvent::Kind::Reconnected:
                break;  // the server's challstr drives the (re-)login
        }
    });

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

        if (!login.handleMessage(msg)) g_running = false;  // login budget spent
    });

    std::signal(SIGINT, handleSignal);
    client.connect();

    bool stopAsked = false;
    while (g_running && !battles.done()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        battles.tick();            // choice watchdog + reconnect restore grace
        if (!login.poll()) break;  // a due login retry whose budget is spent
        // Graceful stop: once stop.grind exists and all battles have finished,
        // exit without abandoning anyone mid-game.
        if (g_interrupts > 0 && !stopAsked) {
            stopAsked = true;
            std::cout << "[battle] Interrupted: finishing the live games (Ctrl-C again to quit)\n";
            battles.requestStop();
        }
        if (battles.drained()) {
            std::cout << "[battle] Stop honored; exiting after live games finished\n";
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
