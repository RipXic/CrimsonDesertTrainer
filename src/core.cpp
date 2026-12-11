// Crimson Bridge - core: config, log, memory tools, address expressions,
// main-thread runner, crash diagnostics, guarded calls, DLL entry.
// Derived from the RipXic trainer core.
#define _CRT_RAND_S
#include "common.h"
#include "skin.h"
#include <tlhelp32.h>
#include <psapi.h>
#include <cstdarg>
#include <deque>
#include <fstream>
#include <share.h>
#include <algorithm>
#include "MinHook.h"
#include "host_api.h"
#include "trinity/game/player.h"
#include <dbghelp.h>
#include <filesystem>
#pragma comment(lib, "dbghelp.lib")
#include <thread>
#include <csignal>
#include <exception>

namespace wb {

Config g_cfg;
std::atomic<bool> g_retired{false};
std::atomic<bool> g_features_off{false};
std::atomic<bool> g_reload_failed{false};
static std::atomic<int> g_drain_active{0};
static HANDLE g_active_marker = nullptr;
static HMODULE g_self = nullptr;

// ------------------------------------------------------------------ util
std::string hexstr(uint64_t v) { char b[32]; sprintf_s(b, "0x%llX", (unsigned long long)v); return b; }

std::string to_hex(const uint8_t* p, size_t n) {
    std::string s; char b[4];
    for (size_t i = 0; i < n; ++i) { sprintf_s(b, "%02X", p[i]); if (i) s += ' '; s += b; }
    return s;
}

// "48 89 05 ?? ?? ?? ??" (single ? also accepted)
bool parse_pattern(const std::string& s, std::vector<int>& pat) {
    size_t i = 0;
    while (i < s.size()) {
        if (isspace((unsigned char)s[i])) { ++i; continue; }
        if (s[i] == '?') { pat.push_back(-1); while (i < s.size() && s[i] == '?') ++i; continue; }
        if (i + 1 >= s.size() || !isxdigit((unsigned char)s[i]) || !isxdigit((unsigned char)s[i + 1])) return false;
        pat.push_back((int)strtoul(s.substr(i, 2).c_str(), nullptr, 16)); i += 2;
    }
    return !pat.empty();
}

// ------------------------------------------------------------------ log
static std::mutex g_log_mtx;
static std::deque<std::string> g_log_ring;
static FILE* g_log_file = nullptr;

void log(const char* fmt, ...) {
    char msg[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    SYSTEMTIME t; GetLocalTime(&t);
    char line[2200];
    sprintf_s(line, "[%02d:%02d:%02d.%03d] %s", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, msg);
    std::lock_guard<std::mutex> lk(g_log_mtx);
    g_log_ring.push_back(line);
    while (g_log_ring.size() > 800) g_log_ring.pop_front();
    if (g_log_file) { fprintf(g_log_file, "%s\n", line); fflush(g_log_file); }
}

HMODULE self_module() { return g_self; }
void release_active_marker() { if (g_active_marker) { CloseHandle(g_active_marker); g_active_marker = nullptr; } }
void log_close() { std::lock_guard<std::mutex> lk(g_log_mtx); if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; } }

std::vector<std::string> log_tail(size_t n) {
    std::lock_guard<std::mutex> lk(g_log_mtx);
    size_t start = g_log_ring.size() > n ? g_log_ring.size() - n : 0;
    return std::vector<std::string>(g_log_ring.begin() + start, g_log_ring.end());
}

// ------------------------------------------------------------------ config
extern std::atomic<int> g_blockVk, g_counterVk;   // engine.cpp: keys auto parry / auto counter press
void load_config() {
    std::ifstream f(g_cfg.root + "\\config.json");
    if (!f) { save_config(); return; }
    try {
        json j = json::parse(f);
        g_cfg.port = j.value("port", g_cfg.port);
        g_cfg.toggle_key = j.value("toggle_key", g_cfg.toggle_key);
        g_cfg.pad_combo = j.value("pad_combo", g_cfg.pad_combo); if (g_cfg.pad_combo < 0 || g_cfg.pad_combo > 3) g_cfg.pad_combo = 0;
        g_cfg.block_vk = j.value("block_vk", g_cfg.block_vk); if (g_cfg.block_vk < 1 || g_cfg.block_vk > 254) g_cfg.block_vk = VK_RBUTTON;
        g_cfg.attack_vk = j.value("attack_vk", g_cfg.attack_vk); if (g_cfg.attack_vk < 1 || g_cfg.attack_vk > 254) g_cfg.attack_vk = VK_LBUTTON;
        g_blockVk = g_cfg.block_vk; g_counterVk = g_cfg.attack_vk;
        g_cfg.allow_raw = j.value("allow_raw", g_cfg.allow_raw);
        g_cfg.lock_input = j.value("lock_input", g_cfg.lock_input);
        g_cfg.backup_minutes = j.value("backup_minutes", g_cfg.backup_minutes);
        g_cfg.tx_cooldown_ms = j.value("tx_cooldown_ms", g_cfg.tx_cooldown_ms);
        g_cfg.language = j.value("language", g_cfg.language);
    } catch (std::exception& e) {
        log("config.json is not valid JSON (%s) - using defaults. Fix the file and use BRIDGE.RELOAD_CONFIG.", e.what());
    }
}

void save_config() {
    json j = { {"port", g_cfg.port}, {"toggle_key", g_cfg.toggle_key}, {"pad_combo", g_cfg.pad_combo}, {"block_vk", g_cfg.block_vk}, {"attack_vk", g_cfg.attack_vk}, {"allow_raw", g_cfg.allow_raw},
               {"lock_input", g_cfg.lock_input}, {"backup_minutes", g_cfg.backup_minutes}, {"tx_cooldown_ms", g_cfg.tx_cooldown_ms}, {"language", g_cfg.language} };
    std::ofstream f(g_cfg.root + "\\config.json");
    f << j.dump(2);
}

// ------------------------------------------------------------------ modules / memory
static std::mutex g_mod_mtx;
static std::vector<ModuleInfo> g_mods;

std::vector<ModuleInfo> list_modules(bool refresh) {
    std::lock_guard<std::mutex> lk(g_mod_mtx);
    if (refresh || g_mods.empty()) {
        g_mods.clear();
        HMODULE mods[2048]; DWORD needed = 0;
        if (EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &needed)) {
            for (DWORD i = 0; i < needed / sizeof(HMODULE) && i < 2048; ++i) {
                MODULEINFO mi{}; char name[MAX_PATH]{};
                GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi);
                GetModuleBaseNameA(GetCurrentProcess(), mods[i], name, MAX_PATH);
                g_mods.push_back({ name, (uintptr_t)mi.lpBaseOfDll, (size_t)mi.SizeOfImage });
            }
        }
    }
    return g_mods;
}

