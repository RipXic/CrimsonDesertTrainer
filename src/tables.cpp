// Crimson Bridge - lazy StaticInfo tables (game 1.0.0.3840 and later).
//
// Up to 1.0.0.3576 every *info table was loaded at start: table = [global], u32 count at +8, row pointers at +0x58.
// From 1.0.0.3840 the rows are loaded on demand and dropped again:
//   typed GetRow(table rcx, u16 index edx) -> row   (one copy per table, e.g. ItemInfo 0x3EA540 on 3840)
//   table: +0x18 slots (0x30 each), +0x20 u32 count; slot +0x08 = name holder ([[slot+8]] -> "Pyeonjeon_Arrow"),
//          +0x20 = row (null = not loaded), +0x28 = u64 expiry (now + 30000 ms, set by every GetRow)
//   the per-table sweep (0x2901D50 etc.) frees a row when expiry <= now.
// Edits the trainer makes to rows (stack caps, forge stats, mount limits, ...) would be lost when a row is dropped. So:
//   1. find each table by its loader name ("iteminfo") at runtime: loader -> its GetRow copy -> the global the game's
//      callers pass as the table (mov rcx,[rip+X]; call GetRow) - no addresses per game version;
//   2. load every row of a table the trainer asks for through the game's own GetRow (game thread, a few hundred per tick),
//      and keep them PINNED (expiry = max, refreshed a slice per frame - each game access resets it to now + 30 s);
//   3. hand FindTableGlobal a compatible table (count at +8, row pointers at +0x58), so the existing row code works;
//      the row's name holder moved from row+0 to the slot: tbl_key_field(row).
// Field offsets inside rows moved too: heal_fo() (heal.cpp) translates the trainer's 3479 offsets by field name.
// AI doorway: ENGINE.CALL tables.status | tables.row {name, index}
#include "common.h"
#include <map>
#include <unordered_map>
#include <cctype>
#include <thread>
#include <cmath>

