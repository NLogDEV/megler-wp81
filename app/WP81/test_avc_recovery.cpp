// c++ -std=c++17 app/WP81/test_avc_recovery.cpp -o /tmp/test-recovery && /tmp/test-recovery
#include "PhoneAvcRecovery.h"
#include "PhoneVideoBudget.h"
#include <cassert>
#include <cstdio>

using namespace megler::app;
using Bytes = std::vector<uint8_t>;

static void testTextureBudget() {
    // A burst of 16 unreleased pictures, followed by steady playback.
    const int64_t frame = 854 * 480 * 4;
    int allocated = 0, idle = 0, copied = 0;
    for (int i = 0; i < 16; ++i) {
        if (idle) --idle;
        else ++allocated;
        assert(allocated * frame <= phonePictureBudget);
        if (reserveConversionSlot(allocated * frame, frame, idle > 0)) {
            ++idle;
            ++copied;
        }
    }
    assert(allocated == 10 && idle == 1 && copied == 7);
    // A second returned slot allows the next frame to stay on the GPU.
    assert(!reserveConversionSlot(allocated * frame, frame, true));
    assert(!reserveConversionSlot(phonePictureBudget - frame, frame, false));
    assert(reserveConversionSlot(phonePictureBudget, frame, false));
}

int main() {
    testTextureBudget();
    const Bytes key = {0,0,0,1,0x67,6, 0,0,0,1,0x68,7, 0,0,0,1,0x65,8};
    const Bytes delta = {0,0,0,1,0x41,1};
    const Bytes idr = {0,0,0,1,0x65,8};
    PhoneAvcRecovery recovery;
    std::vector<Bytes> received;
    std::vector<int64_t> times;
    auto send = [&](const uint8_t* p, size_t n, int64_t pts) {
        received.emplace_back(p, p+n);
        times.push_back(pts);
        return true;
    };

    // A delayed first sample fails conversion. Replay in decode order,
    // including the original, possibly non-monotonic timestamps.
    Bytes scratch = key;
    recovery.remember(scratch.data(), scratch.size(), 40000);
    scratch = delta;
    recovery.remember(scratch.data(), scratch.size(), 0);
    assert(recovery.restart(send) && !recovery.waiting);
    assert(received.size() == 2 && received[0] == key && received[1] == delta);
    assert(times[0] == 40000 && times[1] == 0);

    // Once a frame has been emitted, never repeat it. Retain the headers
    // for a later IDR which may arrive without inline SPS and PPS.
    recovery = {};
    recovery.remember(key.data(), key.size(), 0);
    recovery.finishStartup();
    assert(recovery.restart(send) && recovery.waiting);
    assert(recovery.resume(delta.data(), delta.size(), 40000, send));
    assert(received.size() == 2 && recovery.waiting);
    assert(recovery.resume(idr.data(), idr.size(), 80000, send));
    assert(received.size() == 3 && received.back() == key && times.back() == 80000 && !recovery.waiting);

    for (bool large : {false, true}) {
        recovery = {};
        scratch = key;
        if (large) scratch.resize((1u << 20) + 1);
        for (int i = 0; i < (large ? 1 : 17); ++i) recovery.remember(scratch.data(), scratch.size(), i);
        assert(recovery.restart(send) && recovery.waiting && received.size() == 3);
    }
    puts("AVC startup replay, IDR recovery and both memory bounds passed");
}
