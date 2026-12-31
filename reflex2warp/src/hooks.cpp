#include "hooks.h"
#include "camera.h"
#include "input_client.h"
#include "no_bridge.h"
#include "settings.h"
#include "ue4_view.h"
#include "warp.h"
#include <MinHook.h>
#include <d3d11.h>
#include <d3d12.h>
#include <hde/hde64.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace r2w::hooks {

Info g_info;

namespace {

bool g_mh_ready = false;

// ----------------------------------------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------------------------------------

bool safe_read(const void* p, void* out, size_t n) {
    __try {
        std::memcpy(out, p, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

HMODULE module_of(const void* p) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(p), &m))
        return nullptr;
    return m;
}

// For ReShade.log: "module.dll+0x1234", or the kind of memory and where its allocation starts.
std::string describe(const void* p) {
    char text[512];
    if (HMODULE m = module_of(p)) {
        wchar_t path[MAX_PATH];
        const DWORD n = GetModuleFileNameW(m, path, MAX_PATH);
        std::wstring name(path, n < MAX_PATH ? n : 0);
        name = name.substr(name.find_last_of(L"\\/") + 1);
        std::snprintf(text, sizeof(text), "%s+0x%llX", utf8(name).c_str(),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(m)));
        return text;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) {
        std::snprintf(text, sizeof(text), "%p", p);
        return text;
    }
    std::snprintf(text, sizeof(text), "%p (%s memory allocated at %p)", p,
                  mbi.Type == MEM_IMAGE ? "image" : mbi.Type == MEM_MAPPED ? "mapped" : "private", mbi.AllocationBase);
    return text;
}

// ----------------------------------------------------------------------------------------------------
// Far hooks, for when MinHook finds no free memory near a function
// ----------------------------------------------------------------------------------------------------
// MinHook keeps a hook's relay and trampoline within 1 GB of the function and gives up with
// MH_ERROR_MEMORY_ALLOC when nothing there is free. This can happen beside _nvngx.dll in a process with
// many large modules. A far hook needs less: only its relay
// (an absolute jump to the detour) has to be within reach of the 32-bit jump that replaces the function's
// first instructions. The relay goes into fresh memory within 2 GB if there is any, otherwise into the unused
// end of a nearby module's code section (zero bytes after the code, up to the end of its last page; the
// module never runs or reads them). The trampoline (the moved first instructions and a jump back) can then be
// anywhere, so the moved instructions must not use relative addresses.

constexpr int64_t kReach = 0x7FFF0000;   // what a 32-bit jump reaches, with a margin
constexpr size_t kRelaySize = 16;        // jmp qword ptr [rip] (6 bytes) and the 8-byte address, padded
constexpr size_t kTrampolineSize = 32;   // up to 16 bytes of moved instructions and a 14-byte jump back

bool in_reach(uintptr_t next_ip, uintptr_t to) {
    const int64_t d = static_cast<int64_t>(to - next_ip);
    return d > -kReach && d < kReach;
}

// jmp qword ptr [rip]; dq to
void put_jump(uint8_t* at, const void* to) {
    static const uint8_t op[6] = {0xFF, 0x25, 0, 0, 0, 0};
    const uint64_t address = reinterpret_cast<uint64_t>(to);
    std::memcpy(at, op, sizeof(op));
    std::memcpy(at + 6, &address, sizeof(address));
}

// Writes into code, which other threads may be running (made writable only for the moment).
bool write_code(void* at, const void* bytes, size_t n) {
    DWORD old = 0;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

struct CodeArea {
    uint8_t* begin = nullptr;
    size_t size = 0, used = 0;
    HMODULE module = nullptr;  // the module whose unused code bytes these are; nullptr for allocated memory
};
CodeArea g_relay_areas[16];
int g_relay_area_count = 0;
CodeArea g_trampoline_area;

uint8_t* take(CodeArea& a, size_t n, uintptr_t next_ip) {
    if (!a.begin || a.size - a.used < n) return nullptr;
    uint8_t* p = a.begin + a.used;
    if (next_ip && !(in_reach(next_ip, reinterpret_cast<uintptr_t>(p)) && in_reach(next_ip, reinterpret_cast<uintptr_t>(p + n))))
        return nullptr;
    a.used += n;
    return p;
}

// A relay slot in an area already in reach: allocated memory, or else (caves) unused code bytes.
uint8_t* take_relay(uintptr_t next_ip, bool caves, HMODULE& module) {
    for (int i = 0; i < g_relay_area_count; ++i) {
        CodeArea& a = g_relay_areas[i];
        if ((a.module != nullptr) != caves) continue;
        if (uint8_t* p = take(a, kRelaySize, next_ip)) {
            module = a.module;
            return p;
        }
    }
    return nullptr;
}

// A fresh executable page, as near to `origin` as there is free memory within reach (anywhere when `origin` is 0).
// `nearest` receives the distance to the nearest free memory that was found.
uint8_t* new_page(uintptr_t origin, uint64_t* nearest = nullptr) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t page = si.dwPageSize, grain = si.dwAllocationGranularity;
    if (nearest) *nearest = 0;
    if (!origin) return static_cast<uint8_t*>(VirtualAlloc(nullptr, page, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READ));
    const uintptr_t lowest = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t highest = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
    const uintptr_t reach = static_cast<uintptr_t>(kReach);
    const uintptr_t lo = origin > lowest + reach ? origin - reach : lowest;
    const uintptr_t hi = origin < highest - reach ? origin + reach : highest;
    std::vector<std::pair<uint64_t, uintptr_t>> free_spots;  // distance, address
    for (uintptr_t p = lo; p < hi;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) break;
        const uintptr_t region = reinterpret_cast<uintptr_t>(mbi.BaseAddress), region_end = region + mbi.RegionSize;
        if (mbi.State == MEM_FREE) {
            const uintptr_t first = (std::max(region, lo) + grain - 1) / grain * grain;  // allocations start on the granularity
            const uintptr_t end = std::min(region_end, hi);
            if (end > first && end - first >= page) {
                const uintptr_t last = (end - page) / grain * grain;
                const uintptr_t at = origin <= first ? first : origin >= last ? last : origin / grain * grain;
                free_spots.emplace_back(at > origin ? at - origin : origin - at, at);
            }
        }
        if (region_end <= p) break;
        p = region_end;
    }
    std::sort(free_spots.begin(), free_spots.end());
    if (nearest && !free_spots.empty()) *nearest = free_spots.front().first;
    for (size_t i = 0; i < free_spots.size() && i < 64; ++i)
        if (void* m = VirtualAlloc(reinterpret_cast<void*>(free_spots[i].second), page, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READ))
            return static_cast<uint8_t*>(m);
    return nullptr;
}

