#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace megler::app {
// 420O cannot be read on the CPU. Keep a short prefix of compressed input
// until the first GPU conversion works, so a failed first blit can restart
// the software MFT without losing the opening keyframe.
class PhoneAvcRecovery {
    struct Unit {
        std::vector<uint8_t> bytes;
        int64_t pts;
    };
    std::vector<Unit> prefix;
    size_t held = 0;
    bool starting = true;
    std::vector<uint8_t> sps, pps;

    // The core supplies four-byte Annex B start codes, one access unit
    // per push. Stop at the first slice, without scanning the payload.
    bool headers(const uint8_t* data, size_t size) {
        size_t i = 0;
        while (i + 4 < size) {
            if (data[i] || data[i+1] || data[i+2] || data[i+3] != 1) return false;
            const unsigned type = data[i + 4] & 31;
            if (type >= 1 && type <= 5) return type == 5;
            size_t end = i + 5;
            while (end + 4 < size && (data[end] || data[end+1] || data[end+2] || data[end+3] != 1)) ++end;
            if (end + 4 >= size) end = size;
            if ((type == 7 || type == 8) && end - i <= 65536)
                (type == 7 ? sps : pps).assign(data + i, data + end);
            i = end;
        }
        return false;
    }

public:
    bool waiting = false;

    void finishStartup() {
        prefix.clear();
        held = 0;
        starting = false;
    }

    void remember(const uint8_t* data, size_t size, int64_t pts) {
        headers(data, size);
        if (!starting) return;
        if (prefix.size() >= 16 || size > (1u << 20) - held) {
            finishStartup();
            return;
        }
        prefix.push_back({std::vector<uint8_t>(data, data + size), pts});
        held += size;
    }

    template<class Send> bool restart(Send send) {
        waiting = prefix.empty();
        bool ok = true;
        for (const auto& unit : prefix)
            if (!send(unit.bytes.data(), unit.bytes.size(), unit.pts)) {
                ok = false;
                break;
            }
        finishStartup();
        return ok;
    }

    // After a mid-stream failure, skip dependent frames until an IDR.
    template<class Send> bool resume(const uint8_t* data, size_t size, int64_t pts, Send send) {
        if (!headers(data, size)) return true;
        std::vector<uint8_t> unit;
        unit.reserve(sps.size() + pps.size() + size);
        unit.insert(unit.end(), sps.begin(), sps.end());
        unit.insert(unit.end(), pps.begin(), pps.end());
        unit.insert(unit.end(), data, data + size);
        waiting = false;
        return send(unit.data(), unit.size(), pts);
    }
};
}
