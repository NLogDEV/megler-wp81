#pragma once
#include <cstdint>

namespace phone {
constexpr uint32_t importChunk = 512 * 1024;
enum class Transfer { Complete, ReadFailed, WriteFailed, WrongSize };

// The provider owns each block until the next read. Reads can return
// short blocks and the file system can split one block across writes.
template<class Read, class Write, class Progress>
Transfer importStream(uint64_t expected, Read read, Write write, Progress progress) {
    uint64_t total = 0;
    for (;;) {
        const uint8_t* data = nullptr;
        uint32_t size = 0;
        if (!read(data, size) || size > importChunk || (size && !data)) return Transfer::ReadFailed;
        if (!size) return total && (!expected || total == expected) ? Transfer::Complete : Transfer::WrongSize;
        if (expected && size > expected - total) return Transfer::WrongSize;
        while (size) {
            uint32_t written = 0;
            if (!write(data, size, written) || !written || written > size) return Transfer::WriteFailed;
            data += written;
            size -= written;
            total += written;
        }
        progress(total);
    }
}
}
