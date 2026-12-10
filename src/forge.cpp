// Crimson Bridge - Forge: edit an item TYPE's static data (rarity, max durability, the stats each refine level
// gives) in memory. Applies to every copy of that item, is re-applied by the trainer on every start from
// bin\forge.json, and is NEVER written to the save (turn it off / restore = vanilla instantly).
//
// Data (TU 2.04.03, exe 1.0.0.3460; ItemInfo deserializer field order):
//   ItemInfo row: +0x0E u16 _maxEndurance, +0x39 u8 _itemTier (rarity 0..5),
//                 +0x188 ptr -> enchant header {EnchantData* arr, u32 n, u32 cap}
//   EnchantData (stride 0x80, one per refine level): +0x00 u16 _level,
//                 +0x08 maxStatList, +0x18 regenStatList, +0x28 statList_DataDefinedStatic,
//                 +0x38 statList_DataDefinedStaticLevel  (each {entry* p, u32 n, u32 cap})
//   value entry (lists 0,1,2): 16 bytes {u16 statKey, pad, i64 value}   (1000 = 1 shown point)
//   level entry (list 3):      16 bytes {u16 statKey, u8 level, ...}
//   stat keys = StatusInfo row index (0 Hp, 4 DDD attack, 5 DPV defense, 7 AttackSpeedRate, 9 CriticalRate ...)
// Edits never touch the game's own arrays: a new entry array is allocated (never freed) and the list header
// is pointed at it; restore puts the original header back.
#include "common.h"
#include <map>
#include <cstring>
#include <set>
#include <fstream>
#include <thread>
#include <array>
#include <algorithm>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <future>
#include "trinity/game/inventory.h"
#include "trinity/game/equipment.h"
#include "trinity/game/player.h"

