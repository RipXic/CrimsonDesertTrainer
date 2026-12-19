// Crimson Bridge - self-healing updates (2026-11-04).
// On a game build the trainer has not been ported to by hand, verify at game start - read-only, one low-priority pass over
// the game image (src/heal_core.h + heal_run.h, the same engine as tools\healtest) - which features still find exactly the
// code they were verified against, and turn on only those:
//   * the update gate (sigs.cpp): patterns that heal go into builds[<ver>].auto.allow_patterns of bin\build_gate.json
//   * per-file hard-coded addresses (counter, knowledge, pets, mounts, trust_extra, mount_town, snap_aim, dispatch, tp_land):
//     build_rva(id, {known per-build values}) - the known table is the fast path, else the healed anchor, else 0 = feature off
//   * ItemInfo field shift (itemdef_shift) from the game's own deserializer + a data probe of live ItemInfo rows
// The result is cached per exe (build id) in build_gate.json and written to bin\heal_report_<ver>.json. Nothing that fails
// verification is enabled. config.json: "auto_heal": true|false (default true), "heal_test_pretend_unknown": "1.0.0.3527"
// (test only: ignore the hand-made gate entry + per-file tables of that build so the auto-heal has to do the job).
// Doorways: ENGINE.CALL heal.status | heal.report | heal.probe | heal.dry_run.  Panel: Bridge tab -> Update status.
#include "common.h"
#include "heal_run.h"
#include "imgui.h"
#include "ui_kit.h"
#include <fstream>
#include <thread>
#include <mutex>
#include <filesystem>
#include "trinity/game/inventory.h"
#include "host_api.h"

