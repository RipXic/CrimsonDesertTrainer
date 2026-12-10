// Crimson Bridge - Super invisibility (hand-written, client module, hot-reloadable). Research: analysis\stealth\REPORT.md.
// Uses the game's OWN stealth data: the sense ranges every creature uses to notice you. Static tables only, every
// original kept, every write through gated_write; off / features_all_off / engine_all_off / engine_retire put back
// exactly what was found.
//
//   DetectInfo        (44 rows, 0x50): +0x08 u16 key, +0x14 _targetLostDistance, +0x18 DetectSenseData (0x38).
//   DetectDetailInfo  (19 rows, keyed like DetectInfo): +0x08 u16 key, +0x10 64 x DetectSenseData (0x38 each) =
//                     the per-situation ranges (sneaking 3.5 m / walking / running / alerted 35 m ...). This is the
//                     table ghost_mode never touched - why ghost mode only half worked.
//   DetectSenseData   floats: +0x00 sight distance, +0x04/+0x08 view angle min/max (rad), +0x0C near distance,
//                     +0x10 all-around distance, +0x14 far distance, +0x18/+0x1C height min/max,
//                     +0x20 global-detect distance (-1 = none), +0x24/+0x25 flag bytes (0/1).
//   Distances (+0x00 +0x0C +0x10 +0x14, +0x20 when > 0, row +0x14 target-lost) -> 0.05 m. Angles, heights and
//   flags are left alone. Every block is validated (symmetric angle, height window, flag bytes) before writing;
//   a row with a block that doesn't look like sense data is skipped and reported.
//
//   Groups (by DetectInfo row name; detail rows map through their key):
//     people  : Npc*, Monster*, Boss, NpcVehicle            (default on)
//     animals : WildAnimal*, Animal_*, Bird, Fish*, LandSpider*, Turtle   (default on - wild horses = WildAnimal_*)
//     objects : Object_*, Defence_Default (turrets, traps, quest detect objects)  (default OFF - quest triggers)
//     Pet / Pet_Bird are never touched (your own companions).
// AI doorway: ENGINE.CALL stealth.status {row} / stealth.config {on, people, animals, objects}.
#include "common.h"
#include <map>
#include <mutex>
#include <vector>
#include <fstream>
#include <cmath>
#include "trinity/game/inventory.h"

