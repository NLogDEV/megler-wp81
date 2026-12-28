// g++ -std=c++17 -Icore/include app/WP81/test_dns.cpp -o test_dns
#include "PhoneDns.h"
#include "PhoneSettings.h"
#include <cassert>
#include <cstdio>

using namespace phone;
using namespace phone::dns;

static void settingsTests() {
    for (unsigned p = 0; p < PhoneSettings::providerCount; ++p) {
        if (p) assert(std::wstring(providers[p].url).find(L"https://") == 0);
        else assert(!providers[p].url);
        for (unsigned level = 0; level < PhoneSettings::levelCount; ++level) {
            PhoneSettings saved{p, level};
            assert(!PhoneSettings::decode(saved.encode()).segoe);
            saved.segoe = true;
            assert(PhoneSettings::decode(saved.encode()).segoe);
            auto loaded = PhoneSettings::decode(saved.encode());
            assert(loaded.adaptive && !loaded.nativeResolution && !loaded.limitGL && !loaded.adaptiveGL);
            for (int bits = 0; bits < 16; ++bits) {
                saved.adaptive = bits & 1;
                saved.nativeResolution = bits & 2;
                saved.limitGL = bits & 4;
                saved.adaptiveGL = bits & 8;
                auto roundTrip = PhoneSettings::decode(saved.encode());
                assert(roundTrip.encode() == saved.encode());
            }
            assert(loaded.log == level && loaded.provider == p);
            for (int i = MEGLER_LOG_DEBUG; i <= MEGLER_LOG_ERROR; ++i)
                assert(loaded.writes(i) == (i >= int(level)));
        }
    }
    for (unsigned v : {0u, 0xffffffffu, 0x01000005u, 0x01000400u, 0x02000000u}) {
        auto s = PhoneSettings::decode(v);
        assert(s.provider == 0 && s.log == MEGLER_LOG_INFO);
    }
}

static Bytes response(uint8_t type, uint8_t count) {
    auto data = question("example.org", type);
    data[2] = 0x81;
    data[3] = 0x80;
    data[7] = count;
    return data;
}

static Answer read(const Bytes& data, unsigned type = A) {
    return parse("example.org", type, data.data(), data.size());
}

int main() {
    assert(lookupDeadline(1000, 0, 0) == 3400);
    assert(lookupDeadline(1000, 1, 0) == 6000);
    assert(lookupDeadline(1000, 0, 1100) == 1250);
    assert(lookupDeadline(1000, 1, 5990) == 6000);
    settingsTests();
    std::string name = "EXamPle.Org.";
    assert(normalize(name) && name == "example.org" && !local(name));
    for (std::string s : {"", ".", ".org", "a..b", "a..", "a b", "a\\b"}) assert(!normalize(s));
    std::string longLabel(64,'a');
    assert(!normalize(longLabel));
    for (auto s : {"printer", "test.local", "sub.localhost", "home.arpa", "dev.home.arpa"}) assert(local(s));
    assert(!local("test.notlocal") && !local("example.local.com"));
    const Bytes query = {0,0,1,0,0,1,0,0,0,0,0,0,7,'e','x','a','m','p','l','e',3,'o','r','g',0,0,1,0,1};
    assert(question(name,A) == query && read(query).status == MEGLER_DNS_FAILED);
    auto empty = response(A,0);
    assert(read(empty).status == MEGLER_DNS_EMPTY);
    empty[3] = 0x83;
    assert(read(empty).status == MEGLER_DNS_MISSING);
    empty[3] = 0x82;
    assert(read(empty).status == MEGLER_DNS_FAILED);

    auto data = response(A,1);
    const Bytes record = {0xc0,12,0,1,0,1,0,0,0,90,0,4,192,0,2,1};
    data.insert(data.end(), record.begin(), record.end());
    auto a = read(data);
    assert(a.status == MEGLER_DNS_OK && a.ttl == 60 && a.canonical == name);
    assert(a.addresses == Bytes({192,0,2,1}));
    assert(read(data, AAAA).status == MEGLER_DNS_FAILED);
    for (size_t n = 0; n < data.size(); ++n)
        assert(parse(name,A,data.data(),n).status == MEGLER_DNS_FAILED);
    for (auto i : {0, 5, 13}) {
        auto bad = data;
        bad[i] ^= 1;
        assert(read(bad).status == MEGLER_DNS_FAILED);
    }
    auto bad = data;
    bad[2] |= 2; // truncated
    assert(read(bad).status == MEGLER_DNS_FAILED);
    bad = data;
    bad[query.size()+1] = uint8_t(query.size()); // self pointer
    assert(read(bad).status == MEGLER_DNS_FAILED);
    bad[query.size()+1] = 20; // unrelated owner
    assert(read(bad).status == MEGLER_DNS_EMPTY);

    auto alias = response(A,2);
    uint8_t target = uint8_t(alias.size()+12);
    alias.insert(alias.end(), {0xc0,12,0,5,0,1,0,0,0,15,0,6,3,'C','D','N',0xc0,12});
    alias.insert(alias.end(), record.begin(), record.end());
    alias[alias.size()-record.size()+1] = target;
    a = read(alias);
    assert(a.status == MEGLER_DNS_OK && a.ttl == 15 && a.canonical == "cdn.example.org");
    auto loop = response(A,1);
    loop.insert(loop.end(), {0xc0,12,0,5,0,1,0,0,0,30,0,2,0xc0,12});
    assert(read(loop).status == MEGLER_DNS_FAILED);
    auto many = response(A,17);
    for (int i=0; i<17; ++i) {
        many.insert(many.end(), record.begin(), record.end());
        many.back() = uint8_t(i);
    }
    assert(read(many).addresses.size() == sizeof(megler_dns_result::v4));
    auto v6 = response(AAAA,1);
    v6.insert(v6.end(), {0xc0,12,0,28,0,1,0,0,0,0,0,16,0x20,1,0xd,0xb8,0,0,0,0,0,0,0,0,0,0,0,1});
    a = read(v6,AAAA);
    assert(a.status == MEGLER_DNS_OK && a.ttl == 0 && a.addresses.size() == 16 && a.addresses.back() == 1);
    std::puts("Settings, log filtering, DNS over HTTPS wire format and answer validation passed");
}
