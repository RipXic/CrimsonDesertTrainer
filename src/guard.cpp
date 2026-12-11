// Crimson Bridge - guard against Error 298648703 (0x11CD047F, the game's local transaction validator).
//
// 1. Commit watch: every function listed under "commits" in guard.json (by signature name) is detoured.
//    While any of them runs - and for tx_cooldown_ms after the last one returns - tx_active() is true.
//    Re-entrant (depth counter), works on any thread, adds no work to the game's own code path.
// 2. Write gate: all bridge writes (panel locks, features, MEM.WRITE gated:true) go through gated_write().
//    During a transaction they are queued (latest value per address wins) and flushed when it is quiet.
// 3. Journal: last 400 bridge writes (time, address, class of the object, before/after, who wrote it).
// 4. Error watch: functions under "error_reporters" are detoured; when one sees the error code (as an
//    argument or return value), the event is saved to errors.json with the call chain, transaction state,
//    the journal tail and the last feature that wrote - and that feature is switched off automatically.
//    GUARD.SITES lists every place the code is raised in the game, to find/confirm the reporter.
// 5. Save backups: %LOCALAPPDATA%\Pearl Abyss\CD\save is copied to backups\<time>\ on attach and every
//    backup_minutes (newest 15 kept).
#include "common.h"
#include <intrin.h>
#include <fstream>
#include <deque>
#include <map>
#include <thread>
#include <filesystem>
#include <algorithm>
#include "MinHook.h"
#include "imgui.h"

namespace fs = std::filesystem;

namespace wb {

// ------------------------------------------------------------------ timing without calls (safe inside detours)
static double g_tsc_per_ms = 3.0e6;
static void calibrate_tsc() {
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a); uint64_t t0 = __rdtsc();
    Sleep(50);
    QueryPerformanceCounter(&b); uint64_t t1 = __rdtsc();
    double ms = (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart;
    if (ms > 0) g_tsc_per_ms = (double)(t1 - t0) / ms;
}

// ------------------------------------------------------------------ commit watch
static std::atomic<int> g_depth{0};
static std::atomic<uint64_t> g_last_leave_tsc{0};
static std::atomic<uint64_t> g_commit_count{0};
static std::atomic<uint64_t> g_queued_total{0}, g_flushed_total{0};

void guard_tx_enter() { g_depth.fetch_add(1, std::memory_order_acq_rel); g_commit_count.fetch_add(1, std::memory_order_relaxed); }
void guard_tx_leave() { g_last_leave_tsc.store(__rdtsc(), std::memory_order_release); g_depth.fetch_sub(1, std::memory_order_acq_rel); }
static bool (*g_ext_tx)() = nullptr;
void guard_set_external_tx(bool (*fn)()) { g_ext_tx = fn; }

std::string guard_summary() {   // one line for the trainer report
    char b[200]; snprintf(b, sizeof b, "commits seen %llu, commit running %d, quiet time %d ms, in quiet time now %d",
        (unsigned long long)g_commit_count.load(), g_depth.load() > 0 ? 1 : 0, g_cfg.tx_cooldown_ms, tx_active() ? 1 : 0);
    return b;
}
bool tx_in_flight() {   // a watched game commit is running right now (no cooldown)
    return g_depth.load(std::memory_order_acquire) > 0 || (g_ext_tx && g_ext_tx());
}
bool tx_active() {
    if (g_depth.load(std::memory_order_acquire) > 0) return true;
    if (g_ext_tx && g_ext_tx()) return true;
    uint64_t last = g_last_leave_tsc.load(std::memory_order_acquire);
    if (!last) return false;
    return (double)(__rdtsc() - last) < g_cfg.tx_cooldown_ms * g_tsc_per_ms;
}

// Generic integer-argument detours. 12 integer params cover every commit function we watch; xmm
// registers are never touched in the detour so float arguments/returns pass through unchanged.
typedef uint64_t (*Gen12)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

struct WatchSlot {
    std::string sig; uintptr_t addr = 0; Gen12 orig = nullptr; bool reporter = false; int code_arg = -1;
    std::atomic<uint64_t> calls{0};
};
static WatchSlot g_watch[24];
static int g_watch_n = 0;
static std::vector<uint32_t> g_codes = { 298648703u };

static void record_error(int slot, uint64_t code, const uint64_t* args, uint64_t ret, void* retaddr);

// Unoptimized on purpose: the optimizer may copy stack arguments through SSE registers, which would
// clobber float arguments in xmm0-3 before the original runs. Plain code only uses integer registers.
#pragma optimize("", off)
template <int I>
static uint64_t gen_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h, uint64_t i, uint64_t j, uint64_t k, uint64_t l) {
    WatchSlot& w = g_watch[I];
    w.calls.fetch_add(1, std::memory_order_relaxed);
    if (!w.reporter) {
        g_depth.fetch_add(1, std::memory_order_acq_rel);
        g_commit_count.fetch_add(1, std::memory_order_relaxed);
        uint64_t r = w.orig(a, b, c, d, e, f, g, h, i, j, k, l);
        g_last_leave_tsc.store(__rdtsc(), std::memory_order_release);
        g_depth.fetch_sub(1, std::memory_order_acq_rel);
        return r;
    }
    uint64_t args[12] = { a, b, c, d, e, f, g, h, i, j, k, l };
    void* ra = _ReturnAddress();
    for (int x = 0; x < 6; ++x) {
        if (w.code_arg >= 0 && x != w.code_arg) continue;
        for (uint32_t code : g_codes) if ((uint32_t)args[x] == code) { record_error(I, code, args, 0, ra); x = 99; break; }
    }
    uint64_t r = w.orig(a, b, c, d, e, f, g, h, i, j, k, l);
    if (w.code_arg < 0) for (uint32_t code : g_codes) if ((uint32_t)r == code) record_error(I, code, args, r, ra);
    return r;
}

