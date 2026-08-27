#include "protocol/message.h"

#include <string_view>

namespace protocol {

namespace {

std::vector<std::string_view> splitLines(std::string_view text) {
    std::vector<std::string_view> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            if (start < text.size()) lines.push_back(text.substr(start));
            break;
        }
        if (end > start) lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

}  // namespace

std::vector<Message> parseFrame(std::string_view payload) {
    std::vector<Message> messages;
    std::string room;

    for (const std::string_view line : splitLines(payload)) {
        if (line[0] == '>') {
            room = std::string(line.substr(1));
            continue;
        }

        Message msg;
        msg.room = room;
        msg.raw = std::string(line);

        if (line[0] == '|') {
            size_t typeEnd = line.find('|', 1);
            if (typeEnd == std::string::npos) {
                msg.type = std::string(line.substr(1));
            } else {
                msg.type = std::string(line.substr(1, typeEnd - 1));
                size_t start = typeEnd + 1;
                while (true) {
                    size_t end = line.find('|', start);
                    if (end == std::string::npos) {
                        msg.args.emplace_back(line.substr(start));
                        break;
                    }
                    msg.args.emplace_back(line.substr(start, end - start));
                    start = end + 1;
                }
            }
        }
        messages.push_back(std::move(msg));
    }
    return messages;
}

std::string joinArgs(const std::vector<std::string>& args, size_t fromIndex) {
    std::string out;
    for (size_t i = fromIndex; i < args.size(); ++i) {
        if (i > fromIndex) out += '|';
        out += args[i];
    }
    return out;
}

}  // namespace protocol