namespace wb {
namespace {

struct LazyTbl {
    std::string name;
    uintptr_t global = 0, getrow = 0;      // game global holding the table object, its typed GetRow
    uintptr_t fakeHolder = 0;              // what FindTableGlobal returns: [fakeHolder] = compat table
    uint8_t* fake = nullptr;               // compat table: +8 u32 count (set when every row is in), +0x58 row pointers
    uintptr_t* rows = nullptr;
    uint32_t count = 0, next = 0, failed = 0, reloaded = 0, retry = 0;
    bool wanted = false, done = false;
};

std::mutex g_m;
std::map<std::string, LazyTbl*> g_tbl;               // lower-case loader name -> table
std::vector<LazyTbl*> g_unnamed;                     // GetRow copies without a recognised loader: named by RTTI at run time
std::unordered_map<uintptr_t, uintptr_t> g_rowSlot;  // row -> slot (name holder lookup)
std::atomic<int> g_state{0};                          // 0 not scanned, 1 lazy tables found, 2 not a lazy-table game
std::once_flag g_once;
std::atomic<bool> g_tickAdded{false};
uint64_t g_scanMs = 0;

std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

bool rd(uintptr_t a, void* o, size_t n) { return safe_read(a, o, n); }

// Zeroed memory from the TOP of the address space for the compat tables. Trinity treats every pointer below 0x10000000 as
// invalid (kMinPointer); up to 1.0.9 these came from the CRT heap, which sits below that line in some sessions - then the
// CharacterInfo check rejected the table, the controlled character was never identified ("no native character identity")
// and auto parry / auto counter never fired (Discord + RipXic's test, 2026-11-29). Never freed, like before.
void* hi_alloc(size_t n) {
    void* p = VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN, PAGE_READWRITE);
    if (p && reinterpret_cast<uintptr_t>(p) < 0x10000000) { VirtualFree(p, 0, MEM_RELEASE); p = nullptr; }
    return p;
}
template <class T> T rv(uintptr_t a) { T v{}; rd(a, &v, sizeof v); return v; }

void scan() {
    const ULONGLONG t0 = GetTickCount64();
    size_t gsize = 0; const uintptr_t base = game_base(&gsize);
    if (!base || !gsize) { g_state = 2; return; }
    // scan the executable sections in place (committed, read-only code pages); rva ranges [lo, hi)
    const uint8_t* b = reinterpret_cast<const uint8_t*>(base);
    std::vector<std::pair<size_t, size_t>> code;
    for (auto& r : readable_regions(base, gsize)) if (r.exec && r.size > 64) code.push_back({ r.start - base, r.start - base + r.size });
    if (code.empty()) { g_state = 2; return; }
    auto rel32 = [&](size_t at) { int32_t v; memcpy(&v, b + at, 4); return v; };
    auto fstart = [&](size_t lo, size_t p) -> uintptr_t {   // start of the function containing p: 16-aligned after int3 padding
        for (size_t q = p & ~size_t(15); q > lo + 16 && p - q < 0x1000; q -= 16) if (b[q - 1] == 0xCC) return q;
        return 0;
    };

    // 1. loaders: lea r8,[rip+name]; mov rdx,[r14+0x10]; lea rcx,[rbp+0x50]; call <deserializer>
    std::map<uintptr_t, std::string> loaderName;   // loader start rva -> name
    static const uint8_t kL[] = { 0x49, 0x8B, 0x56, 0x10, 0x48, 0x8D, 0x4D, 0x50, 0xE8 };
    for (auto& rg : code) for (size_t i = rg.first; i + 16 < rg.second; ++i) {
        if (b[i] != 0x4C || b[i + 1] != 0x8D || b[i + 2] != 0x05 || memcmp(b + i + 7, kL, sizeof kL)) continue;
        const uintptr_t s = (uintptr_t)(i + 7 + rel32(i + 3));
        char nm[64] = {}; if (!rd(base + s, nm, sizeof nm - 1)) continue;
        if (!isalpha((unsigned char)nm[0])) continue;
        const uintptr_t f = fstart(rg.first, i); if (!f) continue;
        loaderName.emplace(f, lower(nm));
    }
    if (loaderName.empty()) { g_state = 2; log("[tables] no lazy table loaders - tables are loaded at start on this game version"); return; }

    // 2. GetRow copies by their own shape (every copy, also the ones whose loader looks different):
    //    prologue; mov ebp,edx; mov rsi,rcx; cmp edx,[rcx+0x20]; jae; mov rcx,[rcx+8]; call <storage ready>
    //    named by the loader they call (movzx r8d,bp; lea rdx,[rsp+0x48]; mov rcx,rsi; call <loader>), else later by the
    //    RTTI class of the table object ("pa::FactionNodeInfoManager" -> factionnodeinfo, see resolve_unnamed)
    std::map<uintptr_t, std::string> getrowName;   // GetRow start rva -> name ("" = name it at run time)
    static const uint8_t kShape[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57,
                                      0x48, 0x83, 0xEC, 0x30, 0x8B, 0xEA, 0x48, 0x8B, 0xF1, 0x3B, 0x51, 0x20, 0x0F, 0x83 };
    static const uint8_t kShape2[] = { 0x48, 0x8B, 0x49, 0x08, 0xE8 };
    static const uint8_t kG[] = { 0x44, 0x0F, 0xB7, 0xC5, 0x48, 0x8D, 0x54, 0x24, 0x48, 0x48, 0x8B, 0xCE, 0xE8 };
    // Another mod may have hooked a GetRow (ItemPricesAndTypes.asi hooks the iteminfo one with MinHook): its first
    // instruction (the 5-byte mov [rsp+8],rbx) is then a 5-byte jmp to that mod's detour, and the rest is unchanged.
    // Accept that too - calling the function still runs the game's GetRow behind the other mod's hook.
    int hookedRows = 0;
    for (auto& rg : code) for (size_t i = rg.first; i + 0x200 < rg.second; ++i) {
        if (b[i] != 0x48 && b[i] != 0xE9) continue;
        const bool hooked = b[i] == 0xE9;
        if (memcmp(b + i + (hooked ? 5 : 0), kShape + (hooked ? 5 : 0), sizeof kShape - (hooked ? 5 : 0)) || memcmp(b + i + 0x22, kShape2, sizeof kShape2)) continue;
        if (hooked) ++hookedRows;
        std::string nm;
        for (size_t k = i + 0x30; k < i + 0x180 && nm.empty(); ++k)
            if (b[k] == 0x44 && !memcmp(b + k, kG, sizeof kG)) { auto it = loaderName.find((uintptr_t)(k + 17 + rel32(k + 13))); if (it != loaderName.end()) nm = it->second; }
        getrowName.emplace(i, nm);
    }

    // 3. callers of each GetRow: the most common `mov rcx,[rip+X]` right before the call = the table global
    std::map<uintptr_t, std::map<uintptr_t, int>> votes;   // getrow -> global -> count
    for (auto& rg : code) for (size_t i = rg.first + 40; i + 5 < rg.second; ++i) {
        if (b[i] != 0xE8) continue;
        const uintptr_t t = (uintptr_t)(i + 5 + rel32(i + 1));
        if (!getrowName.count(t)) continue;
        for (size_t k = i - 7; k + 32 > i; --k)                // mov rcx,[rip+X] = 48 8B 0D rel32, within 32 bytes before
            if (b[k] == 0x48 && b[k + 1] == 0x8B && b[k + 2] == 0x0D) { votes[t][(uintptr_t)(k + 7 + rel32(k + 3))]++; break; }
    }
    int found = 0;
    std::lock_guard<std::mutex> lk(g_m);
    for (auto& gv : votes) {
        uintptr_t best = 0; int bn = 0; for (auto& v : gv.second) if (v.second > bn) { bn = v.second; best = v.first; }
        if (!best || bn < 2) continue;
        auto* t = new LazyTbl(); t->name = getrowName[gv.first]; t->global = base + best; t->getrow = base + gv.first;
        if (t->name.empty()) { g_unnamed.push_back(t); ++found; continue; }
        if (g_tbl.count(t->name)) { delete t; continue; }
        g_tbl[t->name] = t; ++found;
    }
    g_scanMs = GetTickCount64() - t0;
    g_state = found ? 1 : 2;
    log("[tables] lazy tables: %zu loaders, %zu GetRow copies (%d hooked by another mod), %d tables with a global (%llu ms)", loaderName.size(), getrowName.size(), hookedRows, found, g_scanMs);
}

uintptr_t table_obj(const LazyTbl& t) { const uintptr_t o = rv<uintptr_t>(t.global); return o > 0x10000 ? o : 0; }
// g_m held. Loader name first; else name the unnamed tables whose object exists now by their manager class
// ("pa::FactionNodeInfoManager" -> "factionnodeinfo"); on 2.07+ the tables in kByKey by their row key.
// Game 2.07 (1.0.0.3999) stripped most RTTI names, so the manager class is gone for many tables, and the loader-name
// match mislabels one (the "knowledgeinfo" loader leads to the FactionNodeInfo table: skills catalog empty, dispatch /
// Places without their node table). On 2.07+ these tables are named by a row key only they have (the slot's name
// holder is filled even before the row is loaded); a label that contradicts its key is dropped. first = the key must
// be row 0's (checked with tables.status {unnamed:true}).
struct ByKey { const char* table; const char* key; bool first; };
static const ByKey kByKey[] = {
    { "characterinfo", "Kliff", false }, { "inventoryinfo", "Money", true },
    { "itemgroupinfo", "ItemGroup_Category_Equipment", true }, { "statusinfo", "Hp", true },
    { "levelgimmicksceneobjectinfo", "Quest_Bell", true },   // same GetRow spacing as 3850 (inventory +0x3F0)
    { "knowledgeinfo", "Knowledge_Hp", true }, { "factionnodeinfo", "Node_Her_Temporary_Camp", true } };
static const ByKey* by_key(const std::string& want) {
    if (game_build() < 3999) return nullptr;
    for (const auto& k : kByKey) if (want == k.table) return &k;
    return nullptr;
}
// 1 = the table holds the key, 0 = it does not, -1 = the game has not created the table object yet
static int has_key(const LazyTbl* t, const ByKey& kk) {
    const uintptr_t o = rv<uintptr_t>(t->global); if (o < 0x10000) return -1;
    const uint32_t cnt = rv<uint32_t>(o + 0x20); const uintptr_t s0 = rv<uintptr_t>(o + 0x18);
    if (!cnt || cnt > 200000 || s0 < 0x10000) return -1;
    for (uint32_t i = 0; i < cnt && i < (kk.first ? 1u : 20000u); ++i) {
        const uintptr_t w = rv<uintptr_t>(s0 + 0x30ull * i + 8); if (w < 0x10000) continue;
        const uintptr_t p = rv<uintptr_t>(w); if (p < 0x10000) continue;
        char nm[64] = {}; if (!rd(p, nm, sizeof nm - 1)) continue;
        if (strcmp(nm, kk.key) == 0) return 1;
    }
    return 0;
}
LazyTbl* find_tbl(const std::string& want) {
    const ByKey* kk = by_key(want);
    auto it = g_tbl.find(want);
    if (it != g_tbl.end()) {
        LazyTbl* t = it->second;
        if (!kk || t->fake) return t;                 // already handed out: keep it
        const int v = has_key(t, *kk);
        if (v == 1) return t;
        if (v < 0) return nullptr;                    // not created yet: decide on a later call
        log("[tables] %s: label dropped - row key '%s' is not in that table (global %s)", want.c_str(), kk->key, hexstr(t->global - game_base()).c_str());
        g_tbl.erase(it); t->name.clear(); g_unnamed.push_back(t);
    }
    if (!kk) for (size_t k = 0; k < g_unnamed.size(); ++k) {   // other builds / tables: by the manager class
        LazyTbl* t = g_unnamed[k];
        const uintptr_t o = rv<uintptr_t>(t->global); if (o < 0x10000) continue;
        std::string c = rtti_class_of(o); if (c.rfind("pa::", 0) == 0) c = c.substr(4);
        if (c.size() > 7 && c.compare(c.size() - 7, 7, "Manager") == 0) c.resize(c.size() - 7); else continue;
        c = lower(c); if (c.empty() || g_tbl.count(c)) continue;
        t->name = c; g_tbl[c] = t; g_unnamed.erase(g_unnamed.begin() + k); --k;
        log("[tables] %s: table found by its manager class (global %s, GetRow %s)", c.c_str(), hexstr(t->global - game_base()).c_str(), hexstr(t->getrow - game_base()).c_str());
        if (c == want) return t;
    }
    if (!kk) return nullptr;
    for (size_t k = 0; k < g_unnamed.size(); ++k) {
        LazyTbl* t = g_unnamed[k]; if (has_key(t, *kk) != 1) continue;
        t->name = kk->table; g_tbl[t->name] = t; g_unnamed.erase(g_unnamed.begin() + k);
        log("[tables] %s: table found by its row key '%s' (global %s, GetRow %s)", kk->table, kk->key, hexstr(t->global - game_base()).c_str(), hexstr(t->getrow - game_base()).c_str());
        return t;
    }
    for (auto i2 = g_tbl.begin(); i2 != g_tbl.end(); ++i2) {   // mislabeled by the loader-name match (not handed out yet)
        LazyTbl* t = i2->second; if (t->fake) continue;
        if (const ByKey* own = by_key(i2->first)) if (has_key(t, *own) == 1) continue;   // rightly labeled
        if (has_key(t, *kk) != 1) continue;
        log("[tables] %s: table was labeled '%s' - relabeled by its row key '%s' (global %s)", kk->table, i2->first.c_str(), kk->key, hexstr(t->global - game_base()).c_str());
        g_tbl.erase(i2); t->name = kk->table; g_tbl[t->name] = t;
        return t;
    }
    return nullptr;
}
uintptr_t slot_of(uintptr_t tobj, uint32_t i) { const uintptr_t s = rv<uintptr_t>(tobj + 0x18); return s ? s + 0x30ull * i : 0; }

using GetRow_t = uintptr_t(__fastcall*)(uintptr_t table, uint32_t index);
uintptr_t call_getrow(uintptr_t fn, uintptr_t tobj, uint32_t i) {
    __try { return reinterpret_cast<GetRow_t>(fn)(tobj, i); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// Re-pin rows [from, to) of one table with plain memory access inside one __try. Until 1.0.9 every row of every pinned
// table (~84,000) was re-pinned every 2 s on the game thread with two ReadProcessMemory calls per row plus
// VirtualProtect + WriteProcessMemory where the game had reset the expiry: a 50-60 ms hitch every 2 s (measured), the
// "stutter every 2 seconds" reports on Nexus and Discord. Rows the game dropped and reloaded are reported in mv.
struct Moved { uint32_t i; uintptr_t r; };
int pin_rows(uintptr_t s0, const uintptr_t* rows, uint32_t from, uint32_t to, Moved* mv, int maxMv, int* nMv) {
    *nMv = 0; int pinned = 0;
    __try {
        for (uint32_t i = from; i < to; ++i) {
            if (!rows[i]) continue;
            volatile uint64_t* slot = reinterpret_cast<volatile uint64_t*>(s0 + 0x30ull * i);
            const uint64_t r = slot[4];                       // +0x20 row (0 = not loaded)
            if (!r) continue;
            if (r != rows[i] && *nMv < maxMv) mv[(*nMv)++] = { i, (uintptr_t)r };
            if (slot[5] != ~0ull) { slot[5] = ~0ull; ++pinned; }   // +0x28 expiry
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return pinned;
}

// game thread: load the wanted tables a few hundred rows at a time, then keep them pinned
void tick() {
    if (g_state != 1) return;
    LARGE_INTEGER f, a, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    const LONGLONG budget = f.QuadPart / 500;   // 2 ms per frame for loading
    std::lock_guard<std::mutex> lk(g_m);
    for (auto& kv : g_tbl) {
        LazyTbl& t = *kv.second; if (!t.wanted || t.done) continue;
        const uintptr_t to = table_obj(t); if (!to) continue;
        if (!t.count) {
            const uint32_t cnt = rv<uint32_t>(to + 0x20); if (!cnt || cnt > 200000) continue;
            *reinterpret_cast<uintptr_t*>(t.fake) = rv<uintptr_t>(to);   // the real manager's vtable: RTTI class checks keep working
            t.rows = static_cast<uintptr_t*>(hi_alloc(sizeof(uintptr_t) * cnt)); if (!t.rows) continue;
            t.count = cnt; *reinterpret_cast<uintptr_t**>(t.fake + 0x58) = t.rows;
        }
        while (t.next < t.count) {
            const uint32_t i = t.next; const uintptr_t s = slot_of(to, i);
            uintptr_t r = rv<uintptr_t>(s + 0x20);
            if (!r && rv<uint32_t>(s) != 0) r = call_getrow(t.getrow, to, i);   // slot +0 = row key (0 = empty slot)
            if (r) { t.rows[i] = r; g_rowSlot[r] = s; const uint64_t pin = ~0ull; safe_write(s + 0x28, &pin, 8); }
            else if (rv<uint32_t>(s) != 0) {   // not loadable yet (game data still loading): retry this row next frame, give up after ~5 s
                if (++t.retry < 300) return;
                ++t.failed;
            }
            t.retry = 0; ++t.next;
            QueryPerformanceCounter(&c); if (c.QuadPart - a.QuadPart > budget) return;
        }
        *reinterpret_cast<uint32_t*>(t.fake + 8) = t.count; t.done = true;
        log("[tables] %s: %u rows loaded and pinned (%u failed)", t.name.c_str(), t.count, t.failed);
    }
    // re-pin a small slice every frame (every game access resets the expiry to now + 30 s): 1024 rows per frame, so a
    // full pass over ~84,000 rows takes about 1.5 s at 60 FPS and stays far inside the 30 s even at low frame rates
    static size_t pinTbl = 0; static uint32_t pinRow = 0;
    uint32_t left = 1024;
    for (size_t guard = 0; guard <= g_tbl.size() && left; ++guard) {
        if (pinTbl >= g_tbl.size()) { pinTbl = 0; pinRow = 0; }
        LazyTbl& t = *std::next(g_tbl.begin(), (ptrdiff_t)pinTbl)->second;
        const uintptr_t to = t.done ? table_obj(t) : 0;
        const uintptr_t s0 = to ? rv<uintptr_t>(to + 0x18) : 0;
        if (!s0 || pinRow >= t.count) { ++pinTbl; pinRow = 0; continue; }
        const uint32_t end = std::min<uint32_t>(t.count, pinRow + left);
        Moved mv[64]; int nmv = 0;
        pin_rows(s0, t.rows, pinRow, end, mv, 64, &nmv);
        for (int k = 0; k < nmv; ++k) {   // dropped and reloaded by the game (before we pinned it): follow the new row
            g_rowSlot.erase(t.rows[mv[k].i]); t.rows[mv[k].i] = mv[k].r; g_rowSlot[mv[k].r] = s0 + 0x30ull * mv[k].i; ++t.reloaded;
        }
        left -= end - pinRow; pinRow = end;
        if (pinRow >= t.count) { ++pinTbl; pinRow = 0; }
    }
}

} // namespace

bool tbl_lazy() { std::call_once(g_once, scan); return g_state == 1; }

// start loading the tables the trainer's features read, so the first use of a feature does not find an empty table
void tbl_prewarm() {
    std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        if (!tbl_lazy()) return;
        std::vector<std::string> left = { "iteminfo", "characterinfo", "itemgroupinfo", "stringinfo", "tribeinfo", "mercenaryinfo", "wantedinfo",
                                          "detectinfo", "dropsetinfo", "knowledgeinfo", "knowledgegroupinfo", "regioninfo", "statusinfo", "buffinfo",
                                          "factionnodeinfo", "inventoryinfo" };
        // tables named by their manager class can only be matched once the game has created the manager: retry for ~3 min
        for (int tries = 0; !left.empty() && tries < 90; ++tries) {
            for (size_t k = 0; k < left.size(); ++k) if (tbl_compat_global(left[k].c_str())) { left.erase(left.begin() + k); --k; }
            if (!left.empty()) Sleep(2000);
        }
    }).detach();
}

uintptr_t tbl_compat_global(const char* name) {
    if (!name || !tbl_lazy()) return 0;
    std::lock_guard<std::mutex> lk(g_m);
    LazyTbl* tp = find_tbl(lower(name)); if (!tp) return 0;
    LazyTbl& t = *tp;
    if (!t.fake) {
        t.fake = static_cast<uint8_t*>(hi_alloc(0x1000));   // top of the address space: Trinity rejects pointers below 0x10000000
        if (!t.fake) return 0;
        t.fakeHolder = reinterpret_cast<uintptr_t>(t.fake) + 0x800;
        *reinterpret_cast<uintptr_t*>(t.fakeHolder) = reinterpret_cast<uintptr_t>(t.fake);
        if (const uintptr_t to = table_obj(t)) *reinterpret_cast<uintptr_t*>(t.fake) = rv<uintptr_t>(to);   // vtable (RTTI checks)
        t.wanted = true;
        log("[tables] %s requested: table global %s, GetRow %s - loading every row on the game thread", t.name.c_str(),
            hexstr(t.global - game_base()).c_str(), hexstr(t.getrow - game_base()).c_str());
        if (!g_tickAdded.exchange(true)) add_main_tick(tick);
    }
    return t.fakeHolder;
}

// address of the row's name holder (what was the row's first field up to 3576): StringField(tbl_key_field(row))
uintptr_t tbl_key_field(uintptr_t row) {
    if (g_state != 1 || !row) return row;
    std::lock_guard<std::mutex> lk(g_m);
    auto it = g_rowSlot.find(row); return it == g_rowSlot.end() ? row : it->second + 8;   // not a lazy-table row: old layout
}
bool tbl_row_w(uintptr_t row, uintptr_t& w) {   // w = name holder object, [w] = char*
    const uintptr_t k = tbl_key_field(row); w = 0;
    return k && read_as(k, w) && w > 0x10000;
}
// Size of one LevelGimmickSceneObjectData (a scene's node array element): 0xD0 up to 3576, 0xC0 on 3840. Measured from a
// node array: the first stride s at which node 1 has the same transform shape as node 0 (world scale 1,1,1 at _worldTransform
// and offset scale 1,1,1 at _teleportOffsetTransform). Cached after the first good measurement; 0 = could not tell.
uintptr_t scene_node_stride(uintptr_t nodeArray) {
    static std::atomic<uintptr_t> s_stride{0};
    if (const uintptr_t c = s_stride.load()) return c;
    if (heal_table_build(game_build())) return 0xD0;
    if (!nodeArray) return 0;
    const uintptr_t xw = heal_fo("LevelGimmickSceneObjectData", 0x58), xo = heal_fo("LevelGimmickSceneObjectData", 0x80);
    auto ones = [](uintptr_t a) { float f[3]{}; return safe_read(a, f, 12) && fabsf(f[0] - 1) < 1e-3f && fabsf(f[1] - 1) < 1e-3f && fabsf(f[2] - 1) < 1e-3f; };
    if (!ones(nodeArray + xw) || !ones(nodeArray + xo)) return 0;
    for (uintptr_t s = 0x80; s <= 0x200; s += 8)
        if (ones(nodeArray + s + xw) && ones(nodeArray + s + xo) && ones(nodeArray + 2 * s + xw)) {
            s_stride = s; log("[tables] scene node stride measured: 0x%llx", (unsigned long long)s); return s;
        }
    return 0;
}
uintptr_t tbl_global_addr(const char* name) {   // address of the game's global that holds a lazy table (0 = not lazy)
    if (!name || !tbl_lazy()) return 0;
    std::lock_guard<std::mutex> lk(g_m);
    LazyTbl* tp = find_tbl(lower(name)); return tp ? tp->global : 0;
}
uintptr_t tbl_real_object(const char* name) {   // the game's own table object of a lazy table (0 = not lazy / unknown)
    if (!name || !tbl_lazy()) return 0;
    std::lock_guard<std::mutex> lk(g_m);
    LazyTbl* tp = find_tbl(lower(name)); return tp ? table_obj(*tp) : 0;
}
bool tbl_ready(const char* name) {   // every row of that table is in (or not a lazy-table game)
    if (!tbl_lazy()) return true;
    std::lock_guard<std::mutex> lk(g_m);
    LazyTbl* tp = find_tbl(lower(name)); return !tp || tp->done;
}

json tbl_call(const std::string& fn, const json& a) {
    if (fn == "tables.status") {
        const bool lz = tbl_lazy(); json t = json::array();
        std::lock_guard<std::mutex> lk(g_m);
        for (auto& kv : g_tbl) if (kv.second->wanted || a.value("all", false))
            t.push_back({ {"name", kv.first}, {"global", hexstr(kv.second->global - game_base())}, {"getrow", hexstr(kv.second->getrow - game_base())},
                          {"wanted", kv.second->wanted}, {"rows", kv.second->count}, {"loaded", kv.second->next}, {"done", kv.second->done},
                          {"failed", kv.second->failed}, {"reloaded_by_game", kv.second->reloaded} });
        json un = json::array();
        if (a.value("unnamed", false)) for (LazyTbl* u : g_unnamed) {   // dev: what each unnamed table holds (first row keys)
            const uintptr_t o = rv<uintptr_t>(u->global); json keys = json::array(); uint32_t cnt = 0;
            if (o > 0x10000) {
                cnt = rv<uint32_t>(o + 0x20); const uintptr_t s0 = rv<uintptr_t>(o + 0x18);
                for (uint32_t i = 0; s0 > 0x10000 && i < cnt && i < 200000 && keys.size() < 4; ++i) {
                    const uintptr_t w = rv<uintptr_t>(s0 + 0x30ull * i + 8); const uintptr_t p = w > 0x10000 ? rv<uintptr_t>(w) : 0;
                    char nm[48] = {}; if (p > 0x10000 && rd(p, nm, sizeof nm - 1) && isprint((unsigned char)nm[0])) keys.push_back(nm);
                }
            }
            un.push_back({ {"global", hexstr(u->global - game_base())}, {"getrow", hexstr(u->getrow - game_base())}, {"rows", cnt}, {"keys", keys} });
        }
        return ok({ {"lazy", lz}, {"known_tables", g_tbl.size()}, {"unnamed_tables", g_unnamed.size()}, {"scan_ms", g_scanMs}, {"tables", t}, {"pinned_rows", g_rowSlot.size()}, {"unnamed", un} });
    }
    if (fn == "tables.row") {
        const std::string nm = a.value("name", "iteminfo"); const uint32_t i = a.value("index", 0u);
        const uintptr_t g = tbl_compat_global(nm.c_str()); if (!g) return fail("NOT_FOUND", "no lazy table '" + nm + "'");
        uintptr_t fake = 0, rows = 0, r = 0; uint32_t cnt = 0; read_as(g, fake); read_as(fake + 8, cnt); read_as(fake + 0x58, rows);
        if (rows) read_as(rows + 8ull * i, r);
        std::string key; uintptr_t w = 0, s = 0; char b[96] = {};
        if (tbl_row_w(r, w) && read_as(w, s) && s && safe_read(s, b, 95)) key = b;
        return ok({ {"count", cnt}, {"row", hexstr(r)}, {"key", key}, {"done", tbl_ready(nm.c_str())} });
    }
    return fail("UNKNOWN", fn);
}

} // namespace wb