namespace wb {
using trinity::game::Inventory;
using trinity::game::Equipment;
bool custom_is_dev_base(int t);   // custom_item.cpp: dev/QA block 6191-6258
static const char* kDevRowErr = "dev/QA item row (types 6191-6258): Forge refuses these rows - forge.set on 6198 TestSword crashed the game twice (2026-11-01, see HANDOFF.md)";

#define kDef_MaxDur (heal_fo("ItemInfo", 0x0E))   // _maxEndurance: 0x0E up to 3576, 0x0A on 3840 (heal.cpp field map)
#define kDef_Tier (heal_fo("ItemInfo", 0x39))     // _itemTier: 0x39 up to 3576, 0x3A on 3840
#define kDef_Enchant (0x188 + itemdef_shift())   // _enchantDataList: 0x188 on 3446..3479, 0x190 on exe 3527 (sigs.cpp itemdef_shift)
static constexpr uintptr_t kEnch_Stride = 0x80;
static constexpr int kNL = 5;   // list 4 = _equipBuffs (perks): {u16 buffInfo index, pad, u32 level, 8 bytes}
static constexpr uintptr_t kListOff[kNL] = { 0x08, 0x18, 0x28, 0x38, 0x58 };
static const char* kListName[kNL] = { "max", "regen", "stat", "level", "perk" };
// 2026-12-10: entry size per list, from the game's own EnchantData reader (same on 1.0.0.3840 and 2.07 / 3999):
// max / regen / stat {u16 stat, pad, i64 value} = 16 bytes; level {u16 stat, u8 level, pad} = 4; perk {u16 buff, pad,
// u32 level} = 8 (stored with `mov [rcx+rdx*4]` / `mov [rcx+rdx*8]`). Up to 1.0.18 Forge wrote every list with 16-byte
// entries, so the game read half of a perk / level list from padding: junk buff indices -> the 2.07 close ~2 s after Play.
static constexpr size_t kElem[kNL] = { 16, 16, 16, 4, 8 };

// 2026-11-04 forge crash fix: ONE recursive lock guards all forge state (g_recipes, g_orig, g_allocs, templates,
// type_of_key cache, forge.perks cache). Every write (forge.set / forge.restore / forge.on / boot apply) runs on the
// forge worker thread (forge_call posts it there), never inside the overlay's Present/__try. The render thread reads
// recipes / vanilla values from a published snapshot (g_pub) and never waits on g_fm for them.
static std::recursive_mutex g_fm;
static std::mutex g_tbl_mtx;    // table_mgr cache: called from the render thread (Forge grid / card), the game main thread
                                // (ENGINE.CALL, blessings) and the boot thread - an unguarded std::map insert raced readers.
// 2026-11-02 safe-fail: forge.set crashed the game 3x (dev row 6198 x2 via ENGINE.CALL, blessing perk on the cloak via the
// Blessings tab) - all on the GAME MAIN THREAD, cause unproven. Until it is: perk (list 4) edits and every main-thread
// forge.set are refused. ENGINE.CALL forge.unsafe {on:true} lifts it for one deliberate repro (resets on every load).
static std::atomic<bool> g_unsafe{true};   // 2026-11-04: root cause fixed (ODR clash of wb::Recipe/Orig with custom_item.cpp); RipXic tested stat + perk OK -> perks ON by default. forge.unsafe {on:false} re-locks.
static const char* kUnsafeMsg = WB_PUBLIC ? "Forge perks are turned off in this trainer version (they could close the game)"
                                          : "Forge perks disabled until the crash is fixed";
static std::atomic<bool> g_on{true};
static std::atomic<bool> g_started{false};

// 2026-11-04 ROOT CAUSE of the forge.set crash (write to 0x0 in vector<Bonus>::push_back): custom_item.cpp ALSO declared
// wb::Recipe {string name, desc, donor} and wb::Orig, and both files used std::map<std::string, Recipe> /
// std::map<uint16_t, Orig>. Same mangled names -> ODR violation -> the linker kept ONE copy of map::operator[] (custom_item's),
// so g_recipes[newKey] built a custom_item Recipe (3 empty std::strings) and forge read its "bonus vector" as
// {first 0, last 0, end 0xF} -> push_back stored to address 0. These types now live in an unnamed namespace (internal
// linkage = unique template instantiations); custom_item.cpp, bp.cpp (Slot) and counter.cpp (Slot) got the same treatment.
namespace {
struct Bonus { int list; uint16_t key; int64_t val; };
struct Recipe { int tier = -1; int dur = -1; std::vector<Bonus> bonus; };
struct ListHdr { uintptr_t p; uint32_t n, cap; };
struct Orig { uint16_t type = 0; uint8_t tier = 0; uint16_t dur = 0; std::vector<std::array<ListHdr, kNL>> lv; };
}  // namespace
static_assert(sizeof(Bonus) == 16 && sizeof(std::vector<Bonus>) == 24, "forge: recipe_sane() assumes MSVC vector = {first,last,end}");
// guard: refuse (instead of crashing) if a Recipe's bonus vector is not a valid MSVC vector {first, last, end}
static bool recipe_sane(const Recipe& r) {
    uintptr_t v[3]; memcpy(v, &r.bonus, sizeof v);
    const uintptr_t f = v[0], l = v[1], e = v[2];
    if (!f) return !l && !e;
    return f <= l && l <= e && (l - f) % sizeof(Bonus) == 0 && (e - f) % sizeof(Bonus) == 0 && (e - f) / sizeof(Bonus) <= 4096;
}

static std::map<std::string, Recipe> g_recipes;       // by item key (survives type id changes across patches)
static std::map<uint16_t, Orig> g_orig;               // types we changed, with their vanilla values
static std::vector<void*> g_allocs;

// ---------------------------------------------------------------- tables
static uintptr_t table_mgr(const char* nm) {
    static std::map<std::string, uintptr_t> cache;
    uintptr_t g = 0;
    { std::lock_guard<std::mutex> lk(g_tbl_mtx); auto it = cache.find(nm); if (it != cache.end()) g = it->second; }
    if (!g) {                                          // resolve outside the lock (pattern scan), then publish
        g = Inventory::FindTableGlobal(nm);
        if (g) { std::lock_guard<std::mutex> lk(g_tbl_mtx); cache[nm] = g; }
    }
    uintptr_t m = 0; if (g) read_as(g, m);
    return m;
}
static uintptr_t row_of(uintptr_t mgr, uint32_t i) {
    uint32_t n = 0; uintptr_t rows = 0, r = 0;
    if (!mgr || !read_as(mgr + 8, n) || i >= n || !read_as(mgr + 0x58, rows) || !rows || !read_as(rows + 8ull * i, r)) return 0;
    return r;
}
static uint32_t row_count(uintptr_t mgr) { uint32_t n = 0; if (mgr) read_as(mgr + 8, n); return n; }
static std::string row_key(uintptr_t row) {
    uintptr_t w = 0, s = 0; char b[100] = {};
    if (!row || !tbl_row_w(row, w) || !w || !read_as(w, s) || !s || !safe_read(s, b, 96)) return "";
    b[96] = 0; return b;
}
static uintptr_t item_def(uint16_t t) { return row_of(table_mgr("iteminfo"), t); }
static std::string stat_name(uint16_t k) {
    static const char* kNames[] = { "Hp","Fatal","KnockOut","KnockOutPVRate","DDD","DPV","DPVRate","AttackSpeedRate","MoveSpeedRate",
        "CriticalRate","DHIT","DDV","CriticalDamage","AttackedDamageRate","AttackedDamageReduction","ClimbSpeedRate","SwimSpeedRate" };
    std::string s = row_key(row_of(table_mgr("statusinfo"), k));
    if (s.empty() && k < 17) s = kNames[k];
    if (s.empty()) s = "Stat " + std::to_string(k);
    return s;
}
static const char* stat_label(uint16_t k) {   // friendly names for the common ones
    switch (k) {
    case 0: return "Max HP"; case 4: return "Attack"; case 5: return "Defense"; case 7: return "Attack speed";
    case 8: return "Move speed"; case 9: return "Critical rate"; case 10: return "Accuracy"; case 11: return "Evasion";
    case 12: return "Critical damage"; case 14: return "Damage reduction"; case 22: return "Max stamina"; case 23: return "Max spirit";
    case 46: return "Silver drop"; case 57: return "Fire resistance"; case 58: return "Ice resistance"; case 59: return "Lightning resistance";
    default: return nullptr; }
}

static std::string perk_name(uint16_t k) {
    std::string s = row_key(row_of(table_mgr("buffinfo"), k));
    if (s.empty()) return "Perk " + std::to_string(k);
    for (const char* pre : { "BuffLevel_", "Buff_" }) if (s.rfind(pre, 0) == 0) s = s.substr(strlen(pre));
    for (auto& c : s) if (c == '_') c = ' ';
    return s;
}
static bool read_hdr(uintptr_t a, ListHdr& h) { return safe_read(a, &h, 16); }
static bool enchant(uintptr_t def, uintptr_t& arr, uint32_t& n) {
    uintptr_t hp = 0; arr = 0; n = 0;
    if (!def || !read_as(def + kDef_Enchant, hp) || !hp || !read_as(hp, arr) || !read_as(hp + 8, n)) return false;
    return arr && n > 0 && n <= 64;
}

// ---------------------------------------------------------------- apply / restore
static bool write_hdr(uintptr_t a, const ListHdr& now, const ListHdr& nw) {
    // keep readers safe: growing -> pointer first, then count; shrinking -> count first, then pointer
    bool okk = true;
    if (nw.n >= now.n) { okk &= gated_write(a, &nw.p, 8, "forge"); okk &= gated_write(a + 8, &nw.n, 8, "forge"); }
    else { okk &= gated_write(a + 8, &nw.n, 8, "forge"); okk &= gated_write(a, &nw.p, 8, "forge"); }
    return okk;
}

static Orig* snapshot(uint16_t t, uintptr_t def) {
    auto it = g_orig.find(t);
    if (it != g_orig.end()) return &it->second;
    Orig o; o.type = t;
    read_as(def + kDef_Tier, o.tier); read_as(def + kDef_MaxDur, o.dur);
    uintptr_t arr; uint32_t n;
    if (enchant(def, arr, n)) for (uint32_t L = 0; L < n; ++L) {
        std::array<ListHdr, kNL> h{}; for (int k = 0; k < kNL; ++k) read_hdr(arr + L * kEnch_Stride + kListOff[k], h[k]);
        o.lv.push_back(h);
    }
    return &(g_orig[t] = o);
}

static void restore_type(uint16_t t) {
    auto it = g_orig.find(t); if (it == g_orig.end()) return;
    const uintptr_t def = item_def(t); if (!def) { g_orig.erase(it); return; }
    Orig& o = it->second;
    gated_write(def + kDef_Tier, &o.tier, 1, "forge"); gated_write(def + kDef_MaxDur, &o.dur, 2, "forge");
    uintptr_t arr; uint32_t n;
    if (enchant(def, arr, n)) for (uint32_t L = 0; L < n && L < o.lv.size(); ++L)
        for (int k = 0; k < kNL; ++k) {
            const uintptr_t a = arr + L * kEnch_Stride + kListOff[k]; ListHdr now{}; read_hdr(a, now);
            if (now.p != o.lv[L][k].p) write_hdr(a, now, o.lv[L][k]);
        }
    g_orig.erase(it);
}

// highest valid key + 1 for a list: stats index StatusInfo, perks index BuffInfo (0xFFFF = table not readable: no check)
static uint32_t key_limit(int k) {
    const uint32_t n = row_count(table_mgr(k == 4 ? "buffinfo" : "statusinfo"));
    return n ? n : 0xFFFF;
}
// 2026-12-10: perks Forge may write, with the highest level any vanilla item carries. Built once, from vanilla data
// (before the first recipe is applied), and kept. On 2.07 a perk no item uses, or a level above that max, closed the game
// ~13 s after loading a save (AV read 0x34 in the equip-buff setup). Until 1.0.18 the 16-byte entry bug hid this: the
// game read most perk entries as buff 0 / level 0.
static std::mutex g_caps_mtx;
static std::map<uint16_t, int> g_perk_caps;
static void scan_perks(std::map<uint16_t, std::pair<int, int>>& m, std::map<uint16_t, std::string>* ex) {
    const uintptr_t mgr = table_mgr("iteminfo"); const uint32_t n = row_count(mgr);
    for (uint32_t t = 0; t < n; ++t) {
        const uintptr_t d = row_of(mgr, t); uintptr_t arr; uint32_t c; if (!enchant(d, arr, c)) continue;
        for (uint32_t L = 0; L < c; ++L) {
            ListHdr h{}; if (!read_hdr(arr + L * kEnch_Stride + kListOff[4], h) || !h.p || !h.n || h.n > 32) continue;
            std::vector<uint8_t> e(kElem[4] * h.n); if (!safe_read(h.p, e.data(), e.size())) continue;
            for (uint32_t i = 0; i < h.n; ++i) {
                const uint16_t k = *(uint16_t*)&e[kElem[4] * i]; const int lv = (int)*(uint32_t*)&e[kElem[4] * i + 4];
                auto& r = m[k]; r.first = std::max(r.first, lv); if (L == c - 1) ++r.second;
                if (ex && !ex->count(k)) (*ex)[k] = row_key(d);
            }
        }
    }
}
static int perk_cap(uint16_t k) {                  // 0 = perk not usable on this game version
    std::lock_guard<std::mutex> lk(g_caps_mtx);
    if (g_perk_caps.empty()) {
        std::map<uint16_t, std::pair<int, int>> m; scan_perks(m, nullptr);
        for (auto& kv : m) if (kv.first != 0xFFFF && kv.second.first > 0 && kv.second.first <= 100) g_perk_caps[kv.first] = kv.second.first;
        if (!g_perk_caps.empty()) log("[forge] %zu perks usable (levels capped at what vanilla items carry)", g_perk_caps.size());
    }
    auto it = g_perk_caps.find(k); return it == g_perk_caps.end() ? 0 : it->second;
}
static uint8_t g_level_template[16] = {}, g_perk_template[16] = {};
static bool g_have_template = false, g_have_perk_template = false;

static bool apply_type(uint16_t t, const Recipe& r, std::string& err) {
    if (!itemdef_verified()) { err = "ItemInfo layout not verified on this game version (auto-heal) - not changed"; return false; }
    const uintptr_t def = item_def(t); if (!def) { err = "item not found"; return false; }
    restore_type(t);                       // always build from vanilla
    if (custom_is_dev_base(t)) { err = kDevRowErr; return false; }   // also stops a saved dev-row recipe at boot / forge.on
    if (r.tier < 0 && r.dur < 0 && r.bonus.empty()) return true;
    Orig* o = snapshot(t, def);
    if (r.tier >= 0) { uint8_t v = (uint8_t)std::clamp(r.tier, 0, 5); gated_write(def + kDef_Tier, &v, 1, "forge"); }
    if (r.dur >= 0)  { uint16_t v = (uint16_t)std::clamp(r.dur, 1, 65535); gated_write(def + kDef_MaxDur, &v, 2, "forge"); }
    if (r.bonus.empty()) return true;
    uintptr_t arr; uint32_t n;
    if (!enchant(def, arr, n)) { err = "this item has no stat levels"; return false; }
    for (uint32_t L = 0; L < n && L < o->lv.size(); ++L) {
        for (int k = 0; k < kNL; ++k) {
            bool any = false; for (auto& b : r.bonus) if (b.list == k) any = true;
            if (!any) continue;
            const ListHdr& van = o->lv[L][k];
            if (van.n > 64) { err = "vanilla stat list looks invalid (n " + std::to_string(van.n) + ") - refused"; return false; }
            const size_t es = kElem[k];
            std::vector<std::array<uint8_t, 16>> e(van.n);   // working copy: one game entry (es bytes) per 16-byte slot
            if (van.n) {
                std::vector<uint8_t> raw(es * van.n);
                if (!van.p || !safe_read(van.p, raw.data(), raw.size())) continue;
                for (uint32_t i = 0; i < van.n; ++i) memcpy(e[i].data(), raw.data() + es * i, es);
            }
            for (auto& b : r.bonus) {
                if (b.list != k) continue;
                if (b.key >= key_limit(k)) { err = std::string("unknown ") + (k == 4 ? "perk" : "stat") + " " + std::to_string(b.key) + " on this game version - refused"; return false; }
                const int cap = k == 4 ? perk_cap(b.key) : 100;
                if (k == 4 && !cap) {
                    if (L == 0) log("[forge] type %u: perk %u (%s) skipped - no item carries it on this game version", (unsigned)t, (unsigned)b.key, perk_name(b.key).c_str());
                    continue;
                }
                bool found = false;
                for (auto& x : e) {
                    if (*(uint16_t*)x.data() != b.key) continue;
                    found = true;
                    if (k == 3) { int v = (int)x[2] + (int)b.val; x[2] = (uint8_t)std::clamp(v, 0, 100); }
                    else if (k == 4) { int v = (int)*(uint32_t*)(x.data() + 4) + (int)b.val; *(uint32_t*)(x.data() + 4) = (uint32_t)std::clamp(v, 1, cap); if (v <= 0) *(uint16_t*)x.data() = 0xFFFF; }
                    else { int64_t v = *(int64_t*)(x.data() + 8) + b.val; *(int64_t*)(x.data() + 8) = std::max<int64_t>(v, 0); }
                }
                if (!found && b.val > 0) {
                    std::array<uint8_t, 16> x{};
                    if (k == 3) { if (g_have_template) memcpy(x.data(), g_level_template, 16); x[2] = (uint8_t)std::min<int64_t>(b.val, 100); }
                    else if (k == 4) { if (g_have_perk_template) memcpy(x.data(), g_perk_template, 16); *(uint32_t*)(x.data() + 4) = (uint32_t)std::min<int64_t>(b.val, cap); }
                    else *(int64_t*)(x.data() + 8) = b.val;
                    *(uint16_t*)x.data() = b.key;
                    e.push_back(x);
                }
            }
            e.erase(std::remove_if(e.begin(), e.end(), [](const std::array<uint8_t, 16>& z) { return *(uint16_t*)z.data() == 0xFFFF; }), e.end());
            void* mem = VirtualAlloc(nullptr, std::max<size_t>(16 * e.size(), 16), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!mem) { err = "out of memory"; return false; }
            g_allocs.push_back(mem);
            for (size_t i = 0; i < e.size(); ++i) memcpy(static_cast<uint8_t*>(mem) + es * i, e[i].data(), es);
            const uintptr_t a = arr + L * kEnch_Stride + kListOff[k];
            ListHdr now{};
            if (!read_hdr(a, now) || now.p != van.p || now.n != van.n) { err = "stat list header unreadable or not vanilla - refused"; return false; }
            ListHdr nw{ (uintptr_t)mem, (uint32_t)e.size(), (uint32_t)e.size() };
            if (g_unsafe) log("forge.apply: type %u L%u list %d hdr %s {%s n%u cap%u} -> {%s n%u}", (unsigned)t, L, k, hexstr(a).c_str(), hexstr(now.p).c_str(), now.n, now.cap, hexstr(nw.p).c_str(), nw.n);
            write_hdr(a, now, nw);
        }
    }
    return true;
}

// ---------------------------------------------------------------- published snapshot (render-thread reads)
struct Pub { std::map<std::string, json> recipes; std::map<uint16_t, std::pair<int, int>> vanilla; };
static std::mutex g_pub_mtx;                       // leaf lock, held only to swap / copy the pointer
static std::shared_ptr<const Pub> g_pub = std::make_shared<Pub>();
static void publish() {                            // caller holds g_fm
    auto p = std::make_shared<Pub>();
    for (auto& kv : g_recipes) {
        json b = json::array(); for (auto& x : kv.second.bonus) b.push_back({ x.list, x.key, x.val });
        p->recipes[kv.first] = { {"tier", kv.second.tier}, {"dur", kv.second.dur}, {"bonus", b} };
    }
    for (auto& kv : g_orig) p->vanilla[kv.first] = { (int)kv.second.tier, (int)kv.second.dur };
    std::lock_guard<std::mutex> lk(g_pub_mtx); g_pub = p;
}
static std::shared_ptr<const Pub> pub() { std::lock_guard<std::mutex> lk(g_pub_mtx); return g_pub; }

// ---------------------------------------------------------------- persistence
static std::string forge_path() { return g_cfg.root + "\\forge.json"; }
static void save_recipes() {
    json j = json::object();
    for (auto& kv : g_recipes) {
        json b = json::array(); for (auto& x : kv.second.bonus) b.push_back({ x.list, x.key, x.val });
        j[kv.first] = { {"tier", kv.second.tier}, {"dur", kv.second.dur}, {"bonus", b} };
    }
    std::ofstream(forge_path()) << json({ {"on", g_on.load()}, {"items", j} }).dump(1);
}
static void load_recipes() {
    std::ifstream f(forge_path()); if (!f) return;
    json j; try { f >> j; } catch (...) { return; }
    g_on = j.value("on", true);
    if (!j.contains("items")) return;
    for (auto& [k, v] : j["items"].items()) {
        Recipe r; r.tier = v.value("tier", -1); r.dur = v.value("dur", -1);
        if (v.contains("bonus")) for (auto& b : v["bonus"]) r.bonus.push_back({ b[0].get<int>(), (uint16_t)b[1].get<int>(), b[2].get<int64_t>() });
        g_recipes[k] = r;
    }
}

static uint16_t type_of_key(const std::string& key) {
    const uintptr_t m = table_mgr("iteminfo"); const uint32_t n = row_count(m);
    static std::map<std::string, uint16_t> cache;
    auto it = cache.find(key); if (it != cache.end() && row_key(row_of(m, it->second)) == key) return it->second;
    for (uint32_t i = 0; i < n && i < 0xFFFF; ++i) if (row_key(row_of(m, i)) == key) { cache[key] = (uint16_t)i; return (uint16_t)i; }
    return 0xFFFF;
}

static void find_level_template() {
    if (g_have_template && g_have_perk_template) return;
    const uintptr_t m = table_mgr("iteminfo"); const uint32_t n = row_count(m);
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t arr; uint32_t c; if (!enchant(row_of(m, i), arr, c)) continue;
        ListHdr h{};
        if (!g_have_template && read_hdr(arr + kListOff[3], h) && h.p && h.n && safe_read(h.p, g_level_template, kElem[3])) g_have_template = true;
        if (!g_have_perk_template && read_hdr(arr + kListOff[4], h) && h.p && h.n && safe_read(h.p, g_perk_template, kElem[4])) g_have_perk_template = true;
        if (g_have_template && g_have_perk_template) return;
    }
}

