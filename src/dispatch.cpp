// Crimson Bridge - camp dispatch missions ("FactionOperation"), hand-written client module (hot-reloadable).
// Research: analysis\dispatch\REPORT.md; offsets re-checked live on exe 1.0.0.3479 (2026-11-01, analysis\features3\g4-g6.py).
//
//   Finish missions now : skips the in-game clock FORWARD (World::AdvanceTimeOfDayHours, the Camp tab "+N h" path,
//                         confirmed by RipXic: missions finish and pay out). The per-mission remaining time is not
//                         mapped yet (node record offsets of _operationGotoEndTimeRaw unknown), so the skip is a fixed,
//                         configurable number of hours (default 24, 1-72). It moves the WHOLE world clock.
//   short_missions      : static table write. FactionNodeInfo +0xC0 _factionScheduleInfoList {entry*, u32 n} holds
//                         FactionScheduleInfo entries INLINE, stride 0x120; +0xAC _operationDay (u32, in-game days).
//                         Every value > 1 becomes 1; originals kept and restored on off / all-off / retire.
//                         Live 3479 survey: 1260 nodes, 951 schedule rows, ALL already _operationDay = 1, so on this
//                         game version the toggle changes nothing (it says so) - it is kept for future data.
//   FactionNodeInfoManager: game+0x71BA698 on 3479 (validated: row 0 'Node_Her_Temporary_Camp', 1260 rows); other
//                         builds scan the static-manager pointer block for a manager whose rows are named Node_*.
// AI doorway: ENGINE.CALL dispatch.status | dispatch.finish {hours} | dispatch.config {skip_hours, short}
#include "common.h"
#include <map>
#include <mutex>
#include <fstream>
#include <algorithm>
#include "trinity/game/world.h"

