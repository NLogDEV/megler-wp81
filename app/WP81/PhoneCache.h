#pragma once
#include <string>

namespace phone {
// Mirrors cached_view_of and names_path in mg_dvm_apk.c. An empty owner
// selects only interrupted writes, at startup before a guest can run.
inline bool discardDexFile(const std::wstring& name, const std::wstring& owner) {
    auto at = name.rfind(L"-classes");
    if (at == std::wstring::npos || !at || (!owner.empty() && name.substr(0,at) != owner)) return false;
    at += 8;
    auto digits = [&] {
        size_t first = at;
        while (at < name.size() && name[at] >= L'0' && name[at] <= L'9') ++at;
        return at-first;
    };
    size_t first = at, count = digits();
    if (count > 2 || (count && name[first] == L'0') || (count == 1 && name[first] == L'1')) return false;
    if (name.compare(at,5,L".dex-") != 0) return false;
    at += 5;
    if (name.size()-at < 10) return false;
    for (int i=0; i<8; ++i) {
        wchar_t c = name[at++];
        if (!(c >= L'0' && c <= L'9') && !(c >= L'a' && c <= L'f')) return false;
    }
    if (name[at++] != L'-' || !digits()) return false;
    if (at == name.size()) return !owner.empty();
    return name[at++] == L'.' && digits() && name.compare(at,std::wstring::npos,L".part") == 0;
}
}