static int apply_all(std::string& err, std::set<std::string>* missing = nullptr, const std::set<std::string>* skip = nullptr) {
    int n = 0;
    for (auto& kv : g_recipes) {
        if (skip && skip->count(kv.first)) continue;
        const uint16_t t = type_of_key(kv.first);
        if (t == 0xFFFF) { if (missing) missing->insert(kv.first); else log("[forge] recipe '%s': item key not found in iteminfo (not applied)", kv.first.c_str()); continue; }
        std::string e; if (apply_type(t, kv.second, e)) ++n; else err = kv.first + ": " + e;
    }
    return n;
}
static void restore_all() { std::vector<uint16_t> ts; for (auto& kv : g_orig) ts.push_back(kv.first); for (auto t : ts) restore_type(t); }

// ---------------------------------------------------------------- reads for UI / AI
json forge_item_json(uint16_t t, int level) {
    const uintptr_t def = item_def(t); if (!def) return nullptr;
    uint8_t tier = 0; uint16_t dur = 0; read_as(def + kDef_Tier, tier); read_as(def + kDef_MaxDur, dur);
    json j = { {"type", t}, {"key", row_key(def)}, {"tier", tier}, {"max_durability", dur} };
    char nm[96] = ""; if (Inventory::NameForTypeId(t, nm, sizeof nm)) j["name"] = nm;
    {
        auto p = pub();
        auto io = p->vanilla.find(t);
        if (io != p->vanilla.end()) { j["vanilla_tier"] = io->second.first; j["vanilla_max_durability"] = io->second.second; }
    }
    uintptr_t arr; uint32_t n;
    j["levels"] = 0;
    if (!enchant(def, arr, n)) return j;
    j["levels"] = n;
    const uint32_t L = (uint32_t)std::clamp(level, 0, (int)n - 1);
    j["level"] = L;
    json st = json::array();
    for (int k = 0; k < kNL; ++k) {
        ListHdr h{}; read_hdr(arr + L * kEnch_Stride + kListOff[k], h);
        if (!h.p || !h.n || h.n > 64) continue;
        const size_t es = kElem[k];
        std::vector<uint8_t> e(es * h.n); if (!safe_read(h.p, e.data(), e.size())) continue;
        for (uint32_t i = 0; i < h.n; ++i) {
            const uint16_t key = *(uint16_t*)&e[es * i];
            const int64_t v = k == 3 ? e[es * i + 2] : k == 4 ? *(uint32_t*)&e[es * i + 4] : *(int64_t*)&e[es * i + 8];
            const char* lab = k == 4 ? nullptr : stat_label(key);
            st.push_back({ {"list", k}, {"kind", kListName[k]}, {"key", key}, {"stat", k == 4 ? perk_name(key) : stat_name(key)}, {"label", lab ? lab : ""}, {"value", v} });
        }
    }
    j["stats"] = st;
    return j;
}

