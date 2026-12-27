// c++ -std=c++17 -pthread app/WP81/test_text_cache.cpp
#include "../Megler/player/TextRunCache.h"
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <thread>
using Cache = megler::app::TextRunCache<int, 3, 64>;
static std::atomic<unsigned> allocations{0};
void* operator new(size_t size) {
    ++allocations;
    if (void* p = std::malloc(size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
int main() {
    Cache cache;
    uint16_t text[65] = {0xd83d, 0xde00, 0, 0x308};
    auto a = std::make_shared<int>(1), b = std::make_shared<int>(2);
    Cache::Probe p(&cache, 20, 1, text, 32);
    cache.remember(p, a);
    auto before = allocations.load();
    for (int i=0; i<100000; ++i) assert(cache.lookup({&cache,20,1,text,32}) == a);
    assert(before == allocations.load());
    text[30] = 1;
    Cache::Probe collision(&cache,20,1,text,32);
    collision.hash = p.hash;
    assert(!cache.lookup(collision));
    cache.remember(collision,b);
    assert(cache.lookup(collision)==b);
    text[30] = 0;
    assert(cache.lookup(p)==a);
    assert(!cache.lookup({&cache,19,1,text,32}));
    assert(!cache.lookup({&cache,20,0,text,32}));
    assert(!cache.lookup({&p,20,1,text,32}));
    cache.remember({&cache,20,1,text,65},a);
    assert(!cache.lookup({&cache,20,1,text,65}));
    cache.remember({&cache,20,1,text,8},a);
    assert(cache.lookup(p)==a); // promote from the older generation
    cache.remember({&cache,20,1,text,33},b);
    assert(cache.lookup(p)==a);
    Cache scratch;
    auto stress = [&] {
        for(int i=0; i<10000; ++i) {
            Cache::Probe q(&scratch,20,1,text,(i%48)+1);
            if (auto hit = scratch.lookup(q)) assert(hit==a);
            else scratch.remember(q,a);
        }
    };
    std::thread other(stress);
    stress();
    other.join();
    puts("100000 hot text lookups without allocation, collisions, eviction and concurrent reads passed");
}