#pragma optimize("", on)
static void* detour_for(int i) {
    static void* t[24] = { (void*)&gen_detour<0>, (void*)&gen_detour<1>, (void*)&gen_detour<2>, (void*)&gen_detour<3>, (void*)&gen_detour<4>,
        (void*)&gen_detour<5>, (void*)&gen_detour<6>, (void*)&gen_detour<7>, (void*)&gen_detour<8>, (void*)&gen_detour<9>, (void*)&gen_detour<10>,
        (void*)&gen_detour<11>, (void*)&gen_detour<12>, (void*)&gen_detour<13>, (void*)&gen_detour<14>, (void*)&gen_detour<15>, (void*)&gen_detour<16>,
        (void*)&gen_detour<17>, (void*)&gen_detour<18>, (void*)&gen_detour<19>, (void*)&gen_detour<20>, (void*)&gen_detour<21>, (void*)&gen_detour<22>,
        (void*)&gen_detour<23> };
    return t[i];
}

static bool watch_install(const std::string& sig, bool reporter, int code_arg) {
    if (g_watch_n >= 24) return false;
    for (int k = 0; k < g_watch_n; ++k) if (g_watch[k].sig == sig) return true;   // already watched
    uintptr_t a = sig_addr(sig);
    if (!a) { log("[guard] %s '%s' not resolved on this build - not watched", reporter ? "reporter" : "commit", sig.c_str()); return false; }
    uint8_t first = 0; read_as(a, first);
    if (first == 0xE9) { log("[guard] %s is already hooked by the engine layer - its commits are counted from inside that hook", sig.c_str()); return true; }
    int i = g_watch_n;
    WatchSlot& w = g_watch[i];
    w.sig = sig; w.addr = a; w.reporter = reporter; w.code_arg = code_arg;
    MH_STATUS st = MH_CreateHook((void*)a, detour_for(i), (void**)&w.orig);
    if (st == MH_OK) st = MH_EnableHook((void*)a);
    if (st != MH_OK) {
        log("[guard] could not hook %s at %s (%s)", sig.c_str(), hexstr(a).c_str(), MH_StatusToString(st));
        return false;
    }
    ++g_watch_n;
    log("[guard] watching %s %s at %s", reporter ? "error reporter" : "commit", sig.c_str(), hexstr(a).c_str());
    return true;
}