namespace wb {
using trinity::game::World;

static constexpr uintptr_t kFNI_Global3479 = 0x71BA698, kFNI_Global3527 = 0x71C1938;   // FactionNodeInfoManager* (3479 live; 3527: 86 refs = 3479, and found live by the scan below)
// 3479 offsets, translated by field name on newer games (heal.cpp heal_fo). 3840: schedule list 0xC8, entries 0x128 bytes, day 0xB4
#define kFNI_Sched (heal_fo("FactionNodeInfo", 0xC0))                                  // _factionScheduleInfoList
#define kFSI_Day (heal_fo("FactionScheduleInfo", 0xAC))                                // _operationDay
#define kFSI_Stride (0x120 + heal_fo("FactionScheduleInfo", 0x118) - 0x118)             // entry size (last field _operationStringKey)
static std::recursive_mutex g_dm;
static std::atomic<int> g_skipHours{24};
static std::map<uintptr_t, uint32_t> g_day_orig;            // address of _operationDay -> original value
static int g_sched_rows = 0, g_sched_long = 0;

// ---------------------------------------------------------------- FactionNodeInfo table (shared with places.cpp)
static std::string row_name_at(uintptr_t r) {
    uintptr_t w = 0, c = 0; char b[96]{};
    if (!r || !tbl_row_w(r, w) || w < 0x10000 || !read_as(w, c) || c < 0x10000 || !safe_read(c, b, sizeof b - 1)) return {};
    size_t n = strnlen(b, sizeof b - 1);
    for (size_t i = 0; i < n; ++i) if (b[i] < 0x20 || b[i] > 0x7E) return {};
    return std::string(b, n);
}
static bool valid_node_mgr(uintptr_t mgr, uint32_t* cntOut, uintptr_t* rowsOut) {
    uint32_t cnt = 0; uintptr_t rows = 0, r0 = 0, r1 = 0;
    if (mgr < 0x10000000 || !read_as(mgr + 8, cnt) || cnt < 300 || cnt > 20000 || !read_as(mgr + 0x58, rows) || rows < 0x10000000) return false;
    if (!read_as(rows, r0) || !read_as(rows + 8, r1)) return false;
    if (row_name_at(r0).rfind("Node_", 0) != 0 || row_name_at(r1).rfind("Node_", 0) != 0) return false;
    if (cntOut) *cntOut = cnt; if (rowsOut) *rowsOut = rows;
    return true;
}
// returns the manager or 0; caches the global's address
uintptr_t faction_node_mgr(uint32_t* cnt, uintptr_t* rows, std::string* why) {
    static std::atomic<uintptr_t> s_global{0};
    const uintptr_t base = game_base();
    if (!base) { if (why) *why = "game module not found"; return 0; }
    auto try_global = [&](uintptr_t g) -> uintptr_t { uintptr_t m = 0; return g && read_as(g, m) && valid_node_mgr(m, cnt, rows) ? m : 0; };
    if (uintptr_t m = try_global(s_global.load())) return m;
    if (const uintptr_t lz = tbl_compat_global("factionnodeinfo")) if (uintptr_t m = try_global(lz)) { s_global = lz; return m; }   // 3840+: lazy-style table (tables.cpp)
    const std::string id = game_build_id();
    if (id.substr(0, id.find('|')) == "1.0.0.3479") if (uintptr_t m = try_global(base + kFNI_Global3479)) { s_global = base + kFNI_Global3479; return m; }
    if (id.substr(0, id.find('|')) == "1.0.0.3527" && !heal_pretend_unknown()) if (uintptr_t m = try_global(base + kFNI_Global3527)) { s_global = base + kFNI_Global3527; return m; }
    if (!heal_table_build(game_build())) if (const uintptr_t r = heal_rva("dispatch.fni")) if (uintptr_t m = try_global(base + r)) { s_global = base + r; log("[dispatch] FactionNodeInfoManager global from the auto-heal: game+%llx", (unsigned long long)r); return m; }
    // other builds: the static-info manager pointers sit together in .data (game+0x71B7Bxx item/character, 0x71BA6xx faction)
    static ULONGLONG s_last = 0; const ULONGLONG now = GetTickCount64();
    if (now - s_last > 15000) {
        s_last = now;
        uintptr_t lo = base + 0x71A0000, hi = base + 0x71D0000;
        if (const uintptr_t ig = tbl_global_addr("iteminfo")) { lo = ig - 0x40000; hi = ig + 0x40000; }   // 3840+: the manager globals sit near the item table's
        for (uintptr_t g = lo; g < hi; g += 8) {
            uintptr_t m = 0; if (!read_as(g, m) || m < 0x10000000 || (m >= base && m < base + 0x10000000)) continue;
            if (valid_node_mgr(m, cnt, rows)) { s_global = g; log("[dispatch] FactionNodeInfoManager global found at game+%llx", (unsigned long long)(g - base)); return m; }
        }
    }
    if (why) *why = "FactionNodeInfo table not found on this game version";
    return 0;
}
std::string faction_node_name(uintptr_t row) { return row_name_at(row); }

// ---------------------------------------------------------------- short missions (static, restorable)
template <class F> static int for_each_schedule(F&& f, int* bad) {
    uint32_t cnt = 0; uintptr_t rows = 0; int n = 0;
    if (!faction_node_mgr(&cnt, &rows, nullptr)) return -1;
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t r = 0, p = 0; uint32_t k = 0;
        if (!read_as(rows + 8ull * i, r) || r < 0x10000000 || !read_as(r + kFNI_Sched, p) || !read_as(r + kFNI_Sched + 8, k) || !p || !k) continue;
        if (k > 64 || p < 0x10000000) { if (bad) ++*bad; continue; }
        for (uint32_t j = 0; j < k; ++j) {
            const uintptr_t e = p + kFSI_Stride * j; uint8_t type = 0xFF; uint32_t day = 0;
            if (!read_as(e, type) || !read_as(e + kFSI_Day, day)) { if (bad) ++*bad; continue; }
            if (type > 16 || day > 3650) { if (bad) ++*bad; continue; }
            f(e + kFSI_Day, day); ++n;
        }
    }
    return n;
}
static void short_restore_locked() {
    int n = 0; for (auto& kv : g_day_orig) if (gated_write(kv.first, &kv.second, 4, "feature:short_missions")) ++n;
    if (!g_day_orig.empty()) log("[dispatch] short missions: %d schedule rows restored", n);
    g_day_orig.clear();
}
bool dispatch_short_enable(std::string& err) {
    std::lock_guard<std::recursive_mutex> lk(g_dm);
    if (tx_active()) { err = "the game is saving - try again in a second"; return false; }
    short_restore_locked();
    std::map<uintptr_t, uint32_t> found; int bad = 0;
    const int rows = for_each_schedule([&](uintptr_t a, uint32_t d) { if (d > 1) found[a] = d; }, &bad);
    if (rows < 0) { err = "FactionNodeInfo table not found on this game version"; return false; }
    if (bad > 3) { err = "schedule rows look wrong on this build (" + std::to_string(bad) + " odd entries) - nothing changed"; return false; }
    g_sched_rows = rows; g_sched_long = (int)found.size();
    const uint32_t one = 1; int n = 0;
    for (auto& kv : found) if (gated_write(kv.first, &one, 4, "feature:short_missions")) { g_day_orig[kv.first] = kv.second; ++n; }
    log("[dispatch] short missions ON: %d of %d schedule rows set to 1 day", n, rows);
    toast(n ? "Short missions: " + std::to_string(n) + " mission types now take 1 in-game day (new missions only)"
            : "Short missions: all " + std::to_string(rows) + " mission types already take 1 in-game day - nothing to shorten");
    return true;
}
void dispatch_short_disable() { std::lock_guard<std::recursive_mutex> lk(g_dm); short_restore_locked(); }

