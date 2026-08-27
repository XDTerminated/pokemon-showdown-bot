#pragma once

// Integer parsing for the protocol's number fields (Q-long-tail: atoi ->
// from_chars). Same contract the atoi call sites relied on: an optional
// sign, leading digits, anything after the number ignored, no number = 0.
// No locale, no undefined behaviour on overflow (saturates to 0).

#include <charconv>
#include <string_view>

namespace util {

inline int parseInt(std::string_view text, int fallback = 0) {
    int value = 0;
    const char* first = text.data();
    const char* last = text.data() + text.size();
    if (first != last && *first == '+') ++first;  // from_chars rejects a leading '+'
    const auto res = std::from_chars(first, last, value);
    return res.ec == std::errc() ? value : fallback;
}

}  // namespace util
