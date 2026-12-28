// Run without arguments for boundary tests. Pass a source and a new
// destination to exercise the same loop with a real APK.
#include "ImportStream.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <vector>

using namespace phone;
int main(int argc, char** argv) {
    std::vector<uint8_t> buffer(importChunk);
    uint64_t progress = 0;
    auto report = [&](uint64_t bytes) { progress = bytes; };
    constexpr uint64_t large = (5ull << 30) + 19;
    uint64_t remaining = large;
    auto read = [&](const uint8_t*& data, uint32_t& count) {
        count = uint32_t(std::min<uint64_t>(remaining, importChunk - 31));
        data = buffer.data();
        remaining -= count;
        return true;
    };
    auto write = [](const uint8_t*, uint32_t n, uint32_t& written) {
        written = std::min(n, 65537u);
        return true;
    };
    assert(importStream(large, read, write, report) == Transfer::Complete && progress == large);
    remaining = 10;
    assert(importStream(11, read, write, report) == Transfer::WrongSize);
    remaining = 12;
    assert(importStream(11, read, write, report) == Transfer::WrongSize);
    assert(importStream(0, read, write, report) == Transfer::WrongSize);
    remaining = 21;
    assert(importStream(0, read, write, report) == Transfer::Complete && progress == 21);
    remaining = 18;
    auto stalled = [](const uint8_t*, uint32_t, uint32_t&) { return true; };
    assert(importStream(18, read, stalled, report) == Transfer::WriteFailed);
    auto rejected = [](const uint8_t*&, uint32_t&) { return false; };
    assert(importStream(20, rejected, write, report) == Transfer::ReadFailed);
    puts("5 GiB transfer simulation, short writes, size mismatch and failed reads passed");
    if (argc == 1) return 0;
    assert(argc == 3);
    FILE* src = fopen(argv[1], "rb");
    FILE* dst = fopen(argv[2], "wbx");
    assert(src && dst);
    auto readFile = [&](const uint8_t*& data, uint32_t& count) {
        data = buffer.data();
        count = uint32_t(fread(buffer.data(), 1, importChunk, src));
        return !ferror(src);
    };
    auto writeFile = [&](const uint8_t* data, uint32_t n, uint32_t& written) {
        written = uint32_t(fwrite(data, 1, n, dst));
        return !ferror(dst);
    };
    assert(importStream(std::filesystem::file_size(argv[1]), readFile, writeFile, report) == Transfer::Complete);
    assert(!fclose(dst) && !fclose(src));
    printf("Copied %llu bytes\n", (unsigned long long)progress);
}