// The unused end of each code section of a module: from the end of its code (rounded up to 16 bytes) to the
// end of its last page, where the loader left zeros. Only the part that is still all zeros, counted from the end.
void add_code_caves(HMODULE m) {
    if (!m) return;
    for (int i = 0; i < g_relay_area_count; ++i)
        if (g_relay_areas[i].module == m) return;
    auto* base = reinterpret_cast<uint8_t*>(m);
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS64 nt;
    if (!safe_read(base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) return;
    if (!safe_read(base + dos.e_lfanew, &nt, sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return;
    const uint8_t* table = base + dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    std::vector<IMAGE_SECTION_HEADER> sections(nt.FileHeader.NumberOfSections);
    if (sections.empty() || !safe_read(table, sections.data(), sections.size() * sizeof(IMAGE_SECTION_HEADER))) return;
    for (const IMAGE_SECTION_HEADER& s : sections) {
        if (!(s.Characteristics & IMAGE_SCN_MEM_EXECUTE) || !s.Misc.VirtualSize) continue;
        // Never past the next section (sections share pages when aligned to less than a page).
        uintptr_t limit = nt.OptionalHeader.SizeOfImage;
        for (const IMAGE_SECTION_HEADER& o : sections)
            if (o.VirtualAddress > s.VirtualAddress && o.VirtualAddress < limit) limit = o.VirtualAddress;
        const uintptr_t code_end = uintptr_t(s.VirtualAddress) + s.Misc.VirtualSize;
        uint8_t* begin = base + ((code_end + 15) & ~uintptr_t(15));
        uint8_t* end = base + std::min((code_end + 0xFFF) & ~uintptr_t(0xFFF), limit);
        uint8_t* free_from = end;
        uint8_t block[16];
        while (free_from - begin >= 16 && safe_read(free_from - 16, block, sizeof(block)) &&
               std::all_of(block, block + sizeof(block), [](uint8_t b) { return b == 0; }))
            free_from -= 16;
        MEMORY_BASIC_INFORMATION mbi;
        if (size_t(end - free_from) < kRelaySize || !VirtualQuery(free_from, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            continue;
        if (g_relay_area_count >= int(std::size(g_relay_areas))) return;
        g_relay_areas[g_relay_area_count++] = {free_from, size_t(end - free_from), 0, m};
    }
}

// Every other thread of the process stays suspended while code changes (as MinHook does). Nothing may allocate
// meanwhile: a suspended thread may hold the heap's lock (the lists are destroyed after the threads resume).
struct Frozen {
    std::vector<DWORD> ids;
    std::vector<HANDLE> threads;
    Frozen() = default;
    Frozen(const Frozen&) = delete;
    Frozen& operator=(const Frozen&) = delete;
    ~Frozen() {
        for (HANDLE h : threads) {
            ResumeThread(h);
            CloseHandle(h);
        }
    }
    // `move(ip)` tells where a thread stopped at ip has to continue instead (0: where it is).
    template <class Move>
    bool freeze(Move move) {
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return false;
        THREADENTRY32 te;
        te.dwSize = sizeof(te);
        const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
        for (BOOL more = Thread32First(snapshot, &te); more; more = Thread32Next(snapshot, &te)) {
            if (te.dwSize >= FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof(DWORD) && te.th32OwnerProcessID == pid &&
                te.th32ThreadID != self)
                ids.push_back(te.th32ThreadID);
            te.dwSize = sizeof(te);
        }
        CloseHandle(snapshot);
        threads.reserve(ids.size());
        for (DWORD id : ids) {
            const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
            if (!h) continue;
            if (SuspendThread(h) == DWORD(-1)) {
                CloseHandle(h);
                continue;
            }
            threads.push_back(h);  // reserved above: no allocation
            CONTEXT c;
            c.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(h, &c)) {
                if (const uintptr_t to = move(uintptr_t(c.Rip))) {
                    c.Rip = to;
                    SetThreadContext(h, &c);
                }
            }
        }
        return true;
    }
};

// Bytes of whole instructions at the start of `code` (a copy, 32 bytes) that cover a 5-byte jump, if they can
// run anywhere: no branch, return or relative address. 0 otherwise.
size_t movable_start(const uint8_t* code) {
    size_t n = 0;
    while (n < 5) {
        hde64s hs;
        const unsigned length = hde64_disasm(code + n, &hs);
        if (!length || (hs.flags & (F_ERROR | F_RELATIVE))) return 0;
        if ((hs.flags & F_MODRM) && hs.modrm_mod == 0 && hs.modrm_rm == 5) return 0;  // [rip + displacement]
        switch (hs.opcode) {
            case 0xC2: case 0xC3: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCF:
                return 0;  // returns and interrupts
            case 0xFF:
                if (hs.modrm_reg >= 2 && hs.modrm_reg <= 5) return 0;  // indirect calls and jumps
                break;
            default:
                break;
        }
        n += length;
    }
    return n <= 16 ? n : 0;
}

struct FarHook {
    uint8_t* target = nullptr;
    uint8_t* relay = nullptr;
    uint8_t saved[5] = {};  // the function's first bytes
    uint8_t jump[5] = {};   // what replaced them
};
FarHook g_far_hooks[8];
int g_far_hook_count = 0;

// `near_module`: another module whose unused code bytes may hold the relay (besides the function's own module).
// `note` tells where the relay went, or why there is no hook.
bool far_hook(void* function, void* detour, void** original, HMODULE near_module, std::string& note) {
    auto* target = static_cast<uint8_t*>(function);
    uint8_t code[32];
    if (g_far_hook_count >= int(std::size(g_far_hooks))) {
        note = "there are too many far hooks";
        return false;
    }
    if (!safe_read(target, code, sizeof(code))) {
        note = "its code cannot be read";
        return false;
    }
    const size_t moved = movable_start(code);
    if (!moved) {
        note = "its first instructions cannot be moved (a branch or a relative address)";
        return false;
    }

    // The relay, within reach of the jump: allocated memory if there is any, then unused code bytes.
    const uintptr_t next_ip = reinterpret_cast<uintptr_t>(target) + 5;
    HMODULE relay_module = nullptr;
    uint64_t nearest = 0;
    uint8_t* relay = take_relay(next_ip, false, relay_module);
    if (!relay) {
        if (uint8_t* page = new_page(next_ip, &nearest)) {
            if (g_relay_area_count < int(std::size(g_relay_areas))) g_relay_areas[g_relay_area_count++] = {page, 4096, 0, nullptr};
            relay = take_relay(next_ip, false, relay_module);
        }
    }
    if (!relay) {
        add_code_caves(module_of(target));
        add_code_caves(near_module);
        relay = take_relay(next_ip, true, relay_module);
    }
    if (!relay) {
        char text[200];
        if (nearest)
            std::snprintf(text, sizeof(text), "free memory %llu MB away could not be allocated, and no unused code bytes are in reach",
                          static_cast<unsigned long long>(nearest >> 20));
        else
            std::snprintf(text, sizeof(text), "there is no free memory within 2 GB, and no unused code bytes are in reach");
        note = text;
        return false;
    }
    uint8_t* trampoline = take(g_trampoline_area, kTrampolineSize, 0);
    if (!trampoline) {
        if (uint8_t* page = new_page(0)) g_trampoline_area = {page, 4096, 0, nullptr};
        trampoline = take(g_trampoline_area, kTrampolineSize, 0);
    }
    if (!trampoline) {
        note = "no memory for its trampoline";
        return false;
    }

    uint8_t bytes[kTrampolineSize];
    std::memset(bytes, 0xCC, sizeof(bytes));
    std::memcpy(bytes, code, moved);
    put_jump(bytes + moved, target + moved);
    uint8_t relay_bytes[kRelaySize];
    std::memset(relay_bytes, 0xCC, sizeof(relay_bytes));
    put_jump(relay_bytes, detour);
    if (!write_code(trampoline, bytes, sizeof(bytes)) || !write_code(relay, relay_bytes, sizeof(relay_bytes))) {
        note = "its relay or trampoline could not be written";
        return false;
    }
    // Ready before the jump goes in: a call can come as soon as it does.
    *original = trampoline;

    FarHook h;
    h.target = target;
    h.relay = relay;
    std::memcpy(h.saved, code, sizeof(h.saved));
    const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(reinterpret_cast<uintptr_t>(relay) - next_ip));
    h.jump[0] = 0xE9;
    std::memcpy(h.jump + 1, &rel, sizeof(rel));
    bool written = false;
    {
        // A thread stopped inside the instructions that move continues with their copies.
        const uintptr_t from = reinterpret_cast<uintptr_t>(target), to = reinterpret_cast<uintptr_t>(trampoline);
        Frozen frozen;
        if (frozen.freeze([&](uintptr_t ip) -> uintptr_t { return ip > from && ip < from + moved ? to + (ip - from) : 0; }))
            written = write_code(target, h.jump, sizeof(h.jump));
    }
    if (!written) {
        *original = nullptr;
        note = "its first bytes could not be replaced";
        return false;
    }
    g_far_hooks[g_far_hook_count++] = h;

    char text[256];
    const uintptr_t a = reinterpret_cast<uintptr_t>(relay), b = reinterpret_cast<uintptr_t>(target);
    const unsigned long long mb = (a > b ? a - b : b - a) >> 20;
    if (relay_module)
        std::snprintf(text, sizeof(text), "unused code bytes at %s, %llu MB away (no free memory within 2 GB)", describe(relay).c_str(), mb);
    else
        std::snprintf(text, sizeof(text), "memory allocated %llu MB away", mb);
    note = text;
    return true;
}

// Puts the functions' first bytes back, where they are still the far hooks' jumps. The relays and trampolines
// stay: a thread may still be on its way through one.
void remove_far_hooks() {
    if (!g_far_hook_count) return;
    {
        Frozen frozen;
        frozen.freeze([](uintptr_t ip) -> uintptr_t {
            for (int i = 0; i < g_far_hook_count; ++i)  // about to leave for the detour: back to the function
                if (ip == reinterpret_cast<uintptr_t>(g_far_hooks[i].relay)) return reinterpret_cast<uintptr_t>(g_far_hooks[i].target);
            return 0;
        });
        for (int i = 0; i < g_far_hook_count; ++i) {
            const FarHook& h = g_far_hooks[i];
            uint8_t now[5];
            if (safe_read(h.target, now, sizeof(now)) && std::memcmp(now, h.jump, sizeof(now)) == 0) write_code(h.target, h.saved, sizeof(h.saved));
        }
    }
    g_far_hook_count = 0;
}

// MinHook, or a far hook when MinHook finds no free memory near the function (`near_module`: see far_hook).
template <class T>
bool install(void* target, void* detour, T& original, const char* what, HMODULE near_module = nullptr) {
    if (!target || !g_mh_ready) return false;
    MH_STATUS s = MH_CreateHook(target, detour, reinterpret_cast<void**>(&original));
    if (s == MH_ERROR_MEMORY_ALLOC) {
        std::string note;
        if (far_hook(target, detour, reinterpret_cast<void**>(&original), near_module, note)) {
            logf(Log::info, "hooked %s at %s with a far hook (MinHook found no free memory within 1 GB); relay in %s", what,
                 describe(target).c_str(), note.c_str());
            return true;
        }
        logf(Log::error, "could not hook %s at %s: MinHook found no free memory within 1 GB, and a far hook failed: %s", what,
             describe(target).c_str(), note.c_str());
        return false;
    }
    if (s != MH_OK && s != MH_ERROR_ALREADY_CREATED) {
        logf(Log::error, "could not hook %s at %s: %s", what, describe(target).c_str(), MH_StatusToString(s));
        return false;
    }
    s = MH_EnableHook(target);
    if (s != MH_OK && s != MH_ERROR_ENABLED) {
        logf(Log::error, "could not enable the %s hook: %s", what, MH_StatusToString(s));
        return false;
    }
    logf(Log::info, "hooked %s", what);
    return true;
}

// Streamline structures begin with BaseStructure { next, StructType (a GUID), version }.
bool guid_is(const uint8_t* structure, uint32_t d1, uint16_t d2, uint16_t d3, const uint8_t (&d4)[8]) {
    uint8_t g[16];
    if (!safe_read(structure + 8, g, 16)) return false;
    uint32_t a;
    uint16_t b, c;
    std::memcpy(&a, g, 4);
    std::memcpy(&b, g + 4, 2);
    std::memcpy(&c, g + 6, 2);
    return a == d1 && b == d2 && c == d3 && std::memcmp(g + 8, d4, 8) == 0;
}
constexpr uint8_t kConstantsD4[8] = {0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe};    // sl::Constants
constexpr uint8_t kResourceTagD4[8] = {0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53};  // sl::ResourceTag
constexpr uint8_t kResourceD4[8] = {0x83, 0x91, 0x13, 0xf8, 0x72, 0x1c, 0x72, 0x61};     // sl::Resource

// ----------------------------------------------------------------------------------------------------
// NGX (_nvngx.dll)
// ----------------------------------------------------------------------------------------------------

using PfnCreate = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnEvaluate = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*,
                                                  PFN_NVSDK_NGX_ProgressCallback);
PfnCreate g_create_orig = nullptr;
PfnEvaluate g_evaluate_orig = nullptr;
std::recursive_mutex g_ngx_mutex;
NgxApi g_api{};
std::atomic<bool> g_api_ready{false};
std::atomic<const NVSDK_NGX_Handle*> g_own_handle{nullptr};
// Different views can use different depth directions, render sizes and vector
// resolutions. Keep the creation contract with its handle, even on a resize.
struct HandleSlot {
    const void* handle = nullptr;
    int feature = -1, flags = -1;
    unsigned int w = 0, h = 0, out_w = 0, out_h = 0;
};
std::mutex g_handles_mutex;
HandleSlot g_handles[64];

void remember(const HandleSlot& entry) {
    std::lock_guard<std::mutex> lock(g_handles_mutex);
    for (auto& s : g_handles) {
        if (!s.handle || s.handle == entry.handle) {
            s = entry;
            return;
        }
    }
    g_handles[(reinterpret_cast<uintptr_t>(entry.handle) >> 4) % 64] = entry;
}
HandleSlot feature_of(const void* h) {
    std::lock_guard<std::mutex> lock(g_handles_mutex);
    for (const auto& s : g_handles)
        if (s.handle == h) return s;
    return {};
}

bool is_dlss(int feature) { return feature == NVSDK_NGX_Feature_SuperSampling || feature == NVSDK_NGX_Feature_RayReconstruction; }

bool linearization(const float* m, float near_plane, float far_plane, int inverted, float& a, float& b);
int64_t on_ngx_camera(const float w2v[16], const float v2c[16], int inverted);

NVSDK_NGX_Result NVSDK_CONV hk_create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* params,
                                      NVSDK_NGX_Handle** out) {
    NVSDK_NGX_Result r;
    {
        std::lock_guard<std::recursive_mutex> lock(g_ngx_mutex);
        r = g_create_orig(list, feature, params, out);
    }
    // Our own Latewarp request now comes through this callback, too. Keep
    // those handles out of the game's per-view table during a resize.
    if (NVSDK_NGX_SUCCEED(r) && out && *out && feature != NVSDK_NGX_Feature_Reserved15) {
        HandleSlot entry{*out, int(feature)};
        if (is_dlss(feature) && params) {
            params->Get(NVSDK_NGX_Parameter_Width, &entry.w);
            params->Get(NVSDK_NGX_Parameter_Height, &entry.h);
            params->Get(NVSDK_NGX_Parameter_OutWidth, &entry.out_w);
            params->Get(NVSDK_NGX_Parameter_OutHeight, &entry.out_h);
            if (params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &entry.flags) != NVSDK_NGX_Result_Success) entry.flags = -1;
        }
        remember(entry);
    }
    return r;
}

