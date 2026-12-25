#include "input_client.h"
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace r2w {

InputClient g_input;

namespace {

using CreateProcessWFn = BOOL(WINAPI*)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID,
                                       LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);

// An export of a loaded module, read from its export directory: a mod loader can redirect GetProcAddress.
// Forwarded exports are not followed (nullptr).
const void* module_export(HMODULE module, const char* name) {
    const auto* base = reinterpret_cast<const BYTE*>(module);
    if (!base) return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress || !dir.Size) return nullptr;
    const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
    DWORD low = 0, high = exports->NumberOfNames;  // the names are sorted, as the loader's own lookup assumes
    while (low < high) {
        const DWORD mid = low + (high - low) / 2;
        const int order = std::strcmp(name, reinterpret_cast<const char*>(base + names[mid]));
        if (order > 0) {
            low = mid + 1;
        } else if (order < 0) {
            high = mid;
        } else {
            if (ordinals[mid] >= exports->NumberOfFunctions) return nullptr;
            const DWORD rva = functions[ordinals[mid]];
            const bool forwarder = rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size;
            return rva && !forwarder && rva < nt->OptionalHeader.SizeOfImage ? base + rva : nullptr;
        }
    }
    return nullptr;
}

// Where the jumps at the start of a function lead: an import thunk, or an inline hook and its relay
// (MinHook, for example, jumps to a relay next to the target that jumps on to the hook).
const BYTE* follow_jumps(const BYTE* p) {
    __try {
        for (int hop = 0; hop < 4; ++hop) {
            const BYTE* next = nullptr;
            if (p[0] == 0xE9) next = p + 5 + *reinterpret_cast<const int32_t*>(p + 1);  // jmp rel32
            else if (p[0] == 0xEB) next = p + 2 + static_cast<int8_t>(p[1]);             // jmp rel8
            else if (p[0] == 0xFF && p[1] == 0x25)                                       // jmp [rip+rel32]
                next = *reinterpret_cast<const BYTE* const*>(p + 6 + *reinterpret_cast<const int32_t*>(p + 2));
            else if (p[0] == 0x48 && p[1] == 0xFF && p[2] == 0x25)                       // rex.W jmp [rip+rel32]
                next = *reinterpret_cast<const BYTE* const*>(p + 7 + *reinterpret_cast<const int32_t*>(p + 3));
            else if (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0)     // mov rax, imm64; jmp rax
                next = *reinterpret_cast<const BYTE* const*>(p + 2);
            else if (p[0] == 0x49 && p[1] == 0xBB && p[10] == 0x41 && p[11] == 0xFF && p[12] == 0xE3)  // mov r11, imm64; jmp r11
                next = *reinterpret_cast<const BYTE* const*>(p + 2);
            if (!next) break;
            p = next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return p;
}

HMODULE module_at(const void* address) {
    HMODULE m = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCWSTR>(address), &m) ? m : nullptr;
}

const void* kernelbase_create_process() {
    return module_export(GetModuleHandleW(L"kernelbase.dll"), "CreateProcessW");
}

}  // namespace

std::string hook_owner(const void* function) {
    if (!function) return {};
    const auto* start = static_cast<const BYTE*>(function);
    const BYTE* lands = follow_jumps(start);
    if (lands == start) return {};
    const HMODULE owner = module_at(lands);
    if (!owner) return "allocated memory";
    if (owner == module_at(start)) return {};
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(owner, path, MAX_PATH * 2);
    if (!n || n >= MAX_PATH * 2) return "an unnamed module";
    const wchar_t* name = path + n;
    while (name > path && name[-1] != L'\\' && name[-1] != L'/') --name;
    return utf8(name);
}

// Overlays hook kernel32's CreateProcessW to load themselves into every child process of the game; the Steam overlay
// does, except for the helpers on its own list. The hidden mouse helper needs no overlay, and an injection that goes
// wrong kills it before wWinMain. Steam's stub calls the LoadLibraryW address that GetProcAddress returned in the game
// process. A mod loader that redirects GetProcAddress there (seen with a proxy winmm.dll in Stellar Blade) sends that
// call into its own DLL, which the child does not have: every child crashed with 0xC0000005, the game's crash
// handler included. KernelBase exports the same documented function (API-set imports, as from onecore.lib, resolve
// to it), and the overlay does not hook that one.
DWORD launch_process(const std::wstring& exe, std::wstring cmdline, const std::wstring& folder, PROCESS_INFORMATION& pi) {
    CreateProcessWFn create = &CreateProcessW;
    if (const void* direct = kernelbase_create_process()) create = reinterpret_cast<CreateProcessWFn>(const_cast<void*>(direct));
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    if (!bytes) return GetLastError();
    std::vector<BYTE> storage(bytes);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) return GetLastError();
    // Proxy DLLs in the game's folder (winmm.dll, version.dll and the like) must not load into the helper.
    DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_PREFER_SYSTEM32_ALWAYS_ON;
    const bool started = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
                                                   &policy, sizeof(policy), nullptr, nullptr) &&
                         create(exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                                nullptr, folder.empty() ? nullptr : folder.c_str(), &si.StartupInfo, &pi);
    const DWORD error = started ? ERROR_SUCCESS : GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    return error;
}

