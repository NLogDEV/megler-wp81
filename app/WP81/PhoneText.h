#pragma once
#include <string>

namespace phone {
// A leading space lets the phone delete a character that was already
// in Android's field when the keyboard opened. A suggestion may replace
// several characters. Android Backspace removes one Unicode scalar.
struct TextEdit {
    unsigned erase = 0;
    size_t start = 0;
};
inline TextEdit changedTail(const std::wstring& before, const std::wstring& after) {
    size_t same = 0;
    while (same < before.size() && same < after.size() && before[same] == after[same]) ++same;
    if (same && before[same-1] >= 0xd800 && before[same-1] <= 0xdbff) --same;
    unsigned erase = 0;
    for (size_t i = same; i < before.size(); ++i)
        if (before[i] < 0xdc00 || before[i] > 0xdfff) ++erase;
    // Focus can select the leading spacer. Replacing it with text must
    // not backspace into an Android field that already had a value.
    if (!same && !after.empty() && !before.empty() && before[0] == L' ') --erase;
    return {erase, same};
}
inline int coveredPixels(float covered, float extent, int pixels) {
    if (!(extent > 0 && covered > 0 && covered <= extent && pixels > 0)) return 0;
    return int(covered * pixels / extent + 0.5f);
}

// The XAML window stays upright when only the Android surface rotates.
// In landscape the native keyboard covers a side of the guest.
struct PhoneInsets {
    int left, top, right, keyboard;
};
inline PhoneInsets inputInsets(int rotation, int status, int keyboard) {
    switch (rotation) {
    case 1: return {0, 0, keyboard, 0};
    case 2: return {0, keyboard, 0, 0};
    case 3: return {keyboard, 0, 0, 0};
    default: return {0, status, 0, keyboard};
    }
}
}
