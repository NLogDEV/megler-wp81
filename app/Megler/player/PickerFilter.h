#pragma once
#include "megler.h"
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace megler::app::pickerHost {
/// What Windows' picker is given for a request's MIME types ('\n' after each, as megler_pick_request has them): the
/// extensions it shows (".jpg"...; "*" for every file), where it opens (MEGLER_PICK_START_*, as asked), and whether it
/// shows thumbnails rather than a list.
struct Filter {
    std::vector<std::wstring> extensions;
    int start = MEGLER_PICK_START_DOCUMENTS;
    bool thumbnails = false;
};
inline Filter filterFor(const std::string& types, int start) {
    // The extensions of each kind and type an app asks for, as Windows' picker filters by them. A type of a kind Windows'
    // picker has no list of -- or "*/*", or none -- is every file.
    struct Kind {
        const char* type;
        const wchar_t* extensions;
    };
    static const Kind known[] = {
        {"image/*", L".jpg .jpeg .png .gif .bmp .webp .heic .heif .tif .tiff .dng .jxr .ico"},
        {"image/jpeg", L".jpg .jpeg .jpe .jfif"},
        {"image/jpg", L".jpg .jpeg"},
        {"image/png", L".png"},
        {"image/gif", L".gif"},
        {"image/bmp", L".bmp"},
        {"image/webp", L".webp"},
        {"image/heic", L".heic"},
        {"image/heif", L".heif"},
        {"image/tiff", L".tif .tiff"},
        {"video/*", L".mp4 .m4v .3gp .3g2 .mov .avi .wmv .mkv .webm .ts .mpg .mpeg"},
        {"video/mp4", L".mp4 .m4v"},
        {"video/3gpp", L".3gp"},
        {"video/quicktime", L".mov"},
        {"video/webm", L".webm"},
        {"video/x-matroska", L".mkv"},
        {"audio/*", L".mp3 .m4a .aac .wav .ogg .oga .opus .flac .wma .amr .mid .midi .3ga"},
        {"audio/mpeg", L".mp3"},
        {"audio/mp4", L".m4a"},
        {"audio/aac", L".aac"},
        {"audio/ogg", L".ogg .oga .opus"},
        {"audio/wav", L".wav"},
        {"audio/x-wav", L".wav"},
        {"audio/flac", L".flac"},
        {"application/pdf", L".pdf"},
        {"text/plain", L".txt .log .text"},
        {"text/*", L".txt .log .csv .htm .html .xml .md .json"},
        {"text/csv", L".csv"},
        {"text/html", L".htm .html"},
        {"application/json", L".json"},
        {"application/zip", L".zip"},
        {"application/vnd.android.package-archive", L".apk"},
        {"application/msword", L".doc"},
        {"application/vnd.openxmlformats-officedocument.wordprocessingml.document", L".docx"},
        {"application/vnd.ms-excel", L".xls"},
        {"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", L".xlsx"},
        {"application/vnd.ms-powerpoint", L".ppt"},
        {"application/vnd.openxmlformats-officedocument.presentationml.presentation", L".pptx"},
        {"application/epub+zip", L".epub"},
        {"application/x-fictionbook+xml", L".fb2"},
    };
    Filter f;
    bool any = false, media = true;
    size_t at = 0;
    while (at < types.size()) {
        size_t end = types.find('\n', at);
        if (end == std::string::npos) end = types.size();
        std::string t = types.substr(at, end - at);
        at = end + 1;
        std::transform(t.begin(), t.end(), t.begin(), [](char c) { return char(std::tolower((unsigned char)c)); });
        if (t.empty()) continue;
        const Kind* found = nullptr;
        for (const Kind& k : known)
            if (t == k.type) found = &k;
        // A type of a known kind that has no list of its own (image/x-icon): the kind's.
        if (!found && t.find('/') != std::string::npos) {
            const std::string whole = t.substr(0, t.find('/')) + "/*";
            for (const Kind& k : known)
                if (whole == k.type && whole != "text/*") found = &k;
        }
        if (!found) {
            any = true;
            continue;
        }
        if (t.rfind("image/", 0) != 0 && t.rfind("video/", 0) != 0) media = false;
        std::wstring list = found->extensions;
        size_t from = 0;
        while (from < list.size()) {
            size_t space = list.find(L' ', from);
            if (space == std::wstring::npos) space = list.size();
            const std::wstring e = list.substr(from, space - from);
            if (std::find(f.extensions.begin(), f.extensions.end(), e) == f.extensions.end()) f.extensions.push_back(e);
            from = space + 1;
        }
    }
    if (any || f.extensions.empty()) {
        f.extensions = {L"*"};
        media = false;
    }
    f.start = start;
    f.thumbnails = media && (start == MEGLER_PICK_START_PICTURES || start == MEGLER_PICK_START_VIDEOS);
    return f;
}

} // namespace megler::app::pickerHost
