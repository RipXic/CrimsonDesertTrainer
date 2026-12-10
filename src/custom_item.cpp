// Crimson Bridge - Custom item (step 1): turn an unused dev/QA ItemInfo row (types 6191-6258, no shipped text)
// into RipXic's own item: custom name + description + the look (mesh, icon, docking) of a donor item.
// Design + offsets: analysis\customitem\REPORT.md (exe 1.0.0.3479). Lifecycle copied from forge.cpp:
// settings in bin\custom_items.json, worker re-applies at start, engine_all_off / engine_retire restore vanilla.
// NAME/DESC: per-provider vtable copy, block = [COL][vanilla dtor][stub][char* text]; provider->vtable = &block[1]
// (one aligned 8-byte CAS). stub (own RX page, leaked) = mov rax,[rcx]; mov rax,[rax+0x10]; ret -> block[3].
// Restore = CAS the vanilla vtable back. Text and blocks are never freed.
// LOOK: pointer copy of the donor's +0x230 / +0x108 16-byte vec headers and +0x1A0 docking ptr; originals kept for
// restore. equipType (+0x4A) must match. Never touches row+0x00/+0x08 (keys), the row array or the save.
#include "common.h"
#include <map>
#include <set>
#include <cstring>
#include <fstream>
#include <thread>
#include <algorithm>
#include <intrin.h>
#include "trinity/game/inventory.h"