std::string module_name_of(uintptr_t a) {
    for (auto& m : list_modules()) if (a >= m.base && a < m.base + m.size) return m.name;
    return "";
}

uintptr_t module_base(const std::string& name, size_t* size) {
    for (int pass = 0; pass < 2; ++pass)
        for (auto& m : list_modules(pass == 1))
            if (_stricmp(m.name.c_str(), name.c_str()) == 0) { if (size) *size = m.size; return m.base; }
    return 0;
}

uintptr_t game_base(size_t* size) {
    static uintptr_t b = 0; static size_t s = 0;
    if (!b) b = module_base(kGameExe, &s);
    if (size) *size = s;
    return b;
}

bool safe_read(uintptr_t addr, void* out, size_t n) {
    if (addr < 0x10000) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, out, n, &got) && got == n;
}

bool safe_write(uintptr_t addr, const void* in, size_t n) {
    if (addr < 0x10000) return false;
    DWORD old = 0;
    if (!VirtualProtect((LPVOID)addr, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    SIZE_T put = 0;
    BOOL okw = WriteProcessMemory(GetCurrentProcess(), (LPVOID)addr, in, n, &put);
    DWORD tmp; VirtualProtect((LPVOID)addr, n, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), (LPCVOID)addr, n);
    return okw && put == n;
}

std::vector<Region> readable_regions(uintptr_t base, size_t size) {
    std::vector<Region> out;
    uintptr_t a = base, end = base + size;
    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi)) break;
        uintptr_t rs = (uintptr_t)mbi.BaseAddress, re = std::min<uintptr_t>(rs + mbi.RegionSize, end);
        DWORD p = mbi.Protect & 0xFF;
        bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD) && p != PAGE_NOACCESS;
        bool exec = p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY || p == PAGE_EXECUTE;
        if (readable) out.push_back({ std::max(rs, a), (size_t)(re - std::max(rs, a)), exec });
        a = re;
    }
    return out;
}

// ------------------------------------------------------------------ address expressions
namespace {
struct Parser {
    const std::string& s; size_t i = 0; std::string err;
    explicit Parser(const std::string& src) : s(src) {}
    void ws() { while (i < s.size() && isspace((unsigned char)s[i])) ++i; }
    bool term(uintptr_t& v) {
        ws();
        if (i >= s.size()) { err = "unexpected end of expression"; return false; }
        if (s[i] == '[') {
            ++i; uintptr_t inner;
            if (!expr(inner)) return false;
            ws(); if (i >= s.size() || s[i] != ']') { err = "missing ']'"; return false; }
            ++i;
            if (!read_as(inner, v)) { err = "cannot read pointer at " + hexstr(inner); return false; }
            return true;
        }
        if (isdigit((unsigned char)s[i])) {
            size_t st = i; int base = 10;
            if (s.compare(i, 2, "0x") == 0 || s.compare(i, 2, "0X") == 0) { base = 16; i += 2; st = i; }
            while (i < s.size() && isxdigit((unsigned char)s[i])) ++i;
            v = (uintptr_t)strtoull(s.substr(st, i - st).c_str(), nullptr, base);
            return true;
        }
        size_t st = i;
        while (i < s.size() && (isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '.' || s[i] == ':' || s[i] == '-')) {
            if (s[i] == '-' && i > st) break;
            ++i;
        }
        std::string sym = s.substr(st, i - st);
        if (sym.empty()) { err = std::string("unexpected character '") + s[i] + "'"; return false; }
        if (_stricmp(sym.c_str(), "game") == 0) { v = game_base(); if (!v) { err = "game module not found"; return false; } return true; }
        if (_strnicmp(sym.c_str(), "sig:", 4) == 0) {
            v = sig_addr(sym.substr(4));
            if (!v) { err = "signature '" + sym.substr(4) + "' is not resolved on this game build (SIG.LIST)"; return false; }
            return true;
        }
        v = module_base(sym);
        if (!v) { err = "unknown symbol or module '" + sym + "'"; return false; }
        return true;
    }
    bool expr(uintptr_t& v) {
        if (!term(v)) return false;
        for (;;) {
            ws();
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
                char op = s[i++]; uintptr_t r;
                if (!term(r)) return false;
                v = op == '+' ? v + r : v - r;
            } else return true;
        }
    }
};
}

