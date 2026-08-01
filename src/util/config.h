#pragma once

#include <string>

struct Config {
    std::string server_url;
    std::string login_url;
    std::string username;
    std::string password;   // empty = play as unregistered name (guest assertion)
    std::string format;
    std::string avatar;
    bool insecure_tls = false;  // last-resort escape hatch if cert verification fails

    // Throws std::runtime_error with a human-readable message on failure.
    static Config load(const std::string& path);
};
