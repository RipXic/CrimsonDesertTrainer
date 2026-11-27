// Crimson Desert Trainer - Copyright (c) 2026 RipXic. Source-available, see LICENSE.
// xinput1_4.dll drop-in loader (2026-11-26). Placed next to the game exe: <game>\bin64\xinput1_4.dll, together with the
// CrimsonTrainer\ folder. CrimsonDesert.exe imports XINPUT1_4.dll and Windows looks in the exe's folder first, so the game
// loads this file by itself at startup - nothing runs outside the game and nothing is injected.
//   1. Every XInput call is passed on, unchanged, to the real System32\xinput1_4.dll - or to xinput1_4_chain.dll when the
//      user kept another mod's xinput1_4.dll under that name - so controllers work as before.
//   2. It loads the user's other mods the way the common ASI loaders do: *.asi in bin64, bin64\scripts and bin64\plugins,
//      and *.dll in bin64\mods (alphabetical order). Crimson Desert is protected by Denuvo, so the game's code is never
//      patched: the mods load from a thread as soon as this file is loaded (before the game opens its window).
//   3. A thread waits until the game has loaded DirectX and then loads the trainer:
//        public build (WB_PUBLIC=1): <bin64>\CrimsonTrainer\native.dll
//        dev build:                  WB_DEV_BIN\CrimsonBridge.dll, through a fresh copy in WB_DEV_BIN\loaded\ so the
//                                    build output stays unlocked (rebuilds + hot reload keep working)
//      If a trainer copy is already active in this game (Local\CrimsonBridgeActive_<pid>), nothing.
// Each start writes CrimsonTrainer\loaded_mods.log (file names only). Uninstall: delete xinput1_4.dll and CrimsonTrainer.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>
#ifndef WB_PUBLIC
#define WB_PUBLIC 1
#endif

static HMODULE g_self = nullptr, g_real = nullptr, g_chain = nullptr;
static std::wstring g_dir;          // this dll's folder (the game's bin64)
static bool g_game = false;         // running inside CrimsonDesert.exe
static const wchar_t* kGameExe = L"CrimsonDesert.exe";
static const wchar_t* kTrainerFolder = L"CrimsonTrainer";
static const wchar_t* kTrainerDll = L"native.dll";

// ------------------------------------------------------------------ log (file names only, no user folders)
static std::wstring log_dir() { return WB_PUBLIC ? g_dir + L"\\" + kTrainerFolder : std::wstring(); }
static void mlog(const std::wstring& line, bool fresh = false) {
    const std::wstring dir = log_dir();
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, (dir + L"\\loaded_mods.log").c_str(), fresh ? L"w, ccs=UTF-8" : L"a, ccs=UTF-8") || !f) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fwprintf(f, L"%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, line.c_str());
    fclose(f);
}

// ------------------------------------------------------------------ xinput1_4_chain.dll
// Another mod's xinput1_4.dll kept as xinput1_4_chain.dll: loaded once (outside DllMain), and XInput calls go through it.
// A renamed copy of this loader is skipped (it would call itself forever); checked without running its DllMain.
static INIT_ONCE g_chain_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK chain_init(PINIT_ONCE, PVOID, PVOID*) {
    if (!g_game || g_dir.empty()) return TRUE;
    const std::wstring p = g_dir + L"\\xinput1_4_chain.dll";
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return TRUE;
    if (HMODULE peek = LoadLibraryExW(p.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES)) {
        const bool ours = GetProcAddress(peek, "CrimsonTrainerProxy") != nullptr;
        FreeLibrary(peek);
        if (ours) { mlog(L"skipped xinput1_4_chain.dll (it is a copy of this loader)"); return TRUE; }
    }
    g_chain = LoadLibraryW(p.c_str());
    if (g_chain) mlog(L"loaded xinput1_4_chain.dll (controller calls go through it)");
    else mlog(L"FAILED xinput1_4_chain.dll (error " + std::to_wstring(GetLastError()) + L")");
    return TRUE;
}
static void init_chain() { InitOnceExecuteOnce(&g_chain_once, chain_init, nullptr, nullptr); }