// ---------------------------------------------------------------- finish missions now (clock skip forward)
static std::string cfg_path() { return g_cfg.root + "\\dispatch.json"; }
static void load_cfg() {
    static bool done = false; if (done) return; done = true;
    std::ifstream f(cfg_path()); if (!f) return; json j; try { f >> j; } catch (...) { return; }
    g_skipHours = std::clamp(j.value("skip_hours", 24), 1, 72);
}
static void save_cfg() { std::ofstream(cfg_path()) << json({ {"skip_hours", g_skipHours.load()} }).dump(1); }
int dispatch_skip_hours() { load_cfg(); return g_skipHours; }
void dispatch_set_skip_hours(int h) { load_cfg(); g_skipHours = std::clamp(h, 1, 72); save_cfg(); }

json dispatch_finish(int hours) {
    load_cfg();
    if (hours <= 0) hours = g_skipHours;
    hours = std::clamp(hours, 1, 72);                          // forward only, never backward (backward resets missions)
    int d0 = 0, h0 = 0, m0 = 0, d1 = 0, h1 = 0, m1 = 0;
    if (!World::GetCurrentTimeOfDay(&d0, &h0, &m0)) return fail("NOT_READY", "the in-game clock is not found yet (load into the world)");
    if (!World::AdvanceTimeOfDayHours(hours)) return fail("FAILED", "could not move the clock");
    World::GetCurrentTimeOfDay(&d1, &h1, &m1);
    const int moved = (d1 * 24 + h1) - (d0 * 24 + h0);
    log("[dispatch] finish missions: clock +%d h (day %d %02d:%02d -> day %d %02d:%02d)", hours, d0, h0, m0, d1, h1, m1);
    toast("Clock +" + std::to_string(hours) + " h - running dispatch missions are done. Claim them at the camp.");
    return ok({ {"hours", hours}, {"moved_hours", moved}, {"before", { {"day", d0}, {"hour", h0}, {"minute", m0} }},
                {"after", { {"day", d1}, {"hour", h1}, {"minute", m1} }},
                {"note", "fixed skip (per-mission remaining time is not readable yet); the whole world clock moved forward"} });
}

json dispatch_call(const std::string& fn, const json& a) {
    load_cfg();
    if (fn == "dispatch.finish") return dispatch_finish(a.contains("hours") ? (a["hours"].is_string() ? atoi(a["hours"].get<std::string>().c_str()) : a["hours"].get<int>()) : 0);
    if (fn == "dispatch.config") {
        if (a.contains("skip_hours")) dispatch_set_skip_hours(a["skip_hours"].is_string() ? atoi(a["skip_hours"].get<std::string>().c_str()) : a["skip_hours"].get<int>());
        if (a.contains("short")) { json r = feature_set("short_missions", a["short"]); if (!r.value("ok", false)) return r; }
    } else if (fn != "dispatch.status") return fail("NOT_FOUND", "no dispatch call '" + fn + "'");
    const bool on = feature_on("short_missions");
    std::lock_guard<std::recursive_mutex> lk(g_dm);
    std::map<uint32_t, int> hist; int bad = 0;
    const int rows = for_each_schedule([&](uintptr_t, uint32_t d) { ++hist[d]; }, &bad);
    json h = json::object(); for (auto& kv : hist) h[std::to_string(kv.first)] = kv.second;
    uint32_t cnt = 0; std::string why; const uintptr_t mgr = faction_node_mgr(&cnt, nullptr, &why);
    int d = 0, hh = 0, m = 0; const bool clk = World::GetCurrentTimeOfDay(&d, &hh, &m);
    json j = { {"short_missions_on", on}, {"rows_changed", g_day_orig.size()}, {"schedule_rows", rows}, {"odd_rows", bad},
               {"operation_day_histogram", h}, {"faction_nodes", cnt}, {"node_table", hexstr(mgr)},
               {"skip_hours", g_skipHours.load()}, {"remaining_time_readable", false} };
    if (!mgr) j["why"] = why;
    if (clk) j["clock"] = { {"day", d}, {"hour", hh}, {"minute", m} };
    return ok(j);
}

void dispatch_all_off() { std::lock_guard<std::recursive_mutex> lk(g_dm); short_restore_locked(); }
}  // namespace wb