bool InputClient::start() {
    if (shared_) return process_ != nullptr;
    wchar_t name[64];
    swprintf(name, 64, kInputMappingFormat, static_cast<unsigned long>(GetCurrentProcessId()));
    mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(InputShared), name);
    if (!mapping_) {
        status_ = "could not create the shared memory block";
        return false;
    }
    const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
    shared_ = static_cast<InputShared*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(InputShared)));
    if (!shared_) {
        status_ = "could not map the shared memory block";
        CloseHandle(mapping_);
        mapping_ = nullptr;
        return false;
    }
    if (!existed || shared_->magic != kInputMagic || shared_->version != kInputVersion) {
        ZeroMemory(shared_, sizeof(InputShared));
        shared_->version = kInputVersion;
        shared_->magic = kInputMagic;
    }
    shared_->quit = 0;

    // A helper started by an earlier load of the add-on in this game process may still run: reuse it.
    if (existed && shared_->helper_pid) {
        HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(shared_->helper_pid));
        if (p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT) {
            process_ = p;
            status_ = "waiting for the helper";
            logf(Log::info, "mouse helper already running (pid %d)", shared_->helper_pid);
            return true;
        }
        if (p) CloseHandle(p);
    }

    // Next to the add-on: where its file really is, where the Windows loader lists it (a mod loader may point that at
    // a copy elsewhere, see module_folder), or else in the game's folder.
    const HMODULE self = self_module();
    const std::wstring folders[] = {module_folder(self), listed_module_folder(self), module_folder(nullptr)};
    std::wstring exe, searched;
    for (const std::wstring& folder : folders) {
        if (folder.empty()) continue;
        const std::wstring candidate = folder + L"reflex2warp_input.exe";
        const DWORD attrs = GetFileAttributesW(candidate.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            exe = candidate;
            break;
        }
        if (searched.find(folder) == std::wstring::npos) searched += (searched.empty() ? L"" : L", ") + folder;
    }
    if (exe.empty()) {
        status_ = "reflex2warp_input.exe is missing (put it next to reflex2warp.addon64)";
        logf(Log::error, "%s; looked in %s", status(), utf8(searched).c_str());
        return false;
    }
    // Name whatever hooks process creation in the game: it explains a helper that crashes on startup.
    const std::string kernel32_hook = hook_owner(module_export(GetModuleHandleW(L"kernel32.dll"), "CreateProcessW"));
    const std::string kernelbase_hook = hook_owner(kernelbase_create_process());
    if (!kernel32_hook.empty() && _stricmp(kernel32_hook.c_str(), "KernelBase.dll") != 0)
        logf(Log::info, "mouse helper: kernel32's CreateProcessW jumps into %s (how overlays load into child processes); "
             "starting the helper through KernelBase", kernel32_hook.c_str());
    if (!kernelbase_hook.empty())
        logf(Log::warning, "mouse helper: KernelBase's CreateProcessW jumps into %s as well", kernelbase_hook.c_str());
    PROCESS_INFORMATION pi{};
    const std::wstring cmd = L"\"" + exe + L"\" " + std::to_wstring(GetCurrentProcessId());
    if (const DWORD error = launch_process(exe, cmd, path_folder(exe), pi)) {
        std::snprintf(exit_status_, sizeof(exit_status_), "launch failed (Windows error %lu)", error);
        status_ = exit_status_;
        logf(Log::error, "mouse helper launch failed (%lu): %s", error, utf8(exe).c_str());
        return false;
    }
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;
    status_ = "starting";
    logf(Log::info, "mouse helper started (pid %lu%s): %s", pi.dwProcessId, kernelbase_create_process() ? ", through KernelBase" : "",
         utf8(exe).c_str());
    return true;
}

void InputClient::stop() {
    if (shared_) shared_->quit = 1;
    if (process_) {
        CloseHandle(process_);
        process_ = nullptr;
    }
    if (shared_) {
        UnmapViewOfFile(shared_);
        shared_ = nullptr;
    }
    if (mapping_) {
        CloseHandle(mapping_);
        mapping_ = nullptr;
    }
    last_beat_ = -1;
    status_ = "stopped";
}

void InputClient::poll() {
    if (!shared_ || !process_) return;
    const int64_t beat = shared_->heartbeat, now = qpc_now();
    if (beat != last_beat_) {
        last_beat_ = beat;
        last_beat_qpc_ = now;
    }
    const bool ok = beat > 0 && qpc_ms(now - last_beat_qpc_) < 1000.0;
    if (WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (GetExitCodeProcess(process_, &code)) {
            std::snprintf(exit_status_, sizeof(exit_status_), "exited (code 0x%08lX)", code);
            status_ = exit_status_;
        } else {
            status_ = "exited (code unavailable)";
        }
        logf(Log::warning, "mouse helper %s", status());
        CloseHandle(process_);
        process_ = nullptr;
    } else if (ok) {
        if (!alive()) status_ = kRunning;
    } else {
        status_ = "waiting for the helper";
    }
}

}  // namespace r2w