// ------------------------------------------------------------------ journal + write gate
struct JEntry { ULONGLONG t; uintptr_t addr; std::string before, after, who, cls; bool queued; };
static std::mutex g_j_mtx;
static std::deque<JEntry> g_journal;
static std::map<uintptr_t, std::pair<std::vector<uint8_t>, std::string>> g_pending;   // addr -> bytes, who
static std::string g_last_feature;
static ULONGLONG g_last_feature_t = 0;

void guard_note_feature(const std::string& name) { std::lock_guard<std::mutex> lk(g_j_mtx); g_last_feature = name; g_last_feature_t = GetTickCount64(); }

static void journal_add(uintptr_t addr, const std::vector<uint8_t>& before, const void* data, size_t n, const std::string& who, bool queued) {
    JEntry e{ GetTickCount64(), addr, to_hex(before.data(), before.size()), to_hex((const uint8_t*)data, n), who, "", queued };
    std::lock_guard<std::mutex> lk(g_j_mtx);
    g_journal.push_back(std::move(e));
    while (g_journal.size() > 400) g_journal.pop_front();
}

bool gated_write(uintptr_t addr, const void* data, size_t n, const std::string& who) {
    std::vector<uint8_t> before(n);
    safe_read(addr, before.data(), n);
    if (memcmp(before.data(), data, n) == 0) return true;            // nothing to change
    if (tx_active()) {
        std::lock_guard<std::mutex> lk(g_j_mtx);
        g_pending[addr] = { std::vector<uint8_t>((const uint8_t*)data, (const uint8_t*)data + n), who };
        ++g_queued_total;
        return true;
    }
    bool w = safe_write(addr, data, n);
    if (w) journal_add(addr, before, data, n, who, false);
    return w;
}

static void flush_pending() {
    if (tx_active()) return;
    std::map<uintptr_t, std::pair<std::vector<uint8_t>, std::string>> work;
    { std::lock_guard<std::mutex> lk(g_j_mtx); work.swap(g_pending); }
    for (auto& kv : work) {
        if (tx_active()) {                                            // a commit started meanwhile: put the rest back
            std::lock_guard<std::mutex> lk(g_j_mtx);
            if (!g_pending.count(kv.first)) g_pending[kv.first] = kv.second;
            continue;
        }
        std::vector<uint8_t> before(kv.second.first.size());
        safe_read(kv.first, before.data(), before.size());
        if (safe_write(kv.first, kv.second.first.data(), kv.second.first.size())) {
            journal_add(kv.first, before, kv.second.first.data(), kv.second.first.size(), kv.second.second, true);
            ++g_flushed_total;
        }
    }
}

// ------------------------------------------------------------------ error events
struct ErrEvent { ULONGLONG t; std::string sig; uint32_t code; std::vector<uint64_t> args; uint64_t ret; uintptr_t retaddr;
                  int depth; bool in_cooldown; std::string last_feature; ULONGLONG last_feature_age; std::vector<std::string> journal_tail; };
static std::mutex g_e_mtx;
static std::vector<ErrEvent> g_events;
static std::atomic<bool> g_err_pending{false};

