#include "steam_redirect.h"

#include <windows.h>
#include <MinHook.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <set>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "log.h"

namespace {

using SteamAPICall_t = uint64_t;
using UGCFileWriteStreamHandle_t = uint64_t;

// ISteamRemoteStorage (STEAMREMOTESTORAGE_INTERFACE_VERSION016) vtable slots.
enum {
    kFileWrite = 0,
    kFileRead = 1,
    kFileWriteAsync = 2,
    kFileReadAsync = 3,
    kFileWriteStreamOpen = 9,
    kFileWriteStreamWriteChunk = 10,
    kFileWriteStreamClose = 11,
    kFileWriteStreamCancel = 12,
};

using FileWriteFn = bool (*)(void*, const char*, const void*, int32_t);
using FileReadFn = int32_t (*)(void*, const char*, void*, int32_t);
using FileWriteAsyncFn = SteamAPICall_t (*)(void*, const char*, const void*, uint32_t);
using FileReadAsyncFn = SteamAPICall_t (*)(void*, const char*, uint32_t, uint32_t);
using StreamOpenFn = UGCFileWriteStreamHandle_t (*)(void*, const char*);
using StreamChunkFn = bool (*)(void*, UGCFileWriteStreamHandle_t, const void*, int32_t);
using StreamCloseFn = bool (*)(void*, UGCFileWriteStreamHandle_t);

FileWriteFn g_origWrite = nullptr;
FileReadFn g_origRead = nullptr;
FileWriteAsyncFn g_origWriteAsync = nullptr;
FileReadAsyncFn g_origReadAsync = nullptr;
StreamOpenFn g_origStreamOpen = nullptr;
StreamChunkFn g_origStreamChunk = nullptr;
StreamCloseFn g_origStreamClose = nullptr;
StreamCloseFn g_origStreamCancel = nullptr;

std::atomic<bool> g_active{false}, g_installed{false};
void* g_rs = nullptr;  // ISteamRemoteStorage
std::wstring g_practiceFile;
std::mutex g_mu;
std::set<UGCFileWriteStreamHandle_t> g_redirectedStreams;
std::vector<uint8_t> g_streamData;
int g_logged = 0;

bool IsSave(const char* name) { return name && _stricmp(name, "dmc1.sav") == 0; }

void Note(const char* what, const char* name, long long size) {
    if (g_logged++ < 200) dlog::Write("[Steam] %s %s (%lld bytes)%s", what, name ? name : "?", size,
                                      g_active ? " -> practice file" : "");
}

bool WritePractice(const void* data, size_t size) {
    const std::wstring tmp = g_practiceFile + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(data, 1, size, f) == size;
    if (fclose(f) != 0 || !ok) return false;
    return MoveFileExW(tmp.c_str(), g_practiceFile.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

// Steam's current copy of the real save (to answer an async write without changing it).
std::vector<uint8_t> RealSave(void* self) {
    std::vector<uint8_t> buf(1 << 20);
    const int32_t n = g_origRead ? g_origRead(self, "dmc1.sav", buf.data(), (int32_t)buf.size()) : 0;
    buf.resize(n > 0 ? n : 0);
    return buf;
}

bool HookedWrite(void* self, const char* name, const void* data, int32_t size) {
    if (IsSave(name)) Note("FileWrite", name, size);
    if (g_active && IsSave(name)) return WritePractice(data, (size_t)size);
    return g_origWrite(self, name, data, size);
}

// Load Game reads the file again each time: while redirected it gets the practice file.
int32_t ReadPractice(void* data, int32_t size) {
    FILE* f = _wfopen(g_practiceFile.c_str(), L"rb");
    if (!f) return 0;
    const size_t n = fread(data, 1, (size_t)size, f);
    fclose(f);
    return (int32_t)n;
}

int32_t HookedRead(void* self, const char* name, void* data, int32_t size) {
    if (g_active && IsSave(name)) {
        const int32_t n = ReadPractice(data, size);
        Note("FileRead", name, n);
        if (n > 0) return n;
        dlog::Write("[Steam] practice file unreadable: the game reads your real save instead");
    }
    const int32_t n = g_origRead(self, name, data, size);
    if (IsSave(name) && !g_active) Note("FileRead", name, n);
    return n;
}

SteamAPICall_t HookedWriteAsync(void* self, const char* name, const void* data, uint32_t size) {
    if (IsSave(name)) Note("FileWriteAsync", name, size);
    if (g_active && IsSave(name)) {
        WritePractice(data, size);
        // The game waits for Steam's "write done" callback: write the real save back unchanged.
        const std::vector<uint8_t> real = RealSave(self);
        if (!real.empty()) return g_origWriteAsync(self, name, real.data(), (uint32_t)real.size());
        dlog::Write("[Steam] couldn't read the real save to answer an async write; skipped it");
        return 0;
    }
    return g_origWriteAsync(self, name, data, size);
}

SteamAPICall_t HookedReadAsync(void* self, const char* name, uint32_t offset, uint32_t size) {
    if (IsSave(name)) Note("FileReadAsync", name, size);
    return g_origReadAsync(self, name, offset, size);
}

UGCFileWriteStreamHandle_t HookedStreamOpen(void* self, const char* name) {
    const UGCFileWriteStreamHandle_t h = g_origStreamOpen(self, name);
    if (IsSave(name)) {
        Note("FileWriteStreamOpen", name, 0);
        if (g_active) {
            std::lock_guard<std::mutex> lock(g_mu);
            g_redirectedStreams.insert(h);
            g_streamData.clear();
        }
    }
    return h;
}

bool Redirected(UGCFileWriteStreamHandle_t h) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_redirectedStreams.count(h) != 0;
}

bool HookedStreamChunk(void* self, UGCFileWriteStreamHandle_t h, const void* data, int32_t size) {
    if (Redirected(h)) {
        std::lock_guard<std::mutex> lock(g_mu);
        const uint8_t* p = static_cast<const uint8_t*>(data);
        g_streamData.insert(g_streamData.end(), p, p + size);
        return true;
    }
    return g_origStreamChunk(self, h, data, size);
}

bool HookedStreamClose(void* self, UGCFileWriteStreamHandle_t h) {
    if (Redirected(h)) {
        std::vector<uint8_t> data;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            data.swap(g_streamData);
            g_redirectedStreams.erase(h);
        }
        Note("FileWriteStreamClose", "dmc1.sav", (long long)data.size());
        WritePractice(data.data(), data.size());
        g_origStreamCancel(self, h);  // nothing reaches the real save
        return true;
    }
    return g_origStreamClose(self, h);
}

// Finding ISteamRemoteStorage. Different builds of the game ship different steam_api64.dll
// versions, which offer different ways in, and the game asks for a particular interface version.
// The version the game uses is read from its own files, then every known route is tried:
//   1. flat API getter        SteamAPI_SteamRemoteStorage_v0NN        (newer SDKs)
//   2. old exported accessor  SteamRemoteStorage()                     (old SDKs)
//   3. SteamInternal_FindOrCreateUserInterface(user, version)          (2018+ SDKs)
//   4. ISteamClient::GetISteamRemoteStorage(user, pipe, version)       (any SDK)
// Only versions 013-016 are accepted: the functions hooked below sit in the same vtable slots in
// all of them (012 and older lay them out differently).
std::string g_rsVersion;        // e.g. "STEAMREMOTESTORAGE_INTERFACE_VERSION014"
std::string g_rsRoute;          // which route found it (for the log)

// Looks for prefix + 3 digits in a module's data sections. Only memory that is committed and
// readable right now is scanned: on the first launch the game is still unpacking its Steam DRM
// and parts of the exe aren't readable yet (reading them crashed the game).
bool Readable(const MEMORY_BASIC_INFORMATION& mbi) {
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                           PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

bool ScanRange(const uint8_t* p, size_t len, const char* prefix, std::string& out) {
    const size_t n = strlen(prefix);
    for (size_t j = 0; j + n + 3 <= len; ++j) {
        if (p[j] != (uint8_t)prefix[0] || memcmp(p + j, prefix, n) != 0) continue;
        const char* d = reinterpret_cast<const char*>(p + j + n);
        if (isdigit((unsigned char)d[0]) && isdigit((unsigned char)d[1]) && isdigit((unsigned char)d[2])) {
            out.assign(reinterpret_cast<const char*>(p + j), n + 3);
            return true;
        }
    }
    return false;
}

bool FindString(HMODULE mod, const char* prefix, std::string& out) {
    if (!mod) return false;
    const auto base = reinterpret_cast<const uint8_t*>(mod);
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base, &mbi, sizeof(mbi)) || !Readable(mbi)) return false;  // headers not readable
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_READ) || (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const uint8_t* p = base + sec->VirtualAddress;
        const uint8_t* end = p + sec->Misc.VirtualSize;
        // Region by region; a string that straddles two regions is missed, which is fine (it'd
        // be found in steam_api64.dll, or the default is used).
        while (p < end && VirtualQuery(p, &mbi, sizeof(mbi))) {
            const uint8_t* regionEnd = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
            if (regionEnd > end) regionEnd = end;
            if (regionEnd <= p) break;
            // Copied out with ReadProcessMemory, which fails instead of crashing if the DRM changes
            // a page's protection while we read. Chunks overlap by the string length.
            if (Readable(mbi)) {
                const size_t n = strlen(prefix) + 3;
                std::vector<uint8_t> buf(0x10000 + n);
                for (const uint8_t* q = p; q < regionEnd; q += 0x10000) {
                    const size_t want = std::min<size_t>(buf.size(), regionEnd - q);
                    SIZE_T got = 0;
                    if (!ReadProcessMemory(GetCurrentProcess(), q, buf.data(), want, &got) || got == 0) break;
                    if (ScanRange(buf.data(), got, prefix, out)) return true;
                }
            }
            p = regionEnd;
        }
    }
    return false;
}

