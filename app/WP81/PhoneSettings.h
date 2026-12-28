#pragma once
#include "megler.h"

namespace phone {
struct Provider {
    const wchar_t* label;
    const wchar_t* url;
};

inline constexpr Provider providers[] = {
    {L"Phone default", nullptr},
    {L"Cloudflare", L"https://cloudflare-dns.com/dns-query"},
    {L"Google Public DNS", L"https://dns.google/dns-query"},
    {L"Quad9", L"https://dns.quad9.net/dns-query"},
};
inline constexpr const wchar_t* logLevels[] = {
    L"Debug", L"Info", L"Warnings", L"Errors", L"Off"
};

struct PhoneSettings {
    unsigned provider = 0;
    unsigned log = MEGLER_LOG_INFO;
    bool segoe = false;
    // Store the opt-out bit so preferences from older versions stay adaptive.
    bool adaptive = true;
    bool nativeResolution = false;
    bool limitGL = false;
    bool adaptiveGL = false;
    static constexpr unsigned providerCount = sizeof(providers)/sizeof(providers[0]);
    static constexpr unsigned levelCount = sizeof(logLevels)/sizeof(logLevels[0]);
    bool writes(int level) const { return log <= MEGLER_LOG_ERROR && level >= int(log); }
    unsigned encode() const {
        return 0x01000000u | (unsigned(adaptiveGL) << 20) | (unsigned(limitGL) << 19) | (unsigned(nativeResolution) << 18) | (unsigned(!adaptive) << 17) |
               (unsigned(segoe) << 16) | (provider << 8) | log;
    }
    static PhoneSettings decode(unsigned value) {
        PhoneSettings s{(value >> 8) & 255, value & 255, (value & 0x10000u) != 0,
                        !(value & 0x20000u), (value & 0x40000u) != 0, (value & 0x80000u) != 0, (value & 0x100000u) != 0};
        if (s.encode() != value || s.provider >= providerCount || s.log >= levelCount) return {};
        return s;
    }
};
}