static void record_error(int slot, uint64_t code, const uint64_t* args, uint64_t ret, void* retaddr) {
    ErrEvent ev; ev.t = GetTickCount64(); ev.sig = g_watch[slot].sig; ev.code = (uint32_t)code;
    ev.args.assign(args, args + 6); ev.ret = ret; ev.retaddr = (uintptr_t)retaddr;
    ev.depth = g_depth.load(); ev.in_cooldown = tx_active();
    {
        std::lock_guard<std::mutex> lk(g_j_mtx);
        ev.last_feature = g_last_feature; ev.last_feature_age = g_last_feature_t ? ev.t - g_last_feature_t : 0;
        size_t st = g_journal.size() > 25 ? g_journal.size() - 25 : 0;
        for (size_t i = st; i < g_journal.size(); ++i) {
            auto& j = g_journal[i];
            ev.journal_tail.push_back(std::to_string(ev.t - j.t) + "ms ago " + j.who + " " + hexstr(j.addr) + " " + j.before + " -> " + j.after + (j.queued ? " (queued)" : ""));
        }
    }
    { std::lock_guard<std::mutex> lk(g_e_mtx); g_events.push_back(ev); }
    g_err_pending = true;   // handled on the main thread (file write, auto-disable, toast)
}

static void handle_errors() {
    if (!g_err_pending.exchange(false)) return;
    std::vector<ErrEvent> evs;
    { std::lock_guard<std::mutex> lk(g_e_mtx); evs = g_events; }
    uintptr_t gb = game_base();
    json arr = json::array();
    for (auto& e : evs) {
        json a = json::array(); for (auto x : e.args) a.push_back(hexstr(x));
        arr.push_back({ {"tick", e.t}, {"via", e.sig}, {"code", e.code}, {"args", a}, {"ret", hexstr(e.ret)},
                        {"called_from_rva", hexstr(e.retaddr - gb)}, {"tx_depth", e.depth}, {"in_cooldown", e.in_cooldown},
                        {"last_feature", e.last_feature}, {"last_feature_ms_ago", e.last_feature_age}, {"journal_tail", e.journal_tail} });
    }
    std::ofstream f(g_cfg.root + "\\errors.json"); f << arr.dump(2);
    const ErrEvent& last = evs.back();
    log("[guard] ERROR %u caught via %s (called from game+%s). Last bridge feature: '%s' %llu ms earlier. Details in errors.json",
        last.code, last.sig.c_str(), hexstr(last.retaddr - gb).c_str(), last.last_feature.c_str(), last.last_feature_age);
    if (!last.last_feature.empty() && last.last_feature_age < 30000) {
        const std::string& lf = last.last_feature;
        if (lf.rfind("state:", 0) == 0) engine_state_set(lf.substr(6), 0);
        else if (lf.rfind("feature:", 0) == 0) feature_set(lf.substr(8), false);
        else feature_set(lf, false);
        toast("Error " + std::to_string(last.code) + " - turned off '" + last.last_feature + "' (see errors.json)");
    } else {
        toast("Error " + std::to_string(last.code) + " caught - details saved to errors.json");
    }
}

// ------------------------------------------------------------------ save backups
static fs::path save_dir() {
    char la[MAX_PATH]{}; GetEnvironmentVariableA("LOCALAPPDATA", la, MAX_PATH);
    return fs::path(la) / "Pearl Abyss" / "CD" / "save";
}
static std::atomic<bool> g_backup_running{false};
static std::string g_last_backup;

