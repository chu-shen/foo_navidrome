#pragma once

#include <cstddef>
#include <string>

namespace navidrome {

inline std::string lowerAscii(std::string text) {
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}

inline std::string archiveMemberPath(std::string member, bool windows) {
    if (windows)
        for (char& c : member)
            if (c == '/') c = '\\';
    return member;
}

inline std::string unpackPathFor(const std::string& archivePath, const std::string& member, bool windows) {
    if (member.empty()) return archivePath;
    const std::size_t dot = archivePath.find_last_of('.');
    if (dot == std::string::npos) return archivePath;
    const std::string type = lowerAscii(archivePath.substr(dot + 1));
    if (type != "zip" && type != "rar" && type != "7z") return archivePath;
    return "unpack://" + type + "|" + std::to_string(archivePath.size()) + "|" + archivePath + "|"
        + archiveMemberPath(member, windows);
}

}
