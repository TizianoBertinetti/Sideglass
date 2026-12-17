#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace twinscreen {

// Incremental H.264 Annex-B NAL unit splitter.
// Finds 0x000001 and 0x00000001 start codes across arbitrary read chunks
// and emits complete NAL units (always normalized with a 4-byte 00 00 00 01 prefix).
class H264NalSplitter {
public:
    using NalCallback = std::function<bool(std::span<const uint8_t>)>;

    explicit H264NalSplitter(NalCallback cb) : callback_(std::move(cb)) {
        buffer_.reserve(512 * 1024);
    }

    // Returns false if callback requested stop (e.g. client disconnected).
    bool feed(std::span<const uint8_t> chunk) {
        buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());

        size_t pos = 0;
        // Find the first start code
        auto first = find_start_code(buffer_, 0);
        if (!first.found) {
            // Keep at most last 3 bytes in case a start code spans chunks
            if (buffer_.size() > 3) {
                buffer_.erase(buffer_.begin(), buffer_.end() - 3);
            }
            return true;
        }

        pos = first.offset;
        size_t current_start = pos;
        size_t search_from = pos + first.length;

        while (true) {
            auto next = find_start_code(buffer_, search_from);
            if (!next.found) {
                break;
            }

            // Emit NAL unit [current_start, next.offset)
            const auto nal_begin = buffer_.data() + current_start;
            const auto nal_size = next.offset - current_start;
            if (nal_size > 4) {
                if (!callback_(std::span<const uint8_t>(nal_begin, nal_size))) {
                    return false;
                }
            }

            current_start = next.offset;
            search_from = next.offset + next.length;
        }

        if (current_start > 0) {
            buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(current_start));
        }
        return true;
    }

private:
    struct StartCode {
        bool found = false;
        size_t offset = 0;
        size_t length = 0;
    };

    static StartCode find_start_code(const std::vector<uint8_t>& buf, size_t from) noexcept {
        const size_t n = buf.size();
        if (n < from + 3) {
            return {};
        }
        for (size_t i = from; i + 2 < n; ++i) {
            if (buf[i] == 0x00 && buf[i + 1] == 0x00) {
                if (buf[i + 2] == 0x01) {
                    return {true, i, 3};
                }
                if (i + 3 < n && buf[i + 2] == 0x00 && buf[i + 3] == 0x01) {
                    return {true, i, 4};
                }
            }
        }
        return {};
    }

    NalCallback callback_;
    std::vector<uint8_t> buffer_;
};

} // namespace twinscreen