// The FG host can pass HUD-less colour and UI to NGX without calling either
// Streamline tagging entry point we see. Only accept a full-frame pair.
ID3D12Resource* fg_texture(const NVSDK_NGX_Parameter* params, const char* name) {
    ID3D12Resource* res = nullptr;
    if (params->Get(name, &res) != NVSDK_NGX_Result_Success || !res) return nullptr;
    const auto d = res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 ||
        d.SampleDesc.Count != 1 || (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return nullptr;
    const auto field = [&](const char* suffix) {
        char key[64];
        std::snprintf(key, sizeof(key), "%sSubrect%s", name, suffix);
        unsigned value = 0;
        return params->Get(key, &value) == NVSDK_NGX_Result_Success ? value : 0u;
    };
    const auto w = field("Width"), h = field("Height");
    return field("BaseX") || field("BaseY") || (w && w != d.Width) || (h && h != d.Height) ? nullptr : res;
}

NVSDK_NGX_Result NVSDK_CONV hk_evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params,
                                        PFN_NVSDK_NGX_ProgressCallback callback) {
    if (!handle || !params || handle == g_own_handle.load(std::memory_order_relaxed)) {
        std::lock_guard<std::recursive_mutex> lock(g_ngx_mutex);
        return g_evaluate_orig(list, handle, params, callback);
    }
    const HandleSlot entry = feature_of(handle);
    int feature = entry.feature;
    ID3D12Resource* depth = nullptr;
    if (params->Get(NVSDK_NGX_Parameter_Depth, &depth) != NVSDK_NGX_Result_Success) depth = nullptr;
    // DLSS Ray Reconstruction (and some super resolution paths) pass the camera matrices as void pointers.
    // Read them before NGX runs: the game may release its parameter values after the evaluation.
    float ngx_w2v[16], ngx_v2c[16];
    bool ngx_camera = false;
    if (feature < 0 || is_dlss(feature)) {
        void* w2v = nullptr;
        void* v2c = nullptr;
        if (params->Get("WorldToViewMatrix", &w2v) == NVSDK_NGX_Result_Success &&
            params->Get("ViewToClipMatrix", &v2c) == NVSDK_NGX_Result_Success && w2v && v2c &&
            safe_read(w2v, ngx_w2v, sizeof(ngx_w2v)) && safe_read(v2c, ngx_v2c, sizeof(ngx_v2c)))
            ngx_camera = true;
    }
    if (feature < 0) {
        // Created before the hook was installed: an evaluation with depth and motion vectors is an upscaler.
        ID3D12Resource* motion = nullptr;
        if (params->Get(NVSDK_NGX_Parameter_MotionVectors, &motion) != NVSDK_NGX_Result_Success) motion = nullptr;
        if (depth && motion) {
            feature = NVSDK_NGX_Feature_SuperSampling;
            remember({handle, feature});
        }
    }
    // Optional inputs observed by MFG Unlock 1.13.0. Copy them before the
    // evaluation returns and use them only after a successful interpolation.
    unsigned int picture = 0, generated = 0;
    float clip_to_prev[16];
    bool batch = false;
    ID3D12Resource *scene = nullptr, *ui = nullptr, *finished = nullptr;
    bool alpha_only = false;
    if (feature == NVSDK_NGX_Feature_FrameGeneration && g_settings.fg_support && g_info.sl_frame_tokens.load()) {
        void* matrix = nullptr;
        batch = params->Get("DLSSG.MultiFrameIndex", &picture) == NVSDK_NGX_Result_Success && picture &&
                params->Get("DLSSG.MultiFrameCount", &generated) == NVSDK_NGX_Result_Success &&
                picture <= generated && generated <= 7 &&
                params->Get("DLSSG.ClipToPrevClip", &matrix) == NVSDK_NGX_Result_Success && matrix &&
                safe_read(matrix, clip_to_prev, sizeof(clip_to_prev));
        if (picture == 1 && generated && generated <= 7 && list && g_settings.enabled && g_settings.hud_enable &&
            g_settings.hud_streamline && ms_since(g_info.sl_hudless_qpc.load()) > 500.0) {
            unsigned idle = 0;
            if (params->Get("DLSSG.NotRenderingGameFrames", &idle) != NVSDK_NGX_Result_Success || !idle) {
                scene = fg_texture(params, "DLSSG.HUDLess");
                ui = fg_texture(params, "DLSSG.UIAlpha");
                alpha_only = ui != nullptr;
                if (!ui) ui = fg_texture(params, "DLSSG.UI");
                ++g_info.fg_hud_checks;
                if (scene && ui) {
                    ++g_info.fg_hud_pairs;
                    // Use the input paired with HUDLess, never an interpolated
                    // output or a swap-chain buffer from a later Present.
                    finished = fg_texture(params, "DLSSG.Backbuffer");
                }
            }
        }
    }
    NVSDK_NGX_Result r;
    {
        std::lock_guard<std::recursive_mutex> lock(g_ngx_mutex);
        r = g_evaluate_orig(list, handle, params, callback);
    }
    if (!NVSDK_NGX_SUCCEED(r)) {
        if (is_dlss(feature)) ue4::suspend();
        return r;
    }
    int inverted = entry.flags >= 0 ? int((entry.flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0) : g_info.sl_depth_inverted.load();
    if (inverted < 0) inverted = 1;  // most engines that ship DLSS use reversed Z
    int64_t camera_qpc = ngx_camera ? on_ngx_camera(ngx_w2v, ngx_v2c, inverted) : 0;
    if (feature == NVSDK_NGX_Feature_FrameGeneration) {
        unsigned int enable = 1;
        if (params->Get("DLSSG.EnableInterp", &enable) != NVSDK_NGX_Result_Success) enable = 1;
        ++g_info.fg_calls;
        if (enable) {
            const int64_t now = qpc_now();
            uint32_t index = 0;
            bool matched = false;
            if (batch) {
                ++g_info.fg_reports;
                matched = camera::note_batch(clip_to_prev, picture, generated, now, &index);
                if (matched) ++g_info.fg_matches;
            }
            g_info.fg_qpc = now;
            if (scene && ui && (matched || present_frame(index, true)))
                g_warp.on_fg_hud(list, scene, ui, alpha_only, index, matched, finished);
        }
    } else if (is_dlss(feature) && depth && list) {
        ++g_info.dlss_calls;
        g_info.dlss_qpc = qpc_now();
        unsigned int bx = 0, by = 0, w = 0, h = 0;
        params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, &bx);
        params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, &by);
        params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &w);
        params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &h);
        if (!w || !h) {
            w = entry.w;
            h = entry.h;
        }
        // Prefer Nuclear Option 6-DoF bridge telemetry when available and Streamline has no camera constants.
        bool no_bridge_fed = false;
        if (g_settings.enabled && g_settings.no_bridge_enable && !camera_qpc &&
            ms_since(g_info.constants_qpc.load()) > 500.0) {
            camera::FrameCam view;
            if (no_bridge::evaluate_frame_cam(g_warp.present_count(), view)) {
                camera_qpc = view.qpc;
                camera::on_constants(view);
                no_bridge_fed = true;
                ue4::suspend();
            }
        }
        // A view belongs to one SR evaluation. Retire the batch also when
        // Streamline or a native DLSS camera takes over.
        if (!no_bridge_fed && ue4::available() && !camera_qpc && inverted && g_settings.enabled && g_settings.ue4_camera &&
            ms_since(g_info.constants_qpc.load()) > 500.0) {
            ue4::Frame frame{w, h};
            if (!w && !h && !bx && !by) {
                const auto desc = depth->GetDesc();
                frame.width = uint32_t(desc.Width);
                frame.height = desc.Height;
            }
            frame.jitter_known = params->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &frame.jitter_x) == NVSDK_NGX_Result_Success &&
                                 params->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &frame.jitter_y) == NVSDK_NGX_Result_Success;
            camera::FrameCam view;
            if (ue4::evaluate(frame, g_warp.present_count(), view)) {
                int reset = 0;
                view.reset = params->Get(NVSDK_NGX_Parameter_Reset, &reset) == NVSDK_NGX_Result_Success && reset;
                camera_qpc = view.qpc;
                camera::on_constants(view);
            }
        } else ue4::suspend();
        // Recorded after DLSS on the same command list: NGX has already replaced the list's descriptor
        // heaps and pipeline state, which the game restores after every evaluation.
        DlssMotion mv;
        if (!camera_qpc && g_settings.use_depth) {
            int reset = 0;
            mv.reset = params->Get(NVSDK_NGX_Parameter_Reset, &reset) == NVSDK_NGX_Result_Success && reset;
        }
        if (!camera_qpc && g_settings.use_depth && ms_since(g_info.constants_qpc.load()) > 500.0 &&
            ms_since(g_info.fg_qpc.load()) > 1000.0) {
            const int flags = entry.flags;
            // Camera motion is already present in DLSS SR's input. Do not interpret
            // a changing temporal jitter as a turn, or a reset as a continuous pan.
            if (g_settings.present_mode && g_settings.follow_game_camera && !mv.reset &&
                (flags < 0 || !(flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered)) &&
                params->Get(NVSDK_NGX_Parameter_MotionVectors, &mv.texture) == NVSDK_NGX_Result_Success && mv.texture) {
                params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, &mv.x);
                params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, &mv.y);
                if (params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &mv.scale_x) != NVSDK_NGX_Result_Success) mv.scale_x = 1;
                if (params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &mv.scale_y) != NVSDK_NGX_Result_Success) mv.scale_y = 1;
                if (flags >= 0 && !(flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes)) {
                    mv.width = entry.out_w;
                    mv.height = entry.out_h;
                } else if (flags >= 0) {
                    mv.width = w;
                    mv.height = h;
                }
            } else mv.texture = nullptr;
        }
        g_warp.on_dlss_depth(list, depth, bx, by, w, h, inverted != 0, camera_qpc, mv);
    } else if (is_dlss(feature)) {
        ue4::suspend();
    }
    return r;
}