static FARPROC real_by(const char* nameOrOrdinal) {
    init_chain();
    if (g_chain) if (FARPROC f = GetProcAddress(g_chain, nameOrOrdinal)) return f;
    if (!g_real) {
        wchar_t sys[MAX_PATH]; UINT n = GetSystemDirectoryW(sys, MAX_PATH);
        if (!n || n >= MAX_PATH) return nullptr;
        g_real = LoadLibraryW((std::wstring(sys) + L"\\xinput1_4.dll").c_str());
        if (!g_real) return nullptr;
    }
    return GetProcAddress(g_real, nameOrOrdinal);
}

// x64: every argument is one 8-byte slot, so UINT_PTR works for DWORD / BYTE / BOOL / pointers; only the COUNT matters.
// The XInput functions return DWORD (ERROR_*), except XInputEnable (void). ERROR_DEVICE_NOT_CONNECTED if the real DLL
// can't be reached - the same thing the game sees with no pad plugged in.
typedef UINT_PTR U;
#define NOREAL ((U)1167)   /* ERROR_DEVICE_NOT_CONNECTED */
extern "C" {
U WINAPI p_XInputGetState(U a, U b)                      { auto f = (U(WINAPI*)(U, U))real_by("XInputGetState"); return f ? f(a, b) : NOREAL; }
U WINAPI p_XInputSetState(U a, U b)                      { auto f = (U(WINAPI*)(U, U))real_by("XInputSetState"); return f ? f(a, b) : NOREAL; }
U WINAPI p_XInputGetCapabilities(U a, U b, U c)          { auto f = (U(WINAPI*)(U, U, U))real_by("XInputGetCapabilities"); return f ? f(a, b, c) : NOREAL; }
void WINAPI p_XInputEnable(U a)                          { auto f = (void(WINAPI*)(U))real_by("XInputEnable"); if (f) f(a); }
U WINAPI p_XInputGetBatteryInformation(U a, U b, U c)    { auto f = (U(WINAPI*)(U, U, U))real_by("XInputGetBatteryInformation"); return f ? f(a, b, c) : NOREAL; }
U WINAPI p_XInputGetKeystroke(U a, U b, U c)             { auto f = (U(WINAPI*)(U, U, U))real_by("XInputGetKeystroke"); return f ? f(a, b, c) : NOREAL; }
U WINAPI p_XInputGetAudioDeviceIds(U a, U b, U c, U d, U e) { auto f = (U(WINAPI*)(U, U, U, U, U))real_by("XInputGetAudioDeviceIds"); return f ? f(a, b, c, d, e) : NOREAL; }
// unnamed exports (by ordinal): 100 GetStateEx(2), 101 WaitForGuideButton(3), 102 CancelGuideButtonWait(1),
// 103 PowerOffController(1), 104 GetBaseBusInformation(2), 108 GetCapabilitiesEx(4), 109 (undocumented: 4 slots passed on)
U WINAPI p_Ord100(U a, U b)           { auto f = (U(WINAPI*)(U, U))real_by((LPCSTR)100); return f ? f(a, b) : NOREAL; }
U WINAPI p_Ord101(U a, U b, U c)      { auto f = (U(WINAPI*)(U, U, U))real_by((LPCSTR)101); return f ? f(a, b, c) : NOREAL; }
U WINAPI p_Ord102(U a)                { auto f = (U(WINAPI*)(U))real_by((LPCSTR)102); return f ? f(a) : NOREAL; }
U WINAPI p_Ord103(U a)                { auto f = (U(WINAPI*)(U))real_by((LPCSTR)103); return f ? f(a) : NOREAL; }
U WINAPI p_Ord104(U a, U b)           { auto f = (U(WINAPI*)(U, U))real_by((LPCSTR)104); return f ? f(a, b) : NOREAL; }
U WINAPI p_Ord108(U a, U b, U c, U d) { auto f = (U(WINAPI*)(U, U, U, U))real_by((LPCSTR)108); return f ? f(a, b, c, d) : NOREAL; }
U WINAPI p_Ord109(U a, U b, U c, U d) { auto f = (U(WINAPI*)(U, U, U, U))real_by((LPCSTR)109); return f ? f(a, b, c, d) : NOREAL; }
// Marks this file as the Crimson Desert Trainer loader (so a renamed copy is never chained to itself).
int WINAPI p_CrimsonTrainerProxy() { return 1; }
}

