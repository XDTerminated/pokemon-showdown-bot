#pragma once

#include <cctype>
#include <string>

namespace util {

// Showdown id: lowercase alphanumerics only ("Great Tusk" -> "greattusk").
// Used for usernames, species, moves, formats — everything keyed server-side.
inline std::string toId(const std::string& text) {
    std::string id;
    for (unsigned char c : text) {
        if (std::isalnum(c)) id += static_cast<char>(std::tolower(c));
    }
    return id;
}

}  // namespace util
