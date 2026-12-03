#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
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

constexpr std::size_t kLyricsTextLimit = 256 * 1024;

inline void appendUtf8(std::string& out, std::uint32_t code) {
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (code >> 18));
        out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

inline std::string decodeLyricsBytes(const std::string& bytes) {
    const auto byte = [&bytes](std::size_t i) { return static_cast<unsigned char>(bytes[i]); };
    std::string decoded;
    if (bytes.size() >= 2 && byte(0) == 0xFF && byte(1) == 0xFE) {
        for (std::size_t i = 2; i + 1 < bytes.size(); i += 2) {
            std::uint32_t code = byte(i) | (byte(i + 1) << 8);
            if (code >= 0xD800 && code <= 0xDBFF && i + 3 < bytes.size()) {
                const std::uint32_t low = byte(i + 2) | (byte(i + 3) << 8);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    i += 2;
                }
            }
            appendUtf8(decoded, code);
        }
    } else if (bytes.size() >= 2 && byte(0) == 0xFE && byte(1) == 0xFF) {
        for (std::size_t i = 2; i + 1 < bytes.size(); i += 2) {
            std::uint32_t code = (byte(i) << 8) | byte(i + 1);
            if (code >= 0xD800 && code <= 0xDBFF && i + 3 < bytes.size()) {
                const std::uint32_t low = (byte(i + 2) << 8) | byte(i + 3);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    i += 2;
                }
            }
            appendUtf8(decoded, code);
        }
    } else {
        decoded = bytes;
        if (decoded.size() >= 3 && byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF) decoded.erase(0, 3);
    }
    std::string text;
    text.reserve(decoded.size());
    for (std::size_t i = 0; i < decoded.size(); ++i) {
        const char c = decoded[i];
        if (c == '\0') return {};
        if (c == '\r') {
            text += '\n';
            if (i + 1 < decoded.size() && decoded[i + 1] == '\n') ++i;
            continue;
        }
        text += c;
    }
    while (!text.empty()) {
        const char back = text.back();
        if (back != '\n' && back != ' ' && back != '\t') break;
        text.pop_back();
    }
    if (text.size() > kLyricsTextLimit) return {};
    return text;
}

struct LyricsSidecarHit {
    std::string path;
    std::string text;
};

template <class Reader>
inline LyricsSidecarHit readLyricsSidecar(const std::string& audioPath, Reader&& readBytes) {
    LyricsSidecarHit plain;
    for (const auto& path : lyricsSidecarCandidates(audioPath)) {
        std::string text = decodeLyricsBytes(readBytes(path));
        if (text.empty()) continue;
        if (lyricsTextHasTimestamps(text)) return { path, std::move(text) };
        if (plain.text.empty()) plain = { path, std::move(text) };
    }
    return plain;
}

}
