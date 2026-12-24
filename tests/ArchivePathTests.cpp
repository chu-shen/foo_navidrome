#include "TestHarness.h"
#include "../src/core/ArchivePath.h"
#include "../src/core/SubsonicTypes.h"

#include <string>

TEST_CASE(testArchivePath) {
    using navidrome::archiveMemberPath;
    using navidrome::unpackPathFor;

    const std::string archive = "P:\\Media02\\Music02\\ANIME\\Album.rar";
    const std::string member = "[220727] Album FLAC+BK/01. Be Crazy For Me.flac";

    const std::string windows = unpackPathFor(archive, member, true);
    check(windows == "unpack://rar|" + std::to_string(archive.size()) + "|" + archive
          + "|[220727] Album FLAC+BK\\01. Be Crazy For Me.flac",
          "Windows member separators become backslashes");
    const std::string posixArchive = "/music/Album.rar";
    const std::string posix = unpackPathFor(posixArchive, "Disc/01.flac", false);
    check(posix == "unpack://rar|" + std::to_string(posixArchive.size()) + "|" + posixArchive + "|Disc/01.flac",
          "POSIX keeps forward slashes");

    check(unpackPathFor("C:\\Music\\Album.ZIP", "x.flac", true).rfind("unpack://zip|", 0) == 0,
          "the archive type is lowercased");
    check(unpackPathFor("C:\\Music\\Album.7z", "x.flac", true).rfind("unpack://7z|", 0) == 0,
          "7z is recognised");
    check(unpackPathFor("C:\\Music\\Song.flac", "x.flac", true) == "C:\\Music\\Song.flac",
          "a non-archive path is left alone");
    check(unpackPathFor("C:\\Music\\NoExtension", "x.flac", true) == "C:\\Music\\NoExtension",
          "a path without an extension is left alone");
    check(unpackPathFor(archive, "", true) == archive, "an empty member opens the archive itself");

    const std::string japanese = "P:\\音楽\\アルバム.rar";
    const std::string packed = unpackPathFor(japanese, "Disc/01.flac", true);
    check(packed.find("|" + std::to_string(japanese.size()) + "|") != std::string::npos,
          "the length is the UTF-8 byte count of the archive path");
    check(archiveMemberPath("a/b/c.flac", true) == "a\\b\\c.flac", "every separator is converted");
    check(archiveMemberPath("a/b/c.flac", false) == "a/b/c.flac", "POSIX members are unchanged");
}