namespace wb {
using trinity::game::Inventory;
std::mutex& inventory_ui_mutex();

// 3479 offsets, translated by field name on newer games (heal.cpp heal_fo): row key +8 -> +0 and tier 0x39 -> 0x3A on 3840
#define kRow_UKey (heal_fo("ItemInfo", 0x08))
#define kRow_Name (heal_fo("ItemInfo", 0x90))
#define kRow_Desc (heal_fo("ItemInfo", 0xB0))
#define kRow_EquipType (heal_fo("ItemInfo", 0x4A))
// ItemInfo offsets are the 3446..3479 values + itemdef_shift() (sigs.cpp; +8 on exe 3527)
#define kRow_Icons  (0x108 + itemdef_shift())
#define kRow_Prefab (0x230 + itemdef_shift())
#define kRow_Dock   (0x1A0 + itemdef_shift())
// STATS (2026-11-01): the look also takes the donor's stats + rarity: pointer copy of the +0x188 enchant header ptr and
// the tier byte (+0x39, written as the aligned qword +0x38). Forge refuses dev rows, so nothing else edits these.
#define kRow_Ench (0x188 + itemdef_shift())
#define kRow_Q38 (heal_fo("ItemInfo", 0x39) & ~uintptr_t(7))                 // qword holding _itemTier
#define kTierMask (0xFFull << ((heal_fo("ItemInfo", 0x39) & 7) * 8))       // its byte (0xFF00 up to 3576)
static constexpr uintptr_t kProv_Key = 0x10, kProv_Off = 0x18;
static constexpr uint32_t kField_Name = 0x70, kField_Desc = 0x71;
static constexpr int kDevFirst = 6191, kDevLast = 6258;
static const uint16_t kNeverUse[] = { 6231, 6241 };       // RipXic owns these (REPORT 3) - never repurpose
static const uint8_t kStub[] = { 0x48, 0x8B, 0x01, 0x48, 0x8B, 0x40, 0x10, 0xC3 };
static constexpr uintptr_t kMinPtr = 0x10000000;

static std::mutex g_mtx;
static std::atomic<bool> g_started{false};
static std::atomic<uintptr_t> g_vanilla_vt{0};
static uintptr_t g_stub = 0;
static std::string g_last_err;
static constexpr int kMaxVt = 1024;                       // our vtables (block+8), read lock-free by LocString
static std::atomic<uintptr_t> g_vts[kMaxVt];
static std::atomic<int> g_nvt{0};
static std::map<uintptr_t, uintptr_t*> g_blocks;          // provider -> its block (never freed)

namespace {   // 2026-11-04: internal linkage - forge.cpp has its own wb::Recipe / wb::Orig (ODR clash crashed forge.set)
struct Recipe { std::string name, desc, donor; };
struct Orig { uintptr_t name_prov = 0, desc_prov = 0; bool look = false; uint8_t pf[16]{}, ic[16]{}; uintptr_t dock = 0; uintptr_t ench = 0; uint64_t q38 = 0; std::string donor; };
}  // namespace
static std::map<std::string, Recipe> g_recipes;           // by base item KEY
static std::map<uint16_t, Orig> g_orig;                   // applied bases

// ---------------------------------------------------------------- memory helpers
static uint8_t* g_arena = nullptr; static size_t g_arena_left = 0;
static void* arena(size_t n) {
    n = (n + 15) & ~size_t(15);
    if (n > g_arena_left) {
        const size_t sz = std::max<size_t>(n, 1 << 16);
        g_arena = (uint8_t*)VirtualAlloc(nullptr, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_arena) { g_arena_left = 0; return nullptr; }
        g_arena_left = sz;
    }
    void* p = g_arena; g_arena += n; g_arena_left -= n; return p;
}
static bool ensure_stub() {
    if (g_stub) return true;
    void* p = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) return false;
    memcpy(p, kStub, sizeof kStub);
    DWORD o = 0;
    if (!VirtualProtect(p, 4096, PAGE_EXECUTE_READ, &o)) return false;
    FlushInstructionCache(GetCurrentProcess(), p, 4096);
    g_stub = (uintptr_t)p;
    return true;
}
static bool cas_seh(uintptr_t a, uint64_t expect, uint64_t val) {
    __try { return (uint64_t)_InterlockedCompareExchange64((volatile long long*)a, (long long)val, (long long)expect) == expect; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// one aligned 8-byte compare-exchange; true when [a] was `expect` and is now `val`
static bool aw64(uintptr_t a, uint64_t expect, uint64_t val) {
    if (a < 0x10000 || (a & 7)) return false;
    if (expect == val) { uint64_t cur = 0; return read_as(a, cur) && cur == val; }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    const DWORD pr = mbi.Protect & 0xFF;
    const bool w = pr == PAGE_READWRITE || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_WRITECOPY;
    DWORD old = 0;
    if (!w && !VirtualProtect((LPVOID)a, 8, (pr & (PAGE_EXECUTE | PAGE_EXECUTE_READ)) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &old)) return false;
    const bool r = cas_seh(a, expect, val);
    if (!w) { DWORD t; VirtualProtect((LPVOID)a, 8, old, &t); }
    return r;
}
// {ptr, u32 n, u32 cap}: growing -> pointer first, shrinking -> count first (readers never overrun)
static bool write_vec(uintptr_t a, const uint8_t nw[16]) {
    uint64_t cur[2]{}, want[2]{};
    if (!safe_read(a, cur, 16)) return false;
    memcpy(want, nw, 16);
    if ((uint32_t)want[1] >= (uint32_t)cur[1]) return aw64(a, cur[0], want[0]) && aw64(a + 8, cur[1], want[1]);
    return aw64(a + 8, cur[1], want[1]) && aw64(a, cur[0], want[0]);
}

// ---------------------------------------------------------------- tables (same walk as forge.cpp)
static uintptr_t items_mgr() { static uintptr_t g = 0; if (!g) g = Inventory::FindTableGlobal("iteminfo"); uintptr_t m = 0; if (g) read_as(g, m); return m; }
static uint32_t row_count() { uint32_t n = 0; const uintptr_t m = items_mgr(); if (m) read_as(m + 8, n); return n; }
static uintptr_t row_of(uint32_t i) {
    const uintptr_t m = items_mgr(); uint32_t n = 0; uintptr_t rows = 0, r = 0;
    if (!m || !read_as(m + 8, n) || i >= n || !read_as(m + 0x58, rows) || !rows || !read_as(rows + 8ull * i, r)) return 0;
    return r;
}
static std::string row_key(uintptr_t row) {
    uintptr_t w = 0, s = 0; char b[100] = {};
    if (!row || !tbl_row_w(row, w) || !w || !read_as(w, s) || !s || !safe_read(s, b, 96)) return "";
    b[96] = 0; return b;
}
static uint16_t type_of_key(const std::string& key) {
    static std::map<std::string, uint16_t> cache;
    if (key.empty()) return 0xFFFF;
    auto it = cache.find(key); if (it != cache.end() && row_key(row_of(it->second)) == key) return it->second;
    const uint32_t n = row_count();
    for (uint32_t i = 0; i < n && i < 0xFFFF; ++i) if (row_key(row_of(i)) == key) { cache[key] = (uint16_t)i; return (uint16_t)i; }
    return 0xFFFF;
}
static uint16_t equip_type(uintptr_t row) { uint16_t v = 0xFFFF; if (row) read_as(row + kRow_EquipType, v); return v; }
static uint32_t prefab_count(uintptr_t row) { uint32_t n = 0; if (row) read_as(row + kRow_Prefab + 8, n); return n; }
static uint32_t prov_offset(uintptr_t row, uintptr_t field) { uintptr_t p = 0; uint32_t off = 0; if (!row || !read_as(row + field, p) || p < kMinPtr || !read_as(p + kProv_Off, off)) return 0; return off; }
static bool is_dev(int t) { return t >= kDevFirst && t <= kDevLast; }
bool custom_is_dev_base(int t) { return is_dev(t); }   // forge.cpp refuses these rows (forge.set on 6198 crashed the game, 2026-11-01)
static bool never_use(int t) { for (auto x : kNeverUse) if (x == t) return true; return false; }
const char* custom_equip_label(uint16_t e) {
    switch (e) {
    case 0: return "1H sword"; case 1: return "Shield"; case 4: return "Helm"; case 5: return "Armor"; case 6: return "Gloves";
    case 7: return "Boots"; case 9: return "Necklace"; case 10: return "Ring"; case 15: return "2H axe"; case 16: return "1H axe";
    case 17: return "2H sword"; case 19: return "Mace"; case 21: return "Lance"; case 83: return "Cloak";
    default: return "Equipment"; }
}
#define equip_label custom_equip_label

// the real pa::LocalizationStringBase vtable, checked by RTTI name (never hard-coded)
static uintptr_t vanilla_vt() {
    uintptr_t v = g_vanilla_vt.load(); if (v) return v;
    const uint32_t n = row_count(); int seen = 0; uintptr_t cand = 0;
    for (uint32_t i = 0; i < n && i < 3000; ++i) {
        const uintptr_t row = row_of(i); uintptr_t p = 0, vt = 0; uint32_t off = 0;
        if (!row || !read_as(row + kRow_Name, p) || p < kMinPtr || !read_as(p + kProv_Off, off) || off == 0xFFFFFFFF || !read_as(p, vt)) continue;
        if (rtti_class_of(p) != "pa::LocalizationStringBase") continue;
        if (cand && vt != cand) return 0;                 // two different vtables -> don't guess
        cand = vt; if (++seen >= 8) break;
    }
    if (seen >= 8) { g_vanilla_vt = cand; log("[custom] LocalizationStringBase vtable %s", hexstr(cand).c_str()); }
    if (seen >= 8) return cand;
    if (seen == 0 && game_build() >= 3999) {   // 2.07 stripped the RTTI name: the vtable (in the exe) nearly every item-name provider has
        std::map<uintptr_t, int> votes; int total = 0; size_t isz = 0; const uintptr_t ib = game_base(&isz);
        for (uint32_t i = 0; i < n && i < 3000 && total < 200; ++i) {
            const uintptr_t row = row_of(i); uintptr_t p = 0, vt = 0; uint32_t off = 0;
            if (!row || !read_as(row + kRow_Name, p) || p < kMinPtr || !read_as(p + kProv_Off, off) || off == 0xFFFFFFFF || !read_as(p, vt)) continue;
            if (vt < ib || vt >= ib + isz) continue;
            ++votes[vt]; ++total;
        }
        uintptr_t best = 0; int bn = 0; for (auto& kv : votes) if (kv.second > bn) { bn = kv.second; best = kv.first; }
        if (total >= 32 && bn * 10 >= total * 9) {
            g_vanilla_vt = best; log("[custom] LocalizationStringBase vtable %s (2.07: %d of %d item-name providers)", hexstr(best).c_str(), bn, total);
            return best;
        }
    }
    return 0;
}
// provider of a loc field, checked to belong to this row only (key = itemKey<<32 | field)
static bool provider_of(uintptr_t row, uintptr_t field, uint32_t fid, uintptr_t& prov, std::string& err) {
    prov = 0;
    if (!read_as(row + field, prov) || prov < kMinPtr) { err = "row has no text provider"; return false; }
    uint32_t uk = 0; uint64_t k = 0;
    if (!read_as(row + kRow_UKey, uk) || !read_as(prov + kProv_Key, k) || k != (((uint64_t)uk << 32) | fid)) { err = "text provider does not belong to this row"; return false; }
    return true;
}

// ---------------------------------------------------------------- text swap
static void register_vt(uintptr_t vt) {
    const int n = g_nvt.load();
    for (int i = 0; i < n; ++i) if (g_vts[i].load() == vt) return;
    if (n >= kMaxVt) return;
    g_vts[n].store(vt); g_nvt.store(n + 1);
}
static bool swap_text(uintptr_t prov, const std::string& text, std::string& err) {
    const uintptr_t van = vanilla_vt();
    if (!van) { err = "LocalizationStringBase vtable not found yet"; return false; }
    if (!ensure_stub()) { err = "stub page alloc failed"; return false; }
    uintptr_t vt = 0; if (!read_as(prov, vt)) { err = "provider not readable"; return false; }
    char* s = (char*)arena(text.size() + 1);
    if (!s) { err = "out of memory"; return false; }
    memcpy(s, text.c_str(), text.size() + 1);
    auto it = g_blocks.find(prov);
    if (it != g_blocks.end() && vt == (uintptr_t)(it->second + 1)) {       // already ours: swap the text only
        _InterlockedExchange64((volatile long long*)&it->second[3], (long long)(uintptr_t)s);
        return true;
    }
    if (vt != van) { err = "provider vtable is not vanilla LocalizationStringBase (" + hexstr(vt) + ")"; return false; }
    uintptr_t* q = nullptr;
    if (it != g_blocks.end()) q = it->second;
    else {
        q = (uintptr_t*)arena(32);
        if (!q || !read_as(van - 8, q[0]) || !read_as(van, q[1])) { err = "vtable copy failed"; return false; }
        q[2] = g_stub; g_blocks[prov] = q; register_vt((uintptr_t)(q + 1));
    }
    _InterlockedExchange64((volatile long long*)&q[3], (long long)(uintptr_t)s);
    if (!aw64(prov, van, (uintptr_t)(q + 1))) { err = "vtable write failed"; return false; }
    return true;
}
static bool unswap(uintptr_t prov) {
    auto it = g_blocks.find(prov); const uintptr_t van = g_vanilla_vt.load();
    if (it == g_blocks.end() || !van) return false;
    return aw64(prov, (uintptr_t)(it->second + 1), van);
}
static bool copy_text_seh(uintptr_t s, char* out, size_t n) {
    __try { size_t i = 0; const char* p = (const char*)s; for (; i + 1 < n && p[i]; ++i) out[i] = p[i]; out[i] = 0; return i > 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
}
// Trinity Inventory::LocString (tools\port_sources.py patch_custom_item_text) asks here first
bool custom_loc_text(uintptr_t provider, char* out, size_t n) {
    const int c = g_nvt.load(std::memory_order_acquire);
    if (!c || !out || n < 2 || provider < kMinPtr) return false;
    uintptr_t vt = 0; if (!read_as(provider, vt)) return false;
    for (int i = 0; i < c; ++i) if (g_vts[i].load(std::memory_order_relaxed) == vt) {
        uintptr_t s = 0; if (!read_as(vt + 0x10, s) || !s) return false;
        return copy_text_seh(s, out, n);
    }
    return false;
}

// ---------------------------------------------------------------- look
static bool restore_look(uintptr_t row, Orig& o) {
    if (!o.look) return true;
    bool r = write_vec(row + kRow_Prefab, o.pf) & write_vec(row + kRow_Icons, o.ic);
    uintptr_t cur = 0; read_as(row + kRow_Dock, cur); r &= aw64(row + kRow_Dock, cur, o.dock);
    if (o.ench) { uintptr_t ce = 0; read_as(row + kRow_Ench, ce); r &= aw64(row + kRow_Ench, ce, o.ench); }
    if (o.q38) { uint64_t cq = 0; read_as(row + kRow_Q38, cq); uint64_t nq = (cq & ~kTierMask) | (o.q38 & kTierMask); r &= aw64(row + kRow_Q38, cq, nq); }
    if (r) { o.look = false; o.donor.clear(); }
    return r;
}
static bool apply_look(uint16_t t, uintptr_t row, const std::string& donorKey, Orig& o, std::string& err) {
    const uint16_t dt = type_of_key(donorKey);
    const uintptr_t drow = dt == 0xFFFF ? 0 : row_of(dt);
    if (!drow) { err = "donor item '" + donorKey + "' not found"; return false; }
    if (dt == t || is_dev(dt)) { err = "donor must be a normal (non dev-block) item"; return false; }
    if (equip_type(drow) != equip_type(row)) { err = std::string("donor equip type differs (base ") + equip_label(equip_type(row)) + ", donor " + equip_label(equip_type(drow)) + ")"; return false; }
    if (!prefab_count(drow)) { err = "donor has no model"; return false; }
    if (o.look && o.donor == donorKey) return true;
    if (o.look && !restore_look(row, o)) { err = "could not restore the previous look"; return false; }
    if (!safe_read(row + kRow_Prefab, o.pf, 16) || !safe_read(row + kRow_Icons, o.ic, 16) || !read_as(row + kRow_Dock, o.dock)) { err = "base row not readable"; return false; }
    uint8_t pf[16], ic[16]; uintptr_t dock = 0;
    if (!safe_read(drow + kRow_Prefab, pf, 16) || !safe_read(drow + kRow_Icons, ic, 16) || !read_as(drow + kRow_Dock, dock)) { err = "donor row not readable"; return false; }
    uintptr_t dench = 0; uint64_t dq = 0;
    if (!read_as(row + kRow_Ench, o.ench) || !read_as(row + kRow_Q38, o.q38) || !read_as(drow + kRow_Ench, dench) || !read_as(drow + kRow_Q38, dq)) { err = "stats not readable"; return false; }
    o.look = true; o.donor = donorKey;
    bool r = write_vec(row + kRow_Prefab, pf) & write_vec(row + kRow_Icons, ic);
    r &= aw64(row + kRow_Dock, o.dock, dock);
    if (dench) r &= aw64(row + kRow_Ench, o.ench, dench);
    { uint64_t nq = (o.q38 & ~kTierMask) | (dq & kTierMask); if (nq != o.q38) r &= aw64(row + kRow_Q38, o.q38, nq); }
    if (!r) { restore_look(row, o); err = "look write failed (restored)"; return false; }
    return true;
}

// ---------------------------------------------------------------- apply / restore
static bool base_ok(uint16_t t, std::string& err) {
    if (!is_dev(t)) { err = "base must be a dev-block row 6191-6258"; return false; }
    if (never_use(t)) { err = "base " + std::to_string(t) + " is reserved - pick another base row"; return false; }
    const uintptr_t row = row_of(t);
    if (!row) { err = "base row not found"; return false; }
    if (prov_offset(row, kRow_Name) != 0xFFFFFFFF) { err = "base has shipped name text - not a free row"; return false; }
    if (!prefab_count(row)) { err = "base has no model"; return false; }
    return true;
}
static void restore_type(uint16_t t) {
    auto it = g_orig.find(t); if (it == g_orig.end()) return;
    Orig& o = it->second; const uintptr_t row = row_of(t);
    if (o.name_prov && unswap(o.name_prov)) o.name_prov = 0;
    if (o.desc_prov && unswap(o.desc_prov)) o.desc_prov = 0;
    if (row) restore_look(row, o);
    if (!o.name_prov && !o.desc_prov && !o.look) g_orig.erase(it);
    else log("[custom] restore of type %u incomplete (name %d desc %d look %d)", t, o.name_prov != 0, o.desc_prov != 0, (int)o.look);
}
static bool apply_type(uint16_t t, const Recipe& r, std::string& err) {
    if (!itemdef_verified()) { err = "ItemInfo layout not verified on this game version (auto-heal) - not changed"; return false; }
    if (!base_ok(t, err)) return false;
    const uintptr_t row = row_of(t);
    Orig& o = g_orig[t];
    auto text = [&](const std::string& s, uintptr_t field, uint32_t fid, uintptr_t& slot) -> bool {
        if (s.empty()) { if (slot && unswap(slot)) slot = 0; return true; }
        uintptr_t p = 0; if (!provider_of(row, field, fid, p, err)) return false;
        if (!swap_text(p, s, err)) return false;
        slot = p; return true;
    };
    bool okk = text(r.name, kRow_Name, kField_Name, o.name_prov) && text(r.desc, kRow_Desc, kField_Desc, o.desc_prov);
    if (okk) { if (r.donor.empty()) restore_look(row, o); else okk = apply_look(t, row, r.donor, o, err); }
    if (!o.name_prov && !o.desc_prov && !o.look) g_orig.erase(t);
    return okk;
}
static int apply_all(std::string& err) {
    int n = 0;
    for (auto& kv : g_recipes) {
        const uint16_t t = type_of_key(kv.first);
        if (t == 0xFFFF) { err = kv.first + ": not found"; continue; }
        std::string e; if (apply_type(t, kv.second, e)) ++n; else err = kv.first + ": " + e;
    }
    return n;
}
static void restore_all() { std::vector<uint16_t> ts; for (auto& kv : g_orig) ts.push_back(kv.first); for (auto t : ts) restore_type(t); }

// ---------------------------------------------------------------- persistence (bin\custom_items.json)
static std::string cfg_path() { return g_cfg.root + "\\custom_items.json"; }
static void save_recipes() {
    json j = json::object();
    for (auto& kv : g_recipes) j[kv.first] = { {"name", kv.second.name}, {"desc", kv.second.desc}, {"look_donor", kv.second.donor} };
    std::ofstream(cfg_path()) << json({ {"items", j} }).dump(1);
}
static void load_recipes() {
    std::ifstream f(cfg_path()); if (!f) return;
    json j; try { f >> j; } catch (...) { return; }
    if (!j.is_object() || !j.contains("items") || !j["items"].is_object()) return;
    for (auto& [k, v] : j["items"].items()) {
        if (!v.is_object()) continue;
        Recipe r; r.name = v.value("name", std::string()); r.desc = v.value("desc", std::string()); r.donor = v.value("look_donor", std::string());
        g_recipes[k] = r;
    }
}

// ---------------------------------------------------------------- reads
static std::string provider_text(uintptr_t row, uintptr_t field) {
    char b[512] = ""; uintptr_t p = 0;
    if (!row || !read_as(row + field, p) || p < kMinPtr) return "";
    if (custom_loc_text(p, b, sizeof b)) return b;
    return "";
}
static const char* vcall_seh(uintptr_t prov, uintptr_t fn) {
    __try { return reinterpret_cast<const char* (__fastcall*)(void*, int)>(fn)((void*)prov, 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static json getname_field(uintptr_t row, uintptr_t field) {
    uintptr_t p = 0, vt = 0, fn = 0;
    if (!read_as(row + field, p) || p < kMinPtr || !read_as(p, vt) || !read_as(vt + 8, fn)) return nullptr;
    const uintptr_t van = g_vanilla_vt.load();
    json j = { {"provider", hexstr(p)}, {"vtable", hexstr(vt)}, {"custom", van && vt != van}, {"pool_offset", hexstr(prov_offset(row, field))} };
    const char* s = vcall_seh(p, fn); char b[512] = "";      // the game's own getter through the vtable (what the UI does)
    if (s) copy_text_seh((uintptr_t)s, b, sizeof b);
    j["vcall"] = b; j["trainer"] = provider_text(row, field);
    return j;
}
static json item_json(uint16_t t) {
    const uintptr_t row = row_of(t); if (!row) return nullptr;
    const std::string key = row_key(row);
    char nm[256] = ""; Inventory::NameForTypeId(t, nm, sizeof nm);
    json j = { {"type", t}, {"key", key}, {"name", nm}, {"equip_type", equip_type(row)}, {"equip", equip_label(equip_type(row))}, {"prefabs", prefab_count(row)} };
    auto io = g_orig.find(t); const bool a = io != g_orig.end();
    j["applied"] = { {"name", a && io->second.name_prov}, {"desc", a && io->second.desc_prov}, {"look", a && io->second.look}, {"donor", a ? io->second.donor : std::string()} };
    auto ir = g_recipes.find(key);
    if (ir != g_recipes.end()) j["saved"] = { {"name", ir->second.name}, {"desc", ir->second.desc}, {"look_donor", ir->second.donor} };
    return j;
}
static int64_t num(const json& a, const char* k, int64_t d) {
    if (!a.contains(k)) return d;
    if (a[k].is_string()) return _strtoi64(a[k].get<std::string>().c_str(), nullptr, 0);
    if (a[k].is_number()) return a[k].get<int64_t>();
    return d;
}
static uint16_t base_arg(const json& a) {
    if (a.contains("base")) return (uint16_t)num(a, "base", 0xFFFF);
    if (a.contains("type")) return (uint16_t)num(a, "type", 0xFFFF);
    return type_of_key(a.value("key", std::string()));
}

// caller holds inventory_ui_mutex (the Items tab already does; ENGINE.CALL goes through custom_call)
json custom_call_locked(const std::string& fn, const json& a) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (fn == "custom.status") {
        json items = json::object();
        for (auto& kv : g_recipes) { const uint16_t t = type_of_key(kv.first); items[kv.first] = t == 0xFFFF ? json(nullptr) : item_json(t); }
        return ok({ {"vanilla_vtable", hexstr(vanilla_vt())}, {"stub", hexstr(g_stub)}, {"swapped_providers", (int)g_blocks.size()},
                    {"applied_bases", (int)g_orig.size()}, {"items", items}, {"last_error", g_last_err} });
    }
    if (fn == "custom.candidates") {     // {equip_type?} dev-block rows with no shipped text
        const int want = a.contains("equip_type") ? (int)num(a, "equip_type", -1) : a.contains("equipType") ? (int)num(a, "equipType", -1) : -1;
        const bool inv = Inventory::Ready();
        json out = json::array();
        for (int t = kDevFirst; t <= kDevLast; ++t) {
            const uintptr_t row = row_of(t); if (!row) continue;
            if (prov_offset(row, kRow_Name) != 0xFFFFFFFF || !prefab_count(row)) continue;
            const uint16_t e = equip_type(row);
            if (want >= 0 && e != want) continue;
            const std::string key = row_key(row);
            const bool owned = inv && Inventory::IsTypeIdOwned((uint16_t)t), mine = g_recipes.count(key) != 0;
            char nm[128] = ""; Inventory::NameForTypeId((uint16_t)t, nm, sizeof nm);
            out.push_back({ {"type", t}, {"key", key}, {"name", nm}, {"equip_type", e}, {"equip", equip_label(e)}, {"owned", owned},
                            {"reserved", never_use(t)}, {"custom", mine}, {"usable", !never_use(t) && (mine || (inv && !owned))} });
        }
        return ok(out);
    }
    if (fn == "custom.donors") {         // {base, q, max} normal items with the same equip type and a model
        const uint16_t t = base_arg(a); const uintptr_t row = row_of(t);
        if (!row) return fail("NOT_FOUND", "no such base");
        const uint16_t e = equip_type(row);
        std::string q = a.value("q", std::string()); for (auto& c : q) c = (char)tolower(c);
        const size_t mx = (size_t)num(a, "max", 400);
        json out = json::array(); const uint32_t n = row_count();
        for (uint32_t i = 0; i < n && out.size() < mx; ++i) {
            if (is_dev((int)i)) continue;
            const uintptr_t r = row_of(i);
            if (!r || equip_type(r) != e || !prefab_count(r)) continue;
            char nm[128] = ""; Inventory::NameForTypeId((uint16_t)i, nm, sizeof nm);
            const std::string key = row_key(r);
            if (!q.empty()) { std::string s = std::string(nm) + " " + key; for (auto& c : s) c = (char)tolower(c); if (s.find(q) == std::string::npos) continue; }
            out.push_back({ {"type", i}, {"key", key}, {"name", nm} });
        }
        return ok(out);
    }
    if (fn == "custom.set") {            // {base|key, name?, desc?, donor? (key or type)}; "" clears that part
        const uint16_t t = base_arg(a);
        std::string err;
        if (t == 0xFFFF || !base_ok(t, err)) return fail("REFUSED", err.empty() ? "no such base" : err);
        const std::string key = row_key(row_of(t));
        const bool fresh = !g_recipes.count(key);
        if (fresh) {                       // a NEW base must not be something the player already has
            if (!Inventory::Ready()) return fail("NOT_READY", "inventory not ready - can't check ownership");
            if (Inventory::IsTypeIdOwned(t)) return fail("REFUSED", "you own this item - pick an unused base");
        }
        if (tx_active()) return fail("BUSY", "the game is saving - try again in a second");
        if (!vanilla_vt()) return fail("NOT_READY", "LocalizationStringBase vtable not found yet");
        Recipe r = fresh ? Recipe{} : g_recipes[key];
        if (a.contains("name")) r.name = a.value("name", std::string());
        if (a.contains("desc")) r.desc = a.value("desc", std::string());
        if (a.contains("donor")) {
            const json& d = a["donor"];
            if (d.is_number()) r.donor = row_key(row_of((uint32_t)d.get<int64_t>()));
            else if (d.is_string()) { const std::string s = d.get<std::string>(); r.donor = (!s.empty() && isdigit((unsigned char)s[0])) ? row_key(row_of((uint32_t)_strtoi64(s.c_str(), nullptr, 0))) : s; }
            else r.donor.clear();
        }
        if (a.contains("look_donor") && a["look_donor"].is_string()) r.donor = a["look_donor"].get<std::string>();
        guard_note_feature("custom:set");
        if (r.name.empty() && r.desc.empty() && r.donor.empty()) { restore_type(t); g_recipes.erase(key); save_recipes(); return ok(item_json(t)); }
        if (!apply_type(t, r, err)) { g_last_err = key + ": " + err; return fail("FAILED", err); }
        g_recipes[key] = r; save_recipes();
        return ok(item_json(t));
    }
    if (fn == "custom.restore") {        // {base|key} or {all:true}; keep:true keeps the saved recipe (re-applied by set / next start)
        const bool keep = a.value("keep", false);
        if (a.value("all", false)) { restore_all(); if (!keep) { g_recipes.clear(); save_recipes(); } return ok({ {"left_applied", (int)g_orig.size()} }); }
        const uint16_t t = base_arg(a); const std::string key = row_key(row_of(t));
        if (t == 0xFFFF || key.empty()) return fail("NOT_FOUND", "no such base");
        restore_type(t);
        if (!keep) { g_recipes.erase(key); save_recipes(); }
        return ok(item_json(t));
    }
    if (fn == "custom.getname") {        // {type}: name + desc via the game's own vcall and via the trainer's reader
        const uint16_t t = base_arg(a); const uintptr_t row = row_of(t);
        if (!row) return fail("NOT_FOUND", "no such type");
        char nm[256] = ""; Inventory::NameForTypeId(t, nm, sizeof nm);
        return ok({ {"type", t}, {"key", row_key(row)}, {"inventory_name", nm}, {"name", getname_field(row, kRow_Name)}, {"desc", getname_field(row, kRow_Desc)} });
    }
    return fail("NOT_FOUND", "no custom call '" + fn + "'");
}
json custom_call(const std::string& fn, const json& a) {   // ENGINE.CALL entry (main thread)
    std::lock_guard<std::mutex> inv(inventory_ui_mutex());
    return custom_call_locked(fn, a);
}

void custom_init() {
    if (g_started.exchange(true)) return;
    { std::lock_guard<std::mutex> lk(g_mtx); load_recipes(); }
    std::thread([] {
        for (int i = 0; i < 600; ++i) {           // wait for the item table + loc vtable, then apply saved items once
            Sleep(1000);
            if (g_retired || g_features_off) return;
            if (row_count() < 1000 || tx_active()) continue;
            std::lock_guard<std::mutex> lk(g_mtx);
            if (g_recipes.empty()) return;
            if (!vanilla_vt()) continue;
            std::string err; const int n = apply_all(err);
            if (!err.empty()) g_last_err = err;
            log("[custom] applied %d saved custom item(s)%s%s", n, err.empty() ? "" : " - ", err.c_str());
            return;
        }
    }).detach();
}
void custom_all_off() {   // reload / panic / retire: everything back to vanilla (custom_items.json is kept)
    std::lock_guard<std::mutex> lk(g_mtx);
    restore_all();
}

}  // namespace wb
