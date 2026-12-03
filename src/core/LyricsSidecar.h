#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace navidrome {

inline std::string replaceFileExtension(const std::string& path, const char* extension) {
    const std::size_t separator = path.find_last_of("/\\");
    const std::size_t dot = path.find_last_of('.');
    const std::size_t cut = (dot == std::string::npos || (separator != std::string::npos && dot < separator))
        ? path.size() : dot;
    return path.substr(0, cut) + extension;
}

inline std::vector<std::string> lyricsSidecarCandidates(const std::string& audioPath) {
    return {
        replaceFileExtension(audioPath, ".lrc"),
        replaceFileExtension(audioPath, ".elrc"),
        replaceFileExtension(audioPath, ".txt"),
    };
}

inline bool lyricsTextHasTimestamps(const std::string& text) {
    std::size_t lineStart = 0;
    while (lineStart <= text.size()) {
        std::size_t pos = lineStart;
        while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) ++pos;
        if (pos < text.size() && text[pos] == '[') {
            ++pos;
            std::size_t minuteDigits = 0;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') { ++pos; ++minuteDigits; }
            if (minuteDigits > 0 && pos < text.size() && text[pos] == ':') {
                ++pos;
                std::size_t secondDigits = 0;
                while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') { ++pos; ++secondDigits; }
                if (secondDigits > 0) return true;
            }
        }
        const std::size_t next = text.find('\n', lineStart);
        if (next == std::string::npos) break;
        lineStart = next + 1;
    }
    return false;
}

}
