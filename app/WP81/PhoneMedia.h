#pragma once
// Small ABI adapter for the two shared Media Foundation hosts. Keep the
// WP8.1 executable independent of the Windows 10 shell and C++/WinRT.
#include <windows.h>
#include <wrl/client.h>
#include <d3d11.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace megler::app {
namespace winrt {
template<class T> class com_ptr {
    Microsoft::WRL::ComPtr<T> p;
public:
    com_ptr() = default;
    com_ptr(std::nullptr_t) {}
    explicit operator bool() const { return p.Get() != nullptr; }
    bool operator!=(std::nullptr_t) const { return get() != nullptr; }
    bool operator==(std::nullptr_t) const { return get() == nullptr; }
    T* get() const { return p.Get(); }
    T* operator->() const { return get(); }
    T** put() { return p.ReleaseAndGetAddressOf(); }
    void** put_void() { return reinterpret_cast<void**>(put()); }
    void attach(T* obj) { p.Attach(obj); }
    void copy_from(T* obj) { p = obj; }
    template<class U> com_ptr<U> try_as() const {
        com_ptr<U> result;
        if (p) p->QueryInterface(__uuidof(U), result.put_void());
        return result;
    }
};
}
namespace platform {
inline std::wstring dataDir;
inline bool preferSoftwareAvc = false;
inline const std::wstring& localStateDirectory() { return dataDir; }
inline const char* packageVersion() { return "0.1.957.22"; }
}
namespace shellLog {
inline void (*sink)(const char*) = nullptr;
inline void write(const std::string& text) {
    if (sink) sink(text.c_str());
}
}
inline std::string format(const char* pattern, ...) {
    char text[2048];
    va_list args;
    va_start(args,pattern);
    vsnprintf(text,sizeof(text),pattern,args);
    va_end(args);
    return text;
}
inline std::string narrow(const wchar_t* s) {
    int n=WideCharToMultiByte(CP_UTF8,0,s,-1,nullptr,0,nullptr,nullptr);
    std::string out(n,0);
    if (n) { WideCharToMultiByte(CP_UTF8,0,s,-1,out.data(),n,nullptr,nullptr); out.pop_back(); }
    return out;
}
inline std::wstring widen(const char* s) {
    int n=MultiByteToWideChar(CP_UTF8,0,s,-1,nullptr,0);
    std::wstring out(n,0);
    if (n) { MultiByteToWideChar(CP_UTF8,0,s,-1,out.data(),n); out.pop_back(); }
    return out;
}
namespace files {
inline bool exists(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    return GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&data)!=FALSE;
}
inline bool read(const std::wstring& path, std::string& text) {
    HANDLE file=CreateFile2(path.c_str(),GENERIC_READ,FILE_SHARE_READ,OPEN_EXISTING,nullptr);
    if (file==INVALID_HANDLE_VALUE) return false;
    char data[4096];
    DWORD n=0;
    bool ok=ReadFile(file,data,sizeof(data),&n,nullptr)!=FALSE;
    CloseHandle(file);
    if (ok) text.assign(data,n);
    return ok;
}
inline void write(const std::wstring& path, const std::string& text) {
    HANDLE file=CreateFile2(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,CREATE_ALWAYS,nullptr);
    if (file==INVALID_HANDLE_VALUE) return;
    DWORD n;
    WriteFile(file,text.data(),DWORD(text.size()),&n,nullptr);
    CloseHandle(file);
}
}
}