// Another add-on (MFG Unlocker / RTXMFG) may already hook an NGX entry with a hotpatch: the export starts
// with a short jump to a long jump just before the function (EB F9 / E9). MinHook cannot relocate that
// short jump (MH_ERROR_UNSUPPORTED_FUNCTION), so follow the existing detour and hook its target instead.
// The call still goes through the other add-on first, then through this add-on, then to NGX.
void* follow_detours(void* fn) {
    auto* p = static_cast<uint8_t*>(fn);
    for (int depth = 0; depth < 4 && p; ++depth) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            break;
        uint8_t code[16];
        if (!safe_read(p, code, sizeof(code))) break;
        if (code[0] == 0xE9) {
            int32_t rel = 0;
            std::memcpy(&rel, code + 1, sizeof(rel));
            p = p + 5 + rel;
            continue;
        }
        if (code[0] == 0xEB) {
            int8_t rel = 0;
            std::memcpy(&rel, code + 1, sizeof(rel));
            p = p + 2 + rel;
            continue;
        }
        if (code[0] == 0xFF && code[1] == 0x25) {
            int32_t disp = 0;
            std::memcpy(&disp, code + 2, sizeof(disp));
            void* to = nullptr;
            if (!safe_read(p + 6 + disp, &to, sizeof(to)) || !to || to == p) break;
            p = static_cast<uint8_t*>(to);
            continue;
        }
        if (code[0] == 0x48 && code[1] == 0xB8 && code[10] == 0xFF && code[11] == 0xE0) {
            void* to = nullptr;
            std::memcpy(&to, code + 2, sizeof(to));
            if (!to || to == p) break;
            p = static_cast<uint8_t*>(to);
            continue;
        }
        break;
    }
    return p;
}

void install_ngx() {
    HMODULE m = GetModuleHandleW(L"_nvngx.dll");
    if (!m) m = GetModuleHandleW(L"nvngx.dll");
    if (!m) return;
    void* create = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_CreateFeature"));
    void* evaluate = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_EvaluateFeature"));
    void* allocate = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_AllocateParameters"));
    void* destroy = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_DestroyParameters"));
    void* release = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_ReleaseFeature"));
    if (!create || !evaluate || !allocate || !destroy || !release) {
        static bool logged = false;
        if (!logged) logf(Log::error, "the NGX core has no D3D12 entry points");
        logged = true;
        return;
    }
    void* create_target = follow_detours(create);
    void* evaluate_target = follow_detours(evaluate);
    if (create_target != create || evaluate_target != evaluate) {
        logf(Log::info, "NGX entry points are behind another add-on's detour (CreateFeature -> %s, EvaluateFeature -> %s); hooking the detour targets",
             describe(create_target).c_str(), describe(evaluate_target).c_str());
    }
    // A far hook's relay may go into _nvngx.dll's unused code bytes (the detours are within 2 GB of it).
    const bool c = install(create_target, reinterpret_cast<void*>(&hk_create), g_create_orig, "NVSDK_NGX_D3D12_CreateFeature", m);
    const bool e = install(evaluate_target, reinterpret_cast<void*>(&hk_evaluate), g_evaluate_orig, "NVSDK_NGX_D3D12_EvaluateFeature", m);
    // An add-on can serialize calls at both the core export and the feature DLL.
    // Calling the trampoline directly with our mutex held would invert that order
    // against a game thread already inside the other add-on's core callback.
    g_api.create_feature = reinterpret_cast<decltype(g_api.create_feature)>(create);
    g_api.evaluate_feature = reinterpret_cast<decltype(g_api.evaluate_feature)>(evaluate);
    g_api.create_hooked = c;
    g_api.evaluate_hooked = e;
    g_api.allocate_parameters = reinterpret_cast<decltype(g_api.allocate_parameters)>(allocate);
    g_api.destroy_parameters = reinterpret_cast<decltype(g_api.destroy_parameters)>(destroy);
    g_api.release_feature = reinterpret_cast<decltype(g_api.release_feature)>(release);
    g_api_ready = true;
    g_info.ngx_hooked = c && e;
}

// ----------------------------------------------------------------------------------------------------
// Streamline (sl.interposer.dll)
// ----------------------------------------------------------------------------------------------------

using PfnSetTag = int (*)(const void* viewport, const void* tags, uint32_t count, void* cmd);
using PfnSetTagForFrame = int (*)(const void* frame, const void* viewport, const void* tags, uint32_t count, void* cmd);
using PfnSetConstants = int (*)(const void* values, const void* frame, const void* viewport);
PfnSetTag g_set_tag_orig = nullptr;
PfnSetTagForFrame g_set_tag_frame_orig = nullptr;
PfnSetConstants g_set_constants_orig = nullptr;

constexpr uint32_t kBufferTypeDepth = 0;        // sl::kBufferTypeDepth
constexpr uint32_t kBufferTypeMotion = 1;       // sl::kBufferTypeMotionVectors
constexpr uint32_t kBufferTypeHudless = 2;      // sl::kBufferTypeHUDLessColor
constexpr uint32_t kBufferTypeUi = 23;          // sl::kBufferTypeUIColorAndAlpha
constexpr uint32_t kBufferTypeUiAlpha = 69;     // sl::kBufferTypeUIAlpha
constexpr uint32_t kLifecycleUntilPresent = 1;  // sl::ResourceLifecycle::eValidUntilPresent
constexpr uint8_t kFrameTokenD4[8] = {0xa8, 0x04, 0x59, 0xb2, 0x06, 0x49, 0x9b, 0x18};  // sl::FrameToken
constexpr uint8_t kViewportD4[8] = {0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4};    // sl::ViewportHandle

