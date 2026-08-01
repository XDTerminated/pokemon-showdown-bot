#include "net/login.h"

#include <cctype>
#include <iostream>

#include <ixwebsocket/IXHttpClient.h>
#include <nlohmann/json.hpp>

namespace net {

namespace {

constexpr const char* kActionUrl = "https://play.pokemonshowdown.com/action.php";

std::string urlEncode(const std::string& value) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

ix::SocketTLSOptions tlsOptions(const Config& cfg) {
    ix::SocketTLSOptions tls;
    tls.caFile = cfg.insecure_tls ? "NONE" : "SYSTEM";
    return tls;
}

// The login API prefixes its JSON body with ']' to prevent JSON hijacking.
std::optional<std::string> assertionFromLoginJson(const std::string& payload) {
    size_t jsonStart = payload.find('{');
    if (jsonStart == std::string::npos) {
        std::cerr << "[login] Unexpected login response: " << payload << "\n";
        return std::nullopt;
    }
    auto j = nlohmann::json::parse(payload.substr(jsonStart), nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.contains("assertion")) {
        std::cerr << "[login] Login response had no assertion: " << payload << "\n";
        return std::nullopt;
    }
    return j["assertion"].get<std::string>();
}

}  // namespace

std::string toUserId(const std::string& name) {
    std::string id;
    for (unsigned char c : name) {
        if (std::isalnum(c)) id += static_cast<char>(std::tolower(c));
    }
    return id;
}

std::optional<std::string> fetchAssertion(const Config& cfg, const std::string& challstr) {
    ix::HttpClient http;
    http.setTLSOptions(tlsOptions(cfg));
    auto args = http.createRequest();
    args->connectTimeout = 15;
    args->transferTimeout = 15;

    std::optional<std::string> assertion;

    if (!cfg.password.empty()) {
        ix::HttpParameters params;
        params["name"] = cfg.username;
        params["pass"] = cfg.password;
        params["challstr"] = challstr;
        auto response = http.post(cfg.login_url, params, ix::HttpFormDataParameters{}, args);
        if (response->statusCode != 200) {
            std::cerr << "[login] Login request failed (HTTP " << response->statusCode << "): "
                      << response->errorMsg << "\n";
            return std::nullopt;
        }
        assertion = assertionFromLoginJson(response->body);
    } else {
        std::string url = std::string(kActionUrl) + "?act=getassertion&userid=" +
                          urlEncode(toUserId(cfg.username)) + "&challstr=" + urlEncode(challstr);
        auto response = http.get(url, args);
        if (response->statusCode != 200) {
            std::cerr << "[login] getassertion failed (HTTP " << response->statusCode << "): "
                      << response->errorMsg << "\n";
            return std::nullopt;
        }
        assertion = response->body;
    }

    if (!assertion || assertion->empty() || *assertion == ";") {
        std::cerr << "[login] Server rejected login (wrong password, or name is registered).\n";
        return std::nullopt;
    }
    if (assertion->rfind(";;", 0) == 0) {
        std::cerr << "[login] Login error: " << assertion->substr(2) << "\n";
        return std::nullopt;
    }
    return assertion;
}

}  // namespace net