static json do_backup(const std::string& why) {
    if (g_backup_running.exchange(true)) return fail("BUSY", "a backup is already running");
    json result;
    try {
        fs::path src = save_dir();
        if (!fs::exists(src)) { g_backup_running = false; return fail("NO_SAVES", "save folder not found: " + src.string()); }
        SYSTEMTIME t; GetLocalTime(&t);
        char stamp[64]; sprintf_s(stamp, "%04d-%02d-%02d_%02d%02d%02d_%s", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, why.c_str());
        fs::path root = fs::path(g_cfg.root) / "backups", dst = root / stamp;
        fs::create_directories(dst);
        fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        uint64_t bytes = 0; size_t files = 0;
        for (auto& e : fs::recursive_directory_iterator(dst)) if (e.is_regular_file()) { bytes += e.file_size(); ++files; }
        // keep the newest 15
        std::vector<fs::path> all;
        for (auto& e : fs::directory_iterator(root)) if (e.is_directory()) all.push_back(e.path());
        std::sort(all.begin(), all.end());
        while (all.size() > 15) { fs::remove_all(all.front()); all.erase(all.begin()); }
        g_last_backup = dst.string();
        log("[guard] save backup (%s): %zu files, %llu KB -> %s", why.c_str(), files, bytes >> 10, dst.string().c_str());
        result = ok({ {"path", dst.string()}, {"files", files}, {"kb", bytes >> 10} }, "saves backed up");
    } catch (std::exception& e) {
        result = fail("BACKUP_FAILED", e.what());
        log("[guard] save backup failed: %s", e.what());
    }
    g_backup_running = false;
    return result;
}

// ------------------------------------------------------------------ error raise sites
static json g_sites = json::array();
static void scan_sites() {
    json out = json::array();
    size_t gsz; uintptr_t gb = game_base(&gsz);
    for (uint32_t code : g_codes) {
        uint8_t pat[4]; memcpy(pat, &code, 4);
        for (auto& r : readable_regions(gb, gsz)) {
            if (!r.exec) continue;
            const uint8_t* p = (const uint8_t*)r.start;
            for (size_t i = 1; i + 4 <= r.size && out.size() < 200; ++i) {
                if (p[i] != pat[0] || memcmp(p + i, pat, 4) != 0) continue;
                uint8_t ctx[24]{}; size_t from = i >= 8 ? i - 8 : 0;
                memcpy(ctx, p + from, std::min<size_t>(24, r.size - from));
                out.push_back({ {"code", code}, {"rva", hexstr(r.start + i - gb)}, {"bytes_from_minus_8", to_hex(ctx, 24)} });
            }
        }
    }
    g_sites = out;
    log("[guard] error code immediate found at %zu place(s) in game code (GUARD.SITES)", out.size());
}

// ------------------------------------------------------------------ init / tick / commands
static json g_guard_cfg;

void guard_init() {
    calibrate_tsc();
    std::ifstream f(g_cfg.root + "\\guard.json");
    if (f) { try { g_guard_cfg = json::parse(f); } catch (std::exception& e) { log("[guard] guard.json invalid: %s", e.what()); } }
    if (!g_guard_cfg.is_object()) {   // no / bad guard.json (fresh install): the built-in watch list instead of stopping the start
        g_guard_cfg = json{ {"commits", json::array({ {{"sig", "inv_commit_placement"}}, {{"sig", "inv_holder_insert"}}, {{"sig", "inv_commit"}},
                                                      {{"sig", "inv_set_expand_slots"}}, {{"sig", "equip_batch"}}, {{"sig", "friendly_set_npc"}},
                                                      {{"sig", "friendly_set_pet"}} })},
                            {"error_reporters", json::array()}, {"error_codes", json::array({ 298648703u })} };
        log("[guard] no guard.json - built-in watch list");
    }
    if (g_guard_cfg.contains("error_codes")) { g_codes.clear(); for (auto& c : g_guard_cfg["error_codes"]) g_codes.push_back(c.get<uint32_t>()); }
    for (auto& c : g_guard_cfg.value("commits", json::array())) watch_install(c.value("sig", ""), false, -1);
    for (auto& c : g_guard_cfg.value("error_reporters", json::array())) watch_install(c.value("sig", ""), true, c.value("code_arg", -1));
    sigs_on_change([]() {
        for (auto& c : g_guard_cfg.value("commits", json::array())) watch_install(c.value("sig", ""), false, -1);
        for (auto& c : g_guard_cfg.value("error_reporters", json::array())) watch_install(c.value("sig", ""), true, c.value("code_arg", -1));
        if (g_sites.empty()) scan_sites();
    });
    std::thread([]() {
        scan_sites();
        do_backup("attach");
        for (;;) {
            for (int i = 0; i < std::max(1, g_cfg.backup_minutes) * 60; ++i) { Sleep(1000); if (g_retired || g_features_off) return; }
            if (g_cfg.backup_minutes > 0) do_backup("auto");
        }
    }).detach();
}