// sl::FrameToken has a virtual operator uint32_t() that returns the frame index. With MSVC the vtable
// pointer comes first, then BaseStructure (next, GUID, version).
uint32_t call_token(const void* token) {
    using Fn = uint32_t (*)(const void*);
    const Fn* vtable = *static_cast<const Fn* const*>(token);
    return vtable[0](token);
}
bool token_index(const void* token, uint32_t& index) {
    if (!token || !guid_is(static_cast<const uint8_t*>(token) + 8, 0x830a0f35, 0xdb84, 0x4171, kFrameTokenD4)) return false;
    __try {
        index = call_token(token);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// sl::ViewportHandle: BaseStructure, then the viewport number.
bool viewport_id(const void* viewport, uint32_t& v) {
    const auto* b = static_cast<const uint8_t*>(viewport);
    return b && guid_is(b, 0x171b6435, 0x9b3c, 0x4fc8, kViewportD4) && safe_read(b + 32, &v, 4);
}

// Every kind of Streamline tag is logged once (what a game hands over tells how its HUD could be found).
std::atomic<uint64_t> g_tag_types_seen[2];
bool first_tag_of_type(uint32_t type) {
    if (type >= 128) return false;
    const uint64_t bit = 1ull << (type & 63);
    return (g_tag_types_seen[type >> 6].fetch_or(bit) & bit) == 0;
}
const char* tag_name(uint32_t type) {
    switch (type) {
        case 0: return "depth";
        case 1: return "motion vectors";
        case 2: return "HUD-less colour";
        case 3: return "upscaler input colour";
        case 4: return "upscaler output colour";
        case 13: return "exposure";
        case 23: return "UI colour and alpha";
        case 53: return "back buffer";
        case 54: return "no-warp mask";
        case 69: return "UI alpha";
        default: return "other";
    }
}

ID3D12Resource* as_texture(void* native) {
    ID3D12Resource* r = nullptr;
    __try {
        if (FAILED(static_cast<IUnknown*>(native)->QueryInterface(__uuidof(ID3D12Resource), reinterpret_cast<void**>(&r)))) return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    if (r && r->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        r->Release();
        return nullptr;
    }
    return r;
}
ID3D12GraphicsCommandList* as_list(void* native) {
    ID3D12GraphicsCommandList* l = nullptr;
    __try {
        if (FAILED(static_cast<IUnknown*>(native)->QueryInterface(__uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&l))))
            return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    return l;
}

// ReShade.log notes when the HUD-less tag comes with another texture, size or area than before (games may
// tag it once and keep it, or tag a new one when the resolution changes). A limited number of times.
void log_hudless_change(ID3D12Resource* r, uint32_t state, const uint32_t extent[4], uint32_t lifecycle, bool first) {
    static std::mutex mutex;
    static ID3D12Resource* last = nullptr;
    static uint32_t last_extent[4] = {};
    static int logs = 0;
    std::lock_guard<std::mutex> lock(mutex);
    if (r == last && std::memcmp(extent, last_extent, sizeof(last_extent)) == 0) return;
    last = r;
    std::memcpy(last_extent, extent, sizeof(last_extent));
    if (first || ++logs > 20) return;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    logf(Log::info, "Streamline HUD-less tag: now %llux%u, format %d, state 0x%X, area %ux%u at %u,%u, %s (%llu HUD-less tags so far)",
         static_cast<unsigned long long>(d.Width), d.Height, int(d.Format), state, extent[2], extent[3], extent[1], extent[0],
         lifecycle == kLifecycleUntilPresent ? "valid until present" : "valid only now",
         static_cast<unsigned long long>(g_info.sl_tag_calls.load()));
}

// Some integrations send depth and HUD-less colour with slSetTag, then immediately call
// slSetConstants with a frame token. Keep this short run of calls together. A different
// viewport, another constants call or a stall breaks the association. The next present
// marker alone cannot identify the batch when the game records ahead of presentation.
struct PendingTags {
    uint64_t batch = 0;
    uint32_t viewport = 0;
    int64_t start = 0;

    bool adjacent(uint32_t vp, int64_t now) const {
        return batch && vp == viewport && now >= start && now - start <= qpc_freq() / 250;  // 4 ms
    }
    uint64_t add(uint32_t vp, int64_t now) {
        static std::atomic<uint64_t> next{0};
        if (!adjacent(vp, now)) *this = {++next, vp, now};
        return batch;
    }
};
thread_local PendingTags t_pending_tags;

void handle_tags(const void* viewport, const void* tags, uint32_t count, void* cmd, bool has_index, uint32_t index, bool legacy) {
    uint32_t vp = 0;
    const bool pairable = viewport_id(viewport, vp) && legacy;
    if (!pairable || vp != t_pending_tags.viewport) t_pending_tags = {};
    if (!tags || !count || count > 64) return;
    const auto* base = static_cast<const uint8_t*>(tags);
    if (!guid_is(base, 0x4c6a5aad, 0xb445, 0x496c, kResourceTagD4)) return;
    // sl::ResourceTag grew over Streamline versions: the stride is the distance to the next tag's GUID.
    size_t stride = 64;
    if (count > 1) {
        stride = 0;
        for (size_t s = 48; s <= 256 && !stride; s += 8)
            if (guid_is(base + s, 0x4c6a5aad, 0xb445, 0x496c, kResourceTagD4)) stride = s;
        if (!stride) return;
    }
    const int64_t tagged = pairable ? qpc_now() : 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* tag = base + i * stride;
        const uint8_t* res = nullptr;
        uint32_t type = 0, lifecycle = 0;
        if (!safe_read(tag + 32, &res, 8) || !safe_read(tag + 40, &type, 4) || !safe_read(tag + 44, &lifecycle, 4)) continue;
        if (!res || !guid_is(res, 0x3a9d70cf, 0x2418, 0x4b72, kResourceD4)) continue;
        const bool first = first_tag_of_type(type);
        const bool wanted = type == kBufferTypeHudless || type == kBufferTypeDepth || type == kBufferTypeUi || type == kBufferTypeUiAlpha ||
                            (type == kBufferTypeMotion && character_protection(g_settings));
        if (!wanted && !first) continue;
        uint8_t rtype = 0xFF;
        void* native = nullptr;
        uint32_t state = 0;
        if (!safe_read(res + 32, &rtype, 1) || !safe_read(res + 40, &native, 8) || !safe_read(res + 64, &state, 4)) continue;
        if (rtype != 0 /* eTex2d */ || !native) {
            if (first) logf(Log::info, "Streamline tag: %s (type %u), not a texture, lifecycle %u", tag_name(type), type, lifecycle);
            continue;
        }
        uint32_t extent[4] = {};  // sl::Extent: top, left, width, height
        if (!safe_read(tag + 48, extent, sizeof(extent))) std::memset(extent, 0, sizeof(extent));
        ID3D12Resource* r = as_texture(native);
        if (!r) continue;
        if (first) {
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            char frame[48] = "no frame token";
            if (has_index) std::snprintf(frame, sizeof(frame), "frame %u", index);
            logf(Log::info, "Streamline tag: %s (type %u), %llux%u, format %d, state 0x%X, area %ux%u at %u,%u, %s, %s, %s, %s, viewport %u", tag_name(type), type,
                 static_cast<unsigned long long>(d.Width), d.Height, int(d.Format), state, extent[2], extent[3], extent[1], extent[0],
                 lifecycle == kLifecycleUntilPresent ? "valid until present" : "valid only now", cmd ? "with a command list" : "no command list",
                 frame, legacy ? "slSetTag" : "slSetTagForFrame", vp);
        }
        if (!wanted) {
            r->Release();
            continue;
        }
        ID3D12GraphicsCommandList* list = cmd ? as_list(cmd) : nullptr;
        if (type == kBufferTypeHudless) {
            ++g_info.sl_tag_calls;
            g_info.sl_hudless_qpc = qpc_now();
            log_hudless_change(r, state, extent, lifecycle, first);
        }
        SlTag t;
        t.type = type;
        t.list = list;
        t.resource = r;
        t.state = state;
        t.until_present = lifecycle == kLifecycleUntilPresent;
        std::memcpy(t.extent, extent, sizeof(extent));
        t.has_index = has_index;
        t.index = index;
        if (pairable && t.until_present && g_settings.fg_support) t.tag_batch = t_pending_tags.add(vp, tagged);
        g_warp.on_sl_tag(t);
        if (list) list->Release();
        r->Release();
    }
}

int hk_set_tag(const void* viewport, const void* tags, uint32_t count, void* cmd) {
    handle_tags(viewport, tags, count, cmd, false, 0, true);
    return g_set_tag_orig(viewport, tags, count, cmd);
}
int hk_set_tag_for_frame(const void* frame, const void* viewport, const void* tags, uint32_t count, void* cmd) {
    uint32_t index = 0;
    const bool has_index = token_index(frame, index);
    if (has_index) g_info.sl_frame_tokens = true;
    handle_tags(viewport, tags, count, cmd, has_index, index, false);
    return g_set_tag_frame_orig(frame, viewport, tags, count, cmd);
}

// A perspective projection in either storage order, read as row vectors (clip = v * P; column vectors store the
// transpose). Exactly one view axis feeds clip w. Direct3D looks along z with y up; some engines (Stingray, as in
// Darktide) look along y with z up, which keeps the same entries in other rows.
struct Perspective {
    int fwd = -1;                // the view axis that becomes clip w (0: x, 1: y, 2: z)
    float w = 0.0f;              // its factor (+1; -1 for a right-handed projection)
    float sx = 0.0f, sy = 0.0f;  // clip x and y per unit of the other two axes: 1 / tan(half the field of view)
    float zf = 0.0f, z0 = 0.0f;  // clip z = zf * forward + z0
};
bool perspective(const float* m, Perspective& out) {
    const auto one = [](float v) { return std::fabs(std::fabs(v) - 1.0f) < 1e-3f; };
    const auto zero = [](float v) { return std::fabs(v) < 1e-5f; };
    if (!zero(m[15])) return false;
    for (int pass = 0; pass < 2; ++pass) {
        const auto P = [&](int r, int c) { return pass == 0 ? m[r * 4 + c] : m[c * 4 + r]; };
        int fwd = -1, others = 0;
        for (int r = 0; r < 3; ++r) {
            if (one(P(r, 3)) && fwd < 0) fwd = r;
            else if (!zero(P(r, 3))) ++others;
        }
        if (fwd < 0 || others) continue;
        // The other two axes feed clip x and clip y, one each.
        const int a = fwd == 0 ? 1 : 0, b = fwd == 2 ? 1 : 2;
        const int ax = std::fabs(P(a, 0)) >= std::fabs(P(b, 0)) ? a : b, ay = ax == a ? b : a;
        out.fwd = fwd;
        out.w = P(fwd, 3);
        out.sx = P(ax, 0);
        out.sy = P(ay, 1);
        out.zf = P(fwd, 2);
        out.z0 = P(3, 2);
        return true;
    }
    return false;
}

// View distance w of a depth value d: w = |b / (d - a)|. From the projection matrix when it is a
// perspective one, otherwise from the near and far planes.
bool linearization(const float* m, float near_plane, float far_plane, int inverted, float& a, float& b) {
    // clip.w = C * forward with C = +-1 and clip.z = zf * forward + z0 (Direct3D's row vectors: C = P[2][3],
    // zf = P[2][2], z0 = P[3][2]). So d = zf / C + z0 / (C * forward), and w = C * forward = z0 / (d - zf / C).
    Perspective p;
    if (perspective(m, p) && std::isfinite(p.zf) && std::isfinite(p.z0) && std::fabs(p.z0) > 1e-12f) {
        a = p.zf / p.w;
        b = p.z0;
        return true;
    }
    if (!(near_plane > 0.0f) || near_plane > 1e30f || inverted < 0) return false;
    if (!std::isfinite(far_plane) || far_plane <= near_plane || far_plane > 1e30f) {  // infinite far plane
        if (inverted != 1) return false;
        a = 0.0f;  // d = n / w
        b = near_plane;
        return true;
    }
    const float n = near_plane, f = far_plane;
    if (inverted) {
        a = -n / (f - n);
        b = n * f / (f - n);
    } else {
        a = f / (f - n);
        b = -n * f / (f - n);
    }
    return true;
}

bool unit(float* v) {
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!std::isfinite(len) || len < 0.5f || len > 2.0f) return false;
    for (int i = 0; i < 3; ++i) v[i] /= len;
    return true;
}

std::atomic<uint32_t> g_main_viewport{~0u};
std::atomic<int64_t> g_main_viewport_qpc{0};  // its last constants
constexpr double kViewportSilenceMs = 500.0;   // then another viewport takes over

}  // namespace

