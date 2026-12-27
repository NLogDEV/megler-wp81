#pragma once
#include <string>
#include <stdint.h>
namespace phone {
inline bool packageId(const std::wstring& name) {
    if (name.empty() || name.size()>150 || name.find(L'.')==std::wstring::npos) return false;
    bool first=true;
    for (wchar_t c:name) {
        if(c==L'.'&&!first){first=true;continue;}
        if((c<L'a'||c>L'z')&&(c<L'A'||c>L'Z')&&(first||(c!=L'_'&&(c<L'0'||c>L'9'))))return false;
        first=false;
    }
    return !first;
}
inline bool bundleExtension(std::wstring ext) {
    for (auto& c : ext) if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
    return ext == L".apks" || ext == L".xapk" || ext == L".apkm";
}
// Only a manifest split ID becomes a filename. Do not reuse names from
// the picker or extract a directory structure supplied by an app.
inline bool splitId(const std::wstring& id) {
    if (id.empty() || id.size() > 95 || id.front() == L'.' || id.back() == L'.') return false;
    for (wchar_t c : id)
        if (!(c >= L'A' && c <= L'Z') && !(c >= L'a' && c <= L'z') &&
            !(c >= L'0' && c <= L'9') && c != L'_' && c != L'.' && c != L'-') return false;
    return true;
}
inline bool tileKey(const std::wstring& key) {
    return key.size()>3&&key.size()<=23&&key.compare(0,3,L"apk")==0&&key.find_first_not_of(L"0123456789",3)==std::wstring::npos;
}
struct Watchdog {
    uint64_t since=0, touched=0;
    unsigned frames=0,polls=0;
    bool alert=false, seen=false;
    void reset(uint64_t now) {since=now;touched=0;alert=false;}
    void input(uint64_t now,unsigned progress) {
        if(!touched&&seen){touched=now;polls=progress;}
    }
    void check(uint64_t now,unsigned count,unsigned progress,bool blocked){
        if(blocked){reset(now);return;}
        if(count!=frames){
            frames=count;seen|=count!=0;
            if(count)reset(now);
        }
        if(!count && now-since>=(seen?10000:30000))alert=true;
        // An app can sit on the same page indefinitely. A new frame or
        // consumption of the pending input proves that it is still alive.
        if(touched&&polls!=progress)reset(now);
        if(touched&&now-touched>=8000)alert=true;
    }
};
}