static int64_t num(const json& a, const char* k, int64_t d) {
    if (!a.contains(k)) return d;
    if (a[k].is_string()) return _strtoi64(a[k].get<std::string>().c_str(), nullptr, 0);
    if (a[k].is_number()) return a[k].get<int64_t>();
    return d;
}

static std::atomic<DWORD> g_worker_tid{0};
static std::atomic<int> g_jobs_pending{0};
static json forge_call_impl(const std::string& fn, const json& a) {   // caller holds g_fm
    if (fn == "forge.status") {
        json r = json::object(); for (auto& kv : g_recipes) r[kv.first] = (int)kv.second.bonus.size();
        return ok({ {"on", g_on.load()}, {"recipes", r}, {"changed_types", (int)g_orig.size()}, {"worker_thread", (uint64_t)g_worker_tid.load()}, {"jobs_pending", g_jobs_pending.load()}, {"items_table", hexstr(table_mgr("iteminfo"))},
                    {"forge_edits_unsafe", g_unsafe.load()} });
    }
    if (fn == "forge.unsafe") {          // {on:bool} - lifts the 2026-11-02 safe-fail for ONE deliberate repro; not saved
        g_unsafe = a.value("on", false);
        log("[forge] forge_edits_unsafe = %s (thread %lu)", g_unsafe.load() ? "ON - perk and main-thread forge.set allowed" : "off", GetCurrentThreadId());
        return ok({ {"forge_edits_unsafe", g_unsafe.load()} });
    }
    if (fn == "forge.item") return ok(forge_item_json((uint16_t)num(a, "type", 0), (int)num(a, "level", 0)));
    if (fn == "forge.equipped") {        // {char 0-2}
        Equipment::SetActiveCharacter((int)num(a, "char", 0)); Equipment::ForceRefresh();
        json out = json::array();
        for (int i = 0; i < Equipment::SlotCount(); ++i) {
            Equipment::SlotInfo s{}; if (!Equipment::GetSlot(i, &s)) continue;
            json j = forge_item_json(s.typeId, s.refineLevel);
            if (j.is_null()) continue;
            j["slot"] = s.slotName; j["tag"] = s.tag; j["refine"] = s.refineLevel; j["durability"] = s.durability;
            out.push_back(j);
        }
        return ok(out);
    }
    if (fn == "forge.perks") {           // every perk (equip buff) any item in the game carries: index, name, max level, items
        static json cache;
        if (cache.is_null() || a.value("rebuild", false)) {
            std::map<uint16_t, std::pair<int, int>> m;   // idx -> (max level, item count)
            std::map<uint16_t, std::string> ex;
            scan_perks(m, &ex);
            cache = json::array();
            for (auto& kv : m) cache.push_back({ {"key", kv.first}, {"name", perk_name(kv.first)}, {"max_level", kv.second.first > 100 ? 1 : kv.second.first}, {"items", kv.second.second}, {"example", ex[kv.first]} });
        }
        return ok(cache);
    }
    if (fn == "forge.owned") {           // every item the player owns that has stat levels (equipment), any storage
        std::set<uint16_t> seen; json out = json::array();
        for (int st = 0; st < Inventory::StorageCount(); ++st)
            for (int c = 0; c < Inventory::CategoryCount(st); ++c)
                for (int i = 0; i < Inventory::ItemCount(st, c); ++i) {
                    Inventory::ItemInfo ii{}; if (!Inventory::GetItemInfo(st, c, i, &ii) || !seen.insert(ii.typeId).second) continue;
                    uintptr_t arr; uint32_t n; if (!enchant(item_def(ii.typeId), arr, n)) continue;
                    out.push_back({ {"type", ii.typeId}, {"name", ii.name ? ii.name : ""}, {"key", ii.key ? ii.key : ""}, {"tier", ii.tier},
                                    {"storage", Inventory::StorageName(st) ? Inventory::StorageName(st) : ""}, {"category", Inventory::CategoryName(st, c) ? Inventory::CategoryName(st, c) : ""} });
                }
        return ok(out);
    }
    if (fn == "forge.set") {             // {type|key, tier, dur, bonus:[[list,key,val]..], clear_bonus}
        const bool onMain = GetCurrentThreadId() == main_thread_id();
        log("forge.set: start (thread %lu%s, unsafe %d) args %s", GetCurrentThreadId(), onMain ? " = game main" : "", (int)g_unsafe.load(), a.dump(-1, ' ', false, json::error_handler_t::replace).substr(0, 300).c_str());
        (void)onMain;                    // 2026-11-04: every forge.set now runs on the forge worker thread (see forge_call)
        if (a.contains("bonus") && !a["bonus"].is_array()) return fail("BAD_ARG", "bonus must be [[list,key,value],...]");
        if (a.contains("bonus")) for (auto& b : a["bonus"])
            if (!b.is_array() || b.size() < 3 || !b[0].is_number() || !b[1].is_number() || !b[2].is_number()) return fail("BAD_ARG", "each bonus entry must be [list,key,value] numbers");
        if (!g_unsafe) {                 // safe-fail gate (perks), before anything is looked up, changed or saved
            bool perk = false;
            if (a.contains("bonus")) for (auto& b : a["bonus"]) if (b[0].get<int>() == 4 && b[2].get<double>() != 0) perk = true;
            if (perk) { log("forge.set: REFUSED perk (list 4) edit - safe-fail"); return fail("REFUSED", kUnsafeMsg); }
        }
        std::string key = a.value("key", std::string());
        uint16_t t = a.contains("type") ? (uint16_t)num(a, "type", 0) : type_of_key(key);
        if (key.empty()) key = row_key(item_def(t));
        log("forge.set: item key '%s' type %u", key.c_str(), (unsigned)t);
        if (key.empty() || t == 0xFFFF) return fail("NOT_FOUND", "no such item");
        if (custom_is_dev_base(t)) return fail("REFUSED", kDevRowErr);   // before anything is changed or saved
        log("forge.set: recipe slot (%d recipes)", (int)g_recipes.size());
        const bool fresh = !g_recipes.count(key);
        Recipe& r = g_recipes[key];
        if (!recipe_sane(r) || (fresh && (r.tier != -1 || r.dur != -1 || !r.bonus.empty()))) {   // guard (see ROOT CAUSE above)
            log("forge.set: REFUSED - recipe slot for '%s' is not a valid forge Recipe (tier %d dur %d) - internal layout bug", key.c_str(), r.tier, r.dur);
            return fail("INTERNAL", "forge recipe storage is inconsistent - refused instead of crashing (see bridge log)");
        }
        if (a.contains("tier")) r.tier = (int)num(a, "tier", -1);
        if (a.contains("dur")) r.dur = (int)num(a, "dur", -1);
        if (a.value("clear_bonus", false)) r.bonus.clear();
        if (a.contains("bonus")) for (auto& b : a["bonus"]) {
            Bonus x{ b[0].get<int>(), (uint16_t)b[1].get<int>(), b[2].get<int64_t>() };
            if (x.list < 0 || x.list >= kNL) continue;
            bool merged = false;
            for (auto& y : r.bonus) if (y.list == x.list && y.key == x.key) { y.val = x.val; merged = true; }
            if (!merged) r.bonus.push_back(x);
            r.bonus.erase(std::remove_if(r.bonus.begin(), r.bonus.end(), [](const Bonus& z) { return z.val == 0; }), r.bonus.end());
        }
        log("forge.set: recipe edited (%d bonus)", (int)r.bonus.size());
        if (r.tier < 0 && r.dur < 0 && r.bonus.empty()) g_recipes.erase(key);
        log("forge.set: template");
        find_level_template();
        log("forge.set: template done (level %d, perk %d)", (int)g_have_template, (int)g_have_perk_template);
        std::string err; bool okk = true;
        log("forge.set: apply (on %d)", (int)g_on.load());
        if (g_on) { auto it = g_recipes.find(key); okk = it == g_recipes.end() ? (restore_type(t), true) : apply_type(t, it->second, err); }
        log("forge.set: apply done ok=%d %s", (int)okk, err.c_str());
        log("forge.set: save");
        save_recipes();
        log("forge.set: json");
        if (!okk) return fail("FAILED", err);
        json out = forge_item_json(t, (int)num(a, "level", 0));
        log("forge.set: done");
        return ok(out);
    }
    if (fn == "forge.restore") {         // {type|key} or {all:true}
        if (a.value("all", false)) { restore_all(); g_recipes.clear(); save_recipes(); return ok(); }
        std::string key = a.value("key", std::string());
        uint16_t t = a.contains("type") ? (uint16_t)num(a, "type", 0) : type_of_key(key);
        if (key.empty()) key = row_key(item_def(t));
        restore_type(t); g_recipes.erase(key); save_recipes();
        return ok();
    }
    if (fn == "forge.on") {              // {on:bool}
        g_on = a.value("on", true);
        std::string err; int n = 0;
        if (g_on) { find_level_template(); n = apply_all(err); } else restore_all();
        save_recipes();
        return ok({ {"on", g_on.load()}, {"applied", n}, {"error", err} });
    }
    return fail("NOT_FOUND", "no forge call '" + fn + "'");
}