// ------------------------------------------------------------------ the user's other mods
static void load_folder(const std::wstring& sub, const wchar_t* pattern) {
    const std::wstring dir = sub.empty() ? g_dir : g_dir + L"\\" + sub;
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW fd; HANDLE fh = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (fh == INVALID_HANDLE_VALUE) return;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) names.push_back(fd.cFileName); } while (FindNextFileW(fh, &fd));
    FindClose(fh);
    std::sort(names.begin(), names.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    for (const auto& n : names) {
        const std::wstring shown = sub.empty() ? n : sub + L"\\" + n;
        if (LoadLibraryW((dir + L"\\" + n).c_str())) mlog(L"loaded " + shown);
        else mlog(L"FAILED " + shown + L" (error " + std::to_wstring(GetLastError()) + L")");
    }
}
static DWORD WINAPI load_mods(LPVOID) {
    mlog(L"Crimson Desert Trainer loader - loading other mods");
    init_chain();
    load_folder(L"", L"*.asi");
    load_folder(L"scripts", L"*.asi");
    load_folder(L"plugins", L"*.asi");
    load_folder(L"mods", L"*.dll");
    mlog(L"done");
    return 0;
}

// ------------------------------------------------------------------ the trainer
static bool trainer_active() {   // same marker the trainer claims in its DllMain (core.cpp)
    wchar_t nm[64]; swprintf_s(nm, L"Local\\CrimsonBridgeActive_%lu", GetCurrentProcessId());
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, nm);
    if (h) { CloseHandle(h); return true; }
    return false;
}


// Runs after the loader lock is released (a thread created in DllMain only starts then), so LoadLibrary is safe here.
static DWORD WINAPI load_trainer(LPVOID) {
    // start once the game has loaded DirectX, so the overlay hook sees the swapchain being created
    for (int i = 0; i < 120 * 20 && !GetModuleHandleW(L"dxgi.dll") && !GetModuleHandleW(L"d3d12.dll"); ++i) Sleep(50);
    Sleep(150);
    if (trainer_active()) return 0;
    std::wstring dll;
    dll = g_dir + L"\\" + kTrainerFolder + L"\\" + kTrainerDll;
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) { mlog(L"trainer not found: CrimsonTrainer\\native.dll is missing"); return 0; }
    if (!LoadLibraryW(dll.c_str())) mlog(L"FAILED to load the trainer (error " + std::to_wstring(GetLastError()) + L")");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        static wchar_t p[32768];
        if (GetModuleFileNameW(nullptr, p, 32768)) {   // only inside the game (crash reporters / tools just get the pass-through)
            std::wstring exe = p; exe = exe.substr(exe.find_last_of(L"\\/") + 1);
            g_game = _wcsicmp(exe.c_str(), kGameExe) == 0;
        }
        if (GetModuleFileNameW(h, p, 32768)) { g_dir = p; g_dir = g_dir.substr(0, g_dir.find_last_of(L"\\/")); }
        if (!g_game) return TRUE;
        mlog(L"Crimson Desert Trainer loader started", true);
        HANDLE m = CreateThread(nullptr, 0, load_mods, nullptr, 0, nullptr);
        if (m) CloseHandle(m);
        HANDLE t = CreateThread(nullptr, 0, load_trainer, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
