#pragma once

#include <optional>
#include <string>

#include "util/config.h"

namespace net {

// Showdown user id: lowercased, alphanumeric only ("Some User!" -> "someuser").
std::string toUserId(const std::string& name);

// Exchanges the server's challstr for a login assertion (the token passed to /trn).
// Registered accounts POST to the login API; unregistered names use act=getassertion.
// Returns nullopt on failure (details are printed to stderr).
std::optional<std::string> fetchAssertion(const Config& cfg, const std::string& challstr);

}  // namespace net
