#pragma once
// Included in namespace phone after Report. Cache only display metadata.
// Activation always resolves a tile ID against the current file listing.
namespace Tiles = W::UI::StartScreen;
extern "C" bool mg_png_decode_bgra(const void*, size_t, void*, int, int, int);

extern "C" uint8_t* mg_png_encode(const uint8_t*, int, int, size_t*);
struct Entry {
    wstring path, id, title, subtitle;
    DWORD iconBytes = 0;
    bool demo = false,store=false;
    string line;
    wstring splits() const {return store?path+L".splits":L"";}

    static wstring tileId(const wstring& file, const WIN32_FIND_DATAW& info) {
        uint64_t hash = 14695981039346656037ULL;
        for (auto c : file) hash = (hash ^ c) * 1099511628211ULL;
        for (DWORD n : {info.ftCreationTime.dwHighDateTime, info.ftCreationTime.dwLowDateTime,
                        info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime,
                        info.nFileSizeHigh, info.nFileSizeLow}) hash = (hash ^ n) * 1099511628211ULL;
        return L"apk" + std::to_wstring(hash);
    }
    wstring cache(const wchar_t* suffix) const {
        return path.substr(0, path.find_last_of(L'\\')+1) + id + suffix;
    }
    static bool save(const wstring& file, const void* bytes, DWORD length) {
        HANDLE h = CreateFile2(file.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD n = 0;
        bool ok = WriteFile(h, bytes, length, &n, nullptr) && n == length;
        CloseHandle(h);
        if (!ok) DeleteFileW(file.c_str());
        return ok;
    }
    static std::vector<BYTE> read(const wstring& file, DWORD limit) {
        std::vector<BYTE> bytes;
        HANDLE h = CreateFile2(file.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
        if (h == INVALID_HANDLE_VALUE) return bytes;
        FILE_STANDARD_INFO meta{};
        if (GetFileInformationByHandleEx(h, FileStandardInfo, &meta, sizeof(meta)) &&
            meta.EndOfFile.QuadPart > 0 && meta.EndOfFile.QuadPart <= limit) {
            DWORD n = 0;
            bytes.resize(meta.EndOfFile.LowPart);
            if (!ReadFile(h, bytes.data(), DWORD(bytes.size()), &n, nullptr) || n != bytes.size()) bytes.clear();
        }
        CloseHandle(h);
        return bytes;
    }
    void load() {
        auto label = read(cache(L".name"), 2048);
        // Only the visible XAML rows request decoded images. The tile
        // and Android package index still use the same cached PNG files.
        WIN32_FILE_ATTRIBUTE_DATA icon{};
        if (GetFileAttributesExW(cache(L".png").c_str(), GetFileExInfoStandard, &icon)
            && !(icon.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
            && !icon.nFileSizeHigh && icon.nFileSizeLow && icon.nFileSizeLow <= (128u << 10))
            iconBytes = icon.nFileSizeLow;
        auto metadata=read(cache(L".pkg"),8192);
        if(!metadata.empty())line.assign(metadata.begin(),metadata.end());
        if (label.empty()||line.empty()) {
            auto apk = utf8(path);
            Report report;
            string dir=utf8(splits());
            char* json=mg_wp81_apk_report(apk.c_str(),store?dir.c_str():nullptr,false);
            report.read(json);
            megler_free(json);
            line=report.listing();
            if(!line.empty())save(cache(L".pkg"),line.data(),DWORD(line.size()));
            if (!report.title.empty()) title = report.title;
            uint8_t* data = nullptr;
            size_t n = 0;
            if (megler_apk_icon_splits(apk.c_str(), store?dir.c_str():nullptr, &data, &n) && n && n <= (8u << 20)) {
                // A bounded square PNG for both the Start tile and future scans.
                std::vector<BYTE> rgba(150*150*4);
                if (mg_png_decode_bgra(data,n,rgba.data(),150,150,600)) {
                    for (size_t i=0; i<rgba.size(); i+=4) {
                        std::swap(rgba[i],rgba[i+2]);
                        unsigned a = rgba[i+3];
                        if (a && a<255) for (int j=0;j<3;++j)
                            rgba[i+j] = BYTE((rgba[i+j]*255u+a/2)/a);
                    }
                    size_t length = 0;
                    auto encoded = mg_png_encode(rgba.data(),150,150,&length);
                    if (encoded && save(cache(L".png"), encoded, DWORD(length)))
                        iconBytes = DWORD(length);
                    megler_free(encoded);
                }
            }
            megler_free(data);
            auto name = utf8(title);
            save(cache(L".name"), name.data(), DWORD(name.size()));
        } else {
            label.push_back(0);
            auto name = wide((char*)label.data());
            if (!name.empty()) title = name;
        }
    }
};
// LocalState only. Never follow links or walk an app's private storage.
static void clearDexFiles(const wstring& root, const wstring& owner) {
    for (auto suffix : {L"\\dex", L"\\dex-names"}) {
        wstring dir = root + suffix;
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(dir.c_str(), GetFileExInfoStandard, &info) ||
            !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        WIN32_FIND_DATAW item{};
        HANDLE it = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &item, FindExSearchNameMatch, nullptr, 0);
        if (it == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(item.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
                discardDexFile(item.cFileName, owner))
                DeleteFileW((dir + L"\\" + item.cFileName).c_str());
        } while (FindNextFileW(it, &item));
        FindClose(it);
    }
}

static void scanStore(const wstring& root,std::vector<Entry>& items);
struct Catalog {
    wstring startupRoot,storeRoot;
    std::vector<Entry> items;
    static DWORD WINAPI scan(void* context) {
        auto& catalog = *static_cast<Catalog*>(context);
        auto& items = catalog.items;
        if (!catalog.startupRoot.empty()) {
            clearDexFiles(catalog.startupRoot, L"");
            catalog.startupRoot.clear();
        }
        WIN32_FIND_DATAW info{};
        HANDLE it = FindFirstFileExW((catalog.storeRoot + L"\\*.apk").c_str(), FindExInfoBasic, &info, FindExSearchNameMatch, nullptr, 0);
        if (it != INVALID_HANDLE_VALUE) {
            do {
                if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                wstring name = info.cFileName;
                if (name.size() < 5 || _wcsicmp(name.c_str()+name.size()-4, L".apk")) continue;
                Entry e;
                e.id = Entry::tileId(name, info);
                e.path = catalog.storeRoot + L"\\" + name;
                e.title = name.substr(0, name.size()-4);
                e.subtitle = name;
                items.push_back(std::move(e));
            } while (FindNextFileW(it, &info));
            FindClose(it);
        }
        scanStore(catalog.storeRoot,items);
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        for (auto& item : items) if (!item.demo) item.load();
        std::sort(items.begin()+3, items.end(), [](const Entry& a, const Entry& b){
            return _wcsicmp(a.title.c_str(), b.title.c_str()) < 0;
        });
        if (SUCCEEDED(hr)) RoUninitialize();
        return 0;
    }
};