// ---------------------------------------------------------------- call wrapper + forge worker thread
static bool is_write_fn(const std::string& fn) { return fn == "forge.set" || fn == "forge.restore" || fn == "forge.on"; }
static json forge_call_guarded(const std::string& fn, const json& a) {
    try {
        std::lock_guard<std::recursive_mutex> lk(g_fm);
        json r = forge_call_impl(fn, a);
        if (is_write_fn(fn)) publish();
        return r;
    } catch (const std::exception& e) {
        log("[forge] %s threw C++ exception: %s (thread %lu) args %s", fn.c_str(), e.what(), GetCurrentThreadId(),
            a.dump(-1, ' ', false, json::error_handler_t::replace).substr(0, 300).c_str());
        return fail("EXCEPTION", fn + ": " + e.what());
    } catch (...) {
        log("[forge] %s threw an unknown C++ exception (thread %lu)", fn.c_str(), GetCurrentThreadId());
        return fail("EXCEPTION", fn + ": unknown exception");
    }
}

struct FJob { std::string fn; json a; std::shared_ptr<std::promise<json>> pr; std::function<void(const json&)> done; };
static std::mutex g_q_mtx;
static std::condition_variable g_q_cv;
static std::deque<FJob> g_q;
static std::atomic<bool> g_worker_stop{false};