void guard_tick() { flush_pending(); handle_errors(); }

json guard_cmd_status(const json&) {
    json w = json::array();
    for (int i = 0; i < g_watch_n; ++i) w.push_back({ {"sig", g_watch[i].sig}, {"role", g_watch[i].reporter ? "error_reporter" : "commit"}, {"addr", hexstr(g_watch[i].addr)}, {"calls", g_watch[i].calls.load()} });
    size_t pend; { std::lock_guard<std::mutex> lk(g_j_mtx); pend = g_pending.size(); }
    size_t nev; { std::lock_guard<std::mutex> lk(g_e_mtx); nev = g_events.size(); }
    return ok({ {"tx_active", tx_active()}, {"tx_depth", g_depth.load()}, {"commits_seen", g_commit_count.load()},
                {"cooldown_ms", g_cfg.tx_cooldown_ms}, {"pending_writes", pend}, {"queued_total", g_queued_total.load()},
                {"flushed_total", g_flushed_total.load()}, {"errors_caught", nev}, {"watching", w},
                {"error_codes", g_codes}, {"raise_sites", g_sites.size()}, {"last_backup", g_last_backup} });
}

json guard_cmd_journal(const json& a) {
    size_t n = a.value("n", 60);
    json arr = json::array(); ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_j_mtx);
    size_t st = g_journal.size() > n ? g_journal.size() - n : 0;
    for (size_t i = st; i < g_journal.size(); ++i) {
        auto& j = g_journal[i];
        arr.push_back({ {"ms_ago", now - j.t}, {"addr", hexstr(j.addr)}, {"who", j.who}, {"before", j.before}, {"after", j.after}, {"queued", j.queued} });
    }
    return ok(arr);
}

json guard_cmd_watch(const json& a) {
    if (a.contains("sig")) {
        bool rep = a.value("role", "commit") == "error_reporter";
        if (!watch_install(a["sig"].get<std::string>(), rep, a.value("code_arg", -1))) return fail("HOOK_FAILED", "see BRIDGE.LOG");
        if (a.value("save", true)) {
            json& list = g_guard_cfg[rep ? "error_reporters" : "commits"];
            if (!list.is_array()) list = json::array();
            json e = { {"sig", a["sig"]} }; if (rep && a.contains("code_arg")) e["code_arg"] = a["code_arg"];
            list.push_back(e);
            std::ofstream f(g_cfg.root + "\\guard.json"); f << g_guard_cfg.dump(2);
        }
        return ok({}, "watching " + a["sig"].get<std::string>());
    }
    return fail("MISSING_ARG", "sig is required (a name from SIG.LIST); role: commit | error_reporter; code_arg: arg index or -1 for return value");
}

json guard_cmd_backup(const json& a) {
    std::string why = "manual";       // folder suffix: <time>_<reason>; only [A-Za-z0-9_-], max 32 chars
    if (a.is_object() && a.contains("reason") && a["reason"].is_string()) {
        std::string s; for (char c : a["reason"].get<std::string>()) if (isalnum((unsigned char)c) || c == '_' || c == '-') s += c;
        if (!s.empty() && s.size() <= 32) why = s;
    }
    return do_backup(why);
}

json guard_cmd_errors(const json&) {
    std::ifstream f(g_cfg.root + "\\errors.json");
    if (!f) return ok(json::array(), "no errors caught this session");
    try { return ok(json::parse(f)); } catch (...) { return fail("BAD_FILE", "errors.json unreadable"); }
}

