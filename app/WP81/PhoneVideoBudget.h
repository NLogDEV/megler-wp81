#pragma once
#include <cstdint>

namespace megler::app {
// Device-wide allowance for converted BGRA output textures. Staging and
// compressed input are separate. A returned slot is already paid for.
constexpr int64_t phonePictureBudget = 16ll << 20;

inline bool reserveConversionSlot(int64_t used, int64_t frame, bool spare) {
    // Leave one matching texture reusable even when the player is holding
    // all earlier outputs. 420O itself has no CPU-readable representation.
    return !spare && frame > phonePictureBudget - used;
}
}