bool eval_addr(const std::string& e, uintptr_t& out, std::string* err) {
    Parser p(e);
    bool okp = p.expr(out);
    if (okp) { p.ws(); if (p.i != e.size()) { p.err = "unexpected text at position " + std::to_string(p.i); okp = false; } }
    if (!okp && err) *err = "address '" + e + "': " + p.err;
    return okp;
}

// ------------------------------------------------------------------ main thread runner
static DWORD g_main_tid = 0;
static std::atomic<uint64_t> g_ticks{0};
static std::mutex g_q_mtx;
static std::vector<std::function<void()>> g_queue;
static std::vector<std::function<void()>> g_tick_fns;
static ULONGLONG g_last_tick_ms = 0;
static thread_local bool t_in_drain = false;

DWORD main_thread_id() { return g_main_tid; }
uint64_t main_ticks() { return g_ticks.load(); }

void add_main_tick(std::function<void()> fn) { std::lock_guard<std::mutex> lk(g_q_mtx); g_tick_fns.push_back(std::move(fn)); }

static void drain_main() {
    if (g_retired || g_features_off) return;
    if (t_in_drain || GetCurrentThreadId() != g_main_tid) return;
    t_in_drain = true;
    ++g_drain_active;
    std::vector<std::function<void()>> work, ticks;
    {
        std::lock_guard<std::mutex> lk(g_q_mtx);
        work.swap(g_queue);
        ULONGLONG now = GetTickCount64();
        if (now - g_last_tick_ms >= 15) { g_last_tick_ms = now; ticks = g_tick_fns; }
    }
    for (auto& w : work) { try { w(); } catch (std::exception& e) { log("main-thread task threw: %s", e.what()); } catch (...) { log("main-thread task threw (unknown)"); } }
    if (!ticks.empty()) { ++g_ticks; for (auto& t : ticks) { if (g_features_off) break; try { t(); } catch (std::exception& e) { log("tick threw: %s", e.what()); } catch (...) { log("tick threw (unknown)"); } } }
    --g_drain_active;
    t_in_drain = false;
}

using PeekMessage_t = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
static PeekMessage_t o_PeekMessageW = nullptr, o_PeekMessageA = nullptr;
static BOOL WINAPI hk_PeekMessageW(LPMSG m, HWND h, UINT a, UINT b, UINT r) { drain_main(); return o_PeekMessageW(m, h, a, b, r); }
static BOOL WINAPI hk_PeekMessageA(LPMSG m, HWND h, UINT a, UINT b, UINT r) { drain_main(); return o_PeekMessageA(m, h, a, b, r); }

struct FindWnd { DWORD pid; HWND best; LONG area; };
static BOOL CALLBACK enum_cb(HWND h, LPARAM lp) {
    auto* f = (FindWnd*)lp; DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != f->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    RECT rc; GetWindowRect(h, &rc);
    LONG area = (rc.right - rc.left) * (rc.bottom - rc.top);
    if (area > f->area) { f->area = area; f->best = h; }
    return TRUE;
}
HWND find_game_window() { FindWnd f{ GetCurrentProcessId(), nullptr, 0 }; EnumWindows(enum_cb, (LPARAM)&f); return f.best; }

bool install_main_thread_hook() {
    HWND w = nullptr;
    for (int i = 0; i < 1800 && !w; ++i) { w = find_game_window(); if (!w) Sleep(100); }
    if (!w) { log("Main thread: game window not found after 180 s - main-thread commands disabled."); return false; }
    g_main_tid = GetWindowThreadProcessId(w, nullptr);
    HMODULE u32 = GetModuleHandleA("user32.dll");
    void* pw = GetProcAddress(u32, "PeekMessageW");
    void* pa = GetProcAddress(u32, "PeekMessageA");
    bool okh = MH_CreateHook(pw, &hk_PeekMessageW, (void**)&o_PeekMessageW) == MH_OK &&
               MH_CreateHook(pa, &hk_PeekMessageA, (void**)&o_PeekMessageA) == MH_OK &&
               MH_EnableHook(pw) == MH_OK && MH_EnableHook(pa) == MH_OK;
    log("Main thread hook %s (thread %lu)", okh ? "installed" : "FAILED", g_main_tid);
    // The splash screen owns the first window; the game window appears later on another thread.
    // PeekMessage hooks are process-wide, so following the largest window is just a thread-id switch.
    std::thread([]() {
        for (;;) {
            Sleep(1000);
            if (g_retired || g_features_off) return;
            HWND w2 = find_game_window();
            if (!w2) continue;
            DWORD tid = GetWindowThreadProcessId(w2, nullptr);
            if (tid != g_main_tid) { log("Main thread moved to %lu (game window %p replaced the splash screen)", tid, w2); g_main_tid = tid; }
        }
    }).detach();
    return okh;
}

