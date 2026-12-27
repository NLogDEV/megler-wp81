#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace megler::app {
// Probe using the caller's UTF-16 buffer. Only an inserted entry owns a
// text copy. The hash is an index, never a substitute for equality.
template<class Run, size_t MaxRuns = 4096, size_t MaxUnits = 256 * 1024>
class TextRunCache {
public:
    struct Probe {
        const void* face;
        uint32_t size, spacing;
        const uint16_t* text;
        size_t count;
        uint32_t hash;

        Probe(const void* f, float px, float gap, const uint16_t* s, size_t n)
            : face(f), text(s), count(n) {
            std::memcpy(&size, &px, 4);
            std::memcpy(&spacing, &gap, 4);
            // Keep the multiply in a single register on ARM32.
            hash = (2166136261u ^ uint32_t(reinterpret_cast<uintptr_t>(face))) * 16777619u;
            hash = (hash ^ size) * 16777619u;
            hash = (hash ^ spacing) * 16777619u;
            for (size_t i = 0; i < n; ++i) hash = (hash ^ s[i]) * 16777619u;
        }
    };

private:
    struct Entry {
        const void* face;
        uint32_t size, spacing;
        std::vector<uint16_t> text;
        std::shared_ptr<Run> run;
        bool matches(const Probe& p) const {
            return face == p.face && size == p.size && spacing == p.spacing &&
                   text.size() == p.count && !std::memcmp(text.data(), p.text, p.count * sizeof(uint16_t));
        }
    };
    using Map = std::unordered_multimap<uint32_t, Entry>;
    std::mutex mutex;
    Map newer, older;
    size_t units = 0;

    static typename Map::iterator find(Map& map, const Probe& p) {
        auto range = map.equal_range(p.hash);
        for (auto it = range.first; it != range.second; ++it)
            if (it->second.matches(p)) return it;
        return map.end();
    }
    bool fits(const Probe& p) const {
        return newer.size() < MaxRuns && p.count <= MaxUnits - units;
    }

public:
    std::shared_ptr<Run> lookup(const Probe& p) {
        std::lock_guard<std::mutex> lock(mutex);
        auto hit = find(newer, p);
        if (hit != newer.end()) return hit->second.run;
        auto prev = find(older, p);
        if (prev == older.end()) return {};
        auto run = prev->second.run;
        if (fits(p)) {
            newer.insert(older.extract(prev));
            units += p.count;
        }
        return run;
    }
    void remember(const Probe& p, const std::shared_ptr<Run>& run) {
        if (p.count > MaxUnits) return;
        Entry entry{p.face, p.size, p.spacing, {p.text, p.text + p.count}, run};
        // Release evicted glyphs, outlines and font references after unlocking.
        Map retired;
        std::lock_guard<std::mutex> lock(mutex);
        if (find(newer, p) != newer.end() || find(older, p) != older.end()) return;
        if (!fits(p)) {
            retired.swap(older);
            older.swap(newer);
            units = 0;
        }
        newer.emplace(p.hash, std::move(entry));
        units += p.count;
    }
};
}
