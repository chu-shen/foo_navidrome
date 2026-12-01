#pragma once

#include <cstdint>

namespace navidrome {

struct CueRange {
    bool   valid = false;
    double start = 0.0;
    double end   = 0.0;
};

inline CueRange cueRangeFromSamples(std::int64_t startSample, std::int64_t endSample, int sampleRate) {
    CueRange range;
    if (sampleRate <= 0 || startSample < 0 || endSample < 0) return range;
    if (endSample > 0 && endSample <= startSample) return range;
    range.start = static_cast<double>(startSample) / static_cast<double>(sampleRate);
    range.end = static_cast<double>(endSample) / static_cast<double>(sampleRate);
    range.valid = true;
    return range;
}
}