namespace wb {

static std::recursive_mutex g_hm;
static constexpr int kHealEngineRev = 4;  // bump when the heal rules change: a cached result from an older engine is re-checked (2 = TLS slot rule, 3 = field remap, 11-26)
static json g_res;                       // heal result for this build (fresh or cached); null = not run
static std::string g_state = "not run";  // human summary
static bool g_needed = false, g_ran = false, g_fromCache = false;
static json g_db;                        // anchors' data specs
static std::map<std::string, std::string> g_dataFail;   // anchor id -> last data check failure
static std::map<std::string, bool> g_dataOk;
static std::map<std::string, ULONGLONG> g_dataAt;

static json read_cfg() { std::ifstream f(g_cfg.root + "\\config.json"); if (f) { try { return json::parse(f); } catch (...) {} } return json::object(); }
bool heal_auto_enabled() { return read_cfg().value("auto_heal", true); }
static std::string pretend_unknown() { static std::string v = read_cfg().value("heal_test_pretend_unknown", std::string()); return v; }
bool heal_pretend_unknown() { const std::string p = pretend_unknown(); return !p.empty() && p == game_version(); }
// builds the per-file address tables were written for (fast path); a "pretend unknown" build is treated as new
bool heal_table_build(int b) { if (heal_pretend_unknown() && b == game_build()) return false; return b == 3479 || b == 3527 || b == 3462; }

static bool seh_copy(const void* s, void* d, size_t n) { return safe_read((uintptr_t)s, d, n); }
std::vector<std::pair<uintptr_t, std::vector<uint8_t>>> foreign_jump_file_bytes(size_t n);   // public_info.cpp
static heal::Image live_image() {
    heal::Image img; size_t sz = 0; const uintptr_t b = game_base(&sz);
    img.base = b; img.size = sz; img.copy = seh_copy;
    for (auto& r : readable_regions(b, sz)) { heal::Range q; q.rva = r.start - b; q.len = r.size; q.exec = r.exec; q.ptr = (const uint8_t*)r.start; img.ranges.push_back(q); }
    img.finish();
    // 2026-12-15: where another mod jumped away from a function the trainer hooks (WingedKliffMenu.asi: damage_apply,
    // move_update), check the exe file's bytes there instead, split in as their own range (scans and reads see them)
    static std::vector<std::vector<uint8_t>> kept;   // the overlay bytes must outlive the image (a few hundred bytes per run)
    for (auto& fb : foreign_jump_file_bytes(512)) {
        kept.push_back(std::move(fb.second)); const std::vector<uint8_t>& v = kept.back(); const size_t at = fb.first, n = v.size();
        for (size_t i = 0; i < img.ranges.size(); ++i) {
            const heal::Range r = img.ranges[i];
            if (at < r.rva || at + n > r.rva + r.len) continue;
            std::vector<heal::Range> parts;
            if (at > r.rva) { heal::Range a = r; a.len = at - r.rva; parts.push_back(a); }
            heal::Range o = r; o.rva = at; o.len = n; o.ptr = v.data(); parts.push_back(o);
            if (at + n < r.rva + r.len) { heal::Range c = r; c.rva = at + n; c.len = r.rva + r.len - (at + n); c.ptr = r.ptr + (c.rva - r.rva); parts.push_back(c); }
            img.ranges.erase(img.ranges.begin() + i); img.ranges.insert(img.ranges.begin() + i, parts.begin(), parts.end());
            break;
        }
    }
    return img;
}
static std::string db_path() { return g_cfg.root + "\\heal_db.json"; }
static std::string db_stamp() {
    std::error_code ec; namespace fs = std::filesystem; const fs::path p = db_path();
    if (!fs::exists(p, ec)) return "";
    return std::to_string(fs::file_size(p, ec)) + "@" + std::to_string(fs::last_write_time(p, ec).time_since_epoch().count());
}
static bool load_db(json& db, std::string& why) {
    std::ifstream f(db_path()); if (!f) { why = "bin\\heal_db.json missing"; return false; }
    try { db = json::parse(f); } catch (std::exception& e) { why = std::string("heal_db.json is not valid JSON: ") + e.what(); return false; }
    if (!db.contains("sigs")) { why = "heal_db.json has no sigs"; return false; }
    return true;
}
static void summarize_locked() {
    if (g_res.is_null()) return;
    int fh = 0, fo = 0; for (auto& f : g_res.value("features", json::array())) (f.value("healed", false) ? fh : fo)++;
    int ph = 0; for (auto& s : g_res.value("sigs", json::array())) if (s.value("healed", false)) ++ph;
    char b[256]; sprintf_s(b, WB_PUBLIC ? "%s: %d features work on this game version, %d not yet; %d/%zu patterns verified"
                                        : "%s: %d features healed automatically, %d off (not on this version yet); %d/%zu patterns verified",
        g_fromCache ? "auto-healed (cached for this exe)" : "auto-healed at this start", fh, fo, ph, g_res.value("sigs", json::array()).size());
    g_state = b;
}

// writes builds[ver].auto (gate cache) without touching anything else in build_gate.json
static void write_gate_cache_locked() {
    const std::string gp = g_cfg.root + "\\build_gate.json";
    json j; { std::ifstream f(gp); if (!f) return; try { j = json::parse(f); } catch (...) { log("[heal] build_gate.json unreadable - auto entry not saved"); return; } }
    if (!j.is_object()) return;
    json a = { {"build_id", game_build_id()}, {"db", db_stamp()}, {"engine", kHealEngineRev}, {"when", (uint64_t)time(nullptr)},
               {"allow_patterns", g_res["allow_patterns"]}, {"itemdef_shift", g_res["itemdef_shift"]}, {"anchors", json::object()},
               {"layouts", json::object()}, {"features", json::array()},
               {"note", "written by the trainer's auto-heal (src/heal.cpp) - only what passed verification; details in heal_report_<ver>.json"} };
    for (auto& kv : g_res["anchors"].items()) if (kv.value().value("ok", false)) a["anchors"][kv.key()] = kv.value()["rva"];
    for (auto& kv : g_res["layouts"].items()) a["layouts"][kv.key()] = kv.value().value("ok", false);
    for (auto& f : g_res["features"]) a["features"].push_back({ {"id", f["id"]}, {"healed", f["healed"]} });
    j["builds"][game_version()]["auto"] = a;
    std::ofstream o(gp); o << j.dump(1);
}

uintptr_t tls_realm_flag();
static json run_now_locked(bool dry) {
    json db; std::string why;
    if (!load_db(db, why)) { if (!dry) { g_state = "auto-heal unavailable: " + why; log("[heal] %s", g_state.c_str()); } return json(); }
    const int oldPrio = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);   // one pass, low priority (PC heat)
    const ULONGLONG t0 = GetTickCount64();
    heal::HealOpts o; o.max_ins = 20;
    if (heal_pretend_unknown()) o.excludeRefs.insert(game_version());   // test: the build's own reference data does not count
    json r;
    heal::g_tls_shift = (int64_t)tls_realm_flag() - 510;   // the verified references all had realm flag 510 (heal_core TLS rule)
    try { r = heal::run_heal(live_image(), db, o, [](const std::string& s) { log("%s", s.c_str()); }); }
    catch (std::exception& e) { r = json(); log("[heal] engine error: %s", e.what()); }
    SetThreadPriority(GetCurrentThread(), oldPrio);
    if (r.is_null()) return r;
    r["ms"] = GetTickCount64() - t0; r["build_id"] = game_build_id(); r["dry_run"] = dry; r["excluded_refs"] = o.excludeRefs;
    for (auto& a : db.value("anchors", json::array())) if (a.contains("data") && r["anchors"].contains(a["id"].get<std::string>())) r["anchors"][a["id"].get<std::string>()]["data"] = a["data"];
    if (!dry) {
        g_db = db; g_res = r; g_ran = true; g_fromCache = false; summarize_locked();
        { std::ofstream f(g_cfg.root + "\\heal_report_" + game_version() + ".json"); f << r.dump(1); }
        // 11-26: a hot-reloaded copy sees the previous copy's kept hooks (the teleport pin setter etc. stay installed by design),
        // so its result can show those as missing: use it for this session, but only a fresh game start writes the per-exe cache.
        if (host_api()) log("[heal] reloaded copy: result used for this session, not cached (the next game start re-checks)");
        else write_gate_cache_locked();
        log("[heal] game %s: %s (%llu ms) - report bin\\heal_report_%s.json", game_version().c_str(), g_state.c_str(), (unsigned long long)r["ms"].get<uint64_t>(), game_version().c_str());
        for (auto& f : r["features"]) log("[heal]   %-6s %s%s", f.value("healed", false) ? "HEALED" : "OFF", f["label"].get<std::string>().c_str(),
                                          f.value("healed", false) || f["reasons"].empty() ? "" : (" - " + f["reasons"][0].get<std::string>()).c_str());
    }
    return r;
}