bool decode_camera(const float in_w[16], const float in_p[16], int inverted, camera::FrameCam& c) {
    c = {};
    const auto ok = [](float v) { return std::isfinite(v) && std::fabs(v) < 1e20f; };
    for (int i = 0; i < 16; ++i)
        if (!ok(in_w[i]) || !ok(in_p[i])) return false;
    float w[16], p[16];
    std::memcpy(w, in_w, sizeof(w));
    std::memcpy(p, in_p, sizeof(p));

    // In row-vector convention a view matrix has its camera axes in the columns and the translation in row 3.
    // Some engines pass the transposed (column-vector) form; accept both.
    const auto read_axes = [&](const float* m, float right[3], float up[3], float zaxis[3]) {
        right[0] = m[0]; right[1] = m[4]; right[2] = m[8];
        up[0] = m[1]; up[1] = m[5]; up[2] = m[9];
        zaxis[0] = m[2]; zaxis[1] = m[6]; zaxis[2] = m[10];
        if (std::fabs(m[3]) > 1e-3f || std::fabs(m[7]) > 1e-3f || std::fabs(m[11]) > 1e-3f || std::fabs(m[15] - 1.0f) > 1e-2f) return false;
        const float lr = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
        const float lu = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        const float lf = std::sqrt(zaxis[0] * zaxis[0] + zaxis[1] * zaxis[1] + zaxis[2] * zaxis[2]);
        if (std::fabs(lr - 1.0f) > 0.02f || std::fabs(lu - 1.0f) > 0.02f || std::fabs(lf - 1.0f) > 0.02f) return false;
        if (std::fabs(right[0] * up[0] + right[1] * up[1] + right[2] * up[2]) > 0.02f ||
            std::fabs(right[0] * zaxis[0] + right[1] * zaxis[1] + right[2] * zaxis[2]) > 0.02f ||
            std::fabs(up[0] * zaxis[0] + up[1] * zaxis[1] + up[2] * zaxis[2]) > 0.02f) return false;
        return true;
    };
    float right[3], up[3], zaxis[3];
    // At the world origin there is no translation to distinguish a view matrix from its
    // transpose. The perspective divide gives a second clue about the storage order.
    const auto unit_w = [](float x) { return std::fabs(std::fabs(x) - 1.0f) < 1e-3f; };
    if ((!unit_w(p[11]) && unit_w(p[14])) || !read_axes(w, right, up, zaxis)) {
        float wt[16];
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) wt[r * 4 + c] = w[c * 4 + r];
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) p[r * 4 + c] = in_p[c * 4 + r];
        std::memcpy(w, wt, sizeof(w));
        if (!read_axes(w, right, up, zaxis)) return false;
    }
    if (!unit_w(p[11]) || std::fabs(p[15]) > 1e-5f || std::fabs(p[0]) < 0.05f || std::fabs(p[5]) < 0.05f) return false;
    // View space looks along +Z in Direct3D's left-handed convention; a right-handed projection (negative P[11])
    // has its column 2 pointing backwards. Use the actual view direction for the camera model.
    const float fwd_sign = p[11] < 0.0f ? -1.0f : 1.0f;
    float fwd[3] = {zaxis[0] * fwd_sign, zaxis[1] * fwd_sign, zaxis[2] * fwd_sign};
    const float pos[3] = {
        -(w[12] * right[0] + w[13] * up[0] + w[14] * zaxis[0]),
        -(w[12] * right[1] + w[13] * up[1] + w[14] * zaxis[1]),
        -(w[12] * right[2] + w[13] * up[2] + w[14] * zaxis[2]),
    };
    c.ngx = true;
    c.vfov = 2.0f * std::atan(1.0f / std::fabs(p[5]));
    c.aspect = std::fabs(p[5] / p[0]);
    if (!(c.vfov > 0.05f && c.vfov < 3.0f && c.aspect > 0.1f && c.aspect < 16.0f)) return false;
    c.inverted = inverted;
    c.depth_ok = linearization(p, 0.0f, 0.0f, inverted, c.lin_a, c.lin_b);
    if (c.depth_ok) {
        const auto dist = [&](float d) {
            const float d2 = std::fabs(c.lin_b / (d - c.lin_a));
            return std::isfinite(d2) ? d2 : 3.0e38f;
        };
        c.near_dist = std::min(dist(0.0f), dist(1.0f));
        c.depth_ok = c.near_dist > 0.0f && c.near_dist < 1e6f;
    }
    // A slight camera roll makes both components of "right" close to zero when looking along Y or Z.
    // Break the tie with the up vector so a pan across that direction doesn't swap vertical axes.
    const float ry = std::fabs(right[1]), rz = std::fabs(right[2]);
    const int axis = std::fabs(ry - rz) < 0.08f ? (std::fabs(up[2]) > std::fabs(up[1]) ? 2 : 1) : (rz < ry ? 2 : 1);
    const float side = up[axis] < 0.0f ? -1.0f : 1.0f;
    c.up_axis = axis;
    c.pitch = std::asin(std::clamp(fwd[axis] * side, -1.0f, 1.0f));
    std::memcpy(c.right, right, sizeof(right));
    std::memcpy(c.up, up, sizeof(up));
    std::memcpy(c.fwd, fwd, sizeof(fwd));
    c.orientation_ok = true;
    if (ok(pos[0]) && ok(pos[1]) && ok(pos[2]) && std::fabs(pos[0]) < 1e7f && std::fabs(pos[1]) < 1e7f && std::fabs(pos[2]) < 1e7f) {
        c.position_ok = true;
        std::memcpy(c.pos, pos, sizeof(pos));
    }
    return true;
}

