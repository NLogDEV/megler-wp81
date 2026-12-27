// c++ -std=c++17 app/WP81/test_battery.cpp -Icore/include -o /tmp/battery && /tmp/battery
#include "PhoneBattery.h"
#include <cassert>

int main() {
    megler_battery b{};
    assert(phone::batteryReading(37, 45000000000LL, b));
    assert(b.present && b.level == 37 && b.status == 3 && !b.plugged);
    assert(b.temperature == INT_MIN && !b.voltage_mv);
    assert(phone::batteryReading(37, INT64_MAX, b) && b.status == 2 && b.plugged);
    assert(phone::batteryReading(100, INT64_MAX, b) && b.status == 5 && b.plugged);
    assert(phone::batteryReading(100, 1, b) && b.status == 3 && !b.plugged);
    assert(phone::batteryReading(0, 0, b) && b.status == 1 && !b.plugged);
    assert(!phone::batteryReading(-1, 1, b));
    assert(!phone::batteryReading(101, INT64_MAX, b));
}