// Runs (or loads from the cache) once per session when this build needs it. Called from the gate (sigs.cpp) and heal_init.
static void ensure_locked() {
    if (g_ran) return;
    g_ran = true;
    if (!heal_auto_enabled()) { g_state = "auto-heal switched off in config.json"; log("[heal] %s", g_state.c_str()); return; }
    // cached result for this exact exe + db?
    json gate; { std::ifstream f(g_cfg.root + "\\build_gate.json"); if (f) { try { gate = json::parse(f); } catch (...) {} } }
    const json cache = gate.is_object() ? gate.value("builds", json::object()).value(game_version(), json::object()).value("auto", json::object()) : json::object();
    std::ifstream rf(g_cfg.root + "\\heal_report_" + game_version() + ".json");
    json rep; if (rf) { try { rep = json::parse(rf); } catch (...) {} }
    // 1.0.24: a saved result with a feature OFF is checked again at every start. A result saved while another mod had
    // patched that code (or before the game finished unpacking it) otherwise kept the feature off for good, even after
    // the other mod was removed (god mode "not on this version yet" on 2.07.01 with no other mod installed).
    size_t cachedOff = 0;
    if (rep.is_object() && rep.contains("features") && rep["features"].is_array())
        for (auto& f : rep["features"]) if (f.is_object() && !f.value("healed", false)) ++cachedOff;
    if (cachedOff) log("[heal] game %s: the saved auto-heal result has %zu feature(s) off - checking again", game_version().c_str(), cachedOff);
    if (!cachedOff && !cache.empty() && cache.value("build_id", "") == game_build_id() && cache.value("db", "") == db_stamp() && cache.value("engine", 1) == kHealEngineRev && rep.is_object() &&
        rep.value("build_id", "") == game_build_id() && !rep.value("dry_run", false) && (rep.value("excluded_refs", json::array()).empty() == !heal_pretend_unknown())) {
        std::string why; load_db(g_db, why);
        g_res = rep; g_fromCache = true; summarize_locked();
        log("[heal] game %s: using the auto-heal result saved for this exe (%zu patterns, %zu anchors)", game_version().c_str(),
            g_res["allow_patterns"].size(), cache.value("anchors", json::object()).size());
        return;
    }
    log("[heal] game %s is not a hand-ported build - verifying what still matches (read-only, low priority)...", game_version().c_str());
    run_now_locked(false);
}