namespace {

int64_t on_ngx_camera(const float in_w[16], const float in_p[16], int inverted) {
    if (ms_since(g_info.constants_qpc.load()) < 500.0) return 0;
    camera::FrameCam c;
    if (!decode_camera(in_w, in_p, inverted, c)) return 0;
    c.qpc = qpc_now();
    c.present = g_warp.present_count();
    ++g_info.ngx_camera_calls;
    g_info.ngx_camera_qpc = c.qpc;
    camera::on_constants(c);
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        logf(Log::info,
             "DLSS camera: WorldToView/ViewToClip from %s, vertical FOV %.1f deg, aspect %.3f, position (%g %g %g), forward (%.3f %.3f %.3f), "
             "near %.3f, depth inverted %d",
             "NGX", c.vfov * 57.2958f, c.aspect, c.pos[0], c.pos[1], c.pos[2], c.fwd[0], c.fwd[1], c.fwd[2], c.near_dist, c.inverted);
    return c.qpc;
}

// sl::Constants (Streamline 2.x): BaseStructure (32 bytes), cameraViewToClip +32, clipToPrevClip +224, mvecScale +360, cameraPos +376,
// cameraUp +388, cameraRight +400, cameraFwd +412, cameraNear +424, cameraFar +428, depthInverted (char) +444.
void handle_constants(const void* values, const void* frame, const void* viewport) {
    const PendingTags pending = std::exchange(t_pending_tags, PendingTags{});
    const auto* b = static_cast<const uint8_t*>(values);
    if (!b || !guid_is(b, 0xdcd35ad7, 0x4e4a, 0x4bad, kConstantsD4)) return;
    // The first viewport with constants is the game's main view. Another level or menu can bring another viewport
    // (Darktide's character selection and its hub), so one that has sent nothing for a while hands over.
    uint32_t vp = 0;
    const bool have_viewport = viewport_id(viewport, vp);
    const int64_t now = qpc_now();
    bool switched = false;
    uint32_t main = g_main_viewport.load();
    if (main != vp) {
        const double silent = qpc_ms(now - g_main_viewport_qpc.load());
        if (main != ~0u && silent < kViewportSilenceMs) {
            ++g_info.sl_other_viewport_constants;
            return;
        }
        const uint32_t old = main;
        if (!g_main_viewport.compare_exchange_strong(main, vp)) {
            if (main != vp) {  // another thread handed over to a third viewport first
                ++g_info.sl_other_viewport_constants;
                return;
            }
        } else if (old != ~0u) {
            switched = true;
            static std::atomic<int> logs{0};
            if (logs.fetch_add(1) < 20)
                logf(Log::info, "Streamline camera: the game's main view is now viewport %u (viewport %u sent no constants for %.0f ms)", vp, old,
                     silent);
        }
    }
    g_main_viewport_qpc = now;
    float proj[16], pos[3], up[3], right[3], fwd[3], planes[2];
    char inverted = 2;
    if (!safe_read(b + 32, proj, sizeof(proj)) || !safe_read(b + 376, pos, sizeof(pos)) || !safe_read(b + 388, up, sizeof(up)) ||
        !safe_read(b + 400, right, sizeof(right)) || !safe_read(b + 412, fwd, sizeof(fwd)) || !safe_read(b + 424, planes, sizeof(planes)) ||
        !safe_read(b + 444, &inverted, 1))
        return;
    ++g_info.sl_constants_calls;
    const auto ok = [](float v) { return std::isfinite(v) && std::fabs(v) < 1e20f; };

    camera::FrameCam c;
    c.qpc = now;
    c.present = g_warp.present_count();
    c.has_index = token_index(frame, c.index);
    if (c.has_index) {
        g_info.sl_frame_tokens = true;
        if (have_viewport && pending.adjacent(vp, now)) c.tag_batch = pending.batch;
    }
    // Direct3D's layout keeps the screen scales on the diagonal (P[0][0], P[1][1]); a camera looking along y has
    // the vertical one in another row.
    Perspective persp;
    const bool perspective_ok = perspective(proj, persp);
    const float sx = perspective_ok ? persp.sx : proj[0], sy = perspective_ok ? persp.sy : proj[5];
    if (ok(sx) && ok(sy) && std::fabs(sx) > 0.05f && std::fabs(sy) > 0.05f) {
        c.vfov = 2.0f * std::atan(1.0f / std::fabs(sy));
        c.aspect = std::fabs(sy / sx);
        g_info.sl_vfov = c.vfov;
        g_info.sl_aspect = c.aspect;
        g_info.constants_qpc = c.qpc;
    }
    if (inverted == 0 || inverted == 1) {
        c.inverted = inverted;
        g_info.sl_depth_inverted = inverted;
    }
    c.depth_ok = linearization(proj, planes[0], planes[1], c.inverted, c.lin_a, c.lin_b);
    // Only use 2D, current-to-previous vectors with camera motion, outside a history reset.
    uint8_t flags[3]{};  // cameraMotionIncluded, motionVectors3D, reset
    const bool motion = character_protection(g_settings) && c.inverted >= 0;
    const bool have_flags = (motion || g_settings.fg_support) && c.has_index && safe_read(b + 445, flags, sizeof(flags));
    c.reset = switched || (have_flags && flags[2] == 1);  // another viewport's camera continues no motion
    if (have_flags && flags[2] == 0 &&
        safe_read(b + 224, c.clip_to_prev, sizeof(c.clip_to_prev))) {
        c.clip_ok = true;
        for (float v : c.clip_to_prev) c.clip_ok &= ok(v);
        if (motion && c.clip_ok && flags[0] == 1 && flags[1] == 0 && safe_read(b + 360, c.mv_scale, sizeof(c.mv_scale))) {
            c.motion_ok = true;
            for (float s : c.mv_scale) c.motion_ok &= ok(s) && std::fabs(s) > 1e-8f && std::fabs(s) <= 4.0f;
        }
    }
    if (c.depth_ok) {
        const auto dist = [&](float d) {
            const float w = std::fabs(c.lin_b / (d - c.lin_a));
            return std::isfinite(w) ? w : 3.0e38f;
        };
        c.near_dist = std::min(dist(0.0f), dist(1.0f));
        c.depth_ok = c.near_dist > 0.0f && c.near_dist < 1e6f;
    }
    if (unit(fwd) && unit(right) && unit(up)) {
        // The world's up axis is the one the camera's right vector has (almost) none of.
        const int axis = std::fabs(right[2]) < std::fabs(right[1]) ? 2 : 1;
        g_info.sl_up_axis = axis;
        c.up_axis = axis;
        // Up is the side of that axis the camera's up vector points to (a world may have -y up).
        const float side = up[axis] < 0.0f ? -1.0f : 1.0f;
        c.pitch = std::asin(std::clamp(fwd[axis] * side, -1.0f, 1.0f));
        g_info.sl_pitch = c.pitch;
        c.orientation_ok = true;
        std::memcpy(c.fwd, fwd, sizeof(fwd));
        std::memcpy(c.right, right, sizeof(right));
        std::memcpy(c.up, up, sizeof(up));
    }
    if (ok(pos[0]) && ok(pos[1]) && ok(pos[2]) && std::fabs(pos[0]) < 1e7f && std::fabs(pos[1]) < 1e7f && std::fabs(pos[2]) < 1e7f) {
        c.position_ok = true;
        std::memcpy(c.pos, pos, sizeof(pos));
    }
    camera::on_constants(c);

    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) == 0) {
        logf(Log::info,
             "Streamline camera: %s, vertical FOV %.1f deg, aspect %.3f, depth inverted %d, depth -> distance %s (|%g / (d - %g)|, near %g), "
             "position %s (%g %g %g), forward %s (%.3f %.3f %.3f), viewport %u",
             c.has_index ? "with frame tokens" : "no frame tokens", c.vfov * 57.2958f, c.aspect, c.inverted, c.depth_ok ? "known" : "unknown",
             c.lin_b, c.lin_a, c.near_dist, c.position_ok ? "valid" : "invalid", pos[0], pos[1], pos[2], c.orientation_ok ? "valid" : "invalid",
             fwd[0], fwd[1], fwd[2], vp);
        logf(Log::info,
             "Streamline camera: projection rows [%g %g %g %g] [%g %g %g %g] [%g %g %g %g] [%g %g %g %g], near %g, far %g, %s %c%c", proj[0],
             proj[1], proj[2], proj[3], proj[4], proj[5], proj[6], proj[7], proj[8], proj[9], proj[10], proj[11], proj[12], proj[13], proj[14],
             proj[15], planes[0], planes[1], perspective_ok ? "looking along" : "not a perspective projection",
             perspective_ok ? (persp.w < 0.0f ? '-' : '+') : ' ', perspective_ok ? "xyz"[persp.fwd] : ' ');
    }
}

int hk_set_constants(const void* values, const void* frame, const void* viewport) {
    handle_constants(values, frame, viewport);
    return g_set_constants_orig(values, frame, viewport);
}

void install_sl() {
    HMODULE sl = GetModuleHandleW(L"sl.interposer.dll");
    if (!sl) return;
    bool any = false;
    any |= install(reinterpret_cast<void*>(GetProcAddress(sl, "slSetTag")), reinterpret_cast<void*>(&hk_set_tag), g_set_tag_orig, "slSetTag");
    any |= install(reinterpret_cast<void*>(GetProcAddress(sl, "slSetTagForFrame")), reinterpret_cast<void*>(&hk_set_tag_for_frame),
                   g_set_tag_frame_orig, "slSetTagForFrame");
    any |= install(reinterpret_cast<void*>(GetProcAddress(sl, "slSetConstants")), reinterpret_cast<void*>(&hk_set_constants),
                   g_set_constants_orig, "slSetConstants");
    g_info.sl_hooked = true;  // (tried once; a failure is in the log)
    (void)any;
}

