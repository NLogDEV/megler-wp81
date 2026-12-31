#include "PhonePcm.h"
#include <cassert>
#include <cstdio>
#include <vector>

int main() {
    std::vector<uint8_t> wave = {
        'R','I','F','F',0,0,0,0,'W','A','V','E',
        'J','U','N','K',1,0,0,0,99,0,
        'f','m','t',' ',16,0,0,0,1,0,2,0,0x80,0xbb,0,0,0,0xee,2,0,4,0,16,0,
        'd','a','t','a',0,0,0,0};
    unsigned header = wave.size();
    for (unsigned i = 0; i < 6216; i++) wave.push_back(uint8_t(i));
    for (unsigned channels : {1u, 2u}) {
        for (unsigned chunk : {1u, 9u, 54u, 107u, 2049u, 7000u}) {
            phone::WavePcm sink;
            unsigned cursor = header;
            auto push = [&](const int16_t* p, int frames) {
                unsigned n = 2 * frames * channels;
                assert(cursor + n <= wave.size());
                assert(!std::memcmp(p, wave.data()+cursor, n));
                cursor += n;
            };
            for (unsigned i = 0; i < wave.size(); i += chunk) {
                unsigned n = std::min<unsigned>(wave.size() - i, chunk);
                assert(sink.write(i, wave.data() + i, n, channels, push));
            }
            assert(sink.write(0, wave.data(), header, channels, push));
            assert(cursor == wave.size());
            phone::WavePcm reserved;
            cursor = header;
            assert(reserved.write(header, wave.data()+header, wave.size()-header, channels, push));
            assert(cursor == wave.size());
        }
    }
    phone::WavePcm invalid;
    auto fail = [](const int16_t*, int) { assert(false); };
    assert(!invalid.write(0, wave.data(), 1, 0, fail));
    assert(!invalid.write(4097, wave.data(), 1, 1, fail));
    assert(!invalid.write(0, wave.data()+1, 12, 1, fail));
    std::puts("Microphone split Wave headers, PCM frames, header rewrites and invalid input passed");
}
