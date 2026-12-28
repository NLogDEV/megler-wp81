#pragma once
#include "megler_wp81_dns.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace phone::dns {
// Elapsed time budget from the start of a lookup. On a slow cold
// connection leave room for one more encrypted attempt. Once one family
// is usable, allow a short grace period for the other family.
inline uint64_t lookupDeadline(uint64_t start, unsigned attempt, uint64_t firstAnswer) {
    uint64_t deadline = start + (attempt ? 5000 : 2400);
    if (firstAnswer && firstAnswer + 150 < deadline) deadline = firstAnswer + 150;
    return deadline;
}

using Bytes = std::vector<uint8_t>;
constexpr uint16_t A = 1, CNAME = 5, AAAA = 28;

inline char lower(char c) { return c >= 'A' && c <= 'Z' ? c + ('a'-'A') : c; }

inline bool normalize(std::string& name) {
    if (!name.empty() && name.back() == '.') name.pop_back();
    if (name.empty() || name.size() > 253) return false;
    size_t label = 0;
    for (auto& c : name) {
        if (c == '.') {
            if (!label) return false;
            label = 0;
        } else {
            if (++label > 63 || c <= ' ' || c >= 127 || c == '\\') return false;
            c = lower(c);
        }
    }
    return label != 0;
}

inline bool local(const std::string& name) {
    auto ends = [&](const std::string& suffix) {
        return name.size() >= suffix.size() && name.compare(name.size()-suffix.size(), suffix.size(), suffix) == 0;
    };
    return name.find('.') == std::string::npos || ends(".local") || ends(".localhost") ||
           name == "home.arpa" || ends(".home.arpa");
}

// RFC 8484 correlates the response via HTTP, so leave the DNS ID at zero.
inline Bytes question(const std::string& name, uint8_t type) {
    Bytes q = {0,0,1,0,0,1,0,0,0,0,0,0};
    size_t length = q.size();
    q.push_back(0);
    for (char c : name) {
        if (c == '.') {
            length = q.size();
            q.push_back(0);
        } else {
            ++q[length];
            q.push_back(uint8_t(c));
        }
    }
    q.insert(q.end(), {0,0,type,0,1});
    return q;
}

inline unsigned word(const uint8_t* p) { return unsigned(p[0]) * 256 + p[1]; }

// Read a compressed name. A pointer must go backwards and we consume only
// the two bytes at the original position, even through multiple jumps.
inline bool readName(const uint8_t* msg, size_t n, size_t& pos, std::string& result) {
    result.clear();
    size_t at = pos, after = 0;
    for (unsigned jumps = 0; at < n;) {
        unsigned len = msg[at++];
        if (!len) {
            pos = after ? after : at;
            return result.size() <= 253;
        }
        if ((len & 192) == 192) {
            if (at >= n || ++jumps > 32) return false;
            size_t target = ((len & 63) << 8) | msg[at];
            if (target < 12 || target >= at-1) return false;
            if (!after) after = at+1;
            at = target;
            continue;
        }
        if (len > 63 || len > n-at || result.size()+len > 253) return false;
        if (!result.empty()) result.push_back('.');
        while (len--) {
            uint8_t c = msg[at++];
            if (c <= 32 || c >= 127 || c == '.' || c == '\\') return false;
            result.push_back(lower(char(c)));
        }
    }
    return false;
}

struct Answer {
    int status = MEGLER_DNS_FAILED;
    unsigned ttl = 60;
    std::string canonical;
    Bytes addresses;
};

// Only accept IN records attached to the original question or its CNAME
// chain. Ignore unrelated answers and additional-section glue.
inline Answer parse(const std::string& name, unsigned type, const uint8_t* m, size_t n) {
    if (n < 12 || n > 65535 || word(m) || (word(m+2) & 0xfa00) != 0x8000 ||
        word(m+4) != 1 || word(m+6) > 128 || (type != A && type != AAAA)) return {};
    size_t pos = 12;
    std::string owner;
    if (!readName(m,n,pos,owner) || owner != name || n-pos < 4 ||
        word(m+pos) != type || word(m+pos+2) != 1) return {};
    pos += 4;
    Answer answer;
    if ((m[3] & 15) == 3) {
        answer.status = MEGLER_DNS_MISSING;
        return answer;
    }
    if (m[3] & 15) return {};
    struct Record { std::string owner, alias; unsigned ttl; size_t address; };
    std::vector<Record> records;
    const unsigned width = type == A ? 4 : 16;
    for (unsigned i = 0; i < word(m+6); ++i) {
        if (!readName(m,n,pos,owner) || n-pos < 10) return {};
        unsigned kind = word(m+pos), cls = word(m+pos+2), len = word(m+pos+8);
        unsigned ttl = (word(m+pos+4) << 16) | word(m+pos+6);
        pos += 10;
        if (n-pos < len) return {};
        if (cls == 1 && kind == CNAME) {
            std::string alias;
            size_t end = pos;
            if (!readName(m,n,end,alias) || alias.empty() || end != pos + len) return {};
            records.push_back({owner, alias, ttl, 0});
        } else if (cls == 1 && kind == type && len == width) {
            records.push_back({owner, {}, ttl, pos});
        }
        pos += len;
    }
    answer.canonical = name;
    for (unsigned hops = 0; ; ++hops) {
        auto it = std::find_if(records.begin(), records.end(), [&](const Record& r) {
            return !r.alias.empty() && r.owner == answer.canonical;
        });
        if (it == records.end()) break;
        if (hops == 16) return {};
        answer.canonical = it->alias;
        answer.ttl = std::min(answer.ttl, it->ttl);
    }
    for (const auto& r : records) {
        if (!r.address || r.owner != answer.canonical) continue;
        answer.ttl = std::min(answer.ttl, r.ttl);
        answer.addresses.insert(answer.addresses.end(), m+r.address, m+r.address+width);
        if (answer.addresses.size() == 16 * width) break;
    }
    answer.status = answer.addresses.empty() ? MEGLER_DNS_EMPTY : MEGLER_DNS_OK;
    return answer;
}
}
