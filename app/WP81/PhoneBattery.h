#pragma once
#include <climits>
#include <cstdint>
#include "megler.h"

namespace phone {
// WP8.1 reports a percentage and remaining discharge time. A charger
// makes the time infinite. The power source type is unavailable.
inline bool batteryReading(int percent, int64_t remaining, megler_battery& out) {
    if (percent < 0 || percent > 100) return false;
    constexpr int unknown = 1, charging = 2, discharging = 3, full = 5;
    out = {};
    out.level = percent;
    out.present = true;
    out.temperature = INT_MIN;
    if (remaining == INT64_MAX) {
        out.plugged = 1; // Android's generic mains value
        out.status = percent == 100 ? full : charging;
    } else {
        out.status = remaining > 0 ? discharging : unknown;
    }
    return true;
}
} // namespace phone