void post_main(std::function<void()> fn) {
    if (GetCurrentThreadId() == g_main_tid) { fn(); return; }
    std::lock_guard<std::mutex> lk(g_q_mtx);
    g_queue.push_back(std::move(fn));
}

json run_on_main(std::function<json()> fn, DWORD timeout_ms) {
    if (GetCurrentThreadId() == g_main_tid) return fn();
    if (!g_main_tid) return fail("NO_MAIN_THREAD", "Main-thread hook is not installed (game window not found). Check bridge.log.");
    struct State { HANDLE ev; json result; };
    auto st = std::make_shared<State>();
    st->ev = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    {
        std::lock_guard<std::mutex> lk(g_q_mtx);
        g_queue.push_back([st, fn]() {
            try { st->result = fn(); } catch (std::exception& e) { st->result = fail("EXCEPTION", e.what()); }
            SetEvent(st->ev);
        });
    }
    if (WaitForSingleObject(st->ev, timeout_ms) != WAIT_OBJECT_0)
        return fail("TIMEOUT", "Game main thread did not run the command within " + std::to_string(timeout_ms) +
                    " ms (loading screen or minimized?). It may still run later.");
    CloseHandle(st->ev);
    return st->result;
}

// ------------------------------------------------------------------ crash diagnostics
static std::atomic<int> g_diag_count{0};
static std::string frame_str(uintptr_t a) {
    std::string m = module_name_of(a);
    if (m.empty()) return hexstr(a);
    return m + "+" + hexstr(a - module_base(m));
}
static std::string cxx_type_name(EXCEPTION_RECORD* er) {
    if (er->NumberParameters < 4) return "?";
    uintptr_t base = er->ExceptionInformation[3], ti = er->ExceptionInformation[2];
    int32_t cta_rva = 0, n = 0, ct_rva = 0, td_rva = 0;
    if (!read_as(ti + 12, cta_rva) || !read_as(base + cta_rva, n) || n <= 0) return "?";
    if (!read_as(base + cta_rva + 4, ct_rva) || !read_as(base + ct_rva + 4, td_rva)) return "?";
    char name[160] = {}; safe_read(base + td_rva + 16, name, sizeof name - 1);
    return name;
}
static thread_local bool t_in_veh = false;
static std::atomic<int> dumps{0};   // minidumps of game-side faults (reset when a reload starts)
static std::atomic<int> g_fatal_dumps{0};   // minidumps of own-module / non-AV faults (separate cap, 2026-11-02)
static std::atomic<bool> g_in_reload{false};   // during a reload, faults inside our own code are reported too
// 2026-11-08 reload dumps: a copy that handed over to a newer one keeps its VEH registered (nothing is ever unloaded)
// with g_in_reload still true, so it dumped every guarded probe of the NEW copy as a foreign fault - and each reload
// added one more such handler. Set right before the new copy is loaded: this copy's VEH steps aside.
static std::atomic<bool> g_handed_over{false};