std::string DetectVersion(HMODULE api) {
    std::string v;
    const char* prefix = "STEAMREMOTESTORAGE_INTERFACE_VERSION";
    if (FindString(GetModuleHandleW(nullptr), prefix, v)) return v;  // what the game itself asks for
    if (FindString(api, prefix, v)) return v;
    return std::string(prefix) + "016";
}

bool VersionOk(const std::string& v) {
    const int n = atoi(v.c_str() + v.size() - 3);
    return n >= 13 && n <= 16;
}

void* RemoteStorage(bool logDetails) {
    HMODULE api = GetModuleHandleW(L"steam_api64.dll");
    if (!api) {
        if (logDetails) dlog::Write("[Steam] steam_api64.dll isn't loaded (yet)");
        return nullptr;
    }
    if (g_rsVersion.empty()) {
        g_rsVersion = DetectVersion(api);
        dlog::Write("[Steam] the game uses %s%s", g_rsVersion.c_str(),
                    VersionOk(g_rsVersion) ? "" : " (not supported: the save hooks need versions 013-016)");
    }
    if (!VersionOk(g_rsVersion)) return nullptr;
    const char* ver = g_rsVersion.c_str();
    const std::string num = g_rsVersion.substr(g_rsVersion.size() - 3);

    using Getter = void* (*)();
    using GetHandle = int32_t (*)();
    using Find = void* (*)(int32_t, const char*);
    using CreateIf = void* (*)(const char*);
    auto flat = reinterpret_cast<Getter>(GetProcAddress(api, ("SteamAPI_SteamRemoteStorage_v" + num).c_str()));
    auto old = reinterpret_cast<Getter>(GetProcAddress(api, "SteamRemoteStorage"));
    auto user = reinterpret_cast<GetHandle>(GetProcAddress(api, "SteamAPI_GetHSteamUser"));
    auto pipe = reinterpret_cast<GetHandle>(GetProcAddress(api, "SteamAPI_GetHSteamPipe"));
    auto find = reinterpret_cast<Find>(GetProcAddress(api, "SteamInternal_FindOrCreateUserInterface"));
    auto client = reinterpret_cast<Getter>(GetProcAddress(api, "SteamClient"));
    auto create = reinterpret_cast<CreateIf>(GetProcAddress(api, "SteamInternal_CreateInterface"));
    const int32_t hUser = user ? user() : 0, hPipe = pipe ? pipe() : 0;
    if (logDetails)
        dlog::Write("[Steam] steam_api64.dll has: flat getter %s, SteamRemoteStorage %s, FindOrCreateUserInterface %s, "
                    "SteamClient %s, CreateInterface %s; Steam user %d, pipe %d",
                    flat ? "yes" : "no", old ? "yes" : "no", find ? "yes" : "no", client ? "yes" : "no",
                    create ? "yes" : "no", hUser, hPipe);

    if (flat) if (void* p = flat()) { g_rsRoute = "flat API getter"; return p; }
    if (old) if (void* p = old()) { g_rsRoute = "SteamRemoteStorage()"; return p; }
    if (!hUser || !hPipe) return nullptr;  // Steam isn't initialised in the game yet
    if (find) if (void* p = find(hUser, ver)) { g_rsRoute = "FindOrCreateUserInterface"; return p; }

    // ISteamClient: GetISteamRemoteStorage is slot 17 in ISteamClient 012-020.
    void* sc = client ? client() : nullptr;
    if (!sc && create) {
        char name[32];
        for (int v = 20; v >= 12 && !sc; --v) {
            snprintf(name, sizeof(name), "SteamClient%03d", v);
            sc = create(name);
        }
    }
    if (!sc) {
        if (HMODULE cl = GetModuleHandleW(L"steamclient64.dll")) {
            using ClientCreate = void* (*)(const char*, int*);
            if (auto ci = reinterpret_cast<ClientCreate>(GetProcAddress(cl, "CreateInterface"))) {
                char name[32];
                for (int v = 20; v >= 12 && !sc; --v) {
                    snprintf(name, sizeof(name), "SteamClient%03d", v);
                    sc = ci(name, nullptr);
                }
            }
        }
    }
    if (sc) {
        using GetRS = void* (*)(void*, int32_t, int32_t, const char*);
        auto get = reinterpret_cast<GetRS>((*reinterpret_cast<void***>(sc))[17]);
        if (void* p = get(sc, hUser, hPipe, ver)) { g_rsRoute = "ISteamClient"; return p; }
    }
    return nullptr;
}

