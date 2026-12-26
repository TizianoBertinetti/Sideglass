#pragma once

#include <cstdint>
#include <span>

namespace twinscreen {

// True if an Annex B frame can start the picture: it carries an IDR, or the headers sent before one.
// Looks only up to the first slice, which decides: the rest of the frame is compressed data.
inline bool starts_picture(std::span<const uint8_t> frame, bool hevc) {
    for (size_t i = 0; i + 3 < frame.size(); ++i) {
        if (frame[i] != 0 || frame[i + 1] != 0 || frame[i + 2] != 1) continue;
        const uint8_t header = frame[i + 3];
        const int type = hevc ? (header >> 1) & 0x3F : header & 0x1F;
        if (hevc ? (type == 19 || type == 20 || type == 32) : (type == 5 || type == 7)) return true;
        if (hevc ? type < 32 : (type >= 1 && type <= 4)) return false;
        i += 3;
    }
    return false;
}

} // namespace twinscreen