// 2026-11-02 crash diag: the old VEH skipped EVERY AV inside CrimsonBridge.dll as a "guarded probe" and ignored all
// codes except AV / C++ throw / stack overflow, so a real fault in our code (or a heap-corruption / fail-fast / int3)
// left no trace. Now: walk the faulting stack (RtlVirtualUnwind from the exception context) and treat an AV as a probe
// ONLY when one of OUR frames has a __try scope (C scope table) covering its pc. Everything else of error severity is
// logged once (flushed) with module+RVA frames, and dumped (own cap).
struct FaultWalk { int n = 0; uintptr_t pc[24] = {}; bool probe = false; int cover_idx = -1; };   // cover_idx: w.pc index of the frame whose __try covers the fault
static void walk_fault(const CONTEXT* c0, FaultWalk& w, uintptr_t selfBase) {
    CONTEXT c = *c0;
    __try {
        for (int i = 0; i < 24; ++i) {
            const uintptr_t pc = (uintptr_t)c.Rip;
            if (pc < 0x10000) break;
            w.pc[w.n++] = pc;
            DWORD64 ib = 0;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(pc, &ib, nullptr);
            if (!fe) {   // leaf function: return address is at [rsp]
                if (c.Rsp < 0x10000) break;
                c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; continue;
            }
            PVOID hd = nullptr; DWORD64 est = 0;
            PEXCEPTION_ROUTINE h = RtlVirtualUnwind(UNW_FLAG_EHANDLER, ib, pc, fe, &c, &hd, &est, nullptr);
            if (h && hd && selfBase && ib == selfBase && !w.probe) {
                // __C_specific_handler / __GSHandlerCheck_SEH data = SCOPE_TABLE {u32 Count; {Begin, End, Handler, Jump}[Count]}.
                // C++ EH data (FH3/FH4) starts with a FuncInfo RVA, which fails the Count / range checks below.
                const uint32_t* st = (const uint32_t*)hd;
                const uint32_t cnt = st[0];
                if (cnt >= 1 && cnt <= 64) {
                    const uint32_t rva = (uint32_t)(pc - ib);
                    for (uint32_t k = 0; k < cnt; ++k) {
                        const uint32_t* e = st + 1 + k * 4;
                        if (e[0] < e[1] && e[1] - e[0] < 0x100000 && e[3] != 0 && rva >= e[0] && rva < e[1]) { w.probe = true; w.cover_idx = w.n - 1; break; }
                    }
                }
            }
            if ((uintptr_t)c.Rip == pc) break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static void frame_buf(uintptr_t a, char* out, size_t n) {
    HMODULE m = nullptr; char path[MAX_PATH] = "";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m &&
        GetModuleFileNameA(m, path, MAX_PATH)) {
        const char* b = strrchr(path, '\\'); b = b ? b + 1 : path;
        sprintf_s(out, n, "%s+0x%llX", b, (unsigned long long)(a - (uintptr_t)m));
    } else sprintf_s(out, n, "0x%llX", (unsigned long long)a);
}
static LONG CALLBACK veh(EXCEPTION_POINTERS* ep) {
    if (t_in_veh || g_retired || g_handed_over) return EXCEPTION_CONTINUE_SEARCH;   // on through a reload, off once handed over
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    const bool cxx = code == 0xE06D7363;
    const bool severe = (code & 0xF0000000u) == 0xC0000000u;       // AV, heap corruption C0000374, illegal instr, div0, stack overflow, assertion C0000420 ...
    if (!cxx && !severe && code != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    t_in_veh = true;
    const uintptr_t at = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    uintptr_t sb = 0, se = 0;
    { MODULEINFO mi{}; if (g_self && GetModuleInformation(GetCurrentProcess(), g_self, &mi, sizeof mi)) { sb = (uintptr_t)mi.lpBaseOfDll; se = sb + mi.SizeOfImage; } }
    FaultWalk w; walk_fault(ep->ContextRecord, w, sb);
    const bool ours_at = sb && at >= sb && at < se;
    bool ours_stack = false; uintptr_t first_ours = 0;
    for (int i = 0; i < w.n; ++i) if (sb && w.pc[i] >= sb && w.pc[i] < se) { ours_stack = true; if (!first_ours) first_ours = w.pc[i]; }
    // a guarded probe: an AV covered by a __try in the faulting function or the one of ours right above it (safe_read ->
    // memcpy, seh_call -> game code). 2026-11-04: a __try further up (Trinity's catch-all around DrawOverlay) is NOT a
    // probe - the forge.set AV of 10:27:13 was swallowed there with no trace, its locks stayed held and the game hung.
    int cover_ord = -1;
    if (w.probe) { cover_ord = 0; for (int i = 0; i < w.cover_idx && i < w.n; ++i) if (sb && w.pc[i] >= sb && w.pc[i] < se) ++cover_ord; }
    const bool near_probe = w.probe && cover_ord <= 1;
    const bool outer_caught = w.probe && !near_probe;
    if (code == EXCEPTION_ACCESS_VIOLATION && near_probe && !g_in_reload) { t_in_veh = false; return EXCEPTION_CONTINUE_SEARCH; }
    // during a reload a guarded probe (an AV caught by our own __try right where it happened) is LOGGED, never dumped:
    // it is handled by design (2026-11-08: every reload wrote 2-6 dumps of Trinity mem::Read64 / ReadCString probes)
    const bool reload_probe = code == EXCEPTION_ACCESS_VIOLATION && near_probe;
    // dedupe: C++ throws all raise at the same KERNELBASE address, so key them on the throwing frame instead
    const uintptr_t key = cxx ? (first_ours ? first_ours : (w.n > 2 ? w.pc[2] : at)) : at;
    {
        static std::mutex seen_mtx; static std::vector<uintptr_t> seen;
        std::lock_guard<std::mutex> lk(seen_mtx);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) { t_in_veh = false; return EXCEPTION_CONTINUE_SEARCH; }
        if (seen.size() < 512) seen.push_back(key);
    }
    const bool important = !cxx && (ours_at || code != EXCEPTION_ACCESS_VIOLATION || outer_caught);   // never capped (still deduped by address)
    if (!important && g_diag_count.fetch_add(1) >= 60) { t_in_veh = false; return EXCEPTION_CONTINUE_SEARCH; }
    char what[160];
    if (cxx) sprintf_s(what, "C++ throw %s", cxx_type_name(ep->ExceptionRecord).c_str());
    else if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        sprintf_s(what, "access violation (%s 0x%llX)", ep->ExceptionRecord->ExceptionInformation[0] == 0 ? "read" : ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "write" : "exec",
                  (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    else sprintf_s(what, "exception 0x%08lX", code);
    char otag[160]; sprintf_s(otag, "%s, caught by an OUTER catch-all __try %d of our frames up (overlay?) - locks held below it stay held",
                              ours_at ? "IN CrimsonBridge" : "called from CrimsonBridge", cover_ord);
    const char* tag = reload_probe ? "guarded read caught by our own __try during a reload - harmless, no dump" : outer_caught ? otag : ours_at ? "IN CrimsonBridge, NOT under __try - likely FATAL" : (ours_stack && !cxx) ? "called from CrimsonBridge, not under our __try" : cxx ? "C++ throw" : "game-side";
    char chain[1800] = ""; size_t len = 0;
    for (int i = 0; i < w.n && len + 80 < sizeof chain; ++i) { char f[96]; frame_buf(w.pc[i], f, sizeof f); len += sprintf_s(chain + len, sizeof chain - len, " <- %s", f); }
    char atb[96]; frame_buf(at, atb, sizeof atb);
    log("[diag] first-chance %s at %s [%s] (thread %lu%s)%s", what, atb, tag, GetCurrentThreadId(), GetCurrentThreadId() == g_main_tid ? ", game main thread" : "", chain);
    // Minidumps (crashes leave no other trace: the game's own reporter uploads and deletes its dump). bin\crashes\.
    // game-side AVs: first 3 per session (fault_*); own-module / non-AV error codes: own cap of 3 (fatal_*).
    const bool fatalish = !cxx && (ours_at || code != EXCEPTION_ACCESS_VIOLATION || (ours_stack && !w.probe));
    if (!cxx && !reload_probe && (fatalish ? g_fatal_dumps.fetch_add(1) < 3 : dumps.fetch_add(1) < 3)) {
        SYSTEMTIME st; GetLocalTime(&st);
        char p[MAX_PATH]; CreateDirectoryA((g_cfg.root + "\\crashes").c_str(), nullptr);
        sprintf_s(p, "%s\\crashes\\%s_%04d%02d%02d_%02d%02d%02d_%d.dmp", g_cfg.root.c_str(), fatalish ? "fatal" : "fault", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                  fatalish ? g_fatal_dumps.load() : dumps.load());
        HANDLE f = CreateFileA(p, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei{ GetCurrentThreadId(), ep, FALSE };
            MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                (MINIDUMP_TYPE)(MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory | MiniDumpWithThreadInfo), &mei, nullptr, nullptr);
            FlushFileBuffers(f); CloseHandle(f);
            log("[diag] minidump written: %s", p);
        }
    }
    t_in_veh = false;
    return EXCEPTION_CONTINUE_SEARCH;
}
// 2026-11-04: exits that never reach a VEH (std::terminate after an uncaught C++ exception, abort, pure virtual call,
// CRT invalid parameter = fail-fast 0xC0000409) are logged (flushed) before the process goes. These handlers belong to
// OUR static CRT only. std::set_terminate is per thread in the MS CRT, so SIGABRT (process-wide) is the real catch;
// install_thread_terminate_handler() is called on our own long-lived threads too.
static std::string current_exception_text() {
    std::exception_ptr ep = std::current_exception();
    if (!ep) return "no active C++ exception";
    try { std::rethrow_exception(ep); }
    catch (const std::exception& e) { return std::string("std::exception: ") + e.what(); }
    catch (...) { return "non-std C++ exception"; }
    return "?";
}
static std::atomic<bool> g_exiting_logged{false};
static void log_fatal_exit(const char* what) {
    if (g_exiting_logged.exchange(true)) return;
    log("[diag] FATAL %s on thread %lu%s: %s - the game will close now", what, GetCurrentThreadId(),
        GetCurrentThreadId() == g_main_tid ? " (game main thread)" : "", current_exception_text().c_str());
}
static void on_terminate() { log_fatal_exit("std::terminate"); abort(); }
static void on_sigabrt(int) { log_fatal_exit("abort()"); }
static void on_purecall() { log_fatal_exit("pure virtual call"); abort(); }
static void on_invalid_param(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    log_fatal_exit("CRT invalid parameter (e.g. a *_s buffer overflow)");
    __fastfail(FAST_FAIL_INVALID_ARG);   // same outcome as the CRT default, now with a log line first
}
void install_thread_terminate_handler() { std::set_terminate(on_terminate); }
void install_crash_diagnostics() {
    AddVectoredExceptionHandler(0, veh);
    std::set_terminate(on_terminate);
    signal(SIGABRT, on_sigabrt);
    _set_purecall_handler(on_purecall);
    _set_invalid_parameter_handler(on_invalid_param);
    log("Crash diagnostics on (VEH v2: outer-__try faults logged; terminate/abort/purecall/invalid-param logged)");
}

// ------------------------------------------------------------------ guarded calls
static int seh_call(uintptr_t fn, const uint64_t* a, int ret_kind, uint64_t* out, DWORD* code) {
    __try {
        if (ret_kind == 1) {
            typedef float (*F)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
            float r = ((F)fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]); memcpy(out, &r, 4);
        } else if (ret_kind == 2) {
            typedef double (*F)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
            double r = ((F)fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]); memcpy(out, &r, 8);
        } else {
            typedef uint64_t (*F)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
            *out = ((F)fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
        }
        return 1;
    } __except ((*code = GetExceptionCode()), EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

json guarded_call(uintptr_t fn, const std::vector<uint64_t>& args, const std::string& ret) {
    uint64_t a[8]{}; for (size_t i = 0; i < args.size() && i < 8; ++i) a[i] = args[i];
    int kind = ret == "f32" ? 1 : ret == "f64" ? 2 : 0;
    uint64_t out = 0; DWORD code = 0;
    if (!seh_call(fn, a, kind, &out, &code))
        return fail("CRASH_CAUGHT", "Function " + hexstr(fn) + " raised exception " + hexstr(code) + " (caught, game still running).");
    json d = { {"rax", hexstr(out)} };
    if (kind == 1) { float f; memcpy(&f, &out, 4); d["value"] = f; }
    else if (kind == 2) { double f; memcpy(&f, &out, 8); d["value"] = f; }
    else d["value"] = out;
    return ok(d);
}

// ------------------------------------------------------------------ Wolcen panel compatibility
json console_exec(const std::string&) { return fail("NOT_AVAILABLE", "Crimson Desert has no CryEngine console - use mem/patch/feature/call actions."); }
json lua_exec(const std::string&, bool) { return fail("NOT_AVAILABLE", "Crimson Desert has no Lua bridge - use mem/patch/feature/call actions."); }
bool lua_live_value(const std::string&, std::string&) { return false; }
bool cvar_value(const std::string&, std::string&) { return false; }

// ------------------------------------------------------------------ companions
// Open-source plugins loaded by the bridge itself from bin\companions\<Name>\*.asi|*.dll, so nothing goes into
// the game folder (no ASI loader). Each finds its INI/data next to its own DLL. config.json "companions":
// {"LiveTransmog": true, "EquipHide": false} switches them (default on; applies on the next game start).
static json g_companions = json::array();
json companions_list(const json&) { return ok(g_companions); }

static void load_companions() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path root = fs::path(g_cfg.root) / "companions";
    if (!fs::exists(root, ec)) return;
    json enabled = json::object();
    { std::ifstream f(g_cfg.root + "\\config.json"); if (f) { try { json j = json::parse(f); enabled = j.value("companions", json::object()); } catch (...) {} } }
    if (sig_gate_safe_mode()) {
        bool allow = false;
        { std::ifstream f(g_cfg.root + "\\config.json"); if (f) { try { allow = json::parse(f).value("companions_in_safe_mode", false); } catch (...) {} } }
        if (!allow) { log("[companion] not loaded: update safe mode (game version not verified; companions may need their own update)"); return; }
    }
    for (auto& d : fs::directory_iterator(root, ec)) {
        if (!d.is_directory()) continue;
        std::string name = d.path().filename().string();
        bool on = enabled.value(name, true);
        for (auto& f : fs::directory_iterator(d.path(), ec)) {
            std::string ext = f.path().extension().string();
            for (auto& c : ext) c = (char)tolower(c);
            if (ext != ".asi" && ext != ".dll") continue;
            json e = { {"name", name}, {"file", f.path().filename().string()}, {"enabled", on}, {"loaded", false} };
            if (on) {
                HMODULE h = LoadLibraryW(f.path().wstring().c_str());
                e["loaded"] = h != nullptr;
                if (!h) e["error"] = (int)GetLastError();
                log("[companion] %s (%s): %s", name.c_str(), f.path().filename().string().c_str(), h ? "loaded" : "FAILED to load");
            } else log("[companion] %s disabled in config.json", name.c_str());
            g_companions.push_back(e);
        }
    }
}

} // namespace wb

namespace wb {

} // namespace wb

// ------------------------------------------------------------------ entry
// one start step: an exception in it is logged and the start goes on (a fresh install must still get its panel)
#define INIT_STEP(x) do { try { x; } catch (std::exception& e_) { wb::log("[init] %s failed: %s", #x, e_.what()); }                           catch (...) { wb::log("[init] %s failed", #x); } } while (0)
static DWORD WINAPI init_thread(LPVOID) {
    using namespace wb;
    char path[MAX_PATH]; GetModuleFileNameA(g_self, path, MAX_PATH);
    std::string p = path; g_cfg.root = p.substr(0, p.find_last_of("\\/"));
    std::string leaf = g_cfg.root.substr(g_cfg.root.find_last_of("\\/") + 1);
    if (_stricmp(leaf.c_str(), "loaded") == 0) g_cfg.root = g_cfg.root.substr(0, g_cfg.root.find_last_of("\\/"));
    // logs: public trainer.log, dev bridge.log. The previous session's log moves to logs\ (newest 20 kept); if that session
    // did not end cleanly (session.running still there = the game crashed or was killed) a copy also goes to logs\crashes\.
    const std::string logName = WB_PUBLIC ? "trainer" : "bridge";
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path cur = g_cfg.root + "\\" + logName + ".log", dir = g_cfg.root + "\\logs", mark = g_cfg.root + "\\session.running";
        const bool crashed = fs::exists(mark, ec);
        if (fs::exists(cur, ec) && fs::file_size(cur, ec) > 0) {
            fs::create_directories(dir, ec);
            auto t = fs::last_write_time(cur, ec);
            auto secs = std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
            const std::string old = logName + "_" + std::to_string(secs) + ".log";
            if (crashed) { fs::create_directories(dir / "crashes", ec); fs::copy_file(cur, dir / "crashes" / old, fs::copy_options::overwrite_existing, ec); }
            fs::rename(cur, dir / old, ec);
            std::vector<fs::path> all; for (auto& e : fs::directory_iterator(dir, ec)) if (e.is_regular_file(ec)) all.push_back(e.path());
            std::sort(all.begin(), all.end());
            while (all.size() > 20) { fs::remove(all.front(), ec); all.erase(all.begin()); }
        }
        std::ofstream(mark.string()) << GetCurrentProcessId();   // removed again when the game closes normally (DllMain)
    }
    g_log_file = _fsopen((g_cfg.root + "\\" + logName + ".log").c_str(), "w", _SH_DENYNO);
    // the "active copy" marker is claimed in DllMain (double-injection guard, 2026-11-10)
    log("%s %s starting", WB_PUBLIC ? "Crimson Desert Trainer" : "Crimson Bridge", kVersion);
    load_config();
    install_crash_diagnostics();
    if (MH_Initialize() != MH_OK) { log("MinHook init failed - cannot hook."); return 0; }
    {   // 2026-12-11: hook memory next to the exe, reserved now while it is free (a Nexus report had every exe hook fail
        // with the memory near the exe taken by the time the game hooks went in; user32 / dxgi hooks still worked)
        const UINT want = 8, got = MH_ReserveNear(GetModuleHandleW(nullptr), want);
        log("[hooks] %u of %u hook memory blocks reserved next to the game exe", got, want);
    }
    INIT_STEP(install_overlay());               // DX12 hooks as early as possible (catches swapchain creation on early attach)
    INIT_STEP(sigs_init());                     // resolve the signature registry for this build
    INIT_STEP(heal_init());                     // self-heal: on a game version not ported by hand, verify what still matches (heal.cpp)
    INIT_STEP(tbl_prewarm());                   // lazy tables (3840+): load the tables the features use in the background (tables.cpp)
    INIT_STEP(install_main_thread_hook());
    INIT_STEP(engine_init());                   // Trinity game modules first: they pattern-scan the untouched functions
    INIT_STEP(guard_init());                    // 298648703 guard: commit watches, error watch, save backups
    INIT_STEP(features_init());
    add_main_tick(guard_tick);
    add_main_tick(feature_tick);
    add_main_tick(queued_add_main_tick);   // 1.0.6: second way in for a stuck Add item
    INIT_STEP(panel_init());                    // loads panel.json, registers the panel tick
    skin_preload();                             // 1.0.5: decode the panel images now, not on the first open
    log("Ready (public trainer). Panel hotkey: %s.", panel_key_name().c_str());
    host_attach_panel();             // after a reload: the host keeps showing 'Reloading...' until now
    if (!host_api()) std::thread([] {   // once per game start: tell the player the trainer is there, once they are in the world
        for (int i = 0; i < 1800 && !trinity::game::Player::Ready(); ++i) Sleep(1000);
        Sleep(3000);
        toast("Trainer ready - press " + panel_key_name() + " to open it");
    }).detach();
    return 0;
}

// Double-injection guard (2026-11-10: the loader watcher and the dev tools' launch both injected 31 ms apart -> two trainers,
// two panels, doubled hooks). The per-game "active copy" marker is claimed HERE, before any thread, log or hook. If another
// live copy already holds it, this copy refuses to load (DllMain returns FALSE -> Windows unloads it, nothing ran).
// A hot reload is unaffected: the old copy releases the marker just before it loads the new one (reload_worker), and
// BRIDGE.UNLOAD releases it too, so a fresh attach after an unload still works.
static void note_refused(HMODULE h) {   // one line in bin\bridge.log; kernel32 only (safe inside DllMain)
    char p[MAX_PATH]; DWORD n = GetModuleFileNameA(h, p, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    char* s = strrchr(p, '\\'); if (!s) return; *s = 0;                                  // ...\bin or ...\bin\loaded
    char* l = strrchr(p, '\\'); if (l && _stricmp(l + 1, "loaded") == 0) *l = 0;          // -> ...\bin
    strcat_s(p, "\\bridge.log");
    HANDLE f = CreateFileA(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t; GetLocalTime(&t);
    char line[200]; const int k = sprintf_s(line, "[%02d:%02d:%02d.%03d] [guard] another Crimson Bridge copy is already active in this game - this second copy refused to load (no double trainer)\n",
                                            t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    DWORD w = 0; if (k > 0) WriteFile(f, line, (DWORD)k, &w, nullptr);
    CloseHandle(f);
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        char nm[64]; sprintf_s(nm, "Local\\CrimsonBridgeActive_%lu", GetCurrentProcessId());
        HANDLE m = CreateMutexA(nullptr, FALSE, nm);
        if (!m) return TRUE;   // could not create the marker at all: keep the old behaviour (load)
        if (GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(m); note_refused(h); return FALSE; }
        wb::g_active_marker = m;
        wb::g_self = h;
        DisableThreadLibraryCalls(h);
        HANDLE t = CreateThread(nullptr, 0, init_thread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH && wb::g_self == h && !wb::g_cfg.root.empty()) {
        // the game closes normally: this session did not crash (kernel32 only, safe in DllMain)
        DeleteFileA((wb::g_cfg.root + "\\session.running").c_str());
    }
    return TRUE;
}