bool Hook(void** vt, int slot, void* detour, void** orig) {
    return MH_CreateHook(vt[slot], detour, orig) == MH_OK && MH_EnableHook(vt[slot]) == MH_OK;
}

DWORD WINAPI InstallThread(LPVOID) {
    void* rs = nullptr;
    // Up to 2 minutes (Steam can be slow to come up). Details in the log on the first try and
    // every 10 seconds, so a failure says what was missing.
    for (int i = 0; i < 1200 && !(rs = RemoteStorage(i % 100 == 0)); ++i) Sleep(100);
    if (!rs) {
        RemoteStorage(true);
        dlog::Write("[Steam] remote storage not found: the practice save can't be kept apart (the mod stays off)");
        return 0;
    }
    void** vt = *reinterpret_cast<void***>(rs);
    const bool ok = Hook(vt, kFileWrite, (void*)&HookedWrite, (void**)&g_origWrite) &&
                    Hook(vt, kFileRead, (void*)&HookedRead, (void**)&g_origRead) &&
                    Hook(vt, kFileWriteAsync, (void*)&HookedWriteAsync, (void**)&g_origWriteAsync) &&
                    Hook(vt, kFileReadAsync, (void*)&HookedReadAsync, (void**)&g_origReadAsync) &&
                    Hook(vt, kFileWriteStreamOpen, (void*)&HookedStreamOpen, (void**)&g_origStreamOpen) &&
                    Hook(vt, kFileWriteStreamWriteChunk, (void*)&HookedStreamChunk, (void**)&g_origStreamChunk) &&
                    Hook(vt, kFileWriteStreamClose, (void*)&HookedStreamClose, (void**)&g_origStreamClose);
    g_origStreamCancel = reinterpret_cast<StreamCloseFn>(vt[kFileWriteStreamCancel]);
    g_installed = ok;
    g_rs = rs;
    dlog::Write("[Steam] save redirect %s (remote storage at %p, %s, via %s)", ok ? "ready" : "FAILED", rs,
                g_rsVersion.c_str(), g_rsRoute.c_str());
    return 0;
}

}  // namespace

void steam_redirect::Install(const std::wstring& practiceFile) {
    g_practiceFile = practiceFile;
    MH_Initialize();  // here, not in the thread: the D3D hooks are installed right after this
    HANDLE t = CreateThread(nullptr, 0, &InstallThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void steam_redirect::SetActive(bool on) {
    g_active = on;
    dlog::Write("[Steam] dmc1.sav writes go to %s", on ? "the practice file" : "your real save");
}
bool steam_redirect::Active() { return g_active; }

bool steam_redirect::ReadRealSave(std::vector<uint8_t>& out) {
    if (!g_installed || !g_rs) return false;
    out = RealSave(g_rs);
    return !out.empty();
}

bool steam_redirect::WriteRealSave(const std::vector<uint8_t>& data) {
    if (!g_installed || !g_rs || data.empty()) return false;
    const bool ok = g_origWrite(g_rs, "dmc1.sav", data.data(), (int32_t)data.size());
    dlog::Write("[Steam] export: real dmc1.sav written (%zu bytes): %s", data.size(), ok ? "ok" : "FAILED");
    return ok;
}
bool steam_redirect::Installed() { return g_installed; }
