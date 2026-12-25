#pragma once
// Small helpers shared by every part of the add-on.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <cstdint>
#include <cwchar>
#include <string>

namespace r2w {

inline int64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
inline int64_t qpc_freq() {
    static const int64_t f = [] {
        LARGE_INTEGER t;
        QueryPerformanceFrequency(&t);
        return t.QuadPart;
    }();
    return f;
}
inline double qpc_ms(int64_t ticks) { return double(ticks) * 1000.0 / double(qpc_freq()); }
// Milliseconds since a QPC time stamp (a very large number when the stamp is 0).
inline double ms_since(int64_t stamp) { return stamp ? qpc_ms(qpc_now() - stamp) : 1e12; }

enum class Log { error = 1, warning = 2, info = 3, debug = 4 };
// Writes to ReShade.log (prefixed with "Reflex2Warp: ").
void logf(Log level, const char* fmt, ...);

// The add-on's own module handle (set in DllMain).
HMODULE self_module();

// Folders end with a backslash; empty when unknown.
inline std::wstring path_folder(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
}

// The folder the Windows loader lists for a module (nullptr: the game's executable).
inline std::wstring listed_module_folder(HMODULE m) {
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(m, path, MAX_PATH * 2);
    return n && n < MAX_PATH * 2 ? path_folder(std::wstring(path, n)) : std::wstring();
}

// The folder of the file a module was really loaded from (nullptr: the game's executable). Mod loaders can rewrite
// the path the Windows loader lists: REFramework points every DLL loaded from the game's folder at a copy in
// "_storage_", so the listed folder need not hold what lies next to the add-on (the mouse helper, Reflex2Warp.ini).
// The file mapped into memory is asked instead, and its device path turned back into a drive or network path.
inline std::wstring module_folder(HMODULE m) {
    if (!m) m = GetModuleHandleW(nullptr);
    wchar_t device[MAX_PATH * 2];
    const DWORD n = GetMappedFileNameW(GetCurrentProcess(), m, device, MAX_PATH * 2);
    if (n && n < MAX_PATH * 2) {
        const std::wstring mapped(device, n);
        constexpr wchar_t kNetwork[] = L"\\Device\\Mup\\";
        constexpr size_t kNetworkLength = sizeof(kNetwork) / sizeof(wchar_t) - 1;
        if (mapped.size() > kNetworkLength && _wcsnicmp(mapped.c_str(), kNetwork, kNetworkLength) == 0)
            return path_folder(L"\\\\" + mapped.substr(kNetworkLength));
        wchar_t drives[128];
        const DWORD length = GetLogicalDriveStringsW(128, drives);
        if (length && length < 128) {
            for (const wchar_t* d = drives; *d; d += std::wcslen(d) + 1) {
                const wchar_t drive[3] = {d[0], L':', 0};
                wchar_t target[MAX_PATH];
                if (!QueryDosDeviceW(drive, target, MAX_PATH)) continue;
                const size_t t = std::wcslen(target);
                if (t && mapped.size() > t && mapped[t] == L'\\' && _wcsnicmp(mapped.c_str(), target, t) == 0)
                    return path_folder(drive + mapped.substr(t));
            }
        }
    }
    return listed_module_folder(m);
}

// For ReShade.log, which is UTF-8.
inline std::string utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), &out[0], n, nullptr, nullptr);
    return out;
}

}  // namespace r2w