static bool post_job(FJob&& j) {
    if (!g_worker_tid.load() || g_worker_stop.load()) return false;
    { std::lock_guard<std::mutex> lk(g_q_mtx); g_q.push_back(std::move(j)); ++g_jobs_pending; }
    g_q_cv.notify_one();
    return true;
}

// boot: wait for the item table, then apply forge.json once; keys the table doesn't know yet are retried for 2 minutes
static void boot_step(bool& booted, ULONGLONG t0, ULONGLONG& ready_at, std::set<std::string>& done) {
    if (GetTickCount64() - t0 > 600000) { booted = true; return; }
    if (!g_on) return;
    const uintptr_t m = table_mgr("iteminfo");
    if (!m || row_count(m) < 1000) return;
    if (!ready_at) ready_at = GetTickCount64();
    std::lock_guard<std::recursive_mutex> lk(g_fm);
    try {
        if (g_recipes.empty()) { booted = true; return; }
        find_level_template();
        std::set<std::string> missing; std::string err;
        const int n = apply_all(err, &missing, &done);
        for (auto& kv : g_recipes) if (!missing.count(kv.first)) done.insert(kv.first);
        if (n || !err.empty()) log("[forge] applied %d saved item recipe(s)%s%s", n, err.empty() ? "" : " - ", err.c_str());
        publish();
        if (missing.empty()) { booted = true; log("[forge] boot apply complete (%d recipe(s))", (int)done.size()); return; }
        if (GetTickCount64() - ready_at > 120000) {
            for (auto& k : missing) log("[forge] recipe '%s': item key not found in iteminfo (not applied)", k.c_str());
            booted = true;
        }
    } catch (const std::exception& e) { log("[forge] boot apply threw: %s", e.what()); booted = true; }
}