// ---- API for sigs.cpp / per-file code ------------------------------------------------------------------------------
bool heal_needed() {
    // per-file tables do not know this build, or the gate has no hand-made entry (sigs.cpp decides the latter)
    return !heal_table_build(game_build());
}
json heal_gate_patterns() {   // called inside the gate's call_once
    std::lock_guard<std::recursive_mutex> lk(g_hm); g_needed = true; ensure_locked();
    return g_res.is_object() ? g_res.value("allow_patterns", json::array()) : json::array();
}
// ---- TLS realm slots (2026-11-26: game 1.0.0.3840 moved them +16: realm flag 510 -> 526, server-thread flag 491 -> 507).
// The game marks each thread client / server with a byte at a fixed offset in its TLS block (gs:[0x58] -> [0]). Add-item
// (Trinity inventory.cpp) and pets.cpp switch / check it. Measured once from the game's own code, like tools\tlsflags.py:
// every "mov rax, gs:[0x58]" with the mov reg, imm32 next to it; the most used offset in 0x1C0..0x23F is the realm flag,
// the second most used must be exactly 19 below it (true on 3446..3840) - else the per-version fallback table is used.
static std::atomic<int> g_tlsRealm{0}, g_tlsServer{0}, g_tlsRealmUses{0}, g_tlsServerUses{0};
static std::once_flag g_tlsOnce;
static void tls_scan_range(const uint8_t* p, size_t n, int* counts) {   // counts[0x80] for offsets 0x1C0..0x23F
    __try {
        for (size_t i = 16; i + 64 < n; ++i) {
            if (p[i] != 0x65 || p[i + 1] != 0x48 || p[i + 2] != 0x8B || p[i + 3] != 0x04 || p[i + 4] != 0x25 ||
                p[i + 5] != 0x58 || p[i + 6] || p[i + 7] || p[i + 8]) continue;
            for (size_t k = i - 12; k < i + 48; ++k) {   // mov r32, imm32 (B8+r, optionally after 41) / mov r64, imm32 (48/49 C7 C0+r)
                uint32_t v = 0;
                if (p[k] >= 0xB8 && p[k] <= 0xBF) memcpy(&v, p + k + 1, 4);
                else if (p[k] == 0xC7 && p[k + 1] >= 0xC0 && p[k + 1] <= 0xC7 && (p[k - 1] == 0x48 || p[k - 1] == 0x49)) memcpy(&v, p + k + 2, 4);
                else continue;
                if (v >= 0x1C0 && v < 0x240) ++counts[v - 0x1C0];
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static void tls_measure_once() {
    int counts[0x80] = {};
    size_t sz = 0; const uintptr_t b = game_base(&sz);
    const ULONGLONG t0 = GetTickCount64();
    if (b) for (auto& r : readable_regions(b, sz)) if (r.exec) tls_scan_range((const uint8_t*)r.start, r.size, counts);
    int a = -1, c = -1;
    for (int i = 0; i < 0x80; ++i) { if (a < 0 || counts[i] > counts[a]) { c = a; a = i; } else if (c < 0 || counts[i] > counts[c]) c = i; }
    const int realm = a >= 0 ? 0x1C0 + a : 0, server = c >= 0 ? 0x1C0 + c : 0;
    const bool ok = realm && counts[a] >= 2000 && counts[c] >= 300 && realm - server == 19;
    const int b_ = game_build();
    const int fbRealm = b_ >= 3840 ? 526 : 510, fbServer = b_ >= 3840 ? 507 : 491;   // measured offline (tools\tlsflags.py)
    g_tlsRealm = ok ? realm : fbRealm; g_tlsServer = ok ? server : fbServer;
    g_tlsRealmUses = a >= 0 ? counts[a] : 0; g_tlsServerUses = c >= 0 ? counts[c] : 0;
    log("[heal] TLS realm flag %d, server-thread flag %d (%s: top %d x%d, next %d x%d, %llu ms)", g_tlsRealm.load(), g_tlsServer.load(),
        ok ? "measured from the game's code" : "measurement not conclusive - per-version table", realm, g_tlsRealmUses.load(), server,
        g_tlsServerUses.load(), (unsigned long long)(GetTickCount64() - t0));
}
static void tls_measure() { std::call_once(g_tlsOnce, tls_measure_once); }   // other threads wait for the result
uintptr_t tls_realm_flag() { tls_measure(); return (uintptr_t)g_tlsRealm.load(); }
uintptr_t tls_server_flag() { tls_measure(); return (uintptr_t)g_tlsServer.load(); }

static bool fixed_by_hand(const json& f);
void heal_init() {
    {   // TLS realm slots first (add-item / pets use them); cheap, lowest priority
        const int oldPrio = GetThreadPriority(GetCurrentThread());
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        tls_measure();
        SetThreadPriority(GetCurrentThread(), oldPrio);
    }
    std::lock_guard<std::recursive_mutex> lk(g_hm);
    if (heal_needed()) { g_needed = true; ensure_locked(); }
    else if (!g_needed) g_state = "not needed - hand-ported game version (" + game_version() + ")";
    if (g_needed) std::thread([] {   // once per game start: tell the player which features wait for a trainer update
        Sleep(45000);
        std::vector<std::string> off;
        { std::lock_guard<std::recursive_mutex> lk2(g_hm);
          if (g_res.is_object()) for (auto& f : g_res["features"]) if (!f.value("healed", false) && !fixed_by_hand(f) && !f.value("quiet", false)) off.push_back(f["label"].get<std::string>()); }
        // "quiet" (heal_db): research / unfinished features - in the log and the report, never in the on-screen message
        if (off.empty()) return;
        std::string t = "Game " + game_version() + " - not available yet: "; for (size_t i = 0; i < off.size(); ++i) t += (i ? ", " : "") + off[i];
        log("[heal] %s", t.c_str()); toast(t + std::string(". Everything else is on. ") + (WB_PUBLIC ? "(Settings page)" : "(Bridge > Update status)"));
    }).detach();
}
static uintptr_t gate_rva(const char* id);
uintptr_t heal_rva(const char* id) {
    if (const uintptr_t g = gate_rva(id)) return g;   // 2026-11-26: hand-verified address for this game version wins (build_gate.json rva)
    std::lock_guard<std::recursive_mutex> lk(g_hm);
    if (!g_res.is_object()) return 0;
    const json& a = g_res["anchors"].value(id, json::object());
    return a.value("ok", false) ? (uintptr_t)heal::unhx(a["rva"]) : 0;
}
// 2026-11-06: hand-verified per-build addresses for anchors the heal db cannot find yet: bin\build_gate.json
// builds["1.0.0.<b>"].rva = { "<id>": "0x..." } (read once; callers still byte-check the code before use).
static uintptr_t gate_rva(const char* id) {
    static std::once_flag once; static json map = json::object();
    std::call_once(once, [] {
        try { std::ifstream f(g_cfg.root + "\\build_gate.json"); json j = json::parse(f);
              const std::string ver = "1.0.0." + std::to_string(game_build());
              json e = j.value("builds", json::object()).value(ver, json::object()).value("rva", json::object());
              if (e.is_object()) map = e; if (!map.empty()) log("[heal] %zu hand-verified address(es) for %s from build_gate.json", map.size(), ver.c_str());
        } catch (...) {}
    });
    if (heal_pretend_unknown() || !map.contains(id) || !map[id].is_string()) return 0;
    return (uintptr_t)strtoull(map[id].get<std::string>().c_str(), nullptr, 16);
}
uintptr_t build_rva(const char* id, std::initializer_list<std::pair<int, uintptr_t>> known) {
    const int b = game_build();
    if (heal_table_build(b)) for (auto& k : known) if (k.first == b) return k.second;
    if (const uintptr_t g = gate_rva(id)) return g;
    return heal_rva(id);
}
// data sanity for healed globals (runtime only): "ptr" = holds a readable pointer, "table:lo:hi" = StaticInfo manager
// with lo..hi rows and a readable row 0 name. Retried at most every 3 s until it passes once.
static bool data_ok_locked(const std::string& id, uintptr_t g, const std::string& spec, std::string& why) {
    uintptr_t m = 0; uint64_t probe = 0;
    if (!read_as(g, m) || m < 0x10000) { why = "global is empty (game data not loaded yet?)"; return false; }
    if (spec == "ptr") { if (!read_as(m, probe)) { why = "pointer not readable"; return false; } return true; }
    if (spec.rfind("table:", 0) == 0) {
        unsigned lo = 0, hi = 0; sscanf_s(spec.c_str() + 6, "%u:%u", &lo, &hi);
        uint32_t cnt = 0; uintptr_t rows = 0, r0 = 0, w = 0, c = 0; char nm[64] = {};
        if (!read_as(m + 8, cnt) || cnt < lo || cnt > hi) { why = "row count " + std::to_string(cnt) + " outside " + std::to_string(lo) + ".." + std::to_string(hi); return false; }
        if (!read_as(m + 0x58, rows) || rows < 0x10000 || !read_as(rows, r0) || r0 < 0x10000 || !read_as(r0, w) || w < 0x10000 || !read_as(w, c) || c < 0x10000 ||
            !safe_read(c, nm, sizeof nm - 1) || nm[0] <= 0x20 || nm[0] >= 0x7F) { why = "row 0 name not readable"; return false; }
        return true;
    }
    return true;
}
uintptr_t heal_global(const char* id) {
    const uintptr_t r = heal_rva(id); if (!r) return 0;
    std::lock_guard<std::recursive_mutex> lk(g_hm);
    const std::string spec = g_res["anchors"][id].value("data", "");
    if (spec.empty() || g_dataOk[id]) return r;
    const ULONGLONG now = GetTickCount64(); if (now - g_dataAt[id] < 3000) return 0; g_dataAt[id] = now;
    std::string why;
    if (data_ok_locked(id, game_base() + r, spec, why)) { g_dataOk[id] = true; g_dataFail.erase(id); log("[heal] %s data check passed (%s)", id, spec.c_str()); return r; }
    g_dataFail[id] = why; return 0;
}
// 3479 field offset -> offset on this game (table rows moved field by field on 1.0.0.3840). Hand-ported builds: unchanged.
// Uses the heal's by-name field map ("remap" layouts); offsets inside a field (size > 1) keep their distance to its start.
// false = not mapped -> the caller must not touch that field.
bool heal_fo_try(const char* st, uintptr_t ref, uintptr_t& out) {
    if (heal_table_build(game_build())) { out = ref; return true; }
    std::lock_guard<std::recursive_mutex> lk(g_hm);
    if (!g_res.is_object()) return false;
    const json& lv = g_res["layouts"].value(st, json::object());
    if (!lv.value("ok", false) || !lv.contains("map")) return false;
    if (ref >= 8 && ref < 0xC && tbl_lazy()) { out = ref - 8; return true; }   // row key u32: +8 up to 3576, +0 on 3840 (+4 = _staticInfoIndex)
    for (auto& e : lv["map"]) {
        const int64_t b = e[0].get<int64_t>(), now = e[1].get<int64_t>(), sz = e[2].get<int64_t>();
        if ((int64_t)ref >= b && (int64_t)ref < b + std::max<int64_t>(sz, 1)) { out = (uintptr_t)(now + ((int64_t)ref - b)); return true; }
    }
    return false;
}
uintptr_t heal_fo(const char* st, uintptr_t ref) {
    uintptr_t o = 0; if (heal_fo_try(st, ref, o)) return o;
    static std::mutex m; static std::set<std::string> told; std::lock_guard<std::mutex> lk(m);
    const std::string k = std::string(st) + "+" + hexstr(ref);
    if (told.insert(k).second) log("[heal] field %s not mapped on this game version - left at its 3479 offset (feature should be off)", k.c_str());
    return ref;
}
bool heal_layout_ok(const char* st) {
    std::lock_guard<std::recursive_mutex> lk(g_hm);
    return g_res.is_object() && g_res["layouts"].value(st, json::object()).value("ok", false);
}
int heal_itemdef_shift() {   // -1 = not verified
    std::lock_guard<std::recursive_mutex> lk(g_hm);
    if (!g_res.is_object() || !g_res["itemdef_shift"].is_number()) return -1;
    return g_res["itemdef_shift"].get<int>();
}

// ---- ItemInfo data probe: which field shift gives plausible icon/group vectors + storage ids on live rows -----------
static int g_probe = 0;            // 0 not run, 1 agrees, -1 disagrees, 2 table not readable yet
static json g_probeInfo;
static ULONGLONG g_probeAt = 0;
static bool vec_ok(uintptr_t a) {
    uintptr_t v[3] = {}; if (!safe_read(a, v, sizeof v)) return false;
    if (!v[0]) return !v[1] && !v[2];
    if (v[0] <= 0x10000 || (v[0] & 7)) return false;
    if (v[0] <= v[1] && v[1] <= v[2] && v[1] - v[0] < 0x10000 && (v[1] - v[0]) % 8 == 0) return true;   // {begin, end, cap}
    const uint32_t n = (uint32_t)v[1], cap = (uint32_t)(v[1] >> 32);                                      // {ptr, u32 count, u32 cap}
    return n <= cap && cap < 0x10000;   // 2026-11-06: ItemInfo vectors are {ptr,n,cap} (live 3576: shift 8 scored 240/240)
}
json heal_itemdef_probe(bool force) {
    std::lock_guard<std::recursive_mutex> lk(g_hm);
    const ULONGLONG now = GetTickCount64();
    if (!force && (g_probe == 1 || g_probe == -1 || now - g_probeAt < 5000)) return g_probeInfo;
    g_probeAt = now;
    const uintptr_t g = trinity::game::Inventory::FindTableGlobal("iteminfo");
    uintptr_t m = 0, rows = 0; uint32_t cnt = 0;
    if (!g || !read_as(g, m) || m < 0x10000 || !read_as(m + 8, cnt) || cnt < 3000 || cnt > 60000 || !read_as(m + 0x58, rows) || rows < 0x10000) {
        g_probe = 2; g_probeInfo = { {"state", "ItemInfo table not readable yet"} }; return g_probeInfo; }
    std::vector<uintptr_t> r; for (uint32_t i = 0; i < cnt && r.size() < 240; i += std::max<uint32_t>(1, cnt / 240)) { uintptr_t x = 0; if (read_as(rows + 8ull * i, x) && x > 0x10000) r.push_back(x); }
    int stride = 0; for (uint32_t i = 0; i + 1 < 32 && i + 1 < cnt; ++i) { uintptr_t a = 0, b = 0; if (read_as(rows + 8ull * i, a) && read_as(rows + 8ull * (i + 1), b) && b - a == 0x280) ++stride; }
    json sc = json::object(); int best = -1, bestN = -1, second = -1;
    for (int s : { 0, 8, 16, 24 }) {
        int n = 0;
        for (uintptr_t x : r) { uint16_t st = 0xFFFF; if (vec_ok(x + 0x108 + s) && vec_ok(x + 0x1F0 + s) && read_as(x + 0x240 + s, st) && st < 64) ++n; }
        sc[std::to_string(s)] = n;
        if (n > bestN) { second = bestN; bestN = n; best = s; } else if (n > second) second = n;
    }
    const int code = g_res.is_object() && g_res["itemdef_shift"].is_number() ? g_res["itemdef_shift"].get<int>() : -1;
    const bool agree = best == code && bestN >= (int)r.size() * 8 / 10 && bestN > second && stride >= 12;   // rows come in chunks: some neighbours are not 0x280 apart
    g_probe = agree ? 1 : -1;
    g_probeInfo = { {"state", agree ? "agrees" : "DISAGREES"}, {"rows", cnt}, {"sampled", r.size()}, {"row_stride_0x280", stride}, {"score_by_shift", sc}, {"data_shift", best}, {"code_shift", code} };
    log("[heal] ItemInfo data probe: %s", g_probeInfo.dump().c_str());
    return g_probeInfo;
}
bool itemdef_verified() {
    if (heal_table_build(game_build()) || (game_build() >= 3446 && game_build() < 3527 && !heal_pretend_unknown())) return true;
    if (heal_itemdef_shift() < 0) return false;
    heal_itemdef_probe(false);
    std::lock_guard<std::recursive_mutex> lk(g_hm);
    return g_probe == 1;   // data probe must agree (table must be loaded) before anything writes ItemInfo
}

// ---- doorways ------------------------------------------------------------------------------------------------------
// a feature the heal left off, but every reason names a signature that was re-found by hand for this version
static bool fixed_by_hand(const json& f) {
    if (f.value("healed", false) || !f.contains("reasons") || f["reasons"].empty()) return false;
    for (auto& r : f["reasons"]) {
        const std::string t = r.is_string() ? r.get<std::string>() : std::string();
        const size_t c = t.find(':');
        if (c == std::string::npos) return false;
        const std::string id = t.substr(0, c);
        if (!sig_gate_hand_name(id) && !gate_rva(id.c_str())) return false;   // hand-verified address (build_gate rva) counts too
    }
    return true;
}
#ifndef WB_PUBLIC
#define WB_PUBLIC 1
#endif
static const char* feature_state(const json& f) { return f.value("healed", false) ? "Healed automatically" : fixed_by_hand(f) ? "Fixed for this version" : (WB_PUBLIC ? "Not on this version yet" : "Off (not on this version yet)"); }   // public build: player wording

json heal_call(const std::string& fn, const json& a) {
    if (fn == "heal.status") {
        std::lock_guard<std::recursive_mutex> lk(g_hm);
        json feats = json::array();
        if (g_res.is_object()) for (auto& f : g_res["features"]) feats.push_back({ {"feature", f["label"]}, {"state", feature_state(f)}, {"reasons", f["reasons"]}, {"quiet", f.value("quiet", false)} });
        json df = json::object(); for (auto& kv : g_dataFail) df[kv.first] = kv.second;
        return ok({ {"game", game_version()}, {"build_id", game_build_id()}, {"auto_heal", heal_auto_enabled()}, {"needed", g_needed}, {"state", g_state},
                    {"pretend_unknown", heal_pretend_unknown()}, {"from_cache", g_fromCache}, {"itemdef_shift", g_res.is_object() ? g_res["itemdef_shift"] : json(nullptr)},
                    {"itemdef_probe", g_probeInfo}, {"data_checks_failing", df}, {"features", feats}, {"gate", sig_gate_status()["reason"]} });
    }
    if (fn == "heal.report") {
        std::lock_guard<std::recursive_mutex> lk(g_hm);
        if (!g_res.is_object()) return fail("NOT_RUN", "auto-heal has not run this session (" + g_state + ")");
        json r = g_res; if (!a.value("full", false)) { json s = json::array(); for (auto& e : r["sigs"]) if (!e.value("healed", false)) s.push_back(e); r["sigs_off"] = s; r.erase("sigs"); }
        return ok(r);
    }
    if (fn == "heal.probe") return ok(heal_itemdef_probe(true));
    if (fn == "heal.dry_run") {   // live re-check, reporting only (no gate/cache change). Our own installed hooks hide those prologues.
        std::lock_guard<std::recursive_mutex> lk(g_hm);
        json r = run_now_locked(true); if (r.is_null()) return fail("NO_DB", "heal_db.json missing or invalid");
        json s = json::array(); for (auto& e : r["sigs"]) if (!e.value("healed", false)) s.push_back(e); r["sigs_off"] = s; r.erase("sigs");
        r["note"] = "dry run on the live image: functions the trainer already hooked show as off here (their first bytes are our jump)";
        return ok(r);
    }
    return fail("UNKNOWN", "heal.status | heal.report {full} | heal.probe | heal.dry_run");
}


// ---- panel: Bridge tab -> Update status ----------------------------------------------------------------------------
void heal_draw_status() {
    json st; { std::lock_guard<std::recursive_mutex> lk(g_hm); st = { {"state", g_state}, {"res", g_res}, {"needed", g_needed} }; }
    ImGui::TextWrapped(tr("Game %s - %s"), game_version().c_str(), tr_msg(st["state"].get<std::string>()).c_str());
    static int s_auto = -1; if (s_auto < 0) s_auto = heal_auto_enabled() ? 1 : 0;
    bool on = s_auto == 1;
    if (ImGui::Checkbox(tr("Auto-heal on unknown game versions (applies at the next game start)"), &on)) {
        s_auto = on ? 1 : 0;
        json j = read_cfg(); j["auto_heal"] = on; std::ofstream f(g_cfg.root + "\\config.json"); f << j.dump(2);
        log("[heal] auto_heal set to %s in config.json", on ? "true" : "false");
    }
    if (!st["res"].is_object()) { ImGui::TextDisabled("%s", tr("Nothing to heal: this game version was ported by hand (or auto-heal is off).")); return; }
    for (auto& f : st["res"]["features"]) {
        const bool h = f.value("healed", false) || fixed_by_hand(f);
        ImGui::TextColored(ui::rgbv(h ? ui::kGreen : ui::kAmber), "%s", tr(feature_state(f)));
        ImGui::SameLine(ui::S(190)); ImGui::TextUnformatted(tr(f["label"].get<std::string>()).c_str());
        if (!h && !f["reasons"].empty() && ImGui::IsItemHovered()) {
            std::string t; for (auto& r : f["reasons"]) t += r.get<std::string>() + "\n";
            ImGui::SetTooltip("%s", t.c_str());
        }
    }
    ImGui::TextDisabled(tr("Hover an Off line for the reason. Full report: bin\\heal_report_%s.json (ENGINE.CALL heal.report)"), game_version().c_str());
}

} // namespace wb
