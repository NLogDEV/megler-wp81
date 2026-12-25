// c++ -std=c++17 app/WP81/test_phone_cache.cpp -o cache && ./cache
#include "PhoneCache.h"
#include <cassert>
#include <cstdio>

int main() {
    using phone::discardDexFile;
    const std::wstring owner = L"Reader (1).apk";
    for (auto entry : {L"classes", L"classes2", L"classes10", L"classes99"}) {
        auto file = owner + L"-" + entry + L".dex-0abcdef1-15520000";
        auto part = file + L".4216.part";
        assert(discardDexFile(file,owner));
        assert(discardDexFile(part,owner));
        assert(discardDexFile(part,L""));
        assert(!discardDexFile(file,L""));
        assert(!discardDexFile(part,L"Reader.apk"));
        assert(!discardDexFile(L"Other-" + file,owner));
        assert(!discardDexFile(file + L".bak",owner));
        assert(!discardDexFile(file + L".part",L""));
    }
    for (auto suffix : {L"-classes.dex-",L"-classes.dex-1234567g-14",L"-classes0.dex-01234567-14",
                        L"-classes1.dex-01234567-14",L"-classes.dex-01234567-4..part",
                        L"-classes.dex-01234567-4.5.part.old",L"-classes.dex-01234567-.2.part",
                        L"-classes.dex-01234567-no.2.part",L".png",L".part",L""}) {
        assert(!discardDexFile(owner + suffix,owner));
        assert(!discardDexFile(owner + suffix,L""));
    }
    std::puts("DEX cleanup selection passed for deleted copies, partial files and unrelated files");
}