void install_thread_terminate_handler();   // core.cpp: log std::terminate on this thread
static void worker_main() {
    install_thread_terminate_handler();
    g_worker_tid = GetCurrentThreadId();
    log("[forge] worker thread %lu: every forge write (panel, ENGINE.CALL, blessings, boot) runs here", GetCurrentThreadId());
    bool booted = false; const ULONGLONG t0 = GetTickCount64(); ULONGLONG ready_at = 0; std::set<std::string> done;
    while (!g_worker_stop.load()) {
        FJob j; bool have = false;
        {
            std::unique_lock<std::mutex> lk(g_q_mtx);
            g_q_cv.wait_for(lk, std::chrono::milliseconds(booted ? 5000 : 1000), [] { return !g_q.empty() || g_worker_stop.load(); });
            if (g_worker_stop.load()) break;
            if (!g_q.empty()) { j = std::move(g_q.front()); g_q.pop_front(); have = true; }
        }
        if (have) {
            json r = forge_call_guarded(j.fn, j.a);
            --g_jobs_pending;
            if (j.pr) { try { j.pr->set_value(r); } catch (...) {} }
            if (j.done) { try { j.done(r); } catch (const std::exception& e) { log("[forge] job callback threw: %s", e.what()); } catch (...) {} }
            continue;
        }
        if (!booted) boot_step(booted, t0, ready_at, done);
    }
    // stopped (reload / panic): fail whatever is still queued so no caller waits forever
    std::deque<FJob> left; { std::lock_guard<std::mutex> lk(g_q_mtx); left.swap(g_q); }
    for (auto& j : left) { --g_jobs_pending; json r = fail("STOPPED", "forge worker stopped"); if (j.pr) { try { j.pr->set_value(r); } catch (...) {} } if (j.done) { try { j.done(r); } catch (...) {} } }
    g_worker_tid = 0;
    log("[forge] worker thread stopped");
}