json guard_cmd_sites(const json&) { return ok(g_sites); }

// ------------------------------------------------------------------ panel tab
void draw_guard_tab() {
    extern ImFont* g_font_bold;
    auto header = [](const char* s) { ImGui::Spacing(); if (g_font_bold) ImGui::PushFont(g_font_bold); ImGui::TextUnformatted(s); if (g_font_bold) ImGui::PopFont(); ImGui::Separator(); };
    bool tx = tx_active();
    header(tr("Error 298648703 guard"));
    ImGui::TextColored(tx ? ImVec4(0.95f, 0.71f, 0.27f, 1) : ImVec4(0.37f, 0.83f, 0.55f, 1), "%s", tx ? tr("Game is committing a transaction - trainer writes wait") : tr("Quiet - trainer writes go straight through"));
    size_t pend; { std::lock_guard<std::mutex> lk(g_j_mtx); pend = g_pending.size(); }
    size_t nev; { std::lock_guard<std::mutex> lk(g_e_mtx); nev = g_events.size(); }
    ImGui::Text(tr("Commits seen: %llu   Queued now: %zu   Queued total: %llu   Flushed: %llu"), (unsigned long long)g_commit_count.load(), pend,
                (unsigned long long)g_queued_total.load(), (unsigned long long)g_flushed_total.load());
    ImGui::Text(tr("Errors caught this session: %zu   Raise sites in game code: %zu"), nev, g_sites.size());
    ImGui::SetNextItemWidth(160); ImGui::SliderInt(trl("Quiet time after a commit (ms)###quietms").c_str(), &g_cfg.tx_cooldown_ms, 100, 2000);

    header(tr("Watched game functions"));
    if (g_watch_n == 0) ImGui::TextDisabled("%s", tr("None yet - their signatures did not resolve on this build (see the log)."));
    for (int i = 0; i < g_watch_n; ++i)
        ImGui::BulletText(tr("%s  %s  (%llu calls)"), g_watch[i].reporter ? tr("[error]") : tr("[commit]"), g_watch[i].sig.c_str(), (unsigned long long)g_watch[i].calls.load());

    header(tr("Saves"));
    ImGui::TextDisabled(tr("Last backup: %s"), g_last_backup.empty() ? tr("(running...)") : g_last_backup.c_str());
    if (ImGui::Button(tr("Back up saves now"))) std::thread([]() { json r = do_backup("manual"); toast(r["ok"].get<bool>() ? "Saves backed up" : "Backup failed: " + r["message"].get<std::string>()); }).detach();

    if (nev) {
        header(tr("Last caught error"));
        ErrEvent e; { std::lock_guard<std::mutex> lk(g_e_mtx); e = g_events.back(); }
        ImGui::TextWrapped(tr("Code %u via %s, %s. Last trainer feature: %s"), e.code, e.sig.c_str(), e.depth ? tr("inside a commit") : tr("outside a commit"),
                           e.last_feature.empty() ? tr("(none)") : e.last_feature.c_str());
    }

    header(tr("Recent trainer writes"));
    ImGui::BeginChild("##journal", ImVec2(0, 0), ImGuiChildFlags_Borders);
    {
        std::lock_guard<std::mutex> lk(g_j_mtx);
        ULONGLONG now = GetTickCount64();
        size_t st = g_journal.size() > 60 ? g_journal.size() - 60 : 0;
        for (size_t i = g_journal.size(); i-- > st;) {
            auto& j = g_journal[i];
            ImGui::Text("%5llus  %-22s %s  %s -> %s%s", (unsigned long long)((now - j.t) / 1000), j.who.c_str(), hexstr(j.addr).c_str(), j.before.c_str(), j.after.c_str(), j.queued ? (std::string("  ") + tr("(waited)")).c_str() : "");
        }
    }
    ImGui::EndChild();
}

} // namespace wb