namespace wb {
std::string game_build_id();
json feature_set(const std::string& name, const json& value);
bool feature_on(const std::string& name);

namespace {
#define kRowKey (heal_fo("DetectInfo", 0x08))   // row key: +8 up to 3576, +0 on 3840
#define kDI_Lost (heal_fo("DetectInfo", 0x14))    // _targetLostDistance (0x10 on 3840)
#define kDI_Sense (heal_fo("DetectInfo", 0x18))   // _detectSenseData (same)
#define kDI_Gap (kDI_Sense - kDI_Lost)             // 4 up to 3576, 8 on 3840 (the bytes between are copied unchanged)
constexpr uintptr_t kDI_Detail3840 = 0x50;          // _detectDetailData: pointer to the row's 64 detail blocks (3840+)
constexpr uintptr_t kDD_First = 0x10, kSenseSize = 0x38;
constexpr uint32_t kDD_Blocks = 64;
const uintptr_t kSenseDist[] = { 0x00, 0x0C, 0x10, 0x14 };
constexpr float kTiny = 0.05f;

std::recursive_mutex g_m;
struct Patch { uintptr_t addr = 0; std::vector<uint8_t> orig, now; std::string row; };
std::vector<Patch> g_patches;               // what is applied right now (originals for restore)
bool g_people = true, g_animals = true, g_objects = false;
uintptr_t g_di_mgr = 0, g_dd_mgr = 0;
std::string g_last_err;
json g_last_apply = json::object();

std::string cfg_file() { return g_cfg.root + "\\stealth.json"; }
void load_cfg() {
    std::ifstream f(cfg_file()); if (!f) return;
    try { json j = json::parse(f); g_people = j.value("people", true); g_animals = j.value("animals", true); g_objects = j.value("objects", false); } catch (...) {}
}
void save_cfg() { std::ofstream f(cfg_file(), std::ios::trunc); f << json{ {"people", g_people}, {"animals", g_animals}, {"objects", g_objects} }.dump(); }

std::string read_cstr(uintptr_t p, size_t maxn = 64) {
    char b[80] = {}; if (p < 0x10000 || maxn >= sizeof b) return "";
    if (!safe_read(p, b, maxn)) { for (size_t i = 0; i < maxn; ++i) if (!safe_read(p + i, b + i, 1)) break; }
    b[maxn] = 0; for (size_t i = 0; i < maxn; ++i) { if (!b[i]) break; if ((unsigned char)b[i] < 32 || (unsigned char)b[i] > 126) return ""; }
    return b;
}
std::string row_name(uintptr_t r) { uintptr_t a = 0, s = 0; if (!tbl_row_w(r, a) || a < 0x10000 || !read_as(a, s)) return ""; return read_cstr(s); }   // name holder: row+0, table slot on 3840

struct Tbl { uintptr_t mgr = 0, defs = 0; uint32_t cnt = 0; };
bool tbl_of(uintptr_t mgr, Tbl& t, uint32_t maxRows) {
    t = {}; if (mgr < 0x10000) return false;
    uint32_t c = 0; uintptr_t d = 0;
    if (!read_as(mgr + 8, c) || !c || c > maxRows || !read_as(mgr + 0x58, d) || d < 0x10000) return false;
    t.mgr = mgr; t.defs = d; t.cnt = c; return true;
}
uintptr_t row_at(const Tbl& t, uint32_t i) { uintptr_t r = 0; return read_as(t.defs + 8ull * i, r) && r >= 0x10000 ? r : 0; }

bool is_class(uintptr_t obj, const char* want) { return rtti_class_of(obj) == want; }

// DetectInfoManager via the trainer's usual string anchor; DetectDetailInfoManager via its own anchor, else by
// looking for the object next to DetectInfoManager (the static-info managers sit together on the heap; on 3479
// DetectDetailInfoManager is 0x5A0 bytes before DetectInfoManager).
bool resolve(std::string& err) {
    if (tbl_lazy()) {   // 1.0.0.3840+: DetectDetailInfo is gone - each DetectInfo row points to its 64 detail blocks (+0x50)
        uintptr_t g = trinity::game::Inventory::FindTableGlobal("detectinfo"), m = 0;
        // game 2.07 (3999) stripped the manager's RTTI name: the lazy-table layer found the table itself (44 rows on 2.07)
        uint32_t n_ = 0;
        const bool ok_ = g && read_as(g, m) && (is_class(m, "pa::DetectInfoManager") ||
                         (game_build() >= 3999 && read_as(m + 8, n_) && n_ >= 8 && n_ <= 4096));
        if (!ok_) { err = "detection table not found"; return false; }
        g_di_mgr = m; g_dd_mgr = 0; return true;
    }
    if (g_di_mgr && is_class(g_di_mgr, "pa::DetectInfoManager") && g_dd_mgr && is_class(g_dd_mgr, "pa::DetectDetailInfoManager")) return true;
    g_di_mgr = g_dd_mgr = 0;
    uintptr_t g = trinity::game::Inventory::FindTableGlobal("detectinfo"), m = 0;
    if (!g || !read_as(g, m) || !is_class(m, "pa::DetectInfoManager")) { err = "detection table not found"; return false; }
    g_di_mgr = m;
    g = trinity::game::Inventory::FindTableGlobal("detectdetailinfo");
    if (g && read_as(g, m) && is_class(m, "pa::DetectDetailInfoManager")) { g_dd_mgr = m; return true; }
    size_t gsz = 0; const uintptr_t gb = game_base(&gsz);
    const uintptr_t lo = (g_di_mgr & ~uintptr_t(0xFFF)) - 0x8000, hi = lo + 0x10000;
    std::vector<uint64_t> page(0x1000 / 8);
    for (uintptr_t a = lo; a < hi && !g_dd_mgr; a += 0x1000) {
        if (!safe_read(a, page.data(), 0x1000)) continue;
        for (size_t k = 0; k < page.size(); ++k) {
            const uint64_t v = page[k]; if (v < gb || v >= gb + gsz) continue;
            if (is_class(a + 8 * k, "pa::DetectDetailInfoManager")) { g_dd_mgr = a + 8 * k; break; }
        }
    }
    if (!g_dd_mgr) { err = "detection detail table not found"; return false; }
    log("[stealth] DetectInfoManager %s, DetectDetailInfoManager %s", hexstr(g_di_mgr).c_str(), hexstr(g_dd_mgr).c_str());
    return true;
}

enum Group { G_SKIP = 0, G_PEOPLE, G_ANIMALS, G_OBJECTS };
const char* group_name(Group g) { return g == G_PEOPLE ? "people" : g == G_ANIMALS ? "animals" : g == G_OBJECTS ? "objects" : "skip"; }
bool starts(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
Group group_of(const std::string& n) {
    if (n.empty() || starts(n, "Pet")) return G_SKIP;
    if (starts(n, "Npc") || starts(n, "Monster") || n == "Boss") return G_PEOPLE;
    if (starts(n, "WildAnimal") || starts(n, "Animal_") || n == "Bird" || starts(n, "Fish") || starts(n, "LandSpider") || n == "Turtle") return G_ANIMALS;
    if (starts(n, "Object_") || starts(n, "Defence")) return G_OBJECTS;
    return G_SKIP;   // unknown new row: leave it alone
}
bool group_on(Group g) { return (g == G_PEOPLE && g_people) || (g == G_ANIMALS && g_animals) || (g == G_OBJECTS && g_objects); }

// 0 = not sense data, 1 = valid, 2 = empty (all zero)
int check_sense(const uint8_t* b) {
    float f[9]; memcpy(f, b, sizeof f);
    bool zero = true; for (float x : f) { if (!std::isfinite(x)) return 0; if (x != 0.f) zero = false; }
    if (zero && b[0x24] == 0 && b[0x25] == 0) return 2;
    if (f[0] < 0 || f[0] > 5000 || f[1] > 0 || f[2] < 0 || f[2] > 3.2f || std::fabs(f[1] + f[2]) > 1e-3f) return 0;
    for (int i : { 3, 4, 5 }) if (f[i] < 0 || f[i] > 5000) return 0;
    if (f[6] > 0 || f[7] < 0 || f[6] < -5000 || f[7] > 5000) return 0;
    if (!(f[8] == -1.f || (f[8] >= 0 && f[8] <= 5000))) return 0;
    if (b[0x24] > 1 || b[0x25] > 1) return 0;
    return 1;
}
bool hide_sense(uint8_t* b) {   // true if something changed
    bool ch = false; float v;
    for (uintptr_t o : kSenseDist) { memcpy(&v, b + o, 4); if (v > kTiny) { memcpy(b + o, &kTiny, 4); ch = true; } }
    memcpy(&v, b + 0x20, 4); if (v > kTiny) { memcpy(b + 0x20, &kTiny, 4); ch = true; }
    return ch;
}

void restore_locked() {
    int n = 0;
    for (auto it = g_patches.rbegin(); it != g_patches.rend(); ++it)
        if (gated_write(it->addr, it->orig.data(), it->orig.size(), "feature:super_invisibility")) ++n;
    if (!g_patches.empty()) log("[stealth] super invisibility off: %d block(s) restored", n);
    g_patches.clear();
}
} // namespace

bool stealth_enable(std::string& err) {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    load_cfg();
    if (!g_patches.empty()) restore_locked();
    if (!resolve(err)) { g_last_err = err; return false; }
    Tbl di, dd;
    const bool merged = tbl_lazy();   // 3840+: detail blocks via DetectInfo +0x50
    if (!tbl_of(g_di_mgr, di, 1024) || (!merged && !tbl_of(g_dd_mgr, dd, 1024))) { err = "detection tables not readable"; g_last_err = err; return false; }
    std::map<uint16_t, std::string> keyName;
    json skipped = json::array(); int rowsDI = 0, rowsDD = 0, blocks = 0;
    std::vector<Patch> todo;
    // DetectInfo: +0x14 target lost + one sense block, written as one 0x3C-byte span (+0x14 .. +0x50)
    for (uint32_t i = 0; i < di.cnt; ++i) {
        const uintptr_t r = row_at(di, i); if (!r) continue;
        const std::string n = row_name(r); uint16_t key = 0; read_as(r + kRowKey, key);
        if (!n.empty()) keyName[key] = n;
        const Group g = group_of(n); if (!group_on(g)) continue;
        std::vector<uint8_t> buf(kDI_Gap + kSenseSize);
        if (!safe_read(r + kDI_Lost, buf.data(), buf.size())) continue;
        const int c = check_sense(buf.data() + kDI_Gap);
        if (c == 0) { skipped.push_back({ {"table", "DetectInfo"}, {"row", n}, {"why", "sense block not recognised"} }); continue; }
        Patch p; p.addr = r + kDI_Lost; p.orig = buf; p.row = n;
        float lost; memcpy(&lost, buf.data(), 4);
        bool ch = false; if (std::isfinite(lost) && lost > kTiny && lost < 5000) { memcpy(buf.data(), &kTiny, 4); ch = true; }
        if (c == 1 && hide_sense(buf.data() + kDI_Gap)) ch = true;
        if (!ch) continue;
        p.now = buf; todo.push_back(std::move(p)); ++rowsDI; ++blocks;
    }
    // 3840+: each DetectInfo row's own 64 detail blocks ([row+0x50]), same checks as the old table
    if (merged) for (uint32_t i = 0; i < di.cnt; ++i) {
        const uintptr_t r = row_at(di, i); if (!r) continue;
        const std::string n = row_name(r); const Group g = group_of(n); if (!group_on(g)) continue;
        uintptr_t blk = 0; if (!read_as(r + kDI_Detail3840, blk) || blk < 0x10000) continue;   // rows without detail data
        std::vector<uint8_t> buf(kDD_Blocks * kSenseSize);
        if (!safe_read(blk, buf.data(), buf.size())) continue;
        bool bad = false, ch = false; int nb = 0;
        for (uint32_t b = 0; b < kDD_Blocks && !bad; ++b) { const int c = check_sense(buf.data() + b * kSenseSize); if (c == 0) bad = true; else if (c == 1) ++nb; }
        if (bad || !nb) { skipped.push_back({ {"table", "DetectInfo detail"}, {"row", n}, {"why", bad ? "a block is not sense data (layout changed?)" : "no sense blocks"} }); continue; }
        Patch p; p.addr = blk; p.orig = buf; p.row = n + " (detail)";
        for (uint32_t b = 0; b < kDD_Blocks; ++b) if (check_sense(buf.data() + b * kSenseSize) == 1 && hide_sense(buf.data() + b * kSenseSize)) { ch = true; ++blocks; }
        if (!ch) continue;
        p.now = buf; todo.push_back(std::move(p)); ++rowsDD;
    }
    // DetectDetailInfo (up to 3576): 64 sense blocks per row, one write per row (+0x10 .. +0xE10)
    if (!merged) for (uint32_t i = 0; i < dd.cnt; ++i) {
        const uintptr_t r = row_at(dd, i); if (!r) continue;
        uint16_t key = 0; read_as(r + kRowKey, key);
        auto kn = keyName.find(key); const std::string n = kn != keyName.end() ? kn->second : "";
        const Group g = group_of(n);
        if (n.empty()) { skipped.push_back({ {"table", "DetectDetailInfo"}, {"key", key}, {"why", "no DetectInfo row with this key"} }); continue; }
        if (!group_on(g)) continue;
        std::vector<uint8_t> buf(kDD_Blocks * kSenseSize);
        if (!safe_read(r + kDD_First, buf.data(), buf.size())) continue;
        bool bad = false, ch = false; int nb = 0;
        for (uint32_t b = 0; b < kDD_Blocks && !bad; ++b) { const int c = check_sense(buf.data() + b * kSenseSize); if (c == 0) bad = true; else if (c == 1) ++nb; }
        if (bad || !nb) { skipped.push_back({ {"table", "DetectDetailInfo"}, {"row", n}, {"why", bad ? "a block is not sense data (layout changed?)" : "no sense blocks"} }); continue; }
        Patch p; p.addr = r + kDD_First; p.orig = buf; p.row = n + " (detail)";
        for (uint32_t b = 0; b < kDD_Blocks; ++b) if (check_sense(buf.data() + b * kSenseSize) == 1 && hide_sense(buf.data() + b * kSenseSize)) { ch = true; ++blocks; }
        if (!ch) continue;
        p.now = buf; todo.push_back(std::move(p)); ++rowsDD;
    }
    if (todo.empty()) { err = "nothing to change (ranges already zero, or no group selected)"; g_last_err = err; return false; }
    if (rowsDD == 0) { err = "detail table layout not recognised - refusing (would only half work, like ghost mode)"; g_last_err = err; return false; }
    int wrote = 0;
    for (auto& p : todo) {
        if (!gated_write(p.addr, p.now.data(), p.now.size(), "feature:super_invisibility")) continue;
        ++wrote; g_patches.push_back(std::move(p));
    }
    g_last_err.clear();
    g_last_apply = { {"detect_rows", rowsDI}, {"detail_rows", rowsDD}, {"sense_blocks", blocks}, {"writes", wrote}, {"skipped", skipped},
                     {"people", g_people}, {"animals", g_animals}, {"objects", g_objects} };
    log("[stealth] super invisibility ON: %d DetectInfo + %d DetectDetailInfo rows, %d sense blocks -> %.2f m (%d writes, %zu skipped)",
        rowsDI, rowsDD, blocks, kTiny, wrote, skipped.size());
    toast("Super invisibility: nobody notices you (people " + std::string(g_people ? "on" : "off") + ", animals " + (g_animals ? "on" : "off") + ")");
    return true;
}

void stealth_disable() { std::lock_guard<std::recursive_mutex> lk(g_m); restore_locked(); }
void stealth_all_off() { stealth_disable(); }

static json sense_json(const uint8_t* b) {
    float f[9]; memcpy(f, b, sizeof f);
    return { {"sight", f[0]}, {"angle", f[2]}, {"near", f[3]}, {"around", f[4]}, {"far", f[5]}, {"h_min", f[6]}, {"h_max", f[7]}, {"global", f[8]} };
}

json stealth_call(const std::string& fn, const json& a) {
    if (fn == "stealth.config") {
        bool regroup = false;
        {
            std::lock_guard<std::recursive_mutex> lk(g_m);
            load_cfg();
            auto b = [&](const char* k, bool& v) { if (a.contains(k)) { const bool nv = a[k].is_boolean() ? a[k].get<bool>() : a[k].is_number() ? a[k].get<double>() != 0 : v; if (nv != v) { v = nv; regroup = true; } } };
            b("people", g_people); b("animals", g_animals); b("objects", g_objects);
            if (regroup) save_cfg();
        }
        const bool was = feature_on("super_invisibility");
        const bool want = !a.contains("on") ? was : a["on"].is_boolean() ? a["on"].get<bool>() : a["on"].is_number() ? a["on"].get<double>() != 0 : !was;
        if (regroup && was && want) feature_set("super_invisibility", false);   // re-apply with the new groups
        if (want != feature_on("super_invisibility")) { json r = feature_set("super_invisibility", want); if (!r.value("ok", false)) return r; }
    } else if (fn != "stealth.status") return fail("NOT_FOUND", fn);
    const bool on = feature_on("super_invisibility"), ghost = feature_on("ghost_mode");   // before g_m (lock order)
    std::lock_guard<std::recursive_mutex> lk(g_m);
    load_cfg();
    std::string err; const bool res = resolve(err);
    json j = { {"on", on}, {"ghost_mode_on", ghost}, {"people", g_people}, {"animals", g_animals}, {"objects", g_objects},
               {"game", game_build_id()}, {"resolved", res}, {"blocks_applied", g_patches.size()}, {"last_apply", g_last_apply} };
    if (!res) j["why"] = err;
    if (!g_last_err.empty()) j["last_error"] = g_last_err;
    if (res) {
        j["detect_mgr"] = hexstr(g_di_mgr); j["detail_mgr"] = hexstr(g_dd_mgr);
        Tbl di, dd; json rows = json::array(); std::map<uint16_t, std::string> keyName; std::map<std::string, uintptr_t> diRow;
        if (tbl_of(g_di_mgr, di, 1024))
            for (uint32_t i = 0; i < di.cnt; ++i) { const uintptr_t r = row_at(di, i); if (!r) continue; uint16_t k = 0; read_as(r + kRowKey, k); const std::string n = row_name(r); keyName[k] = n; diRow[n] = r;
                rows.push_back({ {"name", n}, {"key", k}, {"group", group_name(group_of(n))} }); }
        j["rows"] = rows; j["detect_count"] = di.cnt;
        if (tbl_of(g_dd_mgr, dd, 1024)) j["detail_count"] = dd.cnt;
        // {row: "WildAnimal_Near"} -> live values (read-only) of that row and its detail row: shows whether the write is in place
        const std::string want = a.value("row", std::string("WildAnimal_Near"));
        auto it = diRow.find(want);
        if (it != diRow.end()) {
            std::vector<uint8_t> bv(kDI_Gap + kSenseSize); uint8_t* b = bv.data(); json s = { {"row", want} };
            if (safe_read(it->second + kDI_Lost, b, bv.size())) { float lost; memcpy(&lost, b, 4); s["target_lost"] = lost; s["detect_info"] = sense_json(b + kDI_Gap); }
            uint16_t key = 0; read_as(it->second + kRowKey, key);
            for (uint32_t i = 0; i < dd.cnt; ++i) {
                const uintptr_t r = row_at(dd, i); uint16_t k = 0; if (!r || !read_as(r + kRowKey, k) || k != key) continue;
                std::vector<uint8_t> buf(kDD_Blocks * kSenseSize); if (!safe_read(r + kDD_First, buf.data(), buf.size())) break;
                std::map<std::string, json> uniq;
                for (uint32_t bl = 0; bl < kDD_Blocks; ++bl) if (check_sense(buf.data() + bl * kSenseSize) == 1) { json v = sense_json(buf.data() + bl * kSenseSize); uniq[v.dump()] = v; }
                json arr = json::array(); for (auto& kv : uniq) arr.push_back(kv.second);
                s["detail_distinct"] = arr; break;
            }
            j["sample"] = s;
        }
    }
    return ok(j);
}

} // namespace wb