json forge_call(const std::string& fn, const json& a) {
    if (is_write_fn(fn) && GetCurrentThreadId() != g_worker_tid.load()) {
        auto pr = std::make_shared<std::promise<json>>();
        std::future<json> fu = pr->get_future();
        if (!post_job({ fn, a, pr, nullptr })) return fail("NOT_READY", "forge worker is not running (trainer starting or reloading)");
        if (fu.wait_for(std::chrono::milliseconds(15000)) != std::future_status::ready)
            return fail("TIMEOUT", fn + " is still running on the forge worker - check forge.status in a moment");
        return fu.get();
    }
    return forge_call_guarded(fn, a);
}
// panel: post a write and return at once; done(result) runs on the forge worker (toast / flags only, no ImGui)
bool forge_call_async(const std::string& fn, const json& a, std::function<void(const json&)> done) {
    return post_job({ fn, a, nullptr, std::move(done) });
}
bool forge_busy() { return g_jobs_pending.load() > 0; }

// UI helpers (forge tab in items_tab.cpp) - lock-free for the render thread
int forge_levels(uint16_t t) { uintptr_t arr; uint32_t n; return !custom_is_dev_base(t) && enchant(item_def(t), arr, n) ? (int)n : 0; }   // 0 hides dev rows from the Forge grid
bool forge_on() { return g_on; }
bool forge_edits_unsafe() { return g_unsafe; }
bool forge_has_recipe(const std::string& key) { auto p = pub(); return p->recipes.count(key) != 0; }
json forge_recipe(const std::string& key) {
    auto p = pub(); auto it = p->recipes.find(key);
    return it == p->recipes.end() ? json(nullptr) : it->second;
}

void forge_init() {
    if (g_started.exchange(true)) return;
    { std::lock_guard<std::recursive_mutex> lk(g_fm); try { load_recipes(); } catch (const std::exception& e) { log("[forge] forge.json load threw: %s", e.what()); } publish(); }
    g_worker_stop = false;
    std::thread(worker_main).detach();
}

void forge_all_off() {   // reload / panic: put every item back to vanilla (the next start re-applies forge.json)
    g_worker_stop = true; g_q_cv.notify_all();
    for (int i = 0; i < 100 && g_worker_tid.load(); ++i) Sleep(20);   // let a running job finish (max 2 s)
    std::lock_guard<std::recursive_mutex> lk(g_fm);
    try { restore_all(); publish(); } catch (const std::exception& e) { log("[forge] restore_all threw: %s", e.what()); }
}

}  // namespace wb
