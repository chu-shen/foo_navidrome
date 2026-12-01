#include "TestHarness.h"
#include "../src/core/CueRange.h"

#include <cmath>

TEST_CASE(testCueRangeFromSamples) {
    const auto range = navidrome::cueRangeFromSamples(441000, 4410000, 44100);
    check(range.valid, "a cue range with a start and an end is valid");
    check(std::fabs(range.start - 10.0) < 1e-9, "the start sample converts to seconds");
    check(std::fabs(range.end - 100.0) < 1e-9, "the end sample converts to seconds");

    const auto openEnd = navidrome::cueRangeFromSamples(882000, 0, 44100);
    check(openEnd.valid, "an end of zero means the last cue track, valid to end of file");
    check(std::fabs(openEnd.start - 20.0) < 1e-9, "an open range keeps its start");
    check(openEnd.end == 0.0, "an open range keeps a zero end");

    const auto first = navidrome::cueRangeFromSamples(0, 44100, 44100);
    check(first.valid, "the first cue track starts at sample zero and is still a range");
    check(first.start == 0.0, "the first cue track starts at zero seconds");
    check(std::fabs(first.end - 1.0) < 1e-9, "the first cue track ends where the second begins");
}

TEST_CASE(testCueRangeRejectsBadData) {
    check(!navidrome::cueRangeFromSamples(0, 1000, 0).valid, "a missing sample rate has no range");
    check(!navidrome::cueRangeFromSamples(0, 44100, -48000).valid, "a negative sample rate has no range");
    check(!navidrome::cueRangeFromSamples(-1, 44100, 44100).valid, "a negative start has no range");
    check(!navidrome::cueRangeFromSamples(44100, -1, 44100).valid, "a negative end has no range");
    check(!navidrome::cueRangeFromSamples(44100, 44100, 44100).valid, "an empty range has no range");
    check(!navidrome::cueRangeFromSamples(88200, 44100, 44100).valid, "an end before the start has no range");
}

TEST_CASE(testCueRangeHighSampleRates) {
    const auto hd = navidrome::cueRangeFromSamples(0, 9600000, 96000);
    check(hd.valid, "a 96 kHz range is valid");
    check(std::fabs(hd.end - 100.0) < 1e-9, "a 96 kHz end converts correctly");
    check(std::fabs((hd.end - hd.start) - 100.0) < 1e-9, "a 96 kHz range keeps its length");

    const auto odd = navidrome::cueRangeFromSamples(1, 44101, 44100);
    check(odd.valid, "a range that does not start on a second boundary is valid");
    check(std::fabs(odd.start - (1.0 / 44100.0)) < 1e-12, "the start keeps sample precision");
    check(std::fabs((odd.end - odd.start) - 1.0) < 1e-12, "the length of one second of samples survives");
}
