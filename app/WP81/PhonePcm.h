#pragma once
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace phone {
// MediaCapture emits a seekable Wave file. Only forward complete, new PCM
// frames. The muxer can split the header and rewrite its sizes on close.
class WavePcm {
    uint8_t header[4096]{};
    uint32_t used = 0, begin = 0, partial = 0;
    int16_t block[1024]{};
    uint32_t word(unsigned pos) const {
        uint32_t value;
        std::memcpy(&value, header + pos, 4);
        return value;
    }
    bool parse() {
        if (used < 12) return true;
        if (word(0) != 0x46464952 || word(8) != 0x45564157) return false;
        for (unsigned pos = 12; pos + 8 <= used;) {
            if (word(pos) == 0x61746164) {
                begin = pos + 8;
                return true;
            }
            unsigned size = word(pos + 4);
            if (size > sizeof(header) - pos - 8) return false;
            pos += 8 + size + (size & 1);
        }
        return used < sizeof(header);
    }

public:
    uint64_t end = 0;
    template<class Push>
    bool write(uint64_t offset, const uint8_t* bytes, unsigned count, unsigned channels, Push push) {
        if (channels != 1 && channels != 2) return false;
        if (!count || offset + count <= end) return true;
        if (offset < end) {
            unsigned skip = unsigned(end - offset);
            bytes += skip;
            count -= skip;
        } else if (offset > end) {
            // Some encoders reserve the header and fill it on finalize.
            if (begin || offset > sizeof(header)) return false;
            begin = unsigned(offset);
            end = offset;
        }
        end += count;
        while (!begin && count) {
            header[used++] = *bytes++;
            --count;
            if (!parse()) return false;
        }
        const unsigned stride = 2 * channels;
        while (count) {
            unsigned n = std::min<unsigned>(sizeof(block) - partial, count);
            std::memcpy(reinterpret_cast<uint8_t*>(block) + partial, bytes, n);
            unsigned full = (partial + n) / stride;
            partial = (partial + n) % stride;
            if (full) {
                push(block, int(full));
                if (partial) std::memmove(block, block + full * channels, partial);
            }
            bytes += n;
            count -= n;
        }
        return true;
    }
};
}