// ----------------------------------------------------------------------------------------------------
// NVIDIA Reflex markers (nvapi64.dll)
// ----------------------------------------------------------------------------------------------------

struct NvMarkerParams {  // NV_LATENCY_MARKER_PARAMS_V1 (nvapi.h)
    uint32_t version;
    uint32_t pad0;
    uint64_t frame_id;
    uint32_t marker_type;
    uint32_t pad1;
    uint64_t rsvd0;
    uint8_t rsvd[56];
};
static_assert(sizeof(NvMarkerParams) == 88, "NV_LATENCY_MARKER_PARAMS layout");
constexpr uint32_t kNvSetLatencyMarkerId = 0xD9984C05u;  // NvAPI_D3D_SetLatencyMarker (nvapi_interface.h)
enum : uint32_t { kSimulationStart = 0, kPresentStart = 4, kInputSample = 6 };

using PfnSetMarker = int (*)(IUnknown*, NvMarkerParams*);
PfnSetMarker g_marker_orig = nullptr;

struct FrameRef {
    std::atomic<uint64_t> frame{0};
    std::atomic<int64_t> x{0}, y{0}, qpc{0};
};
FrameRef g_refs[64];
std::mutex g_present_mutex;
uint64_t g_present_frame = 0;
int64_t g_present_qpc = 0;
std::atomic<bool> g_input_markers{false};  // the game sends SIMULATION_START / INPUT_SAMPLE
thread_local bool t_ignore_markers = false;
thread_local uint64_t t_present_frame = 0;  // the newest PRESENT_START set on this thread
thread_local int64_t t_present_qpc = 0;

bool frame_started(uint64_t frame) { return g_refs[frame % 64].frame.load(std::memory_order_acquire) == frame; }

void on_marker(uint32_t type, uint64_t frame) {
    if (t_ignore_markers) {
        ++g_info.own_thread_markers;
        return;
    }
    ++g_info.marker_calls;
    g_info.marker_qpc = qpc_now();
    if (type == kSimulationStart || type == kInputSample) {
        // (INPUT_SAMPLE comes after SIMULATION_START of the same frame and replaces it)
        g_input_markers = true;
        int64_t x, y;
        g_input.read(x, y);
        FrameRef& r = g_refs[frame % 64];
        r.frame.store(0, std::memory_order_relaxed);
        r.x.store(x, std::memory_order_relaxed);
        r.y.store(y, std::memory_order_relaxed);
        r.qpc.store(qpc_now(), std::memory_order_relaxed);
        r.frame.store(frame, std::memory_order_release);
    } else if (type == kPresentStart) {
        // A present of no frame the game started is another swap chain's.
        if (g_input_markers.load() && !frame_started(frame)) {
            ++g_info.foreign_present_markers;
            return;
        }
        t_present_frame = frame;
        t_present_qpc = qpc_now();
        std::lock_guard<std::mutex> lock(g_present_mutex);
        // A late marker on another worker must not move the shared frame backwards.
        if (ms_since(g_present_qpc) <= 100.0 && int32_t(uint32_t(frame) - uint32_t(g_present_frame)) < 0) return;
        g_present_frame = frame;
        g_present_qpc = t_present_qpc;
    }
}

// An FG worker's thread-local marker can belong to an earlier group of pictures.
uint64_t presented_frame(bool frame_generation) {
    if (!frame_generation && t_present_frame && ms_since(t_present_qpc) <= 100.0 &&
        (!g_input_markers.load() || frame_started(t_present_frame)))
        return t_present_frame;
    std::lock_guard<std::mutex> lock(g_present_mutex);
    return ms_since(g_present_qpc) <= 100.0 ? g_present_frame : 0;
}

bool read_marker(const NvMarkerParams* p, uint32_t& version, uint32_t& type, uint64_t& frame) {
    __try {
        version = p->version;
        type = p->marker_type;
        frame = p->frame_id;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int hk_set_marker(IUnknown* device, NvMarkerParams* params) {
    uint32_t version = 0, type = 0;
    uint64_t frame = 0;
    if (params && read_marker(params, version, type, frame) && (version >> 16) == 1 && (version & 0xFFFF) >= 24) on_marker(type, frame);
    return g_marker_orig(device, params);
}

void install_markers() {
    HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
    if (!nvapi) return;
    auto query = reinterpret_cast<void* (*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
    if (!query) return;
    void* fn = query(kNvSetLatencyMarkerId);
    if (!fn) return;
    g_info.marker_hooked = install(fn, reinterpret_cast<void*>(&hk_set_marker), g_marker_orig, "NvAPI_D3D_SetLatencyMarker");
}

std::wstring g_dlss_folder;

void update_dlss_folder() {
    if (!g_dlss_folder.empty()) return;
    // Some frameworks load DLSS through the driver's NGX core without a separate nvngx_dlss.dll module.
    // Fall back to another loaded DLSS runtime such as the late-warp DLL, whose folder is a useful place too.
    HMODULE m = GetModuleHandleW(L"nvngx_dlss.dll");
    if (!m) m = GetModuleHandleW(L"nvngx_dlssd.dll");
    if (!m) m = GetModuleHandleW(L"nvngx_latewarp.dll");
    if (!m) return;
    // Where the file really is (a mod loader may list it elsewhere, see module_folder), without the last backslash.
    std::wstring folder = module_folder(m);
    if (!folder.empty()) folder.pop_back();
    g_dlss_folder = folder;
}

}  // namespace

bool init() {
    if (g_mh_ready) return true;
    const MH_STATUS s = MH_Initialize();
    g_mh_ready = s == MH_OK || s == MH_ERROR_ALREADY_INITIALIZED;
    if (!g_mh_ready) logf(Log::error, "MinHook: %s", MH_StatusToString(s));
    return g_mh_ready;
}

void shutdown() {
    if (!g_mh_ready) return;
    MH_DisableHook(MH_ALL_HOOKS);
    remove_far_hooks();
    MH_Uninitialize();
    g_mh_ready = false;
}

bool hook_function(void* target, void* detour, void** original, const char* what) {
    return install(target, detour, *original, what);
}

void poll() {
    static int64_t last = 0;
    if (ms_since(last) < 500.0) return;
    last = qpc_now();
    // v0.10.0 Phase 2: Standalone custom HLSL + no_bridge mode installs ZERO NGX/Streamline/NvAPI detours.
    // Legacy NGX/Streamline hooks are only installed on demand if the user switches to legacy Latewarp A/B
    // or disables the Nuclear Option bridge.
    const bool standalone_no = (g_settings.warp_engine == 0) && g_settings.no_bridge_enable;
    if (!standalone_no) {
        if (!g_api_ready) install_ngx();
        if (!g_info.sl_hooked) install_sl();
        if (!g_info.marker_hooked) install_markers();
        update_dlss_folder();
    }
}

const NgxApi* ngx() { return g_api_ready ? &g_api : nullptr; }

std::recursive_mutex& ngx_mutex() { return g_ngx_mutex; }

int NgxApi::create(ID3D12GraphicsCommandList* list, int feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) const {
    std::unique_lock<std::recursive_mutex> guard(g_ngx_mutex, std::defer_lock);
    if (!create_hooked) guard.lock();
    return create_feature(list, feature, params, out);
}

int NgxApi::evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params) const {
    std::unique_lock<std::recursive_mutex> guard(g_ngx_mutex, std::defer_lock);
    if (!evaluate_hooked) guard.lock();
    return evaluate_feature(list, handle, params, nullptr);
}

void set_own_handle(const NVSDK_NGX_Handle* handle) { g_own_handle = handle; }

void ignore_markers_on_this_thread() { t_ignore_markers = true; }

bool frame_ref(uint32_t index, int64_t& acc_x, int64_t& acc_y, int64_t& qpc) {
    for (const FrameRef& r : g_refs) {
        const uint64_t f = r.frame.load(std::memory_order_acquire);
        if (!f || uint32_t(f) != index) continue;
        const int64_t t = r.qpc.load(std::memory_order_relaxed);
        if (ms_since(t) > 500.0) return false;
        acc_x = r.x.load(std::memory_order_relaxed);
        acc_y = r.y.load(std::memory_order_relaxed);
        qpc = t;
        return r.frame.load(std::memory_order_acquire) == f;  // not rewritten meanwhile
    }
    return false;
}

bool present_frame(uint32_t& index, bool frame_generation) {
    const uint64_t f = presented_frame(frame_generation);
    if (!f) return false;
    index = uint32_t(f);
    return true;
}

void on_sl_constants(const void* values, const void* frame, const void* viewport) { handle_constants(values, frame, viewport); }

void on_sl_tags(const void* viewport, const void* tags, uint32_t count, void* cmd) {
    handle_tags(viewport, tags, count, cmd, false, 0, true);
}

bool projection_scales(const float view_to_clip[16], float& sx, float& sy, int* forward_axis) {
    Perspective p;
    if (!perspective(view_to_clip, p)) return false;
    sx = p.sx;
    sy = p.sy;
    if (forward_axis) *forward_axis = p.fwd;
    return true;
}

const wchar_t* dlss_folder() { return g_dlss_folder.c_str(); }

}  // namespace r2w::hooks
