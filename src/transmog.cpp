// Crimson Bridge - Transmog (our own code, no Live Transmog / no other modder's code). 2026-11-04, exe 1.0.0.3527.
// Research: analysis\own_transmog\REPORT.md (+ LIVE_BARBER.md, barber_code.bin disasm).
//
// LOOK ENGINE (the same proven mechanism as custom_item.cpp's "look" part):
//   The worn item's ItemInfo row gets a donor's _prefabDataList header (+0x230+shift, 16 bytes) and _dockingChildData
//   pointer (+0x1A0+shift); originals are kept and put back on revert / clear / reload / panic.
//   "Hidden" = our own copy of the row's prefab entries with every mesh-name list emptied (count 0) - same structure,
//   no meshes. Keys, equipType, stats, save data: never touched. Base and donor must have the same equipType.
//   The game builds the visible parts from the row when the slot is (re)equipped, so a change shows after a re-equip
//   (unequip + equip) or a reload of the character. The live per-slot rebuild trigger is NOT found yet (HANDOFF).
//   Side effect (documented): the row is shared, so anyone else wearing the SAME item type also shows the look.
//   State: bin\transmog.json {"applied": {baseKey: {mode item|hidden, donor}}, "presets": {...}, "barber": bool}.
//   preview = live only, apply = save it, revert = back to the saved state, clear = slot back to its own look.
//
// BARBER TAB (EXPERIMENTAL, off by default, transmog.barber {on:true}): one extra top-row part "Transmog" in the game's
// own barber page (character on the right, list on the left), built only with the game's own helpers:
//   * post-hook on the parts builder (0x1138C50): part ctor / sub ctor / sub push / part copy into this+0x388 / dtors,
//     exactly the sequence the builder uses for its own first part (0x1138DAA..0x113923C). Title 0xFF00 / sub 0xFF01.
//     Its single sub-tab is kind 0 (icon list) with slot byte 0xF0, which the game's own code treats as "0 options".
//   * title resolver (LocalStringInfo, 0x3DE9F0) hook: ids 0xFF00..0xFF0F -> our fake row (copy of a real row, provider
//     with our text, custom_item's stub trick). Every other id goes straight to the game.
//   * list sizing (0x1134400) post-hook: when our part is selected, the active icon list gets OUR row count.
//   * barber vtable slot +0x440 (list event callback 0x1130DD0) swapped for ours: event 0 (fill row) and event 4 (pick)
//     of the active icon list are answered by us while our part is selected - SetMesh/SetDecoration never see our
//     picks (nothing for the barber to save or charge). Everything else goes to the game's callback.
//   Rows: level "slots" = Helm / Chest / Cloak / Gloves / Boots (icon = what you wear). In a slot: Back, Original
//   (your item's own look), Hidden (empty tile), then every look of that equip type. A pick previews AND saves
//   (barber_autosave, default on); "Original" clears that slot.
// Guards: every address comes from build_rva (3527 table, else the self-heal anchor -> 0 = feature off) and the first
// 16 code bytes of every hooked / called game function are compared with the 3527 bytes before anything is installed.
// Refuses while CrimsonDesertLiveTransmog is loaded. Hot reload: all hooks disabled + vtable slot restored + rows restored.
// Doorway: ENGINE.CALL transmog.status | slots | list | preview | apply | revert | clear | save | load | presets |
//          barber {on, autosave, icon_type} | refresh_catalog ; barber.tabs (dump the live part list).
#include "common.h"
#include "MinHook.h"
#include "imgui.h"
#include "ui_kit.h"
#include "trinity/game/dye.h"
#include <map>
#include <set>
#include <mutex>
#include <vector>
#include <string>
#include <fstream>
#include <thread>
#include <algorithm>
#include <cmath>
#include <intrin.h>
#include "trinity/game/inventory.h"
#include "trinity/game/equipment.h"
#include "trinity/game/dye.h"
#include "trinity/game/actor_registry.h"
#include "trinity/game/mount_equipment.h"
#include "trinity/game/player.h"
#include "trinity/gui/icons.h"

namespace wb {
extern ImFont* g_font_body;
using trinity::game::Inventory;
using trinity::game::Equipment;

namespace {   // file-private (ODR rule: no plain structs with common names in namespace wb)

// ------------------------------------------------------------------ constants
#define kRow_EquipType (heal_fo("ItemInfo", 0x4A))   // _equipTypeInfo (same on 3840; by name via heal.cpp)
#define TM_PREFAB (0x230 + itemdef_shift())
#define TM_DOCK   (0x1A0 + itemdef_shift())
constexpr uintptr_t kMinPtr = 0x10000000;
constexpr int kDevFirst = 6191, kDevLast = 6258;
constexpr uint16_t kTitlePart = 0xFF00, kTitleSub = 0xFF01, kTitleLast = 0xFF0F;
constexpr uint8_t kSlotMarker = 0xF0;
constexpr int kMaxRows = 250;

struct SlotDef { const char* name; uint16_t equip; };
const SlotDef kSlots[] = { {"Helm", 4}, {"Chest", 5}, {"Cloak", 83}, {"Gloves", 6}, {"Boots", 7} };
constexpr int kNumSlots = 5;

// 3527 addresses (rva) + the first 16 code bytes read from the running 3527 exe (2026-11-04, read-only)
struct Fn { const char* id; uintptr_t rva3527; const char* sig; uintptr_t rva3840 = 0; };
const Fn kFns[] = {
    { "tm.builder",   0x1138C50, "40555356574154415541564157488dac" },   // barber parts builder (hook, post)
    { "tm.resolver",  0x3DE9F0,  "4c8bdc49895b0849896b185657415648" },   // LocalStringInfo row by id (hook)
    { "tm.listsize",  0x1134400, "40564883ec20488bf1e8b21200004c8b" },   // kind-0 list sizing (hook, post)
    { "tm.eventcb",   0x1130DD0, "48895c24085556574154415541564157" },   // list event callback (= barber vt+0x440)
    { "tm.part_ctor", 0x1140A50, "48894c240866c701ffff488d05bf32d6" },
    { "tm.sub_ctor",  0x112FD00, "48894c240866c701ffffc641020733c0" },
    { "tm.sub_push",  0x1149310, "48895c24104889742418574883ec2048" },
    { "tm.sub_dtor",  0x449E20,  "48895c241048894c2408574883ec2048" },
    { "tm.parts_grow",0x114A720, "48895c24105556574154415541564157" },
    { "tm.part_copy", 0x1149570, "48895c2410488974241848894c240857" },
    { "tm.grp_dtor",  0x1149380, "4883ec28e887070000904883c428c3cc" },
    { "tm.subs_dtor", 0x1149930, "40534883ec2048833900488bd9745e48" },
    { "tm.str_assign",0x445390,  "4889742420574883ec20488bf2488bf9" },
    { "tm.str_free",  0x3E5CE0,  "48895c24104889742418574883ec2048" },
    { "tm.img_make",  0x445C00,  "405355564883ec30488b31488bea488b" },
    { "tm.img_p1",    0x1603490, "4056574883ec38488b3948c7c6ffffff" },
    { "tm.img_p2",    0x1603870, "40555741574883ec20488b394c8bf948" },
    { "tm.prop_set",  0x712E00,  "48895c241048896c2418565741544156" },
    { "tm.prop_clear",0x389B660, "48895c24084488442418574883ec2048" },
    { "tm.child",     0x41DAC70, "48895c2408488974241048897c24184c" },
    { "tm.list_sel",  0xDF2BE0,  "488bc488501057415441554156415748" },
    { "tm.list_fin",  0xDF4950,  "40534883ec2083b9e800000000488bd9" },
    { "tm.cursel",    0x11369B0, "48895c2410574883ec20488bd9e8feec" },   // kind-0 "select current value" (hook: skipped for our part)
    { "tm.list_prep", 0xDF2490,  "83b920010000ff0f8495000000488b41" },
    { "tm.show",      0xDED720,  "40564883ec3080b9bd00000000488bf1" },
    { "tm.hide",      0xDED890,  "40564883ec3080b9be00000000488bf1" },
};
enum FnIdx { F_BUILDER, F_RESOLVER, F_LISTSIZE, F_EVENTCB, F_PART_CTOR, F_SUB_CTOR, F_SUB_PUSH, F_SUB_DTOR, F_GROW, F_PART_COPY,
             F_GRP_DTOR, F_SUBS_DTOR, F_STR_ASSIGN, F_STR_FREE, F_IMG_MAKE, F_IMG_P1, F_IMG_P2, F_PROP_SET, F_PROP_CLEAR, F_CHILD,
             F_LIST_SEL, F_LIST_FIN, F_CURSEL, F_LIST_PREP, F_SHOW, F_HIDE, F_COUNT };
// data (3527): barber vtable slot +0x440, the image value object's static, the icon child name, LocalStringInfo global
constexpr uintptr_t kVtSlot3527 = 0x5A5EB68, kImgStatic3527 = 0x6EA3D20, kChildName3527 = 0x5A5CEC8, kLocGlobal3527 = 0x71BEE38;

// ------------------------------------------------------------------ state
std::recursive_mutex g_m;
struct Orig { uint8_t pf[16]{}; uintptr_t dock = 0; uintptr_t hidden = 0; };   // hidden = our emptied copy (leaked)
struct Look { std::string mode, donor; };                                      // mode: item | hidden
std::map<uint16_t, Orig> g_orig;                 // base type -> original row data (only while changed)
std::map<std::string, Look> g_saved, g_live;     // by base item KEY
json g_presets = json::object();
std::string g_err;
bool g_loaded = false;
bool g_hiddenOk = false;                         // transmog.hidden_unsafe {on:true} re-enables the emptied-model Hidden (equip gets refused!)
std::atomic<bool> g_started{false};

struct Worn { uint16_t equip = 0xFFFF, type = 0xFFFF, tag = 0; std::string name, key, icon; };
std::vector<Worn> g_worn;                        // refreshed by the worker
ULONGLONG g_wornAt = 0;
struct Cand { uint16_t type; std::string key, name, icon; char body = '?'; std::vector<uint16_t> ids; };   // body: 'm' male (phm), 'f' female (phw), '?' unknown
char body_of(const std::string& key, const std::string& name, const std::string& icon) {   // 14:45: Damiane / female pieces don't render on Kliff
    std::string k = key + " " + icon; for (auto& c : k) c = (char)tolower((unsigned char)c);
    std::string n = name; for (auto& c : n) c = (char)tolower((unsigned char)c);
    if (k.find("phw") != std::string::npos || k.rfind("demian_", 0) == 0 || n.find("female") != std::string::npos) return 'f';
    if (k.find("phm") != std::string::npos) return 'm';
    return '?';
}
// 15:10 (live data, read-only): each kind-0 prefab entry carries a u16 list at entry+0x40 (count u32 +0x48) naming who the
// model is built for. Everything Kliff wears lists 0x0E and 0x27; 84 of 120 chest looks list only 0x12/0x66/0x30A (NPC
// outfits, e.g. Ankara_Fabric_Armor) and build NOTHING on the player - RipXic: "most of them don't work". A failed donor
// also left g_drawn out of step with what is on screen, so the next good look could fail too ("works, then stops").
// Rule (data-driven, no hard-coded character ids): need = ids every worn ORIGINAL item lists AND that fewer than half
// of all catalog looks list; a donor fits if it lists at least one of them. need empty -> no filtering.
std::vector<uint16_t> pf_ids(const uint8_t pf[16]) {
    std::vector<uint16_t> out; uint64_t h[2]; memcpy(h, pf, 16);
    const uint32_t n = (uint32_t)h[1]; if (!h[0] || h[0] < kMinPtr || !n || n > 16) return out;
    for (uint32_t i = 0; i < n; ++i) {
        const uintptr_t e = h[0] + 0x58ull * i; uint32_t kind = 0xFFFFFFFF, cnt = 0; uintptr_t lp = 0;
        if (!read_as(e + 0x54, kind) || kind != 0 || !read_as(e + 0x40, lp) || !read_as(e + 0x48, cnt) || !lp || lp < kMinPtr || !cnt || cnt > 64) continue;
        uint16_t b[64]{}; if (!safe_read(lp, b, 2ull * cnt)) continue;
        for (uint32_t j = 0; j < cnt; ++j) if (std::find(out.begin(), out.end(), b[j]) == out.end()) out.push_back(b[j]);
    }
    return out;
}
std::vector<uint16_t> row_ids(uintptr_t row) { uint8_t pf[16]{}; if (!row || !safe_read(row + TM_PREFAB, pf, 16)) return {}; return pf_ids(pf); }
std::map<uint16_t, int> g_idFreq; int g_idTotal = 0;    // catalog id frequency (set with g_cat)
std::vector<uint16_t> g_needIds; ULONGLONG g_needAt = 0;
void update_need_ids();                                   // defined after g_orig / g_worn users
bool pws_ready();
// 11-06 10:30: the body-id filter applies with the wrapper swap too. Live read-only (3576): the wrapper is only a NAME record
// (+0 str, +8 len, +0xC hash, +0x10 refs) and NPC prefabs are in use/loaded (cd_m0001_00_so_phm_ub_13001 refs 0x1B), yet on Kliff
// they all draw the same off-white shirt + belts: the prefab has no mesh for the player's body ids (Auld/Ardia list only
// 0x12/0x66/0x30A, Ashen Wolf lists 0xE/0x27 and works), so the game falls back. Not a loading problem. 'Show all bodies' lists them.
bool rig_fits(const Cand& c) {
    update_need_ids();
    if (g_needIds.empty()) return true;
    for (uint16_t i : c.ids) if (std::find(g_needIds.begin(), g_needIds.end(), i) != g_needIds.end()) return true;
    return false;
}
bool body_fits(const Cand& c, bool all) {   // current character: 0 Kliff, 1 Damiane, 2 Oongka, -1 unknown
    if (all) return true;
    if (!rig_fits(c)) return false;
    int ch = -1; __try { ch = trinity::game::Player::GetActiveCharacterIdx(); } __except (EXCEPTION_EXECUTE_HANDLER) { ch = -1; }
    if (ch == 0 || ch == 2) return c.body != 'f';
    if (ch == 1) return c.body != 'm';
    return true;
}
std::map<uint16_t, std::vector<Cand>> g_cat;     // equipType -> looks
bool g_anyBody = false;                          // mirrors the page's Show all bodies / list all_bodies
std::atomic<bool> g_catBusy{false}, g_catReady{false};

// barber
std::atomic<bool> g_bOn{false};                  // wanted (config)
bool g_bAuto = true; int g_iconType = 2;         // part icons use type 2 (0x1130E6A), option icons 1 (0x1138398)
bool g_bInstalled = false; std::string g_bErr;
uintptr_t g_fn[F_COUNT]{};
void* g_oBuilder = nullptr; void* g_oResolver = nullptr; void* g_oListsize = nullptr; void* g_oCursel = nullptr;
uintptr_t g_vtSlot = 0, g_vtOrig = 0;
std::atomic<uint64_t> g_nBuild{0}, g_nAppend{0}, g_nFill{0}, g_nPick{0}, g_nSize{0}, g_nTitle{0};
int g_level = -1;                                // -1 = slot list, else kSlots index
std::vector<std::string> g_rowIcon;              // icons of the rows now shown ("" = empty tile)
std::vector<int> g_rowAct;                       // per row: -2 back, -3 original, -4 hidden, >=0 candidate index, 100+s = slot s
// fake LocalStringInfo rows for our titles
uintptr_t g_fakeRow[16]{}; char* g_titleText[16]{}; uintptr_t g_stub = 0;

// ------------------------------------------------------------------ memory helpers (own copies, same rules as custom_item)
uint8_t* g_arena = nullptr; size_t g_arenaLeft = 0;
void* arena(size_t n) {
    n = (n + 15) & ~size_t(15);
    if (n > g_arenaLeft) {
        const size_t sz = (std::max)(n, size_t(1) << 16);
        g_arena = (uint8_t*)VirtualAlloc(nullptr, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_arena) { g_arenaLeft = 0; return nullptr; }
        g_arenaLeft = sz;
    }
    void* p = g_arena; g_arena += n; g_arenaLeft -= n; return p;
}
bool cas_seh(uintptr_t a, uint64_t expect, uint64_t val) {
    __try { return (uint64_t)_InterlockedCompareExchange64((volatile long long*)a, (long long)val, (long long)expect) == expect; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool aw64(uintptr_t a, uint64_t expect, uint64_t val) {   // aligned 8-byte CAS, works on read-only pages too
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
bool write_vec(uintptr_t a, const uint8_t nw[16]) {         // grow: pointer first; shrink: count first
    uint64_t cur[2]{}, want[2]{};
    if (!safe_read(a, cur, 16)) return false;
    memcpy(want, nw, 16);
    if ((uint32_t)want[1] >= (uint32_t)cur[1]) return aw64(a, cur[0], want[0]) && aw64(a + 8, cur[1], want[1]);
    return aw64(a + 8, cur[1], want[1]) && aw64(a, cur[0], want[0]);
}

// ------------------------------------------------------------------ item table
uintptr_t items_mgr() { static uintptr_t g = 0; if (!g) g = Inventory::FindTableGlobal("iteminfo"); uintptr_t m = 0; if (g) read_as(g, m); return m; }
uint32_t row_count() { uint32_t n = 0; const uintptr_t m = items_mgr(); if (m) read_as(m + 8, n); return n; }
uintptr_t row_of(uint32_t i) {
    const uintptr_t m = items_mgr(); uint32_t n = 0; uintptr_t rows = 0, r = 0;
    if (!m || !read_as(m + 8, n) || i >= n || !read_as(m + 0x58, rows) || !rows || !read_as(rows + 8ull * i, r)) return 0;
    return r;
}
std::string row_key(uintptr_t row) {
    uintptr_t w = 0, s = 0; char b[100] = {};
    if (!row || !tbl_row_w(row, w) || !w || !read_as(w, s) || !s || !safe_read(s, b, 96)) return "";
    b[96] = 0; return b;
}
uint16_t type_of_key(const std::string& key) {
    static std::map<std::string, uint16_t> cache;
    if (key.empty()) return 0xFFFF;
    auto it = cache.find(key); if (it != cache.end() && row_key(row_of(it->second)) == key) return it->second;
    const uint32_t n = row_count();
    for (uint32_t i = 0; i < n && i < 0xFFFF; ++i) if (row_key(row_of(i)) == key) { cache[key] = (uint16_t)i; return (uint16_t)i; }
    return 0xFFFF;
}
uint16_t equip_type(uintptr_t row) { uint16_t v = 0xFFFF; if (row) read_as(row + kRow_EquipType, v); return v; }
bool has_worn_mesh(uintptr_t row) {           // a kind-0 prefab entry with at least one mesh name
    uint64_t h[2]{}; if (!row || !safe_read(row + TM_PREFAB, h, 16)) return false;
    const uint32_t n = (uint32_t)h[1]; if (!h[0] || h[0] < kMinPtr || !n || n > 16) return false;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t kind = 0xFFFFFFFF, meshes = 0;
        if (read_as(h[0] + 0x58ull * i + 0x54, kind) && kind == 0 && read_as(h[0] + 0x58ull * i + 0x18, meshes) && meshes) return true;
    }
    return false;
}
bool is_dev(int t) { return t >= kDevFirst && t <= kDevLast; }
std::string item_name(uint16_t t) { char nm[128] = ""; Inventory::NameForTypeId(t, nm, sizeof nm); return nm; }
std::string item_icon(uint16_t t) { char ic[128] = ""; Inventory::IconForTypeId(t, ic, sizeof ic); return ic; }
const char* slot_name(uint16_t equip) { for (auto& s : kSlots) if (s.equip == equip) return s.name; return "Other"; }
int slot_index(uint16_t equip) { for (int i = 0; i < kNumSlots; ++i) if (kSlots[i].equip == equip) return i; return -1; }

// ------------------------------------------------------------------ live slot rebuild (2026-11-04, our own code)
// The game's own CLIENT-side part rebuild for one equip slot, the same three calls its slot visual fill
// (0xA98E10, "SlotPopulator") makes - verified by disasm on 3527:
//   InitSwapEntry(buf) 0x25FDEE0 -> SlotTagToHandle(comp, &h, tag, 0) 0x2285440 -> PartSlotRefresh(comp, tag, h, buf) 0xA99F70
// comp = pa::ClientEquipSlotActorComponent of the player (Equipment::ClientCompFor; [comp+0xA0] table, 0xD0 rows, tag +0xC8 -
// SlotTagToHandle reads exactly that table). The empty swap entry makes PartSlotRefresh rebuild from what is installed, which
// reads the (transmogged) ItemInfo row again -> the new look shows at once. Visual only: no item move, no server request
// (0xA83A00, the batch equip that moves items, is NOT used). Idea credit: tkhquang's MIT CrimsonDesertTools notes; code is ours.
// Hidden = row swapped to our empty-model copy -> rebuild -> real row put back at once (so equip is never refused; a later
// re-equip shows the real piece again until the next refresh). Game thread only (nexus_tick -> transmog_game_tick).
// 13:10 FIX (live fault 12:55:41 at 0xA8A15D, [rsi+0x130] = -1 inside PartSlotRefresh's callee): calling PartSlotRefresh
// directly skips what the game does around it - the per-slot dispatch cache at comp+0x208 ({u16 slot, blob vec, n, cap},
// 0x18 each) and the component locks - so the part code read a state that was never set up. Now we only call the game's
// own PAIR, exactly like its equip-visual message handlers (0x7A8B80 / 0xCFA200 / 0x6DF9C2 on 3527):
//   SlotUnpopulate(comp, &itemData)       0xA991B0  - removes the item's blob from the slot cache + rebuilds the part
//   SlotPopulate  (comp, &itemData, swap) 0xA98E10  - adds it back + rebuilds the part (re-reads our swapped ItemInfo row)
// itemData (16 bytes, as the game builds it): +0 u16 item type, +2 u8 2, +8 u32 0xFFFFFFFF, +0xC u16 slot tag, rest 0.
// swap = InitSwapEntry(buf) 0x25FDEE0 ... dtor 0x25FF570 (game frames use 0x100-0x118 bytes; we give 0x200).
// Populating an item that is already in the cache is a no-op in the game code (it jumps over the rebuild), so the
// unpopulate first is what makes the rebuild happen. Both are client-visual only (no request, no item move).
const Fn kLiveFns[] = {
    // 3840 (2026-11-27, analysis	m3840): unpopulate 0xB16D30 = populate 0xB16990 + 0x3A0 (as on 3527), both call the slot
    // rebuild 0xB17B20; unpopulate calls swap_init 0x275BCF0 and the swap dtor thunk 0x275D510 (E9, as on 3527).
    { "tm.populate",   0xA98E10,  "48895c24084c89442418555657415441", 0xB16990 },
    { "tm.unpopulate", 0xA991B0,  "48895c240848896c2418565741564881", 0xB16D30 },
    { "tm.swap_init",  0x25FDEE0, "48894c2408534883ec20488bd948c701", 0x275BCF0 },
    { "tm.swap_dtor",  0x25FF570, "e9db41210bf61a0f8137bb1fffe90d6b", 0x275D510 },
};
constexpr int kNumLiveFns = 4;
using PopulateFn   = int64_t(__fastcall*)(int64_t, uint16_t*, int64_t);
using UnpopulateFn = int64_t(__fastcall*)(int64_t, uint16_t*);
using SwapInitFn   = int64_t(__fastcall*)(int64_t);
using SwapDtorFn   = void(__fastcall*)(int64_t);
uintptr_t g_lfn[kNumLiveFns]{};
std::atomic<bool> g_liveOn{true};
std::atomic<bool> g_liveAuto{false};                // session-only auto-off after an exception (never saved)
int g_liveState = 0; std::string g_liveErr;        // 0 unresolved, 1 ok, -1 refused
struct RefreshReq { uint16_t tag; uint16_t restoreType; };
std::mutex g_qm; std::vector<RefreshReq> g_q; std::atomic<bool> g_qPending{false}; std::atomic<ULONGLONG> g_qAt{0};
std::atomic<uint64_t> g_nRefresh{0}, g_nRefreshFail{0}; std::string g_lastRefresh;
constexpr int kMaxTags = 32, kMaxW = 8;            // wrapper swap (see WRAPPER SWAP below)
std::atomic<int> g_unpopTag{-1};                   // slot tag whose unpopulate OUR rebuild is running
std::set<uint16_t> g_hiddenDone;                    // hidden looks already built (row is real again)
bool g_lastOk = false;                              // result of the last preview_slot

bool code_is(uintptr_t a, const char* hex) {
    uint8_t b[16]{}; if (!safe_read(a, b, 16)) return false;
    char s[40]; for (int i = 0; i < 16; ++i) sprintf_s(s + 2 * i, 3, "%02x", b[i]);
    return _stricmp(s, hex) == 0;
}
// 2026-11-06: a hot reload left the previous copy's MinHook jump (E9 rel32) on our functions, because that copy's worker
// thread re-enabled its hooks after MH_RetireAll (it only checked g_retired, which a hot reload never sets). Tell that
// apart from a real game change: E9 at +0 and bytes 5..15 still equal = 'leftover hook from an older trainer copy'.
bool leftover_hook(uintptr_t a, const char* hex) {
    uint8_t b[16]{}; if (!safe_read(a, b, 16) || b[0] != 0xE9) return false;
    char s[40]; for (int i = 0; i < 16; ++i) sprintf_s(s + 2 * i, 3, "%02x", b[i]);
    return _strnicmp(s + 10, hex + 10, 22) == 0;
}
std::atomic<bool> g_tmOff{false};                   // transmog_all_off ran (reload / panic): never (re)enable hooks until re-armed
bool tm_stopped() { return g_retired || g_features_off || g_tmOff; }
constexpr const char* kLeftover = "a hook from an older trainer copy is still on this function - restart the game once";
bool fn_sig_ok(uintptr_t a, const char* id, const char* sig);
bool live_resolve() {
    if (g_liveState) return g_liveState > 0;
    const uintptr_t base = game_base();
    for (int i = 0; i < kNumLiveFns; ++i) {
        const uintptr_t r = build_rva(kLiveFns[i].id, { {3527, kLiveFns[i].rva3527}, {3840, kLiveFns[i].rva3840} });
        if (!r) { g_liveErr = std::string("address not known on this game version: ") + kLiveFns[i].id; g_liveState = -1; return false; }
        if (!fn_sig_ok(base + r, kLiveFns[i].id, kLiveFns[i].sig)) { g_liveErr = std::string("code differs at ") + kLiveFns[i].id; g_liveState = -1; return false; }
        g_lfn[i] = base + r;
    }
    g_liveState = 1; return true;
}
bool live_ready() { return g_liveOn.load() && !g_liveAuto.load() && live_resolve(); }
// 2026-11-04 13:20 fault fix: Equipment::ClientCompFor() returns the SERVER-realm pa::ServerEquipSlotActorComponent on 3527
// (RTTI-checked live). SlotPopulator then walks [[comp+8]+0x68]+0x40 -> +0xE8 -> +0x88 = ServerCharacterControl, whose +0xE8
// is not a visual object -> AV at 0xB64AAF ([rax+0x220], rax=0). The visual rebuild needs the CLIENT-realm component, found
// through the client actor registry (Dye::ClientRegistryGlobal, Trinity's dye-ack anchor): owner -> +0x68 actor -> +0x38 comp
// (pa::ClientEquipSlotActorComponent), matched to the player by the worn item types of the server comp. Live-verified 13:20:
// client key 0xA0100008, comp vt 0x14594B388, +0x40 = pa::ClientCharacterControlActorComponent, +0xE8/+0x88 valid.
bool comp_types(uintptr_t c, std::set<uint16_t>& out) {
    uintptr_t d = 0, arr = 0; uint32_t n = 0;
    if (!read_as(c + 0xA0, d) || d < kMinPtr || !read_as(d + 8, arr) || arr < kMinPtr || !read_as(d + 0x10, n) || !n || n > 64) return false;
    for (uint32_t i = 0; i < n; ++i) { uint16_t ty = 0; if (read_as(arr + 0xD0ull * i + 8, ty) && ty && ty != 0xFFFF) out.insert(ty); }
    return true;
}
bool render_chain_ok(uintptr_t c) {   // exactly the walk that faulted: [[comp+8]+0x68]+0x40 -> +0xE8 -> +0x88
    uintptr_t own = 0, act = 0, ctl = 0, vis = 0, x = 0;
    return read_as(c + 8, own) && own >= kMinPtr && read_as(own + 0x68, act) && act >= kMinPtr && read_as(act + 0x40, ctl) && ctl >= kMinPtr &&
           read_as(ctl + 0xE8, vis) && vis >= kMinPtr && vis < 0x7FFFFFFFFFFFull && read_as(vis + 0x88, x) && x >= kMinPtr;
}
uintptr_t g_cliComp = 0, g_cliOwner = 0;
std::string g_cliWhy;
uintptr_t player_comp() {
    using namespace trinity::game;
    const int idx = Inventory::ActivePlayerCharacterIdx(); if (idx < 0 || idx > 2) { g_cliWhy = "no active character"; return 0; }
    const uintptr_t sc = Equipment::ClientCompFor(idx);
    std::set<uint16_t> want;
    if (sc < kMinPtr || !comp_types(sc, want) || want.size() < 3) { g_cliWhy = "player equipment not readable"; return 0; }
    // cached hit still valid?
    if (g_cliComp && IsNativeClientEquip(g_cliComp)) {
        uintptr_t own = 0; std::set<uint16_t> have;
        if (read_as(g_cliComp + 8, own) && own == g_cliOwner && comp_types(g_cliComp, have) &&
            std::includes(have.begin(), have.end(), want.begin(), want.end()) && render_chain_ok(g_cliComp)) return g_cliComp;
    }
    g_cliComp = g_cliOwner = 0;
    const ActorRegistryView v = ReadActorRegistry(Dye::ClientRegistryGlobal());
    if (!v.bucketCount) { g_cliWhy = "client actor registry not readable"; return 0; }
    uintptr_t hit = 0, hitOwner = 0; int hits = 0;
    for (uint32_t b = 0; b < v.bucketCount; ++b) {
        uint32_t cnt = 0; if (!read_as(v.buckets + uintptr_t{b} * 0x100, cnt) || cnt > 31) continue;
        for (uint32_t r = 0; r < cnt; ++r) {
            const RegistryActor a = ReadRegistryActor(v, b, r); if (!a.owner || IsNativeMountOwner(a.owner)) continue;
            uintptr_t act = 0, c = 0;
            if (!read_as(a.owner + 0x68, act) || act < kMinPtr || !read_as(act + 0x38, c) || c < kMinPtr || !IsNativeClientEquip(c)) continue;
            std::set<uint16_t> have; if (!comp_types(c, have) || !std::includes(have.begin(), have.end(), want.begin(), want.end())) continue;
            if (!render_chain_ok(c)) continue;
            if (c != hit) { ++hits; hit = c; hitOwner = a.owner; }
        }
    }
    if (hits != 1) { char b2[96]; sprintf_s(b2, "client equip component: %d matches (need exactly 1)", hits); g_cliWhy = b2; return 0; }
    g_cliComp = hit; g_cliOwner = hitOwner; g_cliWhy.clear();
    log("[transmog] client equip component %s (owner %s, server comp %s)", hexstr(hit).c_str(), hexstr(hitOwner).c_str(), hexstr(sc).c_str());
    return hit;
}
bool comp_has_tag(uintptr_t c, uint16_t tag, uint16_t* typeOut = nullptr) {
    uintptr_t d = 0, arr = 0; uint32_t n = 0;
    if (!read_as(c + 0xA0, d) || !read_as(d + 8, arr) || !read_as(d + 0x10, n) || n > 64) return false;
    for (uint32_t i = 0; i < n; ++i) { uint16_t t = 0xFFFF, ty = 0; if (read_as(arr + 0xD0ull * i + 0xC8, t) && t == tag && read_as(arr + 0xD0ull * i + 8, ty) && ty && ty != 0xFFFF) { if (typeOut) *typeOut = ty; return true; } }
    return false;
}
int unpop_seh(uintptr_t comp, uint16_t tag, uint16_t type) {      // 1 ok, -1 exception
    alignas(16) uint16_t item[8]{};
    item[0] = type; ((uint8_t*)item)[2] = 2; item[4] = 0xFFFF; item[5] = 0xFFFF; item[6] = tag;
    __try { ((UnpopulateFn)g_lfn[1])((int64_t)comp, item); return 1; } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
int pop_seh(uintptr_t comp, uint16_t tag, uint16_t type) {        // 1 ok, -1 exception
    alignas(16) uint16_t item[8]{};
    item[0] = type; ((uint8_t*)item)[2] = 2; item[4] = 0xFFFF; item[5] = 0xFFFF; item[6] = tag;
    alignas(16) uint8_t swap[0x200]{};
    bool swapLive = false;
    __try {
        const int64_t sw = ((SwapInitFn)g_lfn[2])((int64_t)swap); swapLive = true;
        ((PopulateFn)g_lfn[0])((int64_t)comp, item, sw);
        swapLive = false; ((SwapDtorFn)g_lfn[3])((int64_t)swap);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (swapLive) { __try { ((SwapDtorFn)g_lfn[3])((int64_t)swap); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
        return -1;
    }
}
int refresh_seh(uintptr_t comp, uint16_t tag, uint16_t type) {   // 1 rebuilt, -1 exception
    alignas(16) uint16_t item[8]{};                    // the game's 16-byte itemData
    item[0] = type; ((uint8_t*)item)[2] = 2; item[4] = 0xFFFF; item[5] = 0xFFFF; item[6] = tag;
    alignas(16) uint8_t swap[0x200]{};
    bool swapLive = false;
    __try {
        ((UnpopulateFn)g_lfn[1])((int64_t)comp, item);
        const int64_t sw = ((SwapInitFn)g_lfn[2])((int64_t)swap); swapLive = true;
        ((PopulateFn)g_lfn[0])((int64_t)comp, item, sw);
        swapLive = false; ((SwapDtorFn)g_lfn[3])((int64_t)swap);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (swapLive) { __try { ((SwapDtorFn)g_lfn[3])((int64_t)swap); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
        return -1;
    }
}
bool restore_type(uint16_t t);
uint16_t type_of_key(const std::string& key);
void save_cfg();
void forget_hidden(uint16_t t) {   // a hidden look that could not be built: drop it so no emptied row is ever left behind
    for (auto* m : { &g_live, &g_saved }) for (auto it = m->begin(); it != m->end();) {
        if (it->second.mode == "hidden" && type_of_key(it->first) == t) it = m->erase(it); else ++it;
    }
    save_cfg();
}
// 14:47 helm stacking: the game's unpopulate removes the parts named by the item row AS IT IS NOW. We swap the row first,
// so it looked for the NEW donor's parts, removed nothing, and populate added the donor beside the old model (helms
// stacked; Original left the donor behind). Fix: remember per worn type the prefab data the game last built from
// (g_drawn), put that back into the row just for the unpopulate, then the wanted data for the populate.
struct Drawn { uint8_t pf[16]{}; uintptr_t dock = 0; };
std::map<uint16_t, Drawn> g_drawn;                  // worn type -> row data the game last built from (game thread + g_m)
int rebuild_slot(uintptr_t comp, uint16_t tag, uint16_t ty) {   // game thread; 1 ok, -1 exception, -3 row write failed
    std::lock_guard<std::recursive_mutex> lk(g_m);
    const uintptr_t row = row_of(ty); if (!row) return refresh_seh(comp, tag, ty);
    Drawn cur; if (!safe_read(row + TM_PREFAB, cur.pf, 16) || !read_as(row + TM_DOCK, cur.dock)) return refresh_seh(comp, tag, ty);
    Drawn old;
    auto d = g_drawn.find(ty);
    if (d != g_drawn.end()) old = d->second;
    else { auto o = g_orig.find(ty); if (o != g_orig.end()) { memcpy(old.pf, o->second.pf, 16); old.dock = o->second.dock; } else old = cur; }
    const bool differ = memcmp(old.pf, cur.pf, 16) != 0 || old.dock != cur.dock;
    if (differ) { if (!write_vec(row + TM_PREFAB, old.pf) || !aw64(row + TM_DOCK, cur.dock, old.dock)) { write_vec(row + TM_PREFAB, cur.pf); return -3; } }
    if (tag < kMaxTags) g_unpopTag.store((int)tag, std::memory_order_release);
    int rc = unpop_seh(comp, tag, ty);
    g_unpopTag.store(-1, std::memory_order_release);
    if (differ) { uint64_t nowDock = 0; read_as(row + TM_DOCK, nowDock); write_vec(row + TM_PREFAB, cur.pf); aw64(row + TM_DOCK, nowDock, cur.dock); }
    if (rc == 1) rc = pop_seh(comp, tag, ty);
    if (rc == 1) g_drawn[ty] = cur;
    return rc;
}
// 14:45: a donor whose model is not loaded yet builds nothing new on the first rebuild (the game streams it in afterwards).
// Each successful rebuild therefore schedules two quiet follow-up rebuilds of the same slot (+0.7 s, +2 s); a newer request
// for that slot replaces them.
struct Follow { uint16_t tag; ULONGLONG due; };
std::vector<Follow> g_follow;                       // guarded by g_qm
void queue_refresh(uint16_t tag, uint16_t restoreType) {
    std::lock_guard<std::mutex> lk(g_qm);
    g_follow.erase(std::remove_if(g_follow.begin(), g_follow.end(), [&](const Follow& f) { return f.tag == tag; }), g_follow.end());
    for (auto& r : g_q) if (r.tag == tag) { if (restoreType != 0xFFFF) r.restoreType = restoreType; g_qPending = true; return; }
    g_q.push_back({ tag, restoreType }); g_qAt = GetTickCount64(); g_qPending = true;
}
void drop_queue(const char* why) {   // nothing picked it up: never leave an emptied (hidden) row behind
    std::vector<RefreshReq> q; { std::lock_guard<std::mutex> lk(g_qm); q.swap(g_q); g_qPending = false; }
    for (auto& r : q) if (r.restoreType != 0xFFFF) { std::lock_guard<std::recursive_mutex> lk(g_m); restore_type(r.restoreType); forget_hidden(r.restoreType); }
    if (!q.empty()) { g_lastRefresh = why; log("[transmog] live refresh dropped (%zu): %s", q.size(), why); }
}


// ------------------------------------------------------------------ Hidden = the game's per-part visibility decision
// 2026-11-04 13:30 (own code; read-only verified on 3527, live map dump + disasm):
//  0xB64A70 PartVisDecision(visCtl this, u32* partNameId, u8* out, u8* flag) -> bool. It looks the part up in the map at
//  [[this+0x88]+0x220]+0x28 (lookup 0x51A540 -> entry+8), copies the PartInOut into out, and EquipVisCheck 0xB649A0 reads
//  out+0x20. Armor parts (CD_Cloak*, CD_Helm*, ...) have NO entry -> false -> drawn normally. Live dump: the player's
//  unused weapon/tool sockets carry vis 2, the used ones 0 -> 2 = hidden (GUESSED from that data, untested on armor).
//  Our detour answers "found, vis 2, rest 0" ONLY for the player's vis controller ([[[clientComp+8]+0x68]+0x40]+0xE8)
//  and the part-name ids of slots set to Hidden. No game memory is written; off = MH_DisableHook.
//  Part-name ids = IndexedString ids: table [[G]+0x58] (16-byte rows, char* at +0), count u32 [G]+0x50, G read from the
//  lookup's own `mov rax,[rip+x]` at 0x51A554.
using PartVisFn = uint8_t(__fastcall*)(uintptr_t, uint32_t*, uint8_t*, uint8_t*);
PartVisFn g_oPartVis = nullptr; uintptr_t g_partVisFn = 0, g_strGlobal = 0;
int g_visState = 0; std::string g_visErr; bool g_visHooked = false;
std::atomic<uintptr_t> g_hideVc{0};
constexpr int kMaxHideIds = 1024;
uint32_t g_hideBuf[2][kMaxHideIds]{};
std::atomic<int> g_hideN{0}, g_hideCur{0};
std::atomic<uint64_t> g_nHideHits{0};
std::map<std::string, std::vector<uint32_t>> g_partIds; bool g_partIdsReady = false;
// 13:45 live read of the name table (ids 0xCDC0..0xCF40): part names have NO "CD_" prefix: Helm, Helm_Belt, Helm_Acc_01,
// Upperbody, Upperbody_Acc, Vest, Jacket, Cloak_Belt, Cloak_Acc_01, Cloak_Shoulder, Cloak_Flight_01, Hand, Hand_Down, Foot, Foot_Acc...
// Rule: name == prefix or prefix + "_...", and never a hair part (Cloak_Hair, Upperbody_Hair...) or a socket.
const char* const kHidePrefix[kNumSlots][3] = {
    { "Helm", nullptr, nullptr }, { "Jacket", "Upperbody", "Vest" }, { "Cloak", nullptr, nullptr },
    { "Hand", nullptr, nullptr }, { "Foot", nullptr, nullptr } };

uint8_t __fastcall hk_partvis(uintptr_t self, uint32_t* key, uint8_t* out, uint8_t* flag) {
    const int n = g_hideN.load(std::memory_order_acquire);
    if (n > 0 && self && self == g_hideVc.load(std::memory_order_relaxed) && key && out) {
        const uint32_t* ids = g_hideBuf[g_hideCur.load(std::memory_order_acquire) & 1];
        if (std::binary_search(ids, ids + n, *key)) {
            memset(out, 0, 0x22); out[0x20] = 2;           // same bytes the game copies (+0x00..+0x21), vis 2 = hidden
            if (flag) *flag = 0;
            g_nHideHits.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
    }
    return g_oPartVis(self, key, out, flag);
}
bool vis_resolve() {
    if (g_visState) return g_visState > 0;
    const uintptr_t base = game_base();
    const uintptr_t r = build_rva("tm.partvis", { {3527, 0xB64A70} });
    const uintptr_t lk = build_rva("tm.partlookup", { {3527, 0x51A540} });
    if (!r || !lk) { g_visErr = "address not known on this game version"; g_visState = -1; return false; }
    if (leftover_hook(base + r, "4c894c24204c89442418488954241048")) { g_visErr = kLeftover; g_visState = -1; return false; }
    if (!code_is(base + r, "4c894c24204c89442418488954241048") || !code_is(base + r + 0x38, "488b8188000000488b88200200004885") ||
        !code_is(base + lk, "4883ec08837904004c8bc1750733c048")) { g_visErr = "code differs at the part visibility decision"; g_visState = -1; return false; }
    uint8_t op[3]{}; int32_t rel = 0;
    if (!safe_read(base + lk + 0x14, op, 3) || op[0] != 0x48 || op[1] != 0x8B || op[2] != 0x05 || !read_as(base + lk + 0x17, rel)) {
        g_visErr = "part name table reference not found"; g_visState = -1; return false; }
    g_strGlobal = base + lk + 0x14 + 7 + (intptr_t)rel;
    g_partVisFn = base + r; g_visState = 1; return true;
}
bool build_part_ids() {
    if (g_partIdsReady) return true;
    uintptr_t g = 0, tbl = 0; uint32_t n = 0;
    if (!read_as(g_strGlobal, g) || g < kMinPtr || !read_as(g + 0x58, tbl) || tbl < kMinPtr || !read_as(g + 0x50, n) || n < 1000 || n > 4000000) {
        g_visErr = "part name table not readable"; return false; }
    std::map<std::string, std::vector<uint32_t>> m;
    for (int s2 = 0; s2 < kNumSlots; ++s2) for (const char* p : kHidePrefix[s2]) if (p) m[p];
    for (uint32_t i = 1; i < n; ++i) {
        uintptr_t sp = 0; if (!read_as(tbl + 16ull * i, sp) || sp < kMinPtr) continue;
        char h1 = 0; if (!read_as(sp, h1) || !strchr("HJUVCF", h1) || !h1) continue;
        char b[64]{}; int L = 0;
        for (; L < 63; ++L) { char c = 0; if (!read_as(sp + L, c)) break; b[L] = c; if (!c) break; }
        if (L >= 40 || strstr(b, "Hair") || strstr(b, "Socket")) continue;
        for (auto& [p, v] : m) { const size_t pl = p.size(); if (!strncmp(b, p.c_str(), pl) && (b[pl] == 0 || b[pl] == '_')) v.push_back(i); }
    }
    size_t tot = 0; for (auto& kv : m) tot += kv.second.size();
    g_partIds = m; g_partIdsReady = true;
    log("[transmog] part name ids: %zu (Cloak %zu, Helm %zu, Upperbody %zu)", tot, m["Cloak"].size(), m["Helm"].size(), m["Upperbody"].size());
    if (!tot) { g_partIdsReady = false; g_visErr = "no armor part names found in the name table"; return false; }
    return true;
}
uintptr_t player_vis_ctl() {
    const uintptr_t c = player_comp(); if (!c) return 0;
    uintptr_t own = 0, act = 0, ctl = 0, vc = 0;
    if (read_as(c + 8, own) && own >= kMinPtr && read_as(own + 0x68, act) && act >= kMinPtr && read_as(act + 0x40, ctl) && ctl >= kMinPtr &&
        read_as(ctl + 0xE8, vc) && vc >= kMinPtr && vc < 0x7FFFFFFFFFFFull) return vc;
    return 0;
}
bool vis_ready() { return vis_resolve(); }
const Worn* worn_for(uint16_t equip);
void vis_update() {   // caller holds g_m: hidden slots -> part ids + player's vis controller; hook on while anything is hidden
    if (tm_stopped() || g_hiddenOk) return;
    std::vector<uint32_t> ids;
    bool any = false;
    for (int s2 = 0; s2 < kNumSlots; ++s2) {
        const Worn* w = worn_for(kSlots[s2].equip); if (!w || w->key.empty()) continue;
        auto it = g_live.find(w->key); if (it == g_live.end() || it->second.mode != "hidden") continue;
        any = true;
        if (!vis_resolve() || !build_part_ids()) continue;
        for (const char* p : kHidePrefix[s2]) if (p) { auto f = g_partIds.find(p); if (f != g_partIds.end()) ids.insert(ids.end(), f->second.begin(), f->second.end()); }
    }
    std::sort(ids.begin(), ids.end()); ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    if ((int)ids.size() > kMaxHideIds) ids.resize(kMaxHideIds);
    const uintptr_t vc = any ? player_vis_ctl() : 0;
    if (!ids.empty() && vc) {
        const int nxt = (g_hideCur.load() + 1) & 1;
        g_hideN.store(0, std::memory_order_release);
        std::copy(ids.begin(), ids.end(), g_hideBuf[nxt]);
        g_hideVc.store(vc); g_hideCur.store(nxt, std::memory_order_release);
        g_hideN.store((int)ids.size(), std::memory_order_release);
        if (!g_visHooked && g_partVisFn) {
            if (!g_oPartVis && MH_CreateHook((void*)g_partVisFn, &hk_partvis, (void**)&g_oPartVis) != MH_OK) { g_visErr = "MinHook create failed (part visibility)"; g_hideN = 0; return; }
            if (MH_EnableHook((void*)g_partVisFn) != MH_OK) { g_visErr = "MinHook enable failed (part visibility)"; g_hideN = 0; return; }
            g_visHooked = true; log("[transmog] part visibility hook on (vis ctl %s, %zu part ids)", hexstr(vc).c_str(), ids.size());
        }
    } else {
        g_hideN.store(0, std::memory_order_release);
        if (any && !vc) g_visErr = "player visual controller not found (" + (g_cliWhy.empty() ? std::string("no client equip component") : g_cliWhy) + ")";
        if (g_visHooked && !any) { MH_DisableHook((void*)g_partVisFn); g_visHooked = false; log("[transmog] part visibility hook off (nothing hidden)"); }
    }
}
void vis_off() { g_hideN.store(0); if (g_visHooked) { MH_DisableHook((void*)g_partVisFn); g_visHooked = false; } }

// ------------------------------------------------------------------ WRAPPER SWAP (2026-11-04 15:30, our own code)
// Why: swapping the worn ItemInfo row only works for donors whose prefab entries carry a model for the player's body and
// leaves NPCs with the same item changed too. RipXic 15:13: "some work, some don't". New way (idea from tkhquang's MIT
// notes, code ours, verified read-only on 3527):
//  * 0xA9DFD0 PartDescriptorBuild(comp a1, i16* part, u16 slot tag, u32* a4, char a5, i64 record, u64* out) builds the
//    112-byte (0x70) part descriptors of ONE slot and appends them to out ([out] = container, else [out+8]; container
//    +0 data, +8 u32 count, +0xC cap). Descriptor +0 = the mesh wrapper = *(StringInfo entry + 0x10) (0x521740 copy,
//    refcount at wrapper+0x10, empty = the static 0x6EA3D20 on 3527, read from the build's own lea at +0xF8).
//    a1 = the ClientEquipSlotActorComponent ([a1+0xA0] slot table) -> player only = our client comp.
//  * Donor model: ItemInfo row +0x230+shift {entries, n}, 0x58 each: +0x10 -> u16 mesh ids, +0x18 u32 count, +0x40 u16 body
//    ids (+0x48 count), +0x54 u32 kind (0 = worn). Mesh id = StringInfo index: [[0x71BEE48]+0x58][id] (count [mgr+8]);
//    the global is read from 0x3DDDE0's own `mov rbx,[rip+x]` (+0x15). Live 15:25: chest 5872 entry 0 -> 0x44A3 =
//    cd_m0001_00_skullknight_ub_0003, entry 1 -> cd_phw_... (female), kind 3 -> dropitem.
//  * Detour: after the game built the slot, every descriptor it appended gets the donor's wrapper (i-th -> i-th donor mesh,
//    extra -> the last one). Rows stay vanilla, NPCs untouched. Any donor works (player-body entry preferred, else its
//    first worn entry, e.g. an NPC model). While OUR rebuild runs the unpopulate (g_unpopTag), the detour dresses with
//    what is ON the body (g_onBody) so the game's removal finds it; the populate then uses the wanted look.
//  * 16:30 HELM STACKING (own decode, analysis\own_transmog\pws9-11.py): populate 0xA98E10 and unpopulate 0xA991B0 both end in
//    the slot rebuild 0xA99F70 -> 0xA84290 -> per part 0xA9DFD0 (build) then 0xA89E80 -> 0xA8A0A0(comp, &{parts,n}, &{names,n})
//    -> engine 0x2F23430(model, parts, names): DETACHES every attached part whose NAME is in `names`, then ATTACHES every part of
//    `parts` whose name is not attached yet. `names` is NOT taken from the built descriptors: 0xA89E80 recomputes it from the
//    ItemInfo row (0x2609CF0 mesh ids on this body) = the ORIGINAL mesh names. Rows stay vanilla with the wrapper swap, so a
//    donor that is on the body was never named for removal -> the next look was attached beside it (helms stacked, previews
//    "did not show" because the old mesh stayed on top). Fix: MinHook detour on 0xA8A0A0 (player comp only) that hands the
//    engine `names` + what WE know is on the body for the slots involved (g_onBody, learned from the parts the engine was
//    given at the previous apply), and records the new on-body set afterwards. Removing a name that is not attached is a no-op
//    in 0x2F23430, so over-naming is harmless. The build detour now dresses OUR unpopulate with g_onBody (not the last target).
constexpr uintptr_t kMinAny = 0x10000;                // lowest user pointer we accept for the game's lists (stacks sit < 0x10000000)
using PdbFn = int64_t(__fastcall*)(int64_t, int16_t*, uint16_t, uint32_t*, char, int64_t, uint64_t*);
struct NameList { uintptr_t* data; uint32_t count; };          // 0xA8A0A0 arg 3: wrapper* array + count (read once by the callee)
using ApplyFn = int64_t(__fastcall*)(int64_t, void*, NameList*);
PdbFn g_oPdb = nullptr; ApplyFn g_oApply = nullptr; uintptr_t g_pdbFn = 0, g_applyFn = 0, g_sinfoGlobal = 0, g_wrapEmpty = 0;
int g_pwsState = 0; std::string g_pwsErr; bool g_pwsHooked = false;
std::atomic<bool> g_pwsOn{true};
// 11-06 DONOR COLOURS (own offline decode of the 3576 build 0xA9E3E0, analysis\own_transmog\pws12.log): after the meshes the build
// applies DYE RECORDS per channel (0x8A0120 / 0x8A2270, 16-byte records from [entry+0x78] data / [entry+0x80] count) where entry =
// the build's record arg (a6) when valid, else the comp's slot-table entry for the tag ([comp+0xA0], 0xD0 rows, tag +0xC8) = the WORN
// item's dye. So a donor mesh got Kliff's armour colours per channel -> many donors looked the same (plain white/dark). The whole
// dye block (0xA9EC3E..0xA9F04A) is skipped when the build's 5th arg (char a5, [rbp+0x250], read only there) is non-zero, so for a
// slot with a donor we call the build with a5 = 1: the donor mesh renders with its own default materials (the icon look). Nothing
// is written; the worn item's dye stays on the item. Toggle: transmog.wrapper_swap {donor_colors:false}.
std::atomic<bool> g_pwsDonorColors{true};
std::atomic<uint64_t> g_nNoDye{0};
struct TagW { uint8_t n = 0; uintptr_t w[kMaxW]{}; };
SRWLOCK g_pl = SRWLOCK_INIT;
TagW g_want[kMaxTags];                               // wanted donor wrappers per slot tag (empty = original look)
TagW g_onBody[kMaxTags];                             // wrappers the engine was last given to ATTACH for the tag (what is on the body)
TagW g_builtW[kMaxTags];                             // wrappers in the tag's most recent build (after our rewrite)
TagW g_origW[kMaxTags];                              // the worn item's own wrappers (game truth from an un-rewritten build, else look_wrappers)
std::atomic<uintptr_t> g_pwsComp{0};
std::atomic<uint64_t> g_nSwapped{0}, g_nPdbUnpop{0}, g_nPdbCalls{0}, g_nApply{0}, g_nApplyAdded{0};
bool tw_has(const TagW& t, uintptr_t w) { for (int i = 0; i < t.n; ++i) if (t.w[i] == w) return true; return false; }
void tw_add(TagW& t, uintptr_t w) { if (w && w >= kMinAny && !tw_has(t, w) && t.n < kMaxW) t.w[t.n++] = w; }
std::string g_pwsLast;
std::atomic<int> g_pdbDiag{0};                       // first N builds per arming are logged in detail
constexpr int kPdbDiagMax = 60;
void pdb_diag(uint16_t tag, bool unpop, int tn, uintptr_t c0, uint32_t before, uintptr_t c1, int rw, uint64_t* out);

bool pws_resolve() {
    if (g_pwsState) return g_pwsState > 0;
    const uintptr_t base = game_base();
    // 3840: build 0xB1BDE0 (only other prefix hit is far away), apply 0xB06FA0 (called from 0xB06EDB = the 0xA89E80 copy);
    // the model name table is the lazy StringInfo table (tables.cpp compat holder: +8 count, +0x58 rows).
    const uintptr_t r = build_rva("tm.part_desc_build", { {3527, 0xA9DFD0}, {3840, 0xB1BDE0} });
    const uintptr_t g = tbl_lazy() ? 1 : build_rva("tm.sinfo_get", { {3527, 0x3DDDE0} });
    if (!r || !g) { g_pwsErr = "address not known on this game version"; g_pwsState = -1; return false; }
    if (leftover_hook(base + r, "488bc44c894820664489401848895010")) { g_pwsErr = std::string(kLeftover) + " (part descriptor build)"; g_pwsState = -1; return false; }
    if (!code_is(base + r, "488bc44c894820664489401848895010")) { g_pwsErr = "code differs at the part descriptor build"; g_pwsState = -1; return false; }
    const uintptr_t ap = build_rva("tm.part_apply", { {3527, 0xA8A0A0}, {3840, 0xB06FA0} });
    if (!ap) { g_pwsErr = "part apply address not known on this game version"; g_pwsState = -1; return false; }
    if (leftover_hook(base + ap, "488954241048894c2408555356574154")) { g_pwsErr = std::string(kLeftover) + " (part apply)"; g_pwsState = -1; return false; }
    if (!code_is(base + ap, "488954241048894c2408555356574154")) { g_pwsErr = "code differs at the part apply"; g_pwsState = -1; return false; }
    g_applyFn = base + ap;
    uint8_t op[3]{}; int32_t rel = 0;
    // the first `lea rcx,[rip+x]` after the part loop setup: +0xF8 on 3527, +0x109 on 3840 (descriptor +0 = empty wrapper)
    g_wrapEmpty = 0;
    for (uintptr_t o = 0xE0; o < 0x140 && !g_wrapEmpty; ++o)
        if (safe_read(base + r + o, op, 3) && op[0] == 0x48 && op[1] == 0x8D && op[2] == 0x0D && read_as(base + r + o + 3, rel)) g_wrapEmpty = base + r + o + 7 + (intptr_t)rel;
    if (!g_wrapEmpty) { g_pwsErr = "empty-wrapper reference not found"; g_pwsState = -1; return false; }
    if (tbl_lazy()) {
        g_sinfoGlobal = tbl_compat_global("stringinfo");
        if (!g_sinfoGlobal) { g_pwsErr = "model name table not found"; g_pwsState = -1; return false; }
    } else {
        if (!safe_read(base + g + 0x15, op, 3) || op[0] != 0x48 || op[1] != 0x8B || op[2] != 0x1D || !read_as(base + g + 0x18, rel)) { g_pwsErr = "model name table reference not found"; g_pwsState = -1; return false; }
        g_sinfoGlobal = base + g + 0x15 + 7 + (intptr_t)rel;
    }
    g_pdbFn = base + r; g_pwsState = 1;
    log("[transmog] wrapper swap resolved: build %s, apply %s, names %s, empty %s", hexstr(g_pdbFn).c_str(), hexstr(g_applyFn).c_str(), hexstr(g_sinfoGlobal).c_str(), hexstr(g_wrapEmpty).c_str());
    return true;
}
bool pws_ready() { return g_pwsOn.load() && pws_resolve(); }
// 15:39 live: every build read "cont 0x0 ... rewrite -9" -> the list pointer was rejected by kMinPtr (0x10000000).
// 15:50 offline decode of the only plain caller 0xA84290 (3527, analysis\own_transmog\pws7.py/.log; the second caller
// 0x97D6058 sits in the protected section): it passes out = &{ [+0] = &list, [+8] = 0 } with the LIST ON ITS OWN STACK:
// { +0 data = inline stack buffer (0x32 descriptors x 0x70 = the caller's 0x1670 frame), +8 count, +0xC cap 0x32 }, one
// list reused for every part of the item, then 0xA9DFD0 appends via 0x51BD70 (copy) + inc [list+8]; 0x51CC00 reserve
// moves it to the heap only past 50 parts. [out+8] (reserve 0x805BD0, same +0/+8/+0xC layout) is the fallback the
// obfuscated caller may use. Thread stacks sit below 0x10000000 here, so accept any user pointer >= 64 KB for the
// list and its data (the reads are SEH/ReadProcessMemory guarded either way).
uintptr_t out_container(uint64_t* o) {
    uint64_t p = 0; if (!o || !read_as((uintptr_t)o, p)) return 0;
    if (p >= kMinAny) return (uintptr_t)p;
    if (!read_as((uintptr_t)o + 8, p)) return 0;
    return p >= kMinAny ? (uintptr_t)p : 0;
}
int pws_rewrite(uintptr_t cont, uint32_t before, const TagW& t) {   // SEH: the game's own memory, one write per descriptor
    int n = 0;
    __try {
        const uintptr_t data = *(uintptr_t*)cont; const uint32_t after = *(uint32_t*)(cont + 8), cap = *(uint32_t*)(cont + 0xC);
        if (data < kMinAny) return -7;                     // -7 list has no data
        if (after <= before) return -8;                    // -8 the build appended no parts
        if (after - before > 64 || after > cap || cap > 4096) return -6;   // -6 implausible count / count past the list's capacity
        for (uint32_t i = before; i < after; ++i) {
            uintptr_t* slot = (uintptr_t*)(data + 0x70ull * i);
            const uintptr_t cur = *slot; if (cur < kMinAny || cur == g_wrapEmpty) continue;
            const uintptr_t want = t.w[(std::min)((uint32_t)(i - before), (uint32_t)t.n - 1)];
            if (!want || want == cur) continue;
            *slot = want;
            volatile long* rc = (volatile long*)(want + 0x10); if (*rc >= 0) _InterlockedIncrement(rc);
            ++n;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return n;
}
std::string wrapper_name(uintptr_t w);
void built_names(uintptr_t cont, uint32_t before, TagW& o) {   // SEH: names (+0 wrappers) of the descriptors appended since `before`
    o = TagW{};
    __try {
        const uintptr_t data = *(uintptr_t*)cont; const uint32_t after = *(uint32_t*)(cont + 8);
        if (data < kMinAny || after <= before || after - before > 64) return;
        for (uint32_t i = before; i < after && o.n < kMaxW; ++i) { const uintptr_t w = *(uintptr_t*)(data + 0x70ull * i); if (w >= kMinAny && w != g_wrapEmpty) tw_add(o, w); }
    } __except (EXCEPTION_EXECUTE_HANDLER) { o = TagW{}; }
}
constexpr int kApplyMax = 64;
struct ApplyIn { uintptr_t names[kApplyMax]; uint32_t nNames; uintptr_t parts[kApplyMax]; uint32_t nParts; };
bool apply_read(void* parts, NameList* names, ApplyIn& in) {   // SEH: copy the engine's two lists (names: wrapper*; parts: 0x70 descriptors)
    in.nNames = in.nParts = 0;
    __try {
        if (names) { const uintptr_t d = (uintptr_t)names->data; const uint32_t n = names->count; if (n > kApplyMax || (n && d < kMinAny)) return false;
                     for (uint32_t i = 0; i < n; ++i) in.names[in.nNames++] = ((uintptr_t*)d)[i]; }
        if (parts) { const uintptr_t d = *(uintptr_t*)parts; const uint32_t n = *(uint32_t*)((uintptr_t)parts + 8); if (n > kApplyMax || (n && d < kMinAny)) return false;
                     for (uint32_t i = 0; i < n; ++i) in.parts[in.nParts++] = *(uintptr_t*)(d + 0x70ull * i); }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
std::atomic<int> g_applyDiag{0};
std::atomic<uint32_t> g_dressedMask{0};   // 1.0.13: slot tags the build hook has swapped parts into (cleared when back on the own look)
// 0xA8A0A0(comp, &{parts,n}, &{names,n}) - see the 16:30 note above. Player comp only; everything else passes straight through.
int64_t __fastcall hk_apply(int64_t comp, void* parts, NameList* names) {
    if (!comp || (uintptr_t)comp != g_pwsComp.load(std::memory_order_relaxed)) return g_oApply(comp, parts, names);
    g_nApply.fetch_add(1, std::memory_order_relaxed);
    ApplyIn in{};
    if (!apply_read(parts, names, in) || (!in.nNames && !in.nParts)) return g_oApply(comp, parts, names);
    uint32_t tagMask = 0; TagW nowOn[kMaxTags]; uintptr_t addW[kApplyMax]; uint32_t nAdd = 0;
    AcquireSRWLockShared(&g_pl);
    for (int t = 0; t < kMaxTags; ++t) {               // slots this apply is about: their last build is in `parts`, or their original names are in `names`
        bool hit = false;
        for (uint32_t i = 0; i < in.nParts && !hit; ++i) hit = tw_has(g_builtW[t], in.parts[i]);
        for (uint32_t i = 0; i < in.nNames && !hit; ++i) hit = tw_has(g_origW[t], in.names[i]);
        if (!hit) continue;
        tagMask |= 1u << t;
        // 1.0.12 (crash on unequip / weapon switch, Nexus + Discord 2026-11-29): only a RE-DRESS of the slot (this apply
        // attaches new parts for it) may get extra removal names. When the slot is emptied the engine gets its own lists
        // unchanged - naming parts it is already taking off made it read a null pointer a moment later.
        bool attaches = false;
        for (uint32_t i = 0; i < in.nParts && !attaches; ++i) attaches = tw_has(g_builtW[t], in.parts[i]);
        if (!attaches) continue;                        // nowOn[t] stays empty: the slot is empty after this apply
        for (uint32_t i = 0; i < in.nParts; ++i) if (tw_has(g_builtW[t], in.parts[i])) tw_add(nowOn[t], in.parts[i]);   // what the engine attaches for t now
        // 1.0.13 (serogumus' 1.0.11 log 2026-11-30: no look set, bow equipped, the next apply on weapon tag 24 crashed):
        // only slots that wear a look, or still have a former look's parts on the body, may get extra removal names.
        // Every other slot (weapons, quivers, unchanged armor) gets the engine's own lists, untouched.
        const bool dressed = (g_dressedMask.load(std::memory_order_relaxed) >> t) & 1u;   // we swapped parts into this slot earlier
        if (!g_want[t].n && !dressed) continue;
        for (int i = 0; i < g_onBody[t].n; ++i) {       // on-body names the engine was not told to remove -> add them
            const uintptr_t w = g_onBody[t].w[i]; bool have = false;
            for (uint32_t j = 0; j < in.nNames && !have; ++j) have = in.names[j] == w;
            for (uint32_t j = 0; j < nAdd && !have; ++j) have = addW[j] == w;
            // 11-06 10:40 REGRESSION FIX: never name for removal a part this same apply attaches again. Live 10:36: the
            // follow-up rebuild (same donor) handed the engine remove{orig, 0379} + parts{0379}; 0x2F23430 skips attaching
            // a name that is still attached, then detaches it -> chest empty -> default casual clothes (swapped ~= removed_extra).
            for (uint32_t j = 0; j < in.nParts && !have; ++j) have = in.parts[j] == w;
            if (!have && nAdd < kApplyMax) addW[nAdd++] = w;
        }
    }
    ReleaseSRWLockShared(&g_pl);
    int64_t r;
    if (nAdd && in.nNames + nAdd <= kApplyMax) {       // hand the engine the original names + what is on the body for those slots
        for (uint32_t i = 0; i < nAdd; ++i) in.names[in.nNames++] = addW[i];
        NameList nl{ in.names, in.nNames };
        g_nApplyAdded.fetch_add(nAdd, std::memory_order_relaxed);
        r = g_oApply(comp, parts, &nl);
    } else { nAdd = 0; r = g_oApply(comp, parts, names); }
    if (tagMask) {
        AcquireSRWLockExclusive(&g_pl);
        for (int t = 0; t < kMaxTags; ++t) if (tagMask & (1u << t)) {
            g_onBody[t] = nowOn[t];
            if (!g_want[t].n) g_dressedMask.fetch_and(~(1u << t), std::memory_order_relaxed);   // slot back on its own look: leave it alone from now on
        }
        ReleaseSRWLockExclusive(&g_pl);
    }
    if (g_applyDiag.load(std::memory_order_relaxed) < kPdbDiagMax && g_applyDiag.fetch_add(1) < kPdbDiagMax) {
        std::string tags, on; for (int t = 0; t < kMaxTags; ++t) if (tagMask & (1u << t)) { tags += " " + std::to_string(t); on += " tag" + std::to_string(t) + "=" + (nowOn[t].n ? wrapper_name(nowOn[t].w[0]) : std::string("(none)")); }
        std::string rem; for (uint32_t i = 0; i < in.nNames; ++i) rem += (i ? "," : "") + wrapper_name(in.names[i]);
        log("[transmog] pws apply tags%s | remove %u(+%u): %s | parts %u | on body now:%s", tags.empty() ? " -" : tags.c_str(), in.nNames - nAdd, nAdd, rem.c_str(), in.nParts, on.empty() ? " -" : on.c_str());
    }
    return r;
}
int64_t __fastcall hk_pdb(int64_t a1, int16_t* part, uint16_t tag, uint32_t* a4, char a5, int64_t rec, uint64_t* out) {
    if (!a1 || !out || tag >= kMaxTags || (uintptr_t)a1 != g_pwsComp.load(std::memory_order_relaxed)) return g_oPdb(a1, part, tag, a4, a5, rec, out);
    g_nPdbCalls.fetch_add(1, std::memory_order_relaxed);
    const bool unpop = g_unpopTag.load(std::memory_order_acquire) == (int)tag;
    TagW t;
    AcquireSRWLockShared(&g_pl); t = unpop ? g_onBody[tag] : g_want[tag]; ReleaseSRWLockShared(&g_pl);   // our unpopulate: dress with what is ON the body
    if (unpop) g_nPdbUnpop.fetch_add(1, std::memory_order_relaxed);
    const uintptr_t c0 = out_container(out); uint32_t before = 0; if (c0) read_as(c0 + 8, before);
    const bool noDye = !unpop && t.n && g_pwsDonorColors.load(std::memory_order_relaxed) && !a5;   // donor look: skip the worn item's dye records
    if (noDye) g_nNoDye.fetch_add(1, std::memory_order_relaxed);
    const int64_t r = g_oPdb(a1, part, tag, a4, noDye ? (char)1 : a5, rec, out);
    const uintptr_t c1 = out_container(out);
    int rw = -9;                                       // -9 no target wrappers for this slot tag (nothing to do)
    if (!c1) rw = -5;                                  // -5 no parts list found at [out] / [out+8] (own code: "no parts found")
    else if (t.n) { if (c1 != c0) before = 0; rw = pws_rewrite(c1, before, t); if (rw > 0) { g_nSwapped.fetch_add(rw, std::memory_order_relaxed); if (tag < 32) g_dressedMask.fetch_or(1u << tag, std::memory_order_relaxed); } }
    if (c1) {                                          // remember what this build holds now (after the rewrite): the apply hook keys on it
        if (c1 != c0) before = 0;
        TagW built; built_names(c1, before, built);
        if (built.n) { AcquireSRWLockExclusive(&g_pl); g_builtW[tag] = built; if (!t.n) g_origW[tag] = built; ReleaseSRWLockExclusive(&g_pl); }
    }
    if (rw < 0 && rw != -9) { static std::atomic<int> s_nProb{0}; if (s_nProb.fetch_add(1) < 8) log("[transmog] pws: slot tag %u build gave no swappable parts (code %d)", tag, rw); }
    if (g_pdbDiag.load(std::memory_order_relaxed) < kPdbDiagMax) pdb_diag(tag, unpop, t.n, c1 ? c1 : c0, before, c1, rw, out);
    return r;
}
bool wrapper_ok(uintptr_t w) {
    if (w < kMinPtr || w == g_wrapEmpty) return false;
    uintptr_t sp = 0; uint32_t len = 0; char b[4]{};
    return read_as(w, sp) && sp >= kMinPtr && read_as(w + 8, len) && len > 3 && len < 256 && safe_read(sp, b, 3) && b[0] == 'c' && b[1] == 'd' && b[2] == '_';
}
std::string wrapper_name(uintptr_t w) {
    uintptr_t sp = 0; uint32_t len = 0; if (!read_as(w, sp) || !read_as(w + 8, len) || len >= 256) return "?";
    char b[256]{}; if (!safe_read(sp, b, len)) return "?"; return std::string(b, len);
}
// donor type -> its worn model wrappers (player-body entry preferred). false + why when it has none / not loaded.
bool look_wrappers(uint16_t d, TagW& out, std::string& why) {
    out = TagW{};
    const uintptr_t row = row_of(d); uint64_t h[2]{};
    if (!row || !safe_read(row + TM_PREFAB, h, 16) || h[0] < kMinPtr || !(uint32_t)h[1] || (uint32_t)h[1] > 16) { why = "no model data"; return false; }
    uintptr_t mgr = 0, arr = 0; uint32_t cnt = 0;
    if (!read_as(g_sinfoGlobal, mgr) || mgr < kMinPtr || !read_as(mgr + 0x58, arr) || arr < kMinPtr || !read_as(mgr + 8, cnt) || !cnt) { why = "model name table not readable"; return false; }
    update_need_ids();
    int pick = -1, first = -1;
    for (uint32_t i = 0; i < (uint32_t)h[1]; ++i) {
        const uintptr_t e = h[0] + 0x58ull * i; uint32_t kind = 0xFFFFFFFF, mc = 0;
        if (!read_as(e + 0x54, kind) || kind != 0 || !read_as(e + 0x18, mc) || !mc || mc > kMaxW) continue;
        if (first < 0) first = (int)i;
        uintptr_t lp = 0; uint32_t ic = 0;
        if (pick < 0 && !g_needIds.empty() && read_as(e + 0x40, lp) && lp >= kMinPtr && read_as(e + 0x48, ic) && ic && ic <= 64) {
            uint16_t b[64]{}; if (safe_read(lp, b, 2ull * ic)) for (uint32_t j = 0; j < ic && pick < 0; ++j)
                if (std::find(g_needIds.begin(), g_needIds.end(), b[j]) != g_needIds.end()) pick = (int)i;
        }
    }
    if (pick < 0) pick = first;
    if (pick < 0) { why = "no worn model"; return false; }
    const uintptr_t e = h[0] + 0x58ull * pick; uintptr_t mp = 0; uint32_t mc = 0;
    if (!read_as(e + 0x10, mp) || mp < kMinPtr || !read_as(e + 0x18, mc) || !mc || mc > kMaxW) { why = "no worn model"; return false; }
    for (uint32_t j = 0; j < mc; ++j) {
        uint16_t id = 0; uintptr_t se = 0, w = 0;
        if (!read_as(mp + 2ull * j, id) || id >= cnt) continue;
        if (!read_as(arr + 8ull * id, se) || se < kMinPtr) { why = "model not loaded yet"; continue; }
        if (!read_as(se + heal_fo("StringInfo", 0x10), w) || !wrapper_ok(w)) { why = "model not loaded yet"; continue; }
        out.w[out.n++] = w;
    }
    if (!out.n) { if (why.empty()) why = "no usable model"; return false; }
    why.clear(); return true;
}
// 15:45 diagnostics (live 15:27: builds 214, in-unpop 107, swapped 0, no reason recorded). One line per build: slot tag,
// unpop phase, how many target wrappers the tag has, the out container + count before/after, the first appended
// descriptor's +0 value and (if it reads as a wrapper) its model name, and the rewrite result (-9 no target for the tag, -8 no parts appended, -7 list has no data,
// -6 implausible count, -5 no parts list at out/out+8, -1 fault, n = parts swapped). Also the raw out, [out], [out+8].
void pdb_diag(uint16_t tag, bool unpop, int tn, uintptr_t cont, uint32_t before, uintptr_t c1, int rw, uint64_t* out) {
    const int k = g_pdbDiag.fetch_add(1, std::memory_order_relaxed); if (k >= kPdbDiagMax) return;
    uintptr_t data = 0; uint32_t after = 0, cap = 0; uintptr_t cur = 0; std::string nm = "-";
    if (cont) { read_as(cont, data); read_as(cont + 8, after); read_as(cont + 0xC, cap); }
    if (data >= kMinAny && after > before) { read_as(data + 0x70ull * before, cur); nm = cur == g_wrapEmpty ? "(empty)" : wrapper_ok(cur) ? wrapper_name(cur) : "(not a wrapper)"; }
    uint64_t o0 = 0, o1 = 0; if (out) { read_as((uintptr_t)out, o0); read_as((uintptr_t)out + 8, o1); }
    log("[transmog] pws build #%d tag %u %s targets %d out %s [+0]=%s [+8]=%s cont %s(%s) count %u->%u cap %u desc0 %s %s rewrite %d",
        k, tag, unpop ? "UNPOP" : "pop", tn, hexstr((uintptr_t)out).c_str(), hexstr(o0).c_str(), hexstr(o1).c_str(),
        hexstr(cont).c_str(), c1 ? "after" : "before", before, after, cap, hexstr(cur).c_str(), nm.c_str(), rw);
}
// caller holds g_m: wanted wrappers per slot tag from g_live + what is worn; hook on while the feature is ready
void pws_update() {
    if (tm_stopped() || !pws_ready()) return;
    // zeroed incl. padding: g_want is compared with memcmp below - uninitialised padding made every call "changed",
    // which logged "[transmog] pws targets" every 2 s and re-armed the diagnostics (seen 2026-11-29)
    TagW nw[kMaxTags]; memset(static_cast<void*>(nw), 0, sizeof nw);
    for (int s2 = 0; s2 < kNumSlots; ++s2) {
        const Worn* w = worn_for(kSlots[s2].equip); if (!w || w->key.empty()) continue;
        auto it = g_live.find(w->key); if (it == g_live.end() || it->second.mode != "item") continue;
        if (w->tag >= kMaxTags) { g_pwsLast = std::string(kSlots[s2].name) + ": slot tag " + std::to_string(w->tag) + " out of range"; continue; }
        std::string why; TagW t;
        if (look_wrappers(type_of_key(it->second.donor), t, why)) nw[w->tag] = t;
        else g_pwsLast = it->second.donor + ": " + why;
    }
    TagW ow[kMaxTags]; bool anyOw = false;             // worn items' own wrappers as a fallback for tags the game has not built un-rewritten yet
    for (auto& w : g_worn) { if (w.tag >= kMaxTags || w.key.empty()) continue; std::string why; TagW t; if (look_wrappers(type_of_key(w.key), t, why)) { ow[w.tag] = t; anyOw = true; } }
    bool changed = false;
    AcquireSRWLockExclusive(&g_pl);
    changed = memcmp(g_want, nw, sizeof nw) != 0; memcpy(g_want, nw, sizeof nw);
    if (anyOw) for (int i = 0; i < kMaxTags; ++i) if (!g_origW[i].n && ow[i].n) g_origW[i] = ow[i];
    ReleaseSRWLockExclusive(&g_pl);
    g_pwsComp = player_comp();
    if (changed) {
        g_pdbDiag = 0; g_applyDiag = 0;                     // re-arm the per-build / per-apply log for the next rebuilds
        std::string s3; int nt = 0;
        for (int i = 0; i < kMaxTags; ++i) if (nw[i].n) { ++nt; s3 += " tag" + std::to_string(i) + "=" + wrapper_name(nw[i].w[0]); }
        std::string worn; for (auto& w : g_worn) worn += " " + std::to_string(w.tag) + ":" + w.key;
        log("[transmog] pws targets:%s%s | worn tags:%s | comp %s | last problem: %s", nt ? "" : " (none)", s3.c_str(), worn.c_str(),
            hexstr(g_pwsComp.load()).c_str(), g_pwsLast.empty() ? "-" : g_pwsLast.c_str());
    }
    // 1.0.12: the build/apply hooks go in only once a look is set (they stay for the session so clearing a look can
    // undress the donor). Players who never use Appearance run the game's own equip code untouched.
    bool anyWant = false; for (int i = 0; i < kMaxTags && !anyWant; ++i) anyWant = nw[i].n > 0;
    if (!g_pwsHooked && anyWant && g_pdbFn && g_applyFn) {
        if (!g_oPdb && MH_CreateHook((void*)g_pdbFn, &hk_pdb, (void**)&g_oPdb) != MH_OK) { g_pwsErr = "MinHook create failed (part descriptor build)"; g_pwsState = -1; return; }
        if (!g_oApply && MH_CreateHook((void*)g_applyFn, &hk_apply, (void**)&g_oApply) != MH_OK) { g_pwsErr = "MinHook create failed (part apply)"; g_pwsState = -1; return; }
        if (MH_EnableHook((void*)g_applyFn) != MH_OK) { g_pwsErr = "MinHook enable failed (part apply)"; g_pwsState = -1; return; }
        if (MH_EnableHook((void*)g_pdbFn) != MH_OK) { MH_DisableHook((void*)g_applyFn); g_pwsErr = "MinHook enable failed (part descriptor build)"; g_pwsState = -1; return; }
        g_pwsHooked = true; log("[transmog] wrapper swap hooks on (build + apply, comp %s)", hexstr(g_pwsComp.load()).c_str());
    }
}
void pws_off() {
    g_pwsComp = 0; g_dressedMask = 0;
    if (g_pwsHooked) { MH_DisableHook((void*)g_pdbFn); MH_DisableHook((void*)g_applyFn); g_pwsHooked = false; }
    AcquireSRWLockExclusive(&g_pl); for (auto* a : { g_want, g_onBody, g_builtW, g_origW }) for (int i = 0; i < kMaxTags; ++i) a[i] = TagW{}; ReleaseSRWLockExclusive(&g_pl);
}

bool lt_loaded() { return GetModuleHandleA("CrimsonDesertLiveTransmog.asi") || GetModuleHandleA("CrimsonDesertLiveTransmog.dll") || GetModuleHandleA("CrimsonDesertLiveTransmog"); }

// ------------------------------------------------------------------ look engine
bool restore_type(uint16_t t) {
    auto it = g_orig.find(t); if (it == g_orig.end()) return true;
    const uintptr_t row = row_of(t); if (!row) return false;
    uint64_t curDock = 0; read_as(row + TM_DOCK, curDock);
    const bool a = write_vec(row + TM_PREFAB, it->second.pf);
    const bool b = aw64(row + TM_DOCK, curDock, it->second.dock);
    if (a && b) { g_orig.erase(it); return true; }
    log("[transmog] restore of type %u incomplete (prefab %d dock %d)", t, a, b);
    return false;
}
bool apply_type(uint16_t t, const Look& L, std::string& err) {
    if (!itemdef_verified()) { err = "ItemInfo layout not verified on this game version - nothing changed"; return false; }
    if (lt_loaded()) { err = "CrimsonDesertLiveTransmog is loaded - remove it first"; return false; }
    if (tx_active()) { err = "the game is saving - try again in a second"; return false; }
    const uintptr_t row = row_of(t); if (!row) { err = "no such item"; return false; }
    if (L.mode == "hidden" && !g_hiddenOk) {      // 13:30: Hidden = part visibility hook, the item row stays vanilla
        if (!vis_ready()) { err = "Hidden is not available: " + g_visErr; return false; }
        restore_type(t); return true;
    }
    if (L.mode == "item" && pws_ready()) {         // 15:30 wrapper swap: row stays vanilla, the detour dresses the slot
        const uint16_t d = type_of_key(L.donor); const uintptr_t drow = row_of(d);
        if (!drow) { err = "donor not found: " + L.donor; return false; }
        if (equip_type(drow) != equip_type(row)) { err = "donor is a different equip type"; return false; }
        TagW tw; std::string why; if (!look_wrappers(d, tw, why)) { err = item_name(d) + ": " + why; return false; }
        restore_type(t); return true;
    }
    if (!g_orig.count(t)) {                       // remember the vanilla look once
        Orig o; if (!safe_read(row + TM_PREFAB, o.pf, 16) || !read_as(row + TM_DOCK, o.dock)) { err = "row not readable"; return false; }
        g_orig[t] = o;
    }
    Orig& o = g_orig[t];
    uint8_t nw[16]{}; uintptr_t dock = o.dock;
    if (L.mode == "hidden" && !g_hiddenOk && !live_ready()) {   // 12:33 live: an emptied model list makes the game REFUSE to equip the item
        err = "Hidden needs the live slot rebuild (off or not available: " + g_liveErr + ")"; return false;
    }
    if (L.mode == "hidden") {
        if (!o.hidden) {                          // our own copy of the prefab entries with no mesh names
            uint64_t h[2]; memcpy(h, o.pf, 16);
            const uint32_t n = (uint32_t)h[1];
            if (!h[0] || !n || n > 16) { err = "this item has no prefab entries to hide"; return false; }
            uint8_t* c = (uint8_t*)arena(0x58ull * n);
            if (!c || !safe_read(h[0], c, 0x58ull * n)) { err = "prefab copy failed"; return false; }
            for (uint32_t i = 0; i < n; ++i) *(uint32_t*)(c + 0x58ull * i + 0x18) = 0;   // mesh-name list count -> 0
            o.hidden = (uintptr_t)c;
        }
        uint64_t h[2]; memcpy(h, o.pf, 16); h[0] = o.hidden;
        const uint32_t n = (uint32_t)h[1]; h[1] = (uint64_t)n | ((uint64_t)n << 32);
        memcpy(nw, h, 16);
    } else if (L.mode == "item") {
        const uint16_t d = type_of_key(L.donor); const uintptr_t drow = row_of(d);
        if (!drow) { err = "donor not found: " + L.donor; return false; }
        if (equip_type(drow) != equip_type(row)) { err = "donor is a different equip type"; return false; }
        if (!has_worn_mesh(drow)) { err = "donor has no worn model"; return false; }
        if (!g_anyBody) { Cand dc; dc.type = d; dc.ids = row_ids(drow); if (!rig_fits(dc)) { err = item_name(d) + " is made for another body - it would not show (turn on Show all bodies to try anyway)"; return false; } }
        if (!safe_read(drow + TM_PREFAB, nw, 16) || !read_as(drow + TM_DOCK, dock)) { err = "donor not readable"; return false; }
    } else { err = "mode must be item or hidden"; return false; }
    uint64_t curDock = 0; read_as(row + TM_DOCK, curDock);
    if (!write_vec(row + TM_PREFAB, nw) || !aw64(row + TM_DOCK, curDock, dock)) { restore_type(t); err = "write failed - put back"; return false; }
    return true;
}
// make the rows match `want` (keys); restores types no longer wanted
int sync_rows(const std::map<std::string, Look>& want, std::string& errs) {
    int n = 0;
    std::vector<uint16_t> keep;
    for (auto& [k, L] : want) {
        const uint16_t t = type_of_key(k); if (t == 0xFFFF) { errs += k + ": not found; "; continue; }
        if (L.mode == "hidden" && !g_hiddenOk) { std::string e; if (apply_type(t, L, e)) ++n; else errs += k + ": " + e + "; "; continue; }   // vis hook, row vanilla
        std::string e; if (apply_type(t, L, e)) { ++n; keep.push_back(t); } else errs += k + ": " + e + "; ";
    }
    std::vector<uint16_t> drop;
    for (auto& kv : g_orig) if (std::find(keep.begin(), keep.end(), kv.first) == keep.end()) drop.push_back(kv.first);
    for (uint16_t t : drop) restore_type(t);
    return n;
}
void restore_all() { std::vector<uint16_t> ts; for (auto& kv : g_orig) ts.push_back(kv.first); for (auto t : ts) restore_type(t); }

// ------------------------------------------------------------------ json
std::string cfg_path() { return g_cfg.root + "\\transmog.json"; }
json looks_json(const std::map<std::string, Look>& m) { json j = json::object(); for (auto& [k, L] : m) j[k] = { {"mode", L.mode}, {"donor", L.donor} }; return j; }
std::map<std::string, Look> looks_from(const json& j) {
    std::map<std::string, Look> m; if (!j.is_object()) return m;
    for (auto& [k, v] : j.items()) if (v.is_object()) { Look L; L.mode = v.value("mode", std::string()); L.donor = v.value("donor", std::string());
        if (L.mode == "item" || L.mode == "hidden") m[k] = L; }
    return m;
}
void save_cfg() {
    json j = { {"version", 1}, {"applied", looks_json(g_saved)}, {"presets", g_presets}, {"barber", g_bOn.load()}, {"barber_autosave", g_bAuto}, {"icon_type", g_iconType}, {"live_refresh", g_liveOn.load()}, {"wrapper_swap", g_pwsOn.load()}, {"donor_colors", g_pwsDonorColors.load()} };
    std::ofstream(cfg_path()) << j.dump(1);
}
void load_cfg() {
    std::ifstream f(cfg_path()); if (!f) return;
    json j; try { f >> j; } catch (...) { return; }
    if (!j.is_object()) return;
    g_saved = looks_from(j.value("applied", json::object())); g_live = g_saved;
    g_presets = j.value("presets", json::object()); if (!g_presets.is_object()) g_presets = json::object();
    g_bOn = j.value("barber", false); g_bAuto = j.value("barber_autosave", true); g_iconType = j.value("icon_type", 2); g_liveOn = j.value("live_refresh", true); g_pwsOn = j.value("wrapper_swap", true); g_pwsDonorColors = j.value("donor_colors", true);
}

// ------------------------------------------------------------------ worn items + catalog
void refresh_worn() {
    std::vector<Worn> w;
    if (Equipment::Ready()) {
        const int n = Equipment::SlotCount();
        for (int i = 0; i < n && i < 64; ++i) {
            Equipment::SlotInfo s{}; if (!Equipment::GetSlot(i, &s) || !s.typeId || s.typeId == 0xFFFF) continue;
            const uintptr_t row = row_of(s.typeId); const uint16_t e = equip_type(row);
            if (slot_index(e) < 0) continue;
            Worn x; x.equip = e; x.type = s.typeId; x.tag = s.tag; x.name = s.itemName; x.key = row_key(row); x.icon = s.icon;
            if (x.icon.empty()) x.icon = item_icon(s.typeId);
            w.push_back(x);
        }
    }
    std::lock_guard<std::recursive_mutex> lk(g_m);
    if (!w.empty() || GetTickCount64() - g_wornAt > 5000) { g_worn = w; g_wornAt = GetTickCount64(); }
}
const Worn* worn_for(uint16_t equip) { for (auto& w : g_worn) if (w.equip == equip) return &w; return nullptr; }
int active_char_tm() { int ch = -1; __try { ch = trinity::game::Player::GetActiveCharacterIdx(); } __except (EXCEPTION_EXECUTE_HANDLER) { ch = -1; } return ch; }
void update_need_ids() {   // caller holds g_m (all callers do: list / page / apply)
    const ULONGLONG now = GetTickCount64(); if (now - g_needAt < 1500 && g_needAt) return; g_needAt = now;
    std::vector<uint16_t> P; bool first = true;
    for (auto& w : g_worn) {
        const uint16_t t = w.type; std::vector<uint16_t> ids;
        auto o = g_orig.find(t); if (o != g_orig.end()) ids = pf_ids(o->second.pf); else ids = row_ids(row_of(t));
        if (ids.empty()) continue;
        if (first) { P = ids; first = false; continue; }
        P.erase(std::remove_if(P.begin(), P.end(), [&](uint16_t x) { return std::find(ids.begin(), ids.end(), x) == ids.end(); }), P.end());
    }
    std::vector<uint16_t> need;
    if (g_idTotal > 0) for (uint16_t x : P) { auto f = g_idFreq.find(x); if (f == g_idFreq.end() || f->second * 2 < g_idTotal) need.push_back(x); }
    // 2026-11-27 (3840 live, analysis via transmog.list ids): Kliff's own model id pair is 0xE + 0x27 - every look that builds
    // on him lists both. Gear like the Frostcursed set also lists 0x200A (an NPC body), and ~130 looks list ONLY 0x200A:
    // they passed the old "any shared id" rule and fell back to the casual outfit on Kliff. While playing Kliff, keep only
    // his pair when the worn gear has it.
    {
        if (active_char_tm() == 0) {
            std::vector<uint16_t> k; for (uint16_t x : need) if (x == 0xE || x == 0x27) k.push_back(x);
            if (!k.empty()) need = k;
        }
    }
    if (need != g_needIds) { g_needIds = need; std::string s; for (auto x : need) { char b[12]; snprintf(b, sizeof b, " 0x%X", x); s += b; } log("[transmog] look filter: player model ids%s", s.empty() ? " (none - no filter)" : s.c_str()); }
}
void build_catalog() {
    if (g_catBusy.exchange(true)) return;
    std::thread([] {
        std::map<uint16_t, std::vector<Cand>> cat;
        const uint32_t n = row_count();
        for (uint32_t i = 0; i < n && i < 0xFFFF; ++i) {
            if (g_retired || g_features_off) break;
            if (is_dev((int)i)) continue;
            const uintptr_t r = row_of(i); const uint16_t e = equip_type(r);
            if (slot_index(e) < 0 || !has_worn_mesh(r)) continue;
            Cand c; c.type = (uint16_t)i; c.key = row_key(r); c.name = item_name((uint16_t)i); c.icon = item_icon((uint16_t)i); c.body = body_of(c.key, c.name, c.icon); c.ids = row_ids(r);
            if (c.name.empty()) continue;                 // no shipped text: dev / unused rows
            cat[e].push_back(std::move(c));
        }
        for (auto& kv : cat) std::sort(kv.second.begin(), kv.second.end(), [](const Cand& a, const Cand& b) { return a.name < b.name; });
        std::map<uint16_t, int> freq; int tot0 = 0;
        for (auto& kv : cat) for (auto& c : kv.second) { ++tot0; for (auto x : c.ids) ++freq[x]; }
        { std::lock_guard<std::recursive_mutex> lk(g_m); g_cat = std::move(cat); g_idFreq = std::move(freq); g_idTotal = tot0; g_needAt = 0; }
        g_catReady = true; g_catBusy = false;
        size_t tot = 0; { std::lock_guard<std::recursive_mutex> lk(g_m); for (auto& kv : g_cat) tot += kv.second.size(); }
        log("[transmog] look catalog: %zu looks", tot);
    }).detach();
}

// ------------------------------------------------------------------ barber: addresses + checks
bool sig_ok(uintptr_t a, const char* hex) {
    uint8_t b[16]{}; if (!safe_read(a, b, 16)) return false;
    char s[40]; for (int i = 0; i < 16; ++i) sprintf_s(s + 2 * i, 3, "%02x", b[i]);
    return _stricmp(s, hex) == 0;
}
// 2026-11-06: byte check on every build (3576 addresses come from build_gate.json rva). Two entries hold a rip-relative
// displacement in their first 16 bytes: compare only the stable part.
bool fn_sig_ok(uintptr_t a, const char* id, const char* sig) {
    std::string s(sig);
    if (!strcmp(id, "tm.part_ctor")) s = s.substr(0, 26);    // 48894c240866c701ffff488d05 | rel32
    if (!strcmp(id, "tm.swap_dtor")) s = s.substr(0, 2);     // e9 | rel32 (thunk into the protected section)
    std::vector<uint8_t> b(s.size() / 2); if (!safe_read(a, b.data(), b.size())) return false;
    for (size_t i = 0; i < b.size(); ++i) { unsigned v = 0; sscanf_s(s.c_str() + 2 * i, "%2x", &v); if (b[i] != (uint8_t)v) return false; }
    return true;
}
bool resolve_fns(std::string& err) {
    const uintptr_t base = game_base();
    for (int i = 0; i < F_COUNT; ++i) {
        const uintptr_t r = build_rva(kFns[i].id, { {3527, kFns[i].rva3527} });
        if (!r) { err = std::string("address not known on this game version: ") + kFns[i].id; return false; }
        if (!fn_sig_ok(base + r, kFns[i].id, kFns[i].sig)) { err = std::string("code differs at ") + kFns[i].id; return false; }
        g_fn[i] = base + r;
    }
    if (game_build() != 3527) { err = "barber tab is verified on 1.0.0.3527 only (data addresses)"; return false; }
    uintptr_t v = 0; g_vtSlot = base + kVtSlot3527;
    if (!read_as(g_vtSlot, v) || v != g_fn[F_EVENTCB]) { err = "barber vtable slot +0x440 is not the event callback"; return false; }
    return true;
}
uintptr_t gb(uintptr_t rva) { return game_base() + rva; }

using V1 = void(__fastcall*)(uintptr_t);
using V2 = void(__fastcall*)(uintptr_t, uintptr_t);
using V2i = void(__fastcall*)(uintptr_t, uint32_t);
using U2 = uintptr_t(__fastcall*)(uintptr_t, uintptr_t);
using Sel = void(__fastcall*)(uintptr_t, uint8_t, uint32_t);
using Prop = void(__fastcall*)(uintptr_t, uint8_t*, void*, uint8_t*);
using Clr = void(__fastcall*)(uintptr_t, uint8_t*);
using ImgMake = void(__fastcall*)(void*, const char*);
using BuilderFn = void(__fastcall*)(uintptr_t);
using ResolverFn = uintptr_t(__fastcall*)(uintptr_t, uint32_t, uintptr_t, uintptr_t);
using ListsizeFn = void(__fastcall*)(uintptr_t);
using EventFn = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uint8_t, uintptr_t, uint32_t, uint64_t, uint64_t, uint64_t);

uintptr_t rd(uintptr_t a) { uintptr_t v = 0; read_as(a, v); return v; }
// our part is the selected top-row part?
bool our_part_selected(uintptr_t self) {
    uintptr_t tabs = rd(self + 0x168), parts = rd(self + 0x388); uint32_t idx = 0xFFFFFFFF, n = 0; uint16_t title = 0;
    if (!tabs || !parts || !read_as(tabs + 0x148, idx) || !read_as(self + 0x390, n) || idx >= n) return false;
    return read_as(parts + 0x38ull * idx, title) && title == kTitlePart;
}

// ---- titles: fake LocalStringInfo rows (custom_item's provider trick)
const uint8_t kStub[] = { 0x48, 0x8B, 0x01, 0x48, 0x8B, 0x40, 0x10, 0xC3 };   // mov rax,[rcx]; mov rax,[rax+0x10]; ret
bool make_title(int i, const std::string& text) {
    if (!g_stub) {
        void* p = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); if (!p) return false;
        memcpy(p, kStub, sizeof kStub); DWORD o = 0; if (!VirtualProtect(p, 4096, PAGE_EXECUTE_READ, &o)) return false;
        FlushInstructionCache(GetCurrentProcess(), p, 4096); g_stub = (uintptr_t)p;
    }
    char* s = (char*)arena(text.size() + 1); if (!s) return false; memcpy(s, text.c_str(), text.size() + 1);
    if (g_fakeRow[i]) {                                   // already built: swap the text only
        uintptr_t prov = rd(g_fakeRow[i] + 0x10); uintptr_t* blk = (uintptr_t*)(rd(prov) - 8);
        _InterlockedExchange64((volatile long long*)&blk[3], (long long)(uintptr_t)s); g_titleText[i] = s; return true;
    }
    // template: a real, loaded LocalStringInfo row (the barber's own first part title) - read only, no call
    const uintptr_t mgr = rd(gb(kLocGlobal3527)); uint32_t cnt = 0; read_as(mgr + 8, cnt);
    uintptr_t rows = rd(mgr + 0x58), real = 0;
    for (uint32_t id : { 0x8C5u, 0x8C6u, 0x8C7u, 0x8D2u }) if (id < cnt && (real = rd(rows + 8ull * id))) break;
    if (!real) return false;
    const uintptr_t rprov = rd(real + 0x10), rvt = rd(rprov); if (!rprov || !rvt) return false;
    uintptr_t* blk = (uintptr_t*)arena(0x20); uint8_t* prov = (uint8_t*)arena(0x40); uint8_t* row = (uint8_t*)arena(0x80);
    if (!blk || !prov || !row || !safe_read(rprov, prov, 0x40) || !safe_read(real, row, 0x80)) return false;
    blk[0] = rd(rvt - 8); blk[1] = rd(rvt); blk[2] = g_stub; blk[3] = (uintptr_t)s;   // [COL][dtor][stub][text]
    *(uintptr_t*)prov = (uintptr_t)&blk[1];
    *(uintptr_t*)(row + 0x10) = (uintptr_t)prov;
    g_fakeRow[i] = (uintptr_t)row; g_titleText[i] = s;
    return true;
}
uintptr_t __fastcall hk_resolver(uintptr_t a1, uint32_t id, uintptr_t a3, uintptr_t a4) {
    if (id >= kTitlePart && id <= kTitleLast) { const uintptr_t r = g_fakeRow[id - kTitlePart]; if (r) { g_nTitle.fetch_add(1, std::memory_order_relaxed); return r; } }
    return ((ResolverFn)g_oResolver)(a1, id, a3, a4);
}

// ---- builder: append our part after the game's own parts
void append_part(uintptr_t self) {
    const uintptr_t vec = self + 0x388; uintptr_t parts = rd(vec); uint32_t n = 0, cap = 0;
    if (!parts || !read_as(vec + 8, n) || !read_as(vec + 12, cap) || !n || n > 32) return;
    for (uint32_t i = 0; i < n; ++i) { uint16_t t = 0; if (read_as(parts + 0x38ull * i, t) && t == kTitlePart) return; }   // already there
    alignas(16) uint8_t part[0x80]{}; alignas(16) uint8_t sub[0x60]{};
    const uintptr_t P = (uintptr_t)part, S0 = (uintptr_t)sub;
    ((V1)g_fn[F_PART_CTOR])(P);
    *(uint16_t*)part = kTitlePart;
    ((V2)g_fn[F_STR_ASSIGN])(P + 8, parts + 8);          // icon string: same as the game's first part (copy-assign)
    uint32_t cam = 0; read_as(parts + 0x30, cam); *(uint32_t*)(part + 0x30) = cam;   // camera: the first part's (full body)
    ((V1)g_fn[F_SUB_CTOR])(S0);
    *(uint16_t*)sub = kTitleSub; sub[2] = kSlotMarker; sub[0x18] = 0;          // kind 0 = icon list
    ((V2)g_fn[F_SUB_PUSH])(P + 0x10, S0);
    ((V1)g_fn[F_SUB_DTOR])(S0);
    if (cap <= n) { uint32_t nc = (cap * 3 + 1) >> 1; if (nc < 1) nc = 1; if (nc < n) nc = n; ((V2i)g_fn[F_GROW])(vec, nc); }
    parts = rd(vec); read_as(vec + 8, n);
    ((V2)g_fn[F_PART_COPY])(parts + 0x38ull * n, P);
    *(uint32_t*)(vec + 8) = n + 1;
    ((V1)g_fn[F_GRP_DTOR])(P + 0x20);
    ((V1)g_fn[F_SUBS_DTOR])(P + 0x10);
    ((V1)g_fn[F_STR_FREE])(P + 8);
    g_nAppend.fetch_add(1, std::memory_order_relaxed);
}
void __fastcall hk_builder(uintptr_t self) {
    ((BuilderFn)g_oBuilder)(self);
    g_nBuild.fetch_add(1, std::memory_order_relaxed);
    if (!g_bOn.load()) return;
    __try { append_part(self); } __except (EXCEPTION_EXECUTE_HANDLER) { g_bErr = "append failed (exception) - barber tab off"; g_bOn = false; }
}

// ---- our rows
void build_rows() {   // caller holds g_m
    g_rowIcon.clear(); g_rowAct.clear();
    if (g_level < 0) {
        for (int s = 0; s < kNumSlots; ++s) { const Worn* w = worn_for(kSlots[s].equip); g_rowIcon.push_back(w ? w->icon : ""); g_rowAct.push_back(100 + s); }
        return;
    }
    const uint16_t e = kSlots[g_level].equip; const Worn* w = worn_for(e);
    g_rowIcon.push_back(w ? w->icon : ""); g_rowAct.push_back(-2);
    if (w) { g_rowIcon.push_back(w->icon); g_rowAct.push_back(-3); g_rowIcon.push_back(""); g_rowAct.push_back(-4); }
    auto it = g_cat.find(e);
    if (it != g_cat.end()) for (size_t i = 0; i < it->second.size() && g_rowIcon.size() < (size_t)kMaxRows; ++i) {
        if (w && it->second[i].type == w->type) continue;
        g_rowIcon.push_back(it->second[i].icon); g_rowAct.push_back((int)i);
    }
}
void set_rows(uintptr_t self) {   // size the active icon list to our rows (same calls as the game's sizing code)
    const uintptr_t list = rd(self + 0x180); if (!list) return;
    uint32_t n = 0; { std::lock_guard<std::recursive_mutex> lk(g_m); build_rows(); n = (uint32_t)g_rowIcon.size(); }
    ((V1)g_fn[F_LIST_PREP])(list);
    uintptr_t q = 0; uint32_t c = 0;
    if (read_as(list + 0x160, q) && q && read_as(list + 0x170, c) && c != n) { *(uintptr_t*)(list + 0x160) = 0; *(uint32_t*)(list + 0x170) = 0; }
    const uintptr_t vt = rd(list);
    ((V2i)rd(vt + 0x5A8))(list, n);
    ((V1)rd(vt + 0x570))(list);
    ((V1)rd(vt + 0x568))(list);
    ((V1)g_fn[F_LIST_FIN])(list);
    ((V1)rd(vt + 0x20))(list);                            // show the list
    if (const uintptr_t ph = rd(self + 0x1A0)) ((V1)g_fn[F_HIDE])(ph);   // hide the "no options" placeholder
    g_nSize.fetch_add(1, std::memory_order_relaxed);
}
void __fastcall hk_listsize(uintptr_t self) {
    ((ListsizeFn)g_oListsize)(self);
    if (!g_bOn.load()) return;
    __try { if (our_part_selected(self)) set_rows(self); } __except (EXCEPTION_EXECUTE_HANDLER) { g_bErr = "list sizing failed (exception)"; }
}
void __fastcall hk_cursel(uintptr_t self) {   // "select the current option" reads the customize table by slot - not for ours
    bool mine = false;
    if (g_bOn.load()) { __try { mine = our_part_selected(self); } __except (EXCEPTION_EXECUTE_HANDLER) { mine = false; } }
    if (!mine) ((ListsizeFn)g_oCursel)(self);
}
void fill_row(uintptr_t self, uintptr_t row, uint32_t idx) {
    if (!row) return;
    std::string icon; { std::lock_guard<std::recursive_mutex> lk(g_m); if (idx >= g_rowIcon.size()) return; icon = g_rowIcon[idx]; }
    const uintptr_t elem = ((U2)g_fn[F_CHILD])(row, gb(kChildName3527));       // "cpp-dye-color-icon"
    if (!elem) return;
    const uintptr_t tgt = rd(elem + 0x20); if (!tgt) return;
    uint8_t prop = 0x26, zero = 0;
    if (icon.empty()) { ((Clr)g_fn[F_PROP_CLEAR])(tgt, &prop); g_nFill.fetch_add(1, std::memory_order_relaxed); return; }
    alignas(16) uint8_t obj[0x40]{};
    *(uintptr_t*)obj = gb(kImgStatic3527); obj[8] = 6; obj[8] = (uint8_t)g_iconType;
    ((ImgMake)g_fn[F_IMG_MAKE])(obj, icon.c_str());
    ((V1)g_fn[F_IMG_P1])((uintptr_t)obj);
    ((V1)g_fn[F_IMG_P2])((uintptr_t)obj);
    ((Prop)g_fn[F_PROP_SET])(tgt, &prop, obj, &zero);
    ((V1)g_fn[F_STR_FREE])((uintptr_t)obj);
    g_nFill.fetch_add(1, std::memory_order_relaxed);
}
void preview_slot(int s, const char* mode, const std::string& donor, std::string& msg);
void pick_row(uintptr_t self, uintptr_t list, uint32_t idx) {
    int act = -999;
    { std::lock_guard<std::recursive_mutex> lk(g_m); if (idx < g_rowAct.size()) act = g_rowAct[idx]; }
    if (act == -999) return;
    std::string msg;
    if (act >= 100) { { std::lock_guard<std::recursive_mutex> lk(g_m); g_level = act - 100; } set_rows(self); toast(std::string("Transmog: ") + kSlots[act - 100].name); return; }
    if (act == -2) { { std::lock_guard<std::recursive_mutex> lk(g_m); g_level = -1; } set_rows(self); return; }
    int lv; { std::lock_guard<std::recursive_mutex> lk(g_m); lv = g_level; }
    if (lv < 0) return;
    if (act == -3) preview_slot(lv, "original", "", msg);
    else if (act == -4) preview_slot(lv, "hidden", "", msg);
    else { std::string key; { std::lock_guard<std::recursive_mutex> lk(g_m); auto it = g_cat.find(kSlots[lv].equip); if (it != g_cat.end() && act < (int)it->second.size()) key = it->second[act].key; }
           if (!key.empty()) preview_slot(lv, "item", key, msg); }
    ((Sel)g_fn[F_LIST_SEL])(list, 1, idx);                // highlight the picked tile (game's own call)
    g_nPick.fetch_add(1, std::memory_order_relaxed);
    if (!msg.empty()) toast(msg);
}
uint64_t __fastcall hk_event(uintptr_t self, uintptr_t list, uint8_t ev, uintptr_t row, uint32_t idx, uint64_t a6, uint64_t a7, uint64_t a8) {
    if (g_bOn.load() && (ev == 0 || ev == 4)) {
        bool mine = false;
        __try { mine = list && list == rd(self + 0x180) && our_part_selected(self); } __except (EXCEPTION_EXECUTE_HANDLER) { mine = false; }
        if (mine) {
            __try { if (ev == 0) fill_row(self, row, idx); else pick_row(self, list, idx); }
            __except (EXCEPTION_EXECUTE_HANDLER) { g_bErr = "row fill / pick failed (exception)"; }
            return 0;
        }
    }
    return ((EventFn)g_vtOrig)(self, list, ev, row, idx, a6, a7, a8);
}

bool barber_install(std::string& err) {   // caller holds g_m
    if (g_bInstalled) return true;
    if (lt_loaded()) { err = "CrimsonDesertLiveTransmog is loaded - our barber tab refuses to install next to it"; return false; }
    if (!resolve_fns(err)) return false;
    for (int i = 0; i < 2; ++i) { const char* t = i == 0 ? "Transmog" : "Transmog - pick a slot"; if (!make_title(i, t)) { err = "title rows not ready (game text table)"; return false; } }
    struct H { int f; void* det; void** orig; } hs[] = { { F_BUILDER, (void*)&hk_builder, &g_oBuilder }, { F_RESOLVER, (void*)&hk_resolver, &g_oResolver },
        { F_LISTSIZE, (void*)&hk_listsize, &g_oListsize }, { F_CURSEL, (void*)&hk_cursel, &g_oCursel } };
    for (auto& h : hs) {
        if (!*h.orig && MH_CreateHook((void*)g_fn[h.f], h.det, h.orig) != MH_OK) { err = std::string("MinHook create failed: ") + kFns[h.f].id; return false; }
    }
    for (auto& h : hs) if (MH_EnableHook((void*)g_fn[h.f]) != MH_OK) { for (auto& k : hs) MH_DisableHook((void*)g_fn[k.f]); err = "MinHook enable failed"; return false; }
    g_vtOrig = g_fn[F_EVENTCB];
    if (!aw64(g_vtSlot, g_vtOrig, (uintptr_t)&hk_event)) { for (auto& k : hs) MH_DisableHook((void*)g_fn[k.f]); err = "vtable slot swap failed"; return false; }
    g_bInstalled = true; g_bErr.clear();
    log("[transmog] barber tab installed (builder/resolver/listsize +cursel hooks + vtable slot %s)", hexstr(g_vtSlot).c_str());
    return true;
}
void barber_uninstall() {   // caller holds g_m
    if (!g_bInstalled) return;
    if (g_vtSlot && g_vtOrig) aw64(g_vtSlot, (uintptr_t)&hk_event, g_vtOrig);
    for (int f : { F_BUILDER, F_RESOLVER, F_LISTSIZE, F_CURSEL }) if (g_fn[f]) MH_DisableHook((void*)g_fn[f]);   // disable-only
    g_bInstalled = false;
    log("[transmog] barber tab removed (hooks off, vtable slot restored)");
}

// ------------------------------------------------------------------ preview / apply
void preview_slot(int s, const char* mode, const std::string& donor, std::string& msg) {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    const Worn* w = worn_for(kSlots[s].equip);
    g_lastOk = false;
    if (!w || w->key.empty()) { msg = std::string("Transmog: nothing worn in ") + kSlots[s].name; return; }
    const uint16_t wt = type_of_key(w->key);
    g_hiddenDone.erase(wt);
    std::map<std::string, Look> want = g_live;
    if (!strcmp(mode, "original")) want.erase(w->key); else want[w->key] = Look{ mode, donor };
    std::string errs; sync_rows(want, errs);
    if (!errs.empty()) { msg = "Transmog: " + errs; g_err = errs; return; }
    g_live = want;
    if (g_bAuto) { g_saved = g_live; save_cfg(); }
    std::string what = !strcmp(mode, "item") ? item_name(type_of_key(donor)) : mode;
    vis_update(); pws_update();
    const bool hidden = !strcmp(mode, "hidden") && g_hiddenOk;   // legacy emptied-model path only
    const bool live = live_ready() && w->tag != 0xFFFF;
    if (live) queue_refresh(w->tag, hidden ? wt : (uint16_t)0xFFFF);
    g_lastOk = true;
    msg = std::string("Transmog ") + kSlots[s].name + ": " + what + (live ? " - updating now" : " - re-equip the piece to see it");
}

void refresh_all_worn() {   // after load / revert / clear all / startup: rebuild every worn slot (hidden looks: swap -> rebuild -> restore)
    if (!live_ready()) return;
    for (auto& w : g_worn) {
        if (w.tag == 0xFFFF) continue;
        const uint16_t t = type_of_key(w.key);
        auto it = g_live.find(w.key);
        const bool hid = it != g_live.end() && it->second.mode == "hidden" && g_hiddenOk;   // legacy path only
        if (hid && g_hiddenDone.count(t)) { g_hiddenDone.erase(t); std::string e; apply_type(t, it->second, e); }
        queue_refresh(w.tag, hid ? t : (uint16_t)0xFFFF);
    }
}
json worn_json() {
    json a = json::array();
    for (auto& w : g_worn) {
        json j = { {"slot", slot_name(w.equip)}, {"equip_type", w.equip}, {"type", w.type}, {"tag", w.tag}, {"key", w.key}, {"name", w.name}, {"icon", w.icon} };
        auto it = g_live.find(w.key); if (it != g_live.end()) j["look"] = { {"mode", it->second.mode}, {"donor", it->second.donor}, {"donor_name", it->second.mode == "item" ? item_name(type_of_key(it->second.donor)) : ""} };
        auto is = g_saved.find(w.key); j["saved"] = is != g_saved.end();
        a.push_back(j);
    }
    return a;
}
int slot_arg(const json& a) {
    if (a.contains("slot") && a["slot"].is_string()) { std::string s = a["slot"]; for (int i = 0; i < kNumSlots; ++i) if (!_stricmp(s.c_str(), kSlots[i].name)) return i; }
    if (a.contains("slot") && a["slot"].is_number()) { int v = a["slot"]; if (v >= 0 && v < kNumSlots) return v; }
    if (a.contains("equip_type")) return slot_index((uint16_t)a["equip_type"].get<int>());
    return -1;
}

}  // namespace

// ------------------------------------------------------------------ public
json transmog_call_impl(const std::string& fn, const json& a);
json transmog_call(const std::string& fn, const json& a) {
    const bool changes = fn != "transmog.status" && fn != "transmog.list" && fn != "transmog.slots";
    if (changes && !g_retired && !g_features_off) g_tmOff = false;   // re-arm after a panic
    json r = transmog_call_impl(fn, a);
    if (fn != "transmog.status" && fn != "transmog.list" && fn != "transmog.slots") { std::lock_guard<std::recursive_mutex> lk(g_m); vis_update(); pws_update(); }
    return r;
}
json transmog_page_call(const json& a);
uintptr_t transmog_player_client_comp() { std::lock_guard<std::recursive_mutex> lk(g_m); return player_comp(); }   // flight_pose.cpp
json transmog_call_impl(const std::string& fn, const json& a) {
    if (fn == "transmog.page") return transmog_page_call(a);
    if (fn == "transmog.slots" || fn == "transmog.status") refresh_worn();
    std::lock_guard<std::recursive_mutex> lk(g_m);
    if (fn == "transmog.status") {
        return ok({ {"itemdef_verified", itemdef_verified()}, {"live_transmog_loaded", lt_loaded()}, {"worn", worn_json()},
                    {"live", looks_json(g_live)}, {"saved", looks_json(g_saved)}, {"changed_rows", (int)g_orig.size()},
                    {"catalog_ready", g_catReady.load()}, {"last_error", g_err},
                    {"barber", { {"wanted", g_bOn.load()}, {"installed", g_bInstalled}, {"error", g_bErr}, {"autosave", g_bAuto}, {"icon_type", g_iconType},
                                 {"level", g_level}, {"rows", (int)g_rowIcon.size()}, {"builds", g_nBuild.load()}, {"appended", g_nAppend.load()},
                                 {"sized", g_nSize.load()}, {"filled", g_nFill.load()}, {"picks", g_nPick.load()}, {"titles", g_nTitle.load()} } },
                    {"live_refresh", { {"on", g_liveOn.load()}, {"ready", live_ready()}, {"error", g_liveErr}, {"rebuilt", g_nRefresh.load()},
                                       {"failed", g_nRefreshFail.load()}, {"last", g_lastRefresh}, {"pending", g_qPending.load()}, {"hidden_built", (int)g_hiddenDone.size()}, {"auto_off", g_liveAuto.load()} } },
                    {"wrapper_swap", { {"on", g_pwsOn.load()}, {"ready", g_pwsState > 0}, {"error", g_pwsErr}, {"hooked", g_pwsHooked}, {"comp", hexstr(g_pwsComp.load())},
                                       {"swapped", g_nSwapped.load()}, {"builds", g_nPdbCalls.load()}, {"builds_in_unpop", g_nPdbUnpop.load()}, {"applies", g_nApply.load()}, {"apply_removed_extra", g_nApplyAdded.load()}, {"last_problem", g_pwsLast} } },
                    {"hidden_parts", { {"state", g_visState}, {"error", g_visErr}, {"hooked", g_visHooked}, {"ids", g_hideN.load()},
                                       {"vis_ctl", hexstr(g_hideVc.load())}, {"hits", g_nHideHits.load()}, {"names_ready", g_partIdsReady} } },
                    {"note", live_ready() ? "Looks change at once (live slot rebuild). Rows are shared: NPCs wearing the same item type show it too."
                                          : "Looks show after a re-equip (unequip + equip). Rows are shared: NPCs wearing the same item type show it too."} });
    }
    if (fn == "transmog.slots") return ok(worn_json());
    if (fn == "transmog.refresh_catalog") { g_catReady = false; build_catalog(); return ok({}, "building"); }
    if (fn == "transmog.list") {        // {slot|equip_type, q, max}
        const int s = slot_arg(a); if (s < 0) return fail("BAD_ARGS", "slot: Helm|Chest|Cloak|Gloves|Boots (or 0-4)");
        if (!g_catReady) { build_catalog(); return fail("NOT_READY", "look catalog is being built - try again in a few seconds"); }
        std::string q = a.value("q", std::string()); for (auto& c : q) c = (char)tolower((unsigned char)c);
        const size_t mx = (size_t)a.value("max", 200);
        json out = json::array(); auto it = g_cat.find(kSlots[s].equip);
        if (it != g_cat.end()) for (auto& c : it->second) {
            if (out.size() >= mx) break;
            if (!body_fits(c, a.value("all_bodies", false))) continue;
            if (!q.empty()) { std::string t = c.name + " " + c.key; for (auto& ch : t) ch = (char)tolower((unsigned char)ch); if (t.find(q) == std::string::npos) continue; }
            json jo = { {"type", c.type}, {"key", c.key}, {"name", c.name}, {"icon", c.icon}, {"body", std::string(1, c.body)} };
            if (a.value("ids", false)) { json ii = json::array(); for (auto x : c.ids) ii.push_back(x); jo["ids"] = ii; }
            out.push_back(jo);
        }
        return ok({ {"slot", kSlots[s].name}, {"count", it == g_cat.end() ? 0 : (int)it->second.size()}, {"looks", out} });
    }
    if (fn == "transmog.preview") {     // {slot, item (key or type) | hidden:true | original:true}
        const int s = slot_arg(a); if (s < 0) return fail("BAD_ARGS", "slot: Helm|Chest|Cloak|Gloves|Boots");
        std::string mode = "item", donor;
        if (a.value("hidden", false) || a.value("mode", std::string()) == "hidden") mode = "hidden";
        else if (a.value("original", false) || a.value("mode", std::string()) == "original") mode = "original";
        else if (a.contains("item")) { if (a["item"].is_string()) donor = a["item"]; else donor = row_key(row_of((uint16_t)a["item"].get<int>())); if (type_of_key(donor) == 0xFFFF) return fail("NOT_FOUND", "item not found"); }
        else return fail("BAD_ARGS", "give item, hidden:true or original:true");
        std::string msg; const bool autoSave = g_bAuto; g_bAuto = a.value("save", false);
        preview_slot(s, mode.c_str(), donor, msg); g_bAuto = autoSave;
        if (!g_lastOk) return fail("FAILED", msg);
        return ok({ {"slots", worn_json()}, {"live", looks_json(g_live)} }, msg);
    }
    if (fn == "transmog.wrapper_swap") {   // {on} | {} -> state; {names:true} -> wanted model names per slot tag
        if (a.contains("on")) { g_pwsOn = a.value("on", true); if (!g_pwsOn) pws_off(); else { pws_update(); } save_cfg(); }
        if (a.contains("donor_colors")) { g_pwsDonorColors = a.value("donor_colors", true); save_cfg(); std::lock_guard<std::recursive_mutex> lk(g_m); refresh_all_worn(); }
        json tags = json::object();
        AcquireSRWLockShared(&g_pl);
        for (int i = 0; i < kMaxTags; ++i) if (g_want[i].n || g_onBody[i].n || g_origW[i].n) {
            json wn = json::array(), dn = json::array(), on = json::array();
            for (int k = 0; k < g_want[i].n; ++k) wn.push_back(wrapper_name(g_want[i].w[k]));
            for (int k = 0; k < g_onBody[i].n; ++k) dn.push_back(wrapper_name(g_onBody[i].w[k]));
            for (int k = 0; k < g_origW[i].n; ++k) on.push_back(wrapper_name(g_origW[i].w[k]));
            tags[std::to_string(i)] = { {"want", wn}, {"on_body", dn}, {"original", on} };
        }
        ReleaseSRWLockShared(&g_pl);
        return ok({ {"on", g_pwsOn.load()}, {"ready", g_pwsState > 0}, {"error", g_pwsErr}, {"hooked", g_pwsHooked}, {"tags", tags},
                    {"swapped", g_nSwapped.load()}, {"builds", g_nPdbCalls.load()}, {"builds_in_unpop", g_nPdbUnpop.load()}, {"applies", g_nApply.load()}, {"apply_removed_extra", g_nApplyAdded.load()}, {"last_problem", g_pwsLast},
                    {"donor_colors", g_pwsDonorColors.load()}, {"builds_without_worn_dye", g_nNoDye.load()} },
                  g_pwsOn ? "wrapper swap on (any look, rows untouched)" : "wrapper swap off (row swap)");
    }
    if (fn == "transmog.live_refresh") {   // {on}
        if (a.contains("on")) { g_liveOn = a.value("on", true); if (g_liveOn) { g_liveAuto = false; if (g_liveState < 0) g_liveState = 0; } save_cfg(); }
        return ok({ {"on", g_liveOn.load()}, {"ready", live_ready()}, {"error", g_liveErr} }, g_liveOn ? "live slot rebuild on" : "live slot rebuild off (looks show after a re-equip)");
    }
    if (fn == "transmog.refresh") {        // {slot} or {all:true}: rebuild worn slot(s) now (game thread, next frame)
        if (!live_ready()) return fail("REFUSED", "live slot rebuild is off or not available: " + g_liveErr);
        if (a.value("all", false)) { refresh_all_worn(); return ok({}, "all worn slots queued"); }
        const int s = slot_arg(a); if (s < 0) return fail("BAD_ARGS", "slot or all:true");
        const Worn* w = worn_for(kSlots[s].equip); if (!w || w->tag == 0xFFFF) return fail("NOT_FOUND", "nothing worn there");
        const uint16_t t = type_of_key(w->key); auto it = g_live.find(w->key);
        const bool hid = it != g_live.end() && it->second.mode == "hidden" && g_hiddenOk;   // legacy path only
        if (hid && g_hiddenDone.count(t)) { g_hiddenDone.erase(t); std::string e; if (!apply_type(t, it->second, e)) return fail("FAILED", e); }
        queue_refresh(w->tag, hid ? t : (uint16_t)0xFFFF);
        return ok({ {"tag", w->tag} }, "queued - rebuilds on the next game frame");
    }
    if (fn == "transmog.apply") { g_saved = g_live; save_cfg(); return ok(looks_json(g_saved), "saved"); }
    if (fn == "transmog.hidden_unsafe") { std::lock_guard<std::recursive_mutex> lk(g_m); g_hiddenOk = a.value("on", false); return ok(json{ {"hidden_unsafe", g_hiddenOk} }, g_hiddenOk ? "emptied-model Hidden ON - the game refuses to equip a hidden item until transmog.clear" : "Hidden off (safe)"); }
        if (fn == "transmog.revert") { std::string e; sync_rows(g_saved, e); g_live = g_saved; refresh_all_worn(); return e.empty() ? ok(looks_json(g_live), "back to the saved looks") : fail("PARTIAL", e); }
    if (fn == "transmog.clear") {       // {slot} or {all:true} - back to the item's own look, saved
        if (a.value("all", false)) { restore_all(); g_live.clear(); g_saved.clear(); save_cfg(); g_hiddenDone.clear(); refresh_all_worn(); return ok({}, "all slots back to their own look"); }
        const int s = slot_arg(a); if (s < 0) return fail("BAD_ARGS", "slot or all:true");
        std::string msg; const bool autoSave = g_bAuto; g_bAuto = true; preview_slot(s, "original", "", msg); g_bAuto = autoSave;
        return ok(worn_json(), msg);
    }
    if (fn == "transmog.save") { const std::string n = a.value("name", std::string()); if (n.empty()) return fail("BAD_ARGS", "name");
        g_presets[n] = looks_json(g_live); save_cfg(); return ok({ {"presets", g_presets} }, "preset saved"); }
    if (fn == "transmog.load") { const std::string n = a.value("name", std::string()); if (!g_presets.contains(n)) return fail("NOT_FOUND", "no such preset");
        auto want = looks_from(g_presets[n]); std::string e; sync_rows(want, e); g_live = want; g_saved = want; save_cfg(); refresh_all_worn();
        return e.empty() ? ok(looks_json(g_live), "preset loaded - re-equip to see it") : fail("PARTIAL", e); }
    if (fn == "transmog.presets") return ok(g_presets);
    if (fn == "transmog.delete_preset") { const std::string n = a.value("name", std::string()); if (!g_presets.contains(n)) return fail("NOT_FOUND", "no such outfit");
        g_presets.erase(n); save_cfg(); return ok({ {"presets", g_presets} }, "outfit deleted"); }
    if (fn == "transmog.barber") {      // {on, autosave, icon_type 1|2}
        if (a.contains("autosave")) g_bAuto = a.value("autosave", true);
        if (a.contains("icon_type")) g_iconType = (int)a.value("icon_type", 2);
        if (a.contains("on")) {
            const bool on = a.value("on", false);
            if (on) { if (!g_catReady) build_catalog(); std::string e; if (!barber_install(e)) { g_bErr = e; g_bOn = false; save_cfg(); return fail("REFUSED", e); } g_bOn = true; }
            else { g_bOn = false; barber_uninstall(); }
        }
        save_cfg();
        return ok({ {"on", g_bOn.load()}, {"installed", g_bInstalled}, {"autosave", g_bAuto}, {"icon_type", g_iconType}, {"error", g_bErr} },
                  g_bOn ? "barber tab on - open a barber (or re-open it) to see the Transmog part" : "barber tab off");
    }
    if (fn == "barber.tabs") {          // dump the live barber part list (read only)
        uintptr_t self = 0; {
            const uintptr_t root = rd(gb(0x71BDF48)), sub = root ? rd(root + 0xB0) : 0, lst = sub ? sub + 0xAC0 + 0x40 : 0;
            uintptr_t ents = lst ? rd(lst) : 0; uint32_t n = 0; if (lst) read_as(lst + 8, n);
            if (game_build() == 3527) for (uint32_t i = 0; ents && i < n && i < 64; ++i) if (rd(ents + 0x20ull * i + 8) == gb(0x1149630)) { self = rd(ents + 0x20ull * i); break; }
        }
        if (!self) return fail("NOT_FOUND", "no barber open (or not 1.0.0.3527)");
        json parts = json::array(); const uintptr_t P = rd(self + 0x388); uint32_t n = 0; read_as(self + 0x390, n);
        for (uint32_t i = 0; P && i < n && i < 32; ++i) {
            const uintptr_t p = P + 0x38ull * i; uint16_t t = 0; uint32_t ns = 0, ng = 0, cam = 0; read_as(p, t); read_as(p + 0x18, ns); read_as(p + 0x28, ng); read_as(p + 0x30, cam);
            char icon[96] = ""; if (uintptr_t so = rd(p + 8)) if (uintptr_t cs = rd(so)) safe_read(cs, icon, 95);
            json subs = json::array(); const uintptr_t S = rd(p + 0x10);
            for (uint32_t k = 0; S && k < ns && k < 16; ++k) { uint16_t st = 0; uint8_t sl = 0, kind = 0; uint32_t pc = 0; read_as(S + 0x20ull * k, st); read_as(S + 0x20ull * k + 2, sl); read_as(S + 0x20ull * k + 0x18, kind); read_as(S + 0x20ull * k + 0x10, pc);
                subs.push_back({ {"title", st}, {"slot", sl}, {"kind", kind}, {"options", pc} }); }
            parts.push_back({ {"index", i}, {"title", t}, {"icon", icon}, {"camera", hexstr(cam)}, {"groups", ng}, {"subs", subs} });
        }
        uint32_t sel = 0; read_as(rd(self + 0x168) + 0x148, sel);
        return ok({ {"barber", hexstr(self)}, {"selected_part", sel}, {"ours_selected", our_part_selected(self)}, {"parts", parts} });
    }
    return fail("NOT_FOUND", "unknown transmog call");
}

void transmog_page_hotkey();
// 11-06: the cloak's parts dock onto the chest (and some hoods onto the helm): rebuilding the chest or helm drops the cloak
// visually until it is rebuilt too. After any successful chest / helm rebuild (main or follow-up), rebuild the worn cloak.
constexpr uint16_t kTagHelm = 3, kTagChest = 4, kTagCloak = 16;
void rebuild_dependents(uintptr_t comp, uint16_t tag, std::vector<uint16_t>& done) {   // game thread
    if (tag != kTagChest && tag != kTagHelm) return;
    if (std::find(done.begin(), done.end(), kTagCloak) != done.end()) return;
    uint16_t ty = 0xFFFF;
    if (!comp || !comp_has_tag(comp, kTagCloak, &ty)) return;
    const int rc = rebuild_slot(comp, kTagCloak, ty);
    done.push_back(kTagCloak);
    if (rc == -1) { g_liveAuto = true; log("[transmog] cloak re-dock after tag %u: EXCEPTION - live rebuild switched off", tag); }
    else if (rc != 1) log("[transmog] cloak re-dock after tag %u: rc %d", tag, rc);
}
void transmog_game_tick() {   // game thread (nexus_tick inside hkMoveUpdate): live slot rebuilds
    if (!g_retired && !g_features_off) transmog_page_hotkey();
    if (g_retired || g_features_off || tx_active()) return;                           // never during a save commit
    const ULONGLONG now = GetTickCount64();
    std::vector<uint16_t> fol;
    {   std::lock_guard<std::mutex> lk(g_qm);
        for (auto it = g_follow.begin(); it != g_follow.end();) { if (now >= it->due) { if (std::find(fol.begin(), fol.end(), it->tag) == fol.end()) fol.push_back(it->tag); it = g_follow.erase(it); } else ++it; }
    }
    if (!fol.empty() && live_ready()) {                             // quiet follow-ups (log only a failure)
        const uintptr_t c = player_comp();
        std::vector<uint16_t> doneF; bool needCloakF = false;
        for (uint16_t tag : fol) { uint16_t ty = 0xFFFF; int rc = -2;
            if (c && comp_has_tag(c, tag, &ty)) rc = rebuild_slot(c, tag, ty);
            if (rc == -1) { g_liveAuto = true; log("[transmog] follow-up refresh tag %u: EXCEPTION - live rebuild switched off", tag); break; }
            doneF.push_back(tag);
            if (rc == 1 && (tag == kTagChest || tag == kTagHelm)) needCloakF = true; }
        if (needCloakF) rebuild_dependents(c, kTagChest, doneF);   // once, after the chest / helm
    }
    if (!g_qPending.load(std::memory_order_acquire)) return;
    std::vector<RefreshReq> q; { std::lock_guard<std::mutex> lk(g_qm); q.swap(g_q); g_qPending = false; }
    const bool ready = live_ready();
    const uintptr_t comp = ready ? player_comp() : 0;
    std::stable_sort(q.begin(), q.end(), [](const RefreshReq& x, const RefreshReq& y) { return (x.tag == kTagCloak) < (y.tag == kTagCloak); });   // cloak last
    std::vector<uint16_t> doneQ; for (auto& r : q) doneQ.push_back(r.tag);   // a cloak in this batch is rebuilt by itself (last)
    bool needCloakQ = false;
    for (auto& r : q) {
        int rc = -2;
        uint16_t ty = 0xFFFF;
        if (ready && comp && comp_has_tag(comp, r.tag, &ty)) rc = rebuild_slot(comp, r.tag, ty);
        if (rc == 1) ++g_nRefresh; else ++g_nRefreshFail;
        const char* what = rc == 1 ? "rebuilt" : rc == -3 ? "row write failed" : rc == -1 ? "EXCEPTION - live rebuild switched off" : (!comp ? (g_cliWhy.empty() ? "no client equip component" : g_cliWhy.c_str()) : "slot not worn");
        char b[160]; sprintf_s(b, "tag %u: %s", r.tag, what); g_lastRefresh = b;
        log("[transmog] live refresh %s (comp %s)", b, hexstr(comp).c_str());
        if (rc == -1) g_liveAuto = true;
        if (rc == 1 && r.restoreType == 0xFFFF) { std::lock_guard<std::mutex> lk(g_qm); g_follow.push_back({ r.tag, now + 700 }); g_follow.push_back({ r.tag, now + 2000 }); }
        if (rc == 1 && (r.tag == kTagChest || r.tag == kTagHelm)) needCloakQ = true;
        if (r.restoreType != 0xFFFF) { std::lock_guard<std::recursive_mutex> lk(g_m); restore_type(r.restoreType); if (rc == 1) g_hiddenDone.insert(r.restoreType); else forget_hidden(r.restoreType); }
    }
    if (needCloakQ && comp) rebuild_dependents(comp, kTagChest, doneQ);   // once, after the chest / helm (skipped if the cloak was in the batch)
}

void transmog_init() {
    // 1.0.11: Appearance page is public (was hidden 1.0.1 - 1.0.10). The old game-style F9 page stays dev-only.
    if (g_started.exchange(true)) return;
    { std::lock_guard<std::recursive_mutex> lk(g_m); load_cfg(); }
    std::thread([] {
        bool applied = false;
        for (int i = 0; ; ++i) {
            Sleep(1000);
            if (g_retired || g_features_off) return;   // hot reload sets only g_features_off - this copy's worker must stop too
            if (row_count() < 1000) continue;
            if (!applied && !tx_active() && itemdef_verified()) {
                std::lock_guard<std::recursive_mutex> lk(g_m);
                if (!g_saved.empty()) { std::string e; const int n = sync_rows(g_saved, e); g_live = g_saved; if (!e.empty()) g_err = e;
                    log("[transmog] applied %d saved look(s)%s%s", n, e.empty() ? "" : " - ", e.c_str()); }
                applied = true;
                if (!g_saved.empty()) { refresh_worn(); pws_update(); refresh_all_worn(); }
            }
            if (!g_catReady && !g_catBusy && i > 20) build_catalog();
            if (i % 2 == 0) { refresh_worn(); std::lock_guard<std::recursive_mutex> lk(g_m); vis_update(); pws_update(); }
            if (g_qPending.load() && GetTickCount64() - g_qAt.load() > 8000) drop_queue("no game frame picked it up in 8 s (menu / loading?) - try again");
            if (g_bOn && !g_bInstalled && i > 20) {
                std::lock_guard<std::recursive_mutex> lk(g_m); std::string e;
                if (!barber_install(e)) { g_bErr = e; g_bOn = false; log("[transmog] barber tab not installed: %s", e.c_str()); }
            }
        }
    }).detach();
}
void transmog_page_off();
void transmog_all_off() {   // reload / panic / retire: vanilla rows + barber hooks off (transmog.json kept)
    g_tmOff = true;          // first: no thread may re-enable a hook after this (re-armed by the next transmog.* change)
    transmog_page_off();
    { std::lock_guard<std::mutex> lq(g_qm); g_q.clear(); g_qPending = false; }
    std::lock_guard<std::recursive_mutex> lk(g_m);
    g_hiddenDone.clear();
    vis_off();
    pws_off();
    barber_uninstall();
    restore_all();
}

// ------------------------------------------------------------------ TRANSMOG PAGE (2026-11-04, RipXic: "open it with the trainer", no NPC)
// Our own full-height page on the LEFT of the screen in the game's look (dark gradient, thin gold accents, the game's item
// icons from its own paks via trinity::ui::DrawItemIcon), the character stays visible on the right. Opened from the trainer
// (Items > TRANSMOG "Open Transmog page"), the hotkey (transmog.json "page_key", default F9) or ENGINE.CALL transmog.page.
// Hover a tile = live preview (debounced, not saved); click = keep (saved); Revert = back to how it was when the page opened.
// Optional preview camera (transmog.json "page_camera", default OFF, EXPERIMENTAL, untested): the dye house's own camera
// switch - script = [A6F400(scene)+0x340], enter = script->vf[0x38](0x17, &{hash("dyeingcamera"),...}), leave =
// script->vf[0x48](0x17, 0, 0) (the dye page's own close path 0x1128120). Game thread only (transmog_game_tick), SEH-guarded,
// first 16 code bytes of both game functions checked on 3527, anchors tm.cam_comp / tm.name_hash for the self-heal.
extern std::atomic<uintptr_t> g_justClient[3];      // engine.cpp: each character's client just-window manager (player.cpp keeps it fresh)
namespace {
std::atomic<bool> g_pgOpen{false};
bool g_pgConfirm = false;                           // 11-08: "discard unapplied changes?" box is up
std::atomic<int> g_pgReq{0};                        // 1 open / 2 close / 3 soft close = ask first when there are unapplied picks (hotkey)
bool g_pgTrainerWas = false;                        // trainer window was open when the page opened
int g_pgSlot = 1; char g_pgQ[64] = ""; int g_pgCat = 0; char g_pgPreset[48] = "";
std::map<std::string, Look> g_pgEntry;              // looks when the page opened (Revert)
std::map<int, Look> g_pgKept;                       // slot -> the look the player kept (Original = mode "")
std::string g_pgHoverKey; int g_pgHoverSlot = -1; ULONGLONG g_pgHoverAt = 0, g_pgLeftAt = 0;
std::string g_pgShown; int g_pgShownSlot = -1;      // what hover preview currently shows ("" = kept look)
std::string g_pgMsg;
bool g_pgCompare = false;                           // Compare: character shows the original looks while on
int g_pgKey = VK_F9; bool g_pgCamWanted = false; bool g_pgAllBodies = false;
// preview pane v2 (11-08): the game's third-person camera framed on Kliff while the page is open, see pv_tick
bool g_pvAuto = true;                         // transmog.json "page_preview": frame + orbit the camera while the page is open
std::atomic<float> g_pvYawStep{0.f};          // radians to add (rotate buttons, Q/E, pad right stick X)
std::atomic<float> g_pvZoomStep{0.f};         // zoom units to add (wheel in the pane, +/- buttons, right stick Y, RT)
std::atomic<int> g_pvReq{0};                  // 1 open (save + frame + face), 2 restore saved, 3 reset view (face + preset), 4 preset only
std::atomic<int> g_pvFrame{0};                // framing preset index (kPvPresets)
std::atomic<float> g_pvYawSet{NAN};           // ENGINE.CALL transmog.page {yaw}: absolute yaw (radians) to write once
std::atomic<float> g_pvZoomSet{NAN};          // ENGINE.CALL transmog.page {zoom}: absolute zoom 0..8 to write once
std::atomic<bool> g_pvSaved{false};
std::atomic<int> g_pvSnapGen{0};              // v3: bumped on open -> the frame jumps onto Kliff instead of gliding in
std::atomic<int> g_pvPaneCx{0}, g_pvScrW{0}, g_pvScrH{0};   // render thread -> game thread: pane centre x + screen size (px)
std::string g_pvErr;
std::atomic<uint64_t> g_pvWrites{0};
// Live-tunable guesses (transmog.json "preview_tune", ENGINE.CALL transmog.page {tune:{...}}) so a wrong guess is fixed
// without a rebuild. Defaults = best guess from the 11-08 obj_diff (3576).
// v3 (11-08 23:50, after the 23:37 live test): +0x158 and the zoom fields are OUTPUTS the game rewrites every frame (side kept 1 /
// overwritten 1428 ticks; zoom read 8.0 vs want 4.0) -> side_on / zoom_hold now default OFF. The frame follows Kliff instead.
constexpr int kPvTuneVer = 3;               // saved tunes from older builds are ignored (they had side_on / auto_frame on)
struct PvTune {
    bool  side_on = false;   // v2 side shift (does nothing: +0x158 is recomputed every frame) - kept for experiments only
    int   side_idx = 0;      // component of the offset vec3 +0x158 used by side_on
    float side_sign = 1.f;
    float depth0 = 1.0f, depthK = 0.5f;   // only for side_on
    bool  zoom_hold = false; // v2 zoom write every tick (does nothing: the game rewrites +0x50/+0xCC from its own input) - experiments only
    float face_off_deg = 0.f;             // GUESSED: Kliff's heading = 2*atan2(qy,qw) of his root quat (+ this offset)
    int   face_quat = 0xDC;               // root quat at ts+0xDC (the auto-counter calibration picked it) or 0xA4
    bool  auto_frame = false;             // switch the pitch preset with the slot tab (off: the camera only moves when you ask)
    // projection (v3): where Kliff is on screen
    int   eye_off = 0;       // camera eye Pos16 offset in the TPS mode; 0 = auto-detect (see pv_find_eye)
    float eye_back = 4.0f;   // GUESSED fallback when no eye field is found: eye = ray origin - forward * this (m)
    float fov_deg = 0.f;     // vertical FOV; 0 = read +0x90 (GUESSED to be vertical degrees; 45 if implausible)
    bool  flip_x = false;    // mirror the projection if the frame lands on the wrong side of Kliff
    float body_h = 0.f;      // Kliff's height (m); 0 = read the game's height field (1.85 if unreadable)
};
PvTune g_pvTune;
json pv_tune_json(const PvTune& t) {
    return { {"v", kPvTuneVer}, {"side_on", t.side_on}, {"side_idx", t.side_idx}, {"side_sign", t.side_sign}, {"depth0", t.depth0}, {"depthK", t.depthK},
             {"zoom_hold", t.zoom_hold}, {"face_off_deg", t.face_off_deg}, {"face_quat", t.face_quat}, {"auto_frame", t.auto_frame},
             {"eye_off", t.eye_off}, {"eye_back", t.eye_back}, {"fov_deg", t.fov_deg}, {"flip_x", t.flip_x}, {"body_h", t.body_h} };
}
void pv_tune_apply(PvTune& t, const json& j) {
    if (!j.is_object()) return;
    try {
        if (j.contains("zoom_hold")) t.zoom_hold = j["zoom_hold"].get<bool>();
        if (j.contains("eye_off")) t.eye_off = std::clamp(j["eye_off"].get<int>(), 0, 0x1F0);
        if (j.contains("eye_back")) t.eye_back = std::clamp((float)j["eye_back"].get<double>(), 0.5f, 30.f);
        if (j.contains("fov_deg")) t.fov_deg = std::clamp((float)j["fov_deg"].get<double>(), 0.f, 120.f);
        if (j.contains("flip_x")) t.flip_x = j["flip_x"].get<bool>();
        if (j.contains("body_h")) t.body_h = std::clamp((float)j["body_h"].get<double>(), 0.f, 5.f);
        if (j.contains("side_on")) t.side_on = j["side_on"].get<bool>();
        if (j.contains("side_idx")) t.side_idx = std::clamp(j["side_idx"].get<int>(), 0, 2);
        if (j.contains("side_sign")) t.side_sign = j["side_sign"].get<double>() < 0 ? -1.f : 1.f;
        if (j.contains("depth0")) t.depth0 = std::clamp((float)j["depth0"].get<double>(), 0.f, 20.f);
        if (j.contains("depthK")) t.depthK = std::clamp((float)j["depthK"].get<double>(), 0.f, 5.f);
        if (j.contains("face_off_deg")) t.face_off_deg = (float)j["face_off_deg"].get<double>();
        if (j.contains("face_quat")) t.face_quat = j["face_quat"].get<int>() == 0xA4 ? 0xA4 : 0xDC;
        if (j.contains("auto_frame")) t.auto_frame = j["auto_frame"].get<bool>();
    } catch (...) {}
}
// Framing presets. GUESSED values: zoom = the wheel level (0 in .. 8 out, +0x50/+0xCC); pitch in radians (+ looks down,
// -1.396 = straight up, measured 11-08). Helm = head close-up, Chest/Gloves = upper body, Boots = low (looks down at the feet).
// v3: the zoom part only applies with tune.zoom_hold (off: the game owns zoom), so the presets are camera ANGLES (pitch, GUESSED values).
struct PvPreset { const char* name; const char* label; float zoom, pitch; const char* tip; };
const PvPreset kPvPresets[] = { {"level", "Level", 8.0f, 0.05f, "level, whole body"}, {"above", "Above", 4.0f, 0.35f, "from above, looking down"},
                                {"below", "Below", 1.6f, -0.25f, "from below, looking up (helmets)"}, {"feet", "Feet", 6.0f, 0.60f, "steep down (boots)"} };
constexpr int kPvNumPresets = 4;
constexpr float kPvZoomMin = 0.f, kPvZoomMax = 8.f;
int pv_preset_for_slot(int s) { switch (s) { case 0: return 2; case 4: return 3; default: return 0; } }   // Helm = Below, Boots = Feet, others Level
int pv_preset_index(const std::string& n) {
    for (int i = 0; i < kPvNumPresets; ++i) if (n == kPvPresets[i].name) return i;
    if (n == "full" || n == "upper") return 0; if (n == "head") return 2; if (n == "low") return 3;   // v2 names
    return -1;
}

// camera
std::atomic<int> g_camReq{0};                       // 1 enter, 2 leave (game thread)
std::atomic<bool> g_camIn{false};
std::string g_camErr;
const char* kCatNames[] = { "All", "Plate", "Chain", "Leather", "Cloth", "Other" };

void page_cfg_load() {
    std::ifstream f(cfg_path()); if (!f) return; json j; try { f >> j; } catch (...) { return; }
    if (!j.is_object()) return;
    g_pgKey = j.value("page_key", VK_F9); g_pgCamWanted = false;   /* 14:45: preview camera disabled (exception in game code on every try) */ g_pgAllBodies = j.value("page_all_bodies", false); g_anyBody = g_pgAllBodies; g_pvAuto = j.value("page_preview", true);
    if (j.contains("preview_tune") && j["preview_tune"].is_object() && j["preview_tune"].value("v", 1) >= kPvTuneVer) pv_tune_apply(g_pvTune, j["preview_tune"]);
}
void page_cfg_save() {
    json j = json::object(); { std::ifstream f(cfg_path()); if (f) { try { f >> j; } catch (...) { j = json::object(); } } }
    if (!j.is_object()) j = json::object();
    j["page_key"] = g_pgKey; j["page_camera"] = false; j["page_all_bodies"] = g_pgAllBodies; j["page_preview"] = g_pvAuto;
    j["preview_tune"] = pv_tune_json(g_pvTune);
    std::ofstream(cfg_path()) << j.dump(1);
}
int cat_of(const std::string& key) {
    std::string k = key; for (auto& c : k) c = (char)tolower((unsigned char)c);
    if (k.find("plate") != std::string::npos) return 1;
    if (k.find("chain") != std::string::npos) return 2;
    if (k.find("leather") != std::string::npos) return 3;
    if (k.find("fabric") != std::string::npos || k.find("cloth") != std::string::npos) return 4;
    return 5;
}
Look kept_for(int s) {   // caller holds g_m
    const Worn* w = worn_for(kSlots[s].equip); if (!w) return {};
    auto it = g_live.find(w->key); return it == g_live.end() ? Look{} : it->second;
}
void show_look(int s, const Look& L, bool keep) {   // caller holds g_m
    std::string m; const bool a = g_bAuto; g_bAuto = keep;
    preview_slot(s, L.mode.empty() ? "original" : L.mode.c_str(), L.donor, m); g_bAuto = a;
    if (keep) g_pgMsg = m;
}
bool looks_equal(const std::map<std::string, Look>& a, const std::map<std::string, Look>& b) {
    if (a.size() != b.size()) return false;
    for (auto& [k, v] : a) { auto it = b.find(k); if (it == b.end() || it->second.mode != v.mode || it->second.donor != v.donor) return false; }
    return true;
}
// 11-06: hover = temporary preview, click = pick (still temporary), Apply = keep (saved), Revert / closing without Apply =
// back to the looks the page opened with (the applied ones).
void pick_look(int s, const Look& L) {   // caller holds g_m
    g_pgKept[s] = L; show_look(s, L, false); g_pgShown.clear(); g_pgShownSlot = -1;
    g_pgMsg = "Picked - press Apply to keep it";
}
bool page_dirty() {   // caller holds g_m: picks differ from the applied looks (hover ignored)
    std::map<std::string, Look> want = g_pgEntry;
    for (int i = 0; i < kNumSlots; ++i) { const Worn* w = worn_for(kSlots[i].equip); if (!w || w->key.empty()) continue;
        auto it = g_pgKept.find(i); if (it == g_pgKept.end()) continue;
        if (it->second.mode.empty()) want.erase(w->key); else want[w->key] = it->second; }
    return !looks_equal(want, g_pgEntry);
}
void page_back_to_entry(const char* why) {   // caller holds g_m
    if (looks_equal(g_live, g_pgEntry)) return;
    std::string e; sync_rows(g_pgEntry, e); g_live = g_pgEntry; refresh_all_worn();
    for (int i = 0; i < kNumSlots; ++i) g_pgKept[i] = kept_for(i);
    log("[transmog] page: %s - back to the applied looks%s", why, e.empty() ? "" : (" (" + e + ")").c_str());
}
void page_open_now() {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    if (g_pgOpen) return;
    page_cfg_load();
    g_pgTrainerWas = overlay_visible();
    g_pgEntry = g_live; g_pgKept.clear(); for (int i = 0; i < kNumSlots; ++i) g_pgKept[i] = kept_for(i);
    g_pgHoverKey.clear(); g_pgShown.clear(); g_pgShownSlot = -1; g_pgMsg.clear(); g_pgCompare = false; g_pgConfirm = false;
    if (!g_catReady) build_catalog();
    ++g_pvSnapGen;
    g_pgOpen = true;
    overlay_set_visible(true);
    if (g_pgCamWanted) g_camReq = 1;
    if (g_pvAuto) { g_pvFrame = g_pvTune.auto_frame ? pv_preset_for_slot(g_pgSlot) : 0; g_pvReq = 1; }   // preview: save the camera, frame Kliff facing us
    if (!g_retired && !g_features_off) g_tmOff = false;   // re-arm after a panic
    log("[transmog] page opened%s", g_pgCamWanted ? " (preview camera requested)" : "");
}
void page_close_now(bool* visible) {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    if (!g_pgOpen) return;
    if (!g_pgShown.empty() && g_pgShownSlot >= 0) show_look(g_pgShownSlot, g_pgKept[g_pgShownSlot], false);   // drop an unkept hover
    if (g_pgCompare) { for (int i = 0; i < kNumSlots; ++i) if (!g_pgKept[i].mode.empty()) show_look(i, g_pgKept[i], false); g_pgCompare = false; }
    g_pgShown.clear(); g_pgShownSlot = -1; g_pgHoverKey.clear();
    page_back_to_entry("closed without Apply");
    g_pgOpen = false; g_pgConfirm = false; overlay_set_page_edge(0);
    if (g_camIn || g_camReq == 1) g_camReq = 2;
    g_pvReq = 2;   // preview: every camera field back to how it was (no-op when nothing was saved)
    if (!g_pgTrainerWas) { if (visible) *visible = false; overlay_set_visible(false); }
    log("[transmog] page closed");
}

// ---- camera (game thread)
using CamCompFn = uintptr_t(__fastcall*)(uintptr_t);
using NameHashFn = uint32_t(__fastcall*)(const char*, uint32_t);
using CamEnterFn = void(__fastcall*)(uintptr_t, uint8_t, void*);
using CamLeaveFn = void(__fastcall*)(uintptr_t, uint8_t, uint64_t, uint64_t);
struct CamArg { uint32_t hash, pad0; uint8_t kind, pad1[3]; uint32_t target; uint32_t m1; uint32_t z; uint64_t ref; };
uintptr_t cam_script(std::string& why) {
    const uintptr_t base = game_base();
    const uintptr_t rc = build_rva("tm.cam_comp", { {3527, 0xA6F400} });
    if (!rc) { why = "camera address not known on this game version"; return 0; }
    if (game_build() == 3527 && !code_is(base + rc, "48895c2408488974241048897c241841")) { why = "camera code differs"; return 0; }
    const uintptr_t root = rd(gb(0x71BDF48)); if (!root) { why = "no camera root"; return 0; }
    const uintptr_t cm = rd(root + 0x50); if (!cm) { why = "no camera manager"; return 0; }
    const uintptr_t a = rd(cm + 0x40); const uintptr_t scene = a ? a - 0x28 : 0;
    if (!scene) { why = "no scene"; return 0; }
    const uintptr_t comp = ((CamCompFn)(base + rc))(scene);
    if (comp < kMinPtr) { why = "no camera component"; return 0; }
    const uintptr_t s = rd(comp + 0x340); if (s < kMinPtr || rd(s) < kMinPtr) { why = "no camera script"; return 0; }
    return s;
}
int cam_seh(int op, std::string& why) {
    __try {
        const uintptr_t base = game_base();
        if (op == 1) {
            const uintptr_t rh = build_rva("tm.name_hash", { {3527, 0x1546830} });
            if (!rh) { return -2; }
            if (game_build() == 3527 && !code_is(base + rh, "48895c2408488974241048897c24188d")) return -3;
            const uintptr_t s = [&]() -> uintptr_t { std::string w; uintptr_t r = cam_script(w); return r; }();
            if (!s) return -4;
            CamArg arg{}; arg.hash = ((NameHashFn)(base + rh))("dyeingcamera", 12); arg.m1 = 0xFFFFFFFFu;
            ((CamEnterFn)rd(rd(s) + 0x38))(s, 0x17, &arg);
            return 1;
        }
        const uintptr_t s = [&]() -> uintptr_t { std::string w; return cam_script(w); }();
        if (!s) return -4;
        ((CamLeaveFn)rd(rd(s) + 0x48))(s, 0x17, 0, 0);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
void cam_tick() {
    const int r = g_camReq.exchange(0); if (!r) return;
    if (r == 1 && g_camIn) return;
    if (r == 2 && !g_camIn) return;
    std::string why; uintptr_t s = cam_script(why);
    if (!s) { g_camErr = why; log("[transmog] page camera: %s", why.c_str()); return; }
    std::string w2; const int rc = cam_seh(r, w2);
    if (rc == 1) { g_camIn = (r == 1); g_camErr.clear(); log("[transmog] page camera %s", r == 1 ? "on (dyeingcamera)" : "back to normal"); }
    else { g_camErr = rc == -1 ? "EXCEPTION - preview camera switched off" : "camera refused (" + std::to_string(rc) + ")";
           if (rc == -1) { g_pgCamWanted = false; page_cfg_save(); }
           log("[transmog] page camera: %s", g_camErr.c_str()); }
}

// ---- preview pane orbit (11-06 11:50): rotate the game's own third-person camera around Kliff while the page is open.
// Camera chain (same as snap_aim.cpp, verified live on 3576 at 11:52, read-only): [game+snap.cam_global] -> q -> cm,
// [cm+0x40] scene, [[scene-0x28+0x210]] comp, [comp+0x340] script, [[script+0x1A0]] active mode. Normal play =
// pa::gameClientScript::PlayerCameraTPSMode (RTTI-verified, vtable 0x5AA40B0 on 3576; anchor vt.tps_mode).
// Fields of PlayerCameraMode (shared with the aim mode snap_aim already writes): yaw +0x1E4, pitch +0x1E8 (radians).
// GUESSED: TPS re-reads yaw/pitch every frame like the aim mode (snap_aim proves it for the aim mode only).
// We only touch yaw/pitch, only while the page is open and the active mode IS the TPS mode; the values from the
// moment the page opened are put back on close / Reset view / reload / panic. Mouse drags inside the pane use the
// existing overlay camera drag (the game's own mouse-look input) - no write needed for those.
//
// ---- preview v2 (11-08). Same chain + TPS check, RE-RESOLVED EVERY TICK: the mode object is re-created at times (moved
// checked 11-08) - never cached across ticks. Fields of PlayerCameraTPSMode (3576):
//   +0x1E4 yaw, +0x1E8 pitch (+ = look down, -1.396 = straight up)       VERIFIED (snap_aim math, 11-06 orbit, 11-08 diff)
//   +0x50 and +0xCC zoom level 0 (in) .. 8 (out)                          MEASURED 11-08; GUESSED: writing both = the wheel
//   +0x158 vec3 offset, ~0 zoomed in .. (1.21, 0.14, 0.61) zoomed out     MEASURED 11-08; GUESSED: side = component tune.side_idx
//   +0x20 crosshair-ray origin Pos16, +0x174 pivot Pos16                  VERIFIED for the aim mode (snap_aim); GUESSED for TPS
//   +0x90 f32 45 = vertical FOV (deg)                                     GUESSED, only used for the side shift (45 if implausible)
// Facing: Kliff's root quat [[client actor+0x68]+0x1A0]+0xDC (tune.face_quat; read only, never written - the 11-01 counter
// write there threw him into the sky). GUESSED: heading = 2*atan2(qy,qw) in the camera's yaw convention (forward =
// (sin yaw, 0, cos yaw), snap_aim). Fallback when unreadable: camera yaw at open + pi (the camera usually trails him).
// Writes: safe_write (camera state, not save data; snap_aim writes the same fields every frame). yaw/pitch only on events
// (open, face, orbit, preset, new mode object) so a mouse drag in the pane still turns the camera; zoom + side are held
// every tick while the page is open. Restore: every touched field as it was when the page opened, written to the current
// TPS object; if the camera is not in TPS at close the restore waits (<= 15 s) for it.
constexpr uintptr_t kPvYaw = 0x1E4, kPvPitch = 0x1E8, kPvZoomA = 0x50, kPvZoomB = 0xCC, kPvOff = 0x158, kPvRay = 0x20, kPvPivot = 0x174, kPvFov = 0x90;
constexpr float kPvPi = 3.14159265f;
struct PvSave { float yaw = 0, pitch = 0, zA = 0, zB = 0, off[3] = {}; };
PvSave g_pvSave;
float g_pvZoom = 8.f;            // zoom we hold (game thread)
float g_pvSideWant = 0.f;        // side offset we hold (game thread)
bool g_pvSideHeld = false;       // a side value was written by us (needs putting back)
bool g_pvZoomTouched = false;    // v3: zoom fields written this session (only then are they restored)
uintptr_t g_pvLastMode = 0;
float g_pvLastYaw = 0.f, g_pvLastPitch = 0.f;
ULONGLONG g_pvRestoreUntil = 0;  // >0 = restore waiting for the TPS mode
std::string g_pvFaceSrc;
std::atomic<uint64_t> g_pvModeChanges{0}, g_pvSideKept{0}, g_pvSideLost{0};
std::mutex g_pvStM; json g_pvSt = json::object();   // status snapshot (game thread writes ~4x/s, server reads)
uintptr_t pv_mode(std::string& why) {
    const uintptr_t game = game_base(); if (!game) { why = "no game"; return 0; }
    const int b = game_build();
    const uintptr_t camG = heal_table_build(b) ? (b == 3527 ? 0x71BDEE0 : (b == 3462 || b == 3479) ? 0x71B6C40 : 0) : heal_global("snap.cam_global");
    const uintptr_t vtT = build_rva("vt.tps_mode", {});
    if (!camG || !vtT) { why = "camera not verified on this game version"; return 0; }
    uintptr_t q = 0, cm = 0, sp = 0, ch = 0, comp = 0, sc = 0, mh = 0, mode = 0, vt = 0;
    if (!read_as(game + camG, q) || !q || !read_as(q, cm) || !cm || !read_as(cm + 0x40, sp) || !sp || !read_as(sp - 0x28 + 0x210, ch) || !ch ||
        !read_as(ch, comp) || !comp || !read_as(comp + 0x340, sc) || !sc || !read_as(sc + 0x1A0, mh) || !mh || !read_as(mh, mode) || !mode ||
        !read_as(mode, vt)) { why = "camera not ready"; return 0; }
    if (vt != game + vtT) { why = "camera is not in the normal third-person mode (riding / aiming / cutscene?)"; return 0; }
    return mode;
}
float pv_wrap(float a) { const float P = kPvPi; while (a > P) a -= 2 * P; while (a < -P) a += 2 * P; return a; }
bool pv_wf(uintptr_t a, float v) { if (!std::isfinite(v)) return false; const bool ok = safe_write(a, &v, sizeof v); if (ok) ++g_pvWrites; return ok; }
int pv_active_char() { int a = 0; __try { a = trinity::game::Player::GetActiveCharacterIdx(); } __except (EXCEPTION_EXECUTE_HANDLER) { a = 0; } return a < 0 || a > 2 ? 0 : a; }
// Kliff's heading (radians, camera yaw convention). Read only. Same client-actor route as counter.cpp player_actor().
bool pv_heading(float& h, std::string& src) {
    uintptr_t mgr = g_justClient[pv_active_char()].load(); if (!mgr) mgr = g_justClient[0].load();
    if (!mgr) { src = "no client actor yet"; return false; }
    const uintptr_t actor = rd(rd(mgr + 0x28) + 8);
    if (!actor || rd(rd(rd(actor + 0x68) + 0x40) + 0xC0) != mgr) { src = "client actor check failed"; return false; }
    const uintptr_t ts = rd(rd(actor + 0x68) + 0x1A0); if (!ts) { src = "no transform"; return false; }
    float q[4] = {}; if (!safe_read(ts + (uintptr_t)g_pvTune.face_quat, q, sizeof q)) { src = "quat unreadable"; return false; }
    const float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (!std::isfinite(n) || fabsf(n - 1.f) > 0.02f || fabsf(q[0]) > 0.05f || fabsf(q[2]) > 0.05f) { src = "quat not a yaw rotation"; return false; }
    h = pv_wrap(2.f * atan2f(q[1], q[3]) + g_pvTune.face_off_deg * kPvPi / 180.f);
    char b[48]; sprintf_s(b, "quat +0x%X", g_pvTune.face_quat); src = b; return true;
}
// side offset that puts Kliff's pivot at the pane centre (NAN = no pane / not computable)
float pv_side_target(uintptr_t m, float zoom, float* fovOut, float* depthOut) {
    const int W = g_pvScrW.load(), H = g_pvScrH.load(), cx = g_pvPaneCx.load();
    if (W <= 0 || H <= 0 || cx <= 0) return NAN;
    float fov = 45.f; if (!read_as(m + kPvFov, fov) || !(fov > 20.f && fov < 100.f)) fov = 45.f;
    const float t = (cx - W * .5f) / (H * .5f) * tanf(fov * kPvPi / 360.f);   // tangent right of the view centre
    const float depth = g_pvTune.depth0 + g_pvTune.depthK * zoom;
    if (fovOut) *fovOut = fov; if (depthOut) *depthOut = depth;
    return g_pvTune.side_sign * -(t * depth);   // ray left of Kliff by t*depth -> Kliff shows right of centre
}
// lateral (m, along the camera's right vector) of the crosshair ray origin vs the pivot - what the side write should change
bool pv_ray_lateral(uintptr_t m, float yaw, float& r) {
    struct P16 { float x, y, z; int16_t sx, sz; } o{}, p{};
    if (!safe_read(m + kPvRay, &o, 16) || !safe_read(m + kPvPivot, &p, 16)) return false;
    const double dx = (o.x - p.x) + 1000.0 * (o.sx - p.sx), dz = (o.z - p.z) + 1000.0 * (o.sz - p.sz);
    if (!std::isfinite(dx) || !std::isfinite(dz) || fabs(dx) > 50 || fabs(dz) > 50) return false;
    r = (float)(dx * cos(yaw) - dz * sin(yaw)); return true;
}
// ---- v3 projection: where Kliff is on screen (game thread; the render thread puts the frame there, smoothed)
// Camera basis from yaw/pitch exactly as snap_aim (verified): F = (sy*cp, -sp, cy*cp), R = (cy, 0, -sy), U = (sy*sp, cp, cy*sp).
// Eye: auto-detected Pos16 field of the TPS mode that sits behind Kliff and looks at him along F (sector match + direction check);
// none found -> GUESSED eye = ray origin (+0x20) - F * tune.eye_back. Kliff: client actor root Pos16 ts+0xB4 (feet, verified in
// counter/snap_aim) and feet + height (game field [[[actor+0x68]+0x40]+0x140]+0x298 as snap_aim reads for NPCs, else 1.85 m).
// FOV: GUESSED vertical degrees at +0x90 (45 if implausible; tune.fov_deg overrides). Read-only, no writes.
struct PvP16 { float x, y, z; int16_t sx, sz; };
struct PvV3 { double x, y, z; };
bool pv_p16(uintptr_t a, PvP16& p) { return safe_read(a, &p, 16) && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
PvV3 pv_d(const PvP16& a, const PvP16& b) { return { (a.x - b.x) + 1000.0 * (a.sx - b.sx), double(a.y) - b.y, (a.z - b.z) + 1000.0 * (a.sz - b.sz) }; }
double pv_dot(const PvV3& a, const PvV3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
std::atomic<bool> g_pjValid{false};
std::atomic<float> g_pjX{0.f}, g_pjTop{0.f}, g_pjBot{0.f};   // screen px: Kliff's centre x, head y, feet y
json g_pjInfo = json::object();                              // status (game thread, copied under g_pvStM)
uintptr_t pv_client_actor(std::string& why) {
    uintptr_t mgr = g_justClient[pv_active_char()].load(); if (!mgr) mgr = g_justClient[0].load();
    if (!mgr) { why = "no client actor yet"; return 0; }
    const uintptr_t actor = rd(rd(mgr + 0x28) + 8);
    if (!actor || rd(rd(rd(actor + 0x68) + 0x40) + 0xC0) != mgr) { why = "client actor check failed"; return 0; }
    return actor;
}
void pv_project(uintptr_t m, float yaw, float pitch, bool info) {   // info: also fill g_pjInfo (status, ~4x/s)
    const int W = g_pvScrW.load(), H = g_pvScrH.load();
    PvP16 piv{}, ray{};
    if (W <= 0 || H <= 0 || !pv_p16(m + kPvPivot, piv)) { g_pjValid = false; if (info) g_pjInfo = { {"valid", false}, {"why", "no screen / pivot"} }; return; }
    const double cy = cos(yaw), sy = sin(yaw), cp = cos(pitch), sp = sin(pitch);
    const PvV3 F{ sy * cp, -sp, cy * cp }, R{ cy, 0.0, -sy }, U{ sy * sp, cp, cy * sp };
    // Kliff: feet + height
    std::string why; PvP16 feet = piv; float h = 1.85f; std::string feetSrc = "pivot +0x174 (root unreadable: " ;
    if (const uintptr_t actor = pv_client_actor(why)) {
        const uintptr_t ts = rd(rd(actor + 0x68) + 0x1A0); PvP16 f{};
        if (ts && pv_p16(ts + 0xB4, f) && abs(f.sx - piv.sx) <= 1 && abs(f.sz - piv.sz) <= 1) { feet = f; feetSrc = "client root ts+0xB4"; }
        else why = "root Pos16 bad";
        float t = 0; const uintptr_t c140 = rd(rd(rd(actor + 0x68) + 0x40) + 0x140);
        if (c140 && read_as(c140 + 0x298, t) && t > 0.5f && t < 5.f) h = t;
    }
    if (feetSrc[0] == 'p') feetSrc += why + ")";
    if (g_pvTune.body_h > 0.f) h = g_pvTune.body_h;
    // eye
    PvP16 eye{}; bool haveEye = false; std::string eyeSrc;
    auto eye_ok = [&](const PvP16& e) {
        if (abs(e.sx - piv.sx) > 1 || abs(e.sz - piv.sz) > 1) return false;
        const PvV3 d = pv_d(piv, e); const double n = sqrt(pv_dot(d, d));
        return n > 0.5 && n < 25.0 && pv_dot(d, F) / n > 0.90;   // Kliff in front, roughly along the view direction
    };
    if (g_pvTune.eye_off > 0) { PvP16 e{}; if (pv_p16(m + (uintptr_t)g_pvTune.eye_off, e) && eye_ok(e)) { eye = e; haveEye = true; char b[32]; sprintf_s(b, "tune +0x%X", g_pvTune.eye_off); eyeSrc = b; } }
    if (!haveEye) {
        static const uintptr_t kCand[] = { 0x30, 0x60, 0x70, 0xA0, 0xB0, 0xE0, 0xF0, 0x100, 0x110, 0x120, 0x130, 0x140, 0x180, 0x190 };
        for (uintptr_t o : kCand) { PvP16 e{}; if (pv_p16(m + o, e) && eye_ok(e)) { eye = e; haveEye = true; char b[32]; sprintf_s(b, "auto +0x%llX", (unsigned long long)o); eyeSrc = b; break; } }
    }
    if (!haveEye) {   // GUESSED fallback: behind the crosshair ray origin (or the pivot) by eye_back metres
        const bool rayOk = pv_p16(m + kPvRay, ray) && abs(ray.sx - piv.sx) <= 1 && abs(ray.sz - piv.sz) <= 1 && sqrt(pv_dot(pv_d(ray, piv), pv_d(ray, piv))) < 5.0;
        eye = rayOk ? ray : piv;
        eye.x -= (float)(F.x * g_pvTune.eye_back); eye.y -= (float)(F.y * g_pvTune.eye_back); eye.z -= (float)(F.z * g_pvTune.eye_back);
        char b[64]; sprintf_s(b, "guess: %s - F*%.1f m", rayOk ? "ray +0x20" : "pivot", g_pvTune.eye_back); eyeSrc = b;
    }
    float fov = g_pvTune.fov_deg;
    if (!(fov > 10.f)) { fov = 45.f; float f = 0; if (read_as(m + kPvFov, f) && f > 20.f && f < 100.f) fov = f; }
    const double focal = (H * .5) / tan(fov * kPvPi / 360.0), sx = g_pvTune.flip_x ? -1.0 : 1.0;
    auto proj = [&](const PvV3& d, float& X, float& Y) {
        const double z = pv_dot(d, F); if (z < 0.2) return false;
        X = (float)(W * .5 + sx * pv_dot(d, R) / z * focal); Y = (float)(H * .5 - pv_dot(d, U) / z * focal);
        return std::isfinite(X) && std::isfinite(Y);
    };
    PvV3 df = pv_d(feet, eye), dh = df; dh.y += h;
    float fx = 0, fy = 0, hx = 0, hy = 0;
    const bool ok = proj(df, fx, fy) && proj(dh, hx, hy) && fy > hy && fx > -W && fx < 2 * W;
    g_pjValid = ok;
    if (ok) { g_pjX = (fx + hx) * .5f; g_pjTop = hy; g_pjBot = fy; }
    if (info) g_pjInfo = { {"valid", ok}, {"eye", eyeSrc}, {"feet", feetSrc}, {"height_m", h}, {"fov", fov}, {"depth_m", pv_dot(df, F)},
                 {"x", ok ? (fx + hx) * .5f : 0.f}, {"head_y", hy}, {"feet_y", fy} };
}
void pv_tick() {   // game thread, every frame (cheap when the page is closed)
    const int r = g_pvReq.exchange(0);
    const float ystep = g_pvYawStep.exchange(0.f), zstep = g_pvZoomStep.exchange(0.f);
    const float yawSet = g_pvYawSet.exchange(NAN), zoomSet = g_pvZoomSet.exchange(NAN);
    const ULONGLONG now = GetTickCount64();
    if (r == 2) { if (g_pvSaved) g_pvRestoreUntil = now + 15000; }
    if (r == 1 && g_pvRestoreUntil) g_pvRestoreUntil = 0;   // reopened before the restore ran: keep the first save
    if (!g_pgOpen && !g_pvRestoreUntil) return;
    std::string why; const uintptr_t m = pv_mode(why);
    if (!m) {
        g_pvErr = why;
        if (g_pvRestoreUntil && now > g_pvRestoreUntil) {
            log("[transmog] preview: camera never came back to third-person within 15 s - restore skipped (%s)", why.c_str());
            g_pvRestoreUntil = 0; g_pvSaved = false; g_pvSideHeld = false; g_pvZoomTouched = false; g_pvLastMode = 0;
        }
        g_pjValid = false;   // frame falls back to the screen centre
        if (r == 1 || r == 3 || r == 4) g_pvReq = r;   // keep the request until the normal camera is back
        return;
    }
    g_pvErr.clear();
    if (g_pvRestoreUntil) {   // ---- restore
        const PvSave& S0 = g_pvSave;
        pv_wf(m + kPvYaw, S0.yaw); pv_wf(m + kPvPitch, S0.pitch);
        if (g_pvZoomTouched) { pv_wf(m + kPvZoomA, S0.zA); pv_wf(m + kPvZoomB, S0.zB); }   // v3: only fields we actually wrote
        if (g_pvSideHeld) for (int i = 0; i < 3; ++i) pv_wf(m + kPvOff + 4 * i, S0.off[i]);
        log("[transmog] preview: camera restored (yaw %.3f pitch %.3f zoom %.2f/%.2f)", S0.yaw, S0.pitch, S0.zA, S0.zB);
        g_pvRestoreUntil = 0; g_pvSaved = false; g_pvSideHeld = false; g_pvZoomTouched = false; g_pvLastMode = 0; g_pjValid = false;
        return;
    }
    float yaw = 0, pitch = 0, zA = 0, zB = 0, off[3] = {};
    if (!read_as(m + kPvYaw, yaw) || !read_as(m + kPvPitch, pitch) || !read_as(m + kPvZoomA, zA) || !read_as(m + kPvZoomB, zB) ||
        !safe_read(m + kPvOff, off, sizeof off) || !std::isfinite(yaw) || !std::isfinite(pitch) || !std::isfinite(zA) || !std::isfinite(zB)) {
        g_pvErr = "camera fields unreadable"; if (r) g_pvReq = r; return;
    }
    if (!g_pvSaved && r != 1) { pv_project(m, yaw, pitch, false); return; }   // preview camera off: frame still follows Kliff (read only)
    const bool newObj = g_pvLastMode && m != g_pvLastMode;
    if (newObj) ++g_pvModeChanges;
    bool face = false, preset = false;
    if (r == 1 && !g_pvSaved) {
        g_pvSave.yaw = yaw; g_pvSave.pitch = pitch; g_pvSave.zA = zA; g_pvSave.zB = zB; memcpy(g_pvSave.off, off, sizeof off);
        g_pvSaved = true; g_pvSideHeld = false; g_pvZoomTouched = false; g_pvSideKept = 0; g_pvSideLost = 0;
        log("[transmog] preview: camera saved (yaw %.3f pitch %.3f zoom %.2f/%.2f off %.2f %.2f %.2f)", yaw, pitch, zA, zB, off[0], off[1], off[2]);
        face = preset = true;
    }
    if (r == 3) face = preset = true;
    if (r == 4) preset = true;
    float wantYaw = yaw, wantPitch = pitch; bool wYaw = false, wPitch = false;
    if (newObj) { wantYaw = g_pvLastYaw; wantPitch = g_pvLastPitch; wYaw = wPitch = true; }   // re-created object: carry our view over
    if (face) {
        float h = 0; std::string src;
        if (pv_heading(h, src)) { wantYaw = pv_wrap(h + kPvPi); g_pvFaceSrc = src; }
        else { wantYaw = pv_wrap(g_pvSave.yaw + kPvPi); g_pvFaceSrc = "camera yaw at open + pi (" + src + ")"; }
        wYaw = true;
    }
    if (preset) { const PvPreset& P = kPvPresets[std::clamp(g_pvFrame.load(), 0, kPvNumPresets - 1)]; if (g_pvTune.zoom_hold) g_pvZoom = P.zoom; wantPitch = P.pitch; wPitch = true; }
    if (std::isfinite(yawSet)) { wantYaw = pv_wrap(yawSet); wYaw = true; }
    if (ystep != 0.f) { wantYaw = pv_wrap(wantYaw + ystep); wYaw = true; }
    if (!g_pvTune.zoom_hold) g_pvZoom = zA;   // v3: zoom is the game's (its own input rewrites +0x50/+0xCC every frame)
    if (std::isfinite(zoomSet)) g_pvZoom = zoomSet;
    if (zstep != 0.f) g_pvZoom += zstep;
    g_pvZoom = std::clamp(g_pvZoom, kPvZoomMin, kPvZoomMax);
    if (wYaw) pv_wf(m + kPvYaw, wantYaw); else wantYaw = yaw;
    if (wPitch) pv_wf(m + kPvPitch, wantPitch); else wantPitch = pitch;
    if (g_pvTune.zoom_hold) {   // experiments only (default off): 23:37 live, the game overwrote these every frame
        if (fabsf(zA - g_pvZoom) > 1e-3f) { pv_wf(m + kPvZoomA, g_pvZoom); g_pvZoomTouched = true; }
        if (fabsf(zB - g_pvZoom) > 1e-3f) { pv_wf(m + kPvZoomB, g_pvZoom); g_pvZoomTouched = true; }
    }
    const int si = std::clamp(g_pvTune.side_idx, 0, 2);
    float fov = 0, depth = 0;
    if (g_pvTune.side_on) {
        const float s = pv_side_target(m, g_pvZoom, &fov, &depth);
        if (std::isfinite(s)) {
            if (g_pvSideHeld && !newObj) { if (fabsf(off[si] - g_pvSideWant) < 1e-3f) ++g_pvSideKept; else ++g_pvSideLost; }   // did last tick's value survive?
            g_pvSideWant = s;
            if (fabsf(off[si] - s) > 1e-3f) pv_wf(m + kPvOff + 4 * si, s);
            g_pvSideHeld = true;
        }
    } else if (g_pvSideHeld) { pv_wf(m + kPvOff + 4 * si, g_pvSave.off[si]); g_pvSideHeld = false; }
    g_pvLastMode = m; g_pvLastYaw = wantYaw; g_pvLastPitch = wantPitch;
    static ULONGLONG stAt = 0;
    const bool info = now - stAt > 250;
    pv_project(m, wantYaw, wantPitch, info);   // v3: every frame, the frame follows Kliff
    if (info) {
        stAt = now; float lat = 0; const bool hasLat = pv_ray_lateral(m, wantYaw, lat);
        char mh[24]; sprintf_s(mh, "0x%llX", (unsigned long long)m);
        json st = { {"mode", mh}, {"mode_changes", g_pvModeChanges.load()}, {"frame", kPvPresets[std::clamp(g_pvFrame.load(), 0, kPvNumPresets - 1)].name},
                    {"yaw", wantYaw}, {"pitch", wantPitch}, {"face_source", g_pvFaceSrc},
                    {"zoom", { {"want", g_pvZoom}, {"read_50", zA}, {"read_CC", zB} }},
                    {"offset_158", { off[0], off[1], off[2] }},
                    {"side", { {"on", g_pvTune.side_on}, {"idx", si}, {"want", g_pvSideWant}, {"kept_ticks", g_pvSideKept.load()}, {"overwritten_ticks", g_pvSideLost.load()} }},
                    {"ray_lateral_m", hasLat ? json(lat) : json(nullptr)}, {"fov_used", fov}, {"depth_used", depth},
                    {"projection", g_pjInfo}, {"pane_cx", g_pvPaneCx.load()}, {"screen", { g_pvScrW.load(), g_pvScrH.load() }},
                    {"saved", { {"yaw", g_pvSave.yaw}, {"pitch", g_pvSave.pitch}, {"zoom_50", g_pvSave.zA}, {"zoom_CC", g_pvSave.zB}, {"off", { g_pvSave.off[0], g_pvSave.off[1], g_pvSave.off[2] }} }} };
        std::lock_guard<std::mutex> lk(g_pvStM); g_pvSt = std::move(st);
    }
}

// ---- drawing helpers
// palette + frame come from the shared UI kit (ui_kit.h, 2026-11-04 UI rework) so the trainer and this page match
constexpr uint32_t kGold = ui::kGold, kGoldHi = ui::kGoldHi, kBone = ui::kBone, kInk = ui::kInk;
void frame_gold(ImDrawList* dl, ImVec2 a, ImVec2 b, float t, float alpha) { ui::gold_frame(dl, a, b, t, alpha); }
void hidden_glyph(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 col) {   // an eye with a slash
    const ImVec2 c((a.x + b.x) * .5f, (a.y + b.y) * .5f); const float r = (b.x - a.x) * .26f;
    dl->AddBezierQuadratic(ImVec2(c.x - r * 1.6f, c.y), ImVec2(c.x, c.y - r * 1.5f), ImVec2(c.x + r * 1.6f, c.y), col, ui::S(2));
    dl->AddBezierQuadratic(ImVec2(c.x - r * 1.6f, c.y), ImVec2(c.x, c.y + r * 1.5f), ImVec2(c.x + r * 1.6f, c.y), col, ui::S(2));
    dl->AddCircle(c, r * .45f, col, 0, ui::S(2));
    dl->AddLine(ImVec2(c.x - r * 1.3f, c.y + r * 1.1f), ImVec2(c.x + r * 1.3f, c.y - r * 1.1f), col, ui::S(2.5f));
}
// one tile; returns 1 click, 2 hovered/focused
int tile(const char* id, const char* icon, bool hiddenTile, bool kept, float sz) {
    using namespace ui;
    ImGui::PushID(id);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool click = ImGui::InvisibleButton("##t", ImVec2(sz, sz));
    const bool hov = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);   // 14:47: a clicked (focused) tile kept stealing the hover
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 q(p.x + sz, p.y + sz);
    tile_bg(dl, p, q, hov);   // shared tile (ui_kit.h)
    const float pad = S(6);
    if (hiddenTile) hidden_glyph(dl, ImVec2(p.x + pad, p.y + pad), ImVec2(q.x - pad, q.y - pad), rgb(kBone, .85f));
    else if (!icon || !*icon || !trinity::ui::DrawItemIcon(dl, icon, ImVec2(p.x + pad, p.y + pad), ImVec2(q.x - pad, q.y - pad))) {
        const char* t = "?"; const ImVec2 ts = ImGui::CalcTextSize(t); dl->AddText(ImVec2(p.x + (sz - ts.x) * .5f, p.y + (sz - ts.y) * .5f), rgb(kBone, .5f), t);
    }
    if (kept) frame_gold(dl, ImVec2(p.x + 1, p.y + 1), ImVec2(q.x - 1, q.y - 1), S(1.5f), 1.f);
    else if (hov) frame_gold(dl, ImVec2(p.x + 1, p.y + 1), ImVec2(q.x - 1, q.y - 1), S(1.f), .7f);
    ImGui::PopID();
    return click ? 1 : hov ? 2 : 0;
}

bool page_draw_impl(bool* visible) {
    using namespace ui;
    const int req = g_pgReq.exchange(0);
    if (req == 1) page_open_now(); else if (req == 2) page_close_now(visible);
    else if (req == 3 && g_pgOpen) {   // hotkey: ask first when there are unapplied picks
        bool ask = false; { std::lock_guard<std::recursive_mutex> lk(g_m); ask = page_dirty(); }
        if (ask) g_pgConfirm = true; else page_close_now(visible);
    }
    if (!g_pgOpen) return false;
    if (visible && !*visible) { page_close_now(nullptr); return false; }

    std::lock_guard<std::recursive_mutex> lk(g_m);
    static ULONGLONG wornAt = 0; const ULONGLONG now = GetTickCount64();
    if (now - wornAt > 1500) { wornAt = now; refresh_worn(); }
    ImGuiIO& io = ImGui::GetIO();
    // 11-08 v3 (live 23:37: the TPS camera keeps Kliff near the screen centre, so a 45% page + right-hand pane hid him behind the
    // page edge). The page now stops before the screen centre and the PREVIEW frame follows Kliff's projected position (pv_project,
    // smoothed); everything outside the frame is dimmed so the frame reads as a window. Without a projection the frame sits at the
    // screen centre (where the TPS camera keeps him anyway).
    const float X = io.DisplaySize.x, H = io.DisplaySize.y;
    const float W = std::clamp(X * .5f - H * .20f - S(36), std::min(S(560), X * .9f), S(1400));
    // Peek: hold Alt / pad LT -> the page fades to ~10% so the whole character shows (11-06: Right Mouse now turns the camera)
    const bool peek = io.KeyAlt || ImGui::IsKeyDown(ImGuiKey_GamepadL2);
    overlay_set_page_edge(g_pgOpen ? (int)(W + S(20)) : 0);   // mouse drags right of this x go to the game camera
    static float a = 1.f; a += ((peek ? .10f : 1.f) - a) * std::min(1.f, io.DeltaTime * 14.f);
    g_pvScrW = (int)X; g_pvScrH = (int)H;

    // background: a solid dark panel behind the page
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    bg->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, H), rgb(kInk, .94f * a), rgb(kInk, .88f * a), rgb(kInk, .88f * a), rgb(kInk, .94f * a));
    bg->AddLine(ImVec2(W, S(24)), ImVec2(W, H - S(24)), rgb(kGold, .22f * a), 1.f);
    // ---- PREVIEW frame around Kliff. Drag right of the page = the game's own camera turn (overlay camera drag);
    // buttons / Q-E / pad right stick = orbit (pv_tick yaw writes).
    {
        const float barH = S(56), barGap = S(12), topM = S(52), botM = barH + barGap + S(20);
        float tcx = X * .5f, tTop = H * .24f, tBot = H * .78f; bool tracked = false;
        if (g_pjValid.load()) {
            const float px = g_pjX.load(), pt = g_pjTop.load(), pb = g_pjBot.load();
            if (px > W && px < X && pb > pt && pb - pt < H * 3.f) { tcx = px; tTop = pt; tBot = pb; tracked = true; }
        }
        const float body = std::clamp(tBot - tTop, S(120), H * 2.f);
        const float fh = std::clamp(body * 1.30f, S(360), H - topM - botM);
        const float fw = std::clamp(fh * .62f, S(300), std::max(S(300), X - W - S(60)));
        float tx0 = tcx - fw * .5f, ty0 = (tTop + tBot) * .5f - fh * .5f;
        tx0 = std::clamp(tx0, W + S(30), std::max(W + S(30), X - fw - S(24)));
        ty0 = std::clamp(ty0, topM, std::max(topM, H - botM - fh));
        static float fx0 = 0, fy0 = 0, fW = 0, fH = 0; static int snapGen = -1;
        if (snapGen != g_pvSnapGen.load() || fW <= 0.f) { fx0 = tx0; fy0 = ty0; fW = fw; fH = fh; snapGen = g_pvSnapGen.load(); }
        else { const float k = std::min(1.f, io.DeltaTime * 6.f);   // smooth follow
               fx0 += (tx0 - fx0) * k; fy0 += (ty0 - fy0) * k; fW += (fw - fW) * k; fH += (fh - fH) * k; }
        const float px0 = fx0, py0 = fy0, px1 = fx0 + fW, py1 = fy0 + fH;
        g_pvPaneCx = (int)((px0 + px1) * .5f);
        ImDrawList* pd = ImGui::GetBackgroundDrawList();
        const float pa = std::max(a, .35f);
        // dim everything right of the page except the frame (a window onto the character)
        const ImU32 dim = rgb(kInk, .55f * a);
        pd->AddRectFilled(ImVec2(W, 0), ImVec2(X, py0), dim);
        pd->AddRectFilled(ImVec2(W, py1), ImVec2(X, H), dim);
        pd->AddRectFilled(ImVec2(W, py0), ImVec2(px0, py1), dim);
        pd->AddRectFilled(ImVec2(px1, py0), ImVec2(X, py1), dim);
        const float edge = S(18);   // soft dark rim inside the frame, interior stays clear
        pd->AddRectFilledMultiColor(ImVec2(px0, py0), ImVec2(px0 + edge, py1), rgb(kInk, .45f * pa), rgb(kInk, 0.f), rgb(kInk, 0.f), rgb(kInk, .45f * pa));
        pd->AddRectFilledMultiColor(ImVec2(px1 - edge, py0), ImVec2(px1, py1), rgb(kInk, 0.f), rgb(kInk, .45f * pa), rgb(kInk, .45f * pa), rgb(kInk, 0.f));
        pd->AddRect(ImVec2(px0, py0), ImVec2(px1, py1), rgb(0x0B0B0D, .85f * pa), 0.f, 0, S(3));
        pd->AddRect(ImVec2(px0 + S(3), py0 + S(3)), ImVec2(px1 - S(3), py1 - S(3)), rgb(kGold, .18f * pa), 0.f, 0, 1.f);
        frame_gold(pd, ImVec2(px0, py0), ImVec2(px1, py1), S(2.f), pa);
        pd->AddText(ImVec2(px0 + S(4), py0 - S(26)), rgb(kGold, pa), tr("PREVIEW"));   // title above the frame: the interior stays clear
        // control bar centred under the frame
        const float bw = std::clamp(S(620), S(360), std::max(S(360), X - W - S(40))), bh = barH;
        const float bx = std::clamp((px0 + px1 - bw) * .5f, W + S(20), std::max(W + S(20), X - bw - S(16)));
        const float by = std::min(py1 + barGap, H - bh - S(8));
        {
            const std::string err = g_pvErr;
            const std::string errTr = tr_msg(err);
            const char* sub = !g_pvAuto ? tr("preview camera off (checkbox on the left) - the frame still follows Kliff")
                            : !err.empty() ? errTr.c_str() : tracked ? tr("drag to turn  -  Q / E or right stick to orbit")
                            : tr("drag to turn  -  Q / E to orbit  -  (position not read: frame at the screen centre)");
            const ImVec2 ts = ImGui::CalcTextSize(sub);
            pd->AddText(ImVec2(std::max(W + S(20), (px0 + px1 - ts.x) * .5f), std::min(by + bh + S(4), H - ts.y - S(2))), rgb(kBone, .55f * pa), sub);
        }
        if (g_pvAuto && !g_pgConfirm) {
            // continuous orbit: Q / E keys, pad right stick X
            float spin = 0.f;
            if (ImGui::IsKeyDown(ImGuiKey_Q)) spin -= 1.f;
            if (ImGui::IsKeyDown(ImGuiKey_E)) spin += 1.f;
            { const float rs = ImGui::GetKeyData(ImGuiKey_GamepadRStickRight)->AnalogValue - ImGui::GetKeyData(ImGuiKey_GamepadRStickLeft)->AnalogValue;
              if (fabsf(rs) > .15f) spin += rs; }
            if (spin != 0.f) g_pvYawStep = g_pvYawStep.load() + spin * 1.8f * io.DeltaTime;
            if (g_pvTune.zoom_hold) {   // experiments only (the game rewrites the zoom fields; see PvTune)
                float zoom = 0.f; const ImVec2 mp = io.MousePos;
                if (io.MouseWheel != 0.f && mp.x > px0 && mp.x < px1 && mp.y > py0 && mp.y < py1 && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow))
                    g_pvZoomStep = g_pvZoomStep.load() - io.MouseWheel * 0.6f;
                { const float ry = ImGui::GetKeyData(ImGuiKey_GamepadRStickDown)->AnalogValue - ImGui::GetKeyData(ImGuiKey_GamepadRStickUp)->AnalogValue; if (fabsf(ry) > .2f) zoom += ry; }
                if (zoom != 0.f) g_pvZoomStep = g_pvZoomStep.load() + zoom * 4.f * io.DeltaTime;
            }
        }
        ImGui::SetNextWindowPos(ImVec2(bx, by));
        ImGui::SetNextWindowSize(ImVec2(bw, bh));
        ImGui::SetNextWindowBgAlpha(.82f * pa);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, rgbv(kInk, .82f * pa)); ImGui::PushStyleColor(ImGuiCol_Border, rgbv(kGold, .30f * pa));
        ImGui::PushStyleColor(ImGuiCol_Button, rgbv(0x15161A, .95f)); ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgbv(0x2A2618, .95f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, rgbv(0x3A321C)); ImGui::PushStyleColor(ImGuiCol_Text, rgbv(kBone));
        if (ImGui::Begin("##tm_preview_bar", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing)) {
            // 9 buttons = 14 width units (Face me + the 4 angle presets are double), 7 normal spacings + 1 group gap
            const float gapW = S(14), unit = (bw - S(24) - gapW - ImGui::GetStyle().ItemSpacing.x * 7) / 14.f, hgt = S(36);
            const float b = unit, bwide = unit * 2;
            ImGui::SetCursorPosY((bh - hgt) * .5f);
            ImGui::SetCursorPosX(S(12));
            const float k45 = 0.7853982f;
            if (!g_pvAuto) ImGui::BeginDisabled();
            if (ImGui::Button("<<##pv", ImVec2(b, hgt))) g_pvYawStep = g_pvYawStep.load() - 2.f * k45;
            ImGui::SameLine(); if (ImGui::Button("<##pv", ImVec2(b, hgt))) g_pvYawStep = g_pvYawStep.load() - k45 * .5f;
            ImGui::SameLine(); if (ImGui::Button(trl("Face me##pv").c_str(), ImVec2(bwide, hgt))) g_pvReq = 3;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Turn the camera so Kliff faces you"));
            ImGui::SameLine(); if (ImGui::Button(">##pv", ImVec2(b, hgt))) g_pvYawStep = g_pvYawStep.load() + k45 * .5f;
            ImGui::SameLine(); if (ImGui::Button(">>##pv", ImVec2(b, hgt))) g_pvYawStep = g_pvYawStep.load() + 2.f * k45;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Turn the camera around Kliff (the game camera; it goes back when you close this page)"));
            ImGui::SameLine(0, gapW);
            for (int i = 0; i < kPvNumPresets; ++i) {
                if (i) ImGui::SameLine();
                const bool on = g_pvFrame.load() == i;
                if (on) ImGui::PushStyleColor(ImGuiCol_Text, rgbv(kGoldHi));
                char id[128]; snprintf(id, sizeof id, "%s##pvf%d", tr(kPvPresets[i].label), i);
                if (ImGui::Button(id, ImVec2(bwide, hgt))) { g_pvFrame = i; g_pvReq = 4; }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip(tr("Camera angle: %s"), tr(kPvPresets[i].tip));
                if (on) ImGui::PopStyleColor();
            }
            if (!g_pvAuto) ImGui::EndDisabled();
        }
        ImGui::End();
        ImGui::PopStyleColor(6);
    }
    if (a < .2f) {   // peeking: only a faint backdrop + a hint, nothing covers the character
        ImGui::GetForegroundDrawList()->AddText(ImVec2(S(34), S(30)), rgb(kGold, .6f), tr("TRANSMOG  -  peek"));
        return true;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);

    ImGui::SetNextWindowPos(ImVec2(0, 0)); ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, rgbv(kBone)); ImGui::PushStyleColor(ImGuiCol_TextDisabled, rgbv(0x8C8676));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, rgbv(0x15161A, .9f)); ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, rgbv(0x202127, .9f));
    ImGui::PushStyleColor(ImGuiCol_Button, rgbv(0x15161A, .9f)); ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgbv(0x2A2618, .95f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, rgbv(0x3A321C)); ImGui::PushStyleColor(ImGuiCol_NavHighlight, rgbv(kGold));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, rgbv(0x3A3628)); ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, rgbv(kGold, .7f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_Header, rgbv(kGold, .18f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, rgbv(kGold, .28f)); ImGui::PushStyleColor(ImGuiCol_PopupBg, rgbv(0x0E0F12, .98f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f); ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(34), S(30))); ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(8), S(8)));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(10), S(7))); ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, S(6));
    ImGui::PushFont(g_font_body);
    bool open = true;
    const float kPageFont = 1.12f;   // 11-06: larger text like the 11-04 page
    ImGui::Begin("##transmog_page", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::SetWindowFontScale(kPageFont);

    // header
    if (g_font_title) ImGui::PushFont(g_font_title);
    ImGui::SetWindowFontScale(1.4f); ImGui::TextUnformatted(tr("TRANSMOG")); ImGui::SetWindowFontScale(kPageFont);
    if (g_font_title) ImGui::PopFont();
    if (page_dirty()) {   // 11-08: "not applied" badge next to the title
        const ImVec2 tmin = ImGui::GetItemRectMin(), tmax = ImGui::GetItemRectMax();
        const char* bt = tr("NOT APPLIED"); const ImVec2 bs = ImGui::CalcTextSize(bt);
        const ImVec2 b0(tmax.x + S(16), (tmin.y + tmax.y - bs.y) * .5f - S(4)), b1(b0.x + bs.x + S(16), b0.y + bs.y + S(8));
        dl->AddRectFilled(b0, b1, rgb(0x3A2E14, .95f)); frame_gold(dl, b0, b1, S(1.f), 1.f);
        dl->AddText(ImVec2(b0.x + S(8), b0.y + S(4)), rgb(kGoldHi), bt);
    }
    { const ImVec2 c = ImGui::GetCursorScreenPos(); dl->AddLine(ImVec2(c.x, c.y), ImVec2(c.x + S(150), c.y), rgb(kGold), S(1.5f));
      dl->AddLine(ImVec2(c.x + S(150), c.y), ImVec2(c.x + W - S(68), c.y), rgb(kGold, .25f), 1.f); }
    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::TextDisabled("%s", tr("Appearance   -   your gear keeps its stats"));
    ImGui::Dummy(ImVec2(0, S(6)));

    // slot tabs (worn item icons)
    const float tsz = S(64);
    for (int i = 0; i < kNumSlots; ++i) {
        if (i) ImGui::SameLine(0, S(12));
        ImGui::BeginGroup();
        const Worn* w = worn_for(kSlots[i].equip);
        char id[16]; sprintf_s(id, "slot%d", i);
        const auto it = w ? g_live.find(w->key) : g_live.end();
        const bool hid = it != g_live.end() && it->second.mode == "hidden";
        const std::string icon = it != g_live.end() && it->second.mode == "item" ? item_icon(type_of_key(it->second.donor)) : (w ? w->icon : std::string());
        if (tile(id, icon.c_str(), hid, g_pgSlot == i, tsz) == 1) { g_pgSlot = i; ImGui::SetScrollY(0); }
        if (w && !w->key.empty()) {   // 11-08: gold dot = this slot's pick differs from the applied look
            const auto e = g_pgEntry.find(w->key); const Look applied = e == g_pgEntry.end() ? Look{} : e->second;
            const auto k = g_pgKept.find(i);
            if (k != g_pgKept.end() && (k->second.mode != applied.mode || k->second.donor != applied.donor)) {
                const ImVec2 mx = ImGui::GetItemRectMax(), mn = ImGui::GetItemRectMin();
                dl->AddCircleFilled(ImVec2(mx.x - S(8), mn.y + S(8)), S(5), rgb(kGoldHi)); dl->AddCircle(ImVec2(mx.x - S(8), mn.y + S(8)), S(5), rgb(kInk), 0, S(1.5f));
            }
        }
        const ImVec2 ts = ImGui::CalcTextSize(tr(kSlots[i].name));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (tsz - ts.x) * .5f);
        ImGui::TextColored(g_pgSlot == i ? rgbv(kGoldHi) : rgbv(0x8C8676), "%s", tr(kSlots[i].name));
        ImGui::EndGroup();
    }
    // LB/RB switch slots
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1)) g_pgSlot = (g_pgSlot + kNumSlots - 1) % kNumSlots;
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1)) g_pgSlot = (g_pgSlot + 1) % kNumSlots;
    {   // 11-08: framing preset follows the slot tab (Helm = head, Chest/Gloves = upper body, Boots = feet, Cloak = full)
        static int lastSlot = -1;
        if (lastSlot != g_pgSlot) { if (lastSlot >= 0 && g_pvAuto && g_pvTune.auto_frame) { g_pvFrame = pv_preset_for_slot(g_pgSlot); g_pvReq = 4; } lastSlot = g_pgSlot; }
    }
    ImGui::Dummy(ImVec2(0, S(4)));

    const int s = g_pgSlot;
    const Worn* w = worn_for(kSlots[s].equip);
    const Look kept = g_pgKept.count(s) ? g_pgKept[s] : Look{};
    // 11-08 pad: X = Original, Y = Hidden for the current slot (a pick - Apply keeps it)
    if (w && !g_pgCompare && !g_pgConfirm) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false)) pick_look(s, Look{});
        else if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)) pick_look(s, Look{ "hidden", "" });
    }
    if (!w) ImGui::TextDisabled("%s", tr("Nothing worn in this slot."));
    else {
        ImGui::Text("%s", w->name.c_str());
        ImGui::SameLine(); ImGui::TextDisabled("   %s", tr("look:")); ImGui::SameLine();
        ImGui::TextColored(rgbv(kGoldHi), "%s", kept.mode == "hidden" ? tr("Hidden") : kept.mode == "item" ? item_name(type_of_key(kept.donor)).c_str() : tr("Original"));
    }
    // search + category
    ImGui::SetNextItemWidth(S(220)); ImGui::InputTextWithHint("##pgq", tr("Search..."), g_pgQ, sizeof g_pgQ);
    for (int c = 0; c < 6; ++c) {
        ImGui::SameLine(0, c ? S(4) : S(12));
        const bool on = g_pgCat == c;
        if (on) ImGui::PushStyleColor(ImGuiCol_Text, rgbv(kGoldHi));
        ImGui::PushID(c); const bool catClicked = ImGui::SmallButton(tr(kCatNames[c])); ImGui::PopID();
        if (catClicked) g_pgCat = c;
        if (on) { ImGui::PopStyleColor(); const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax(); dl->AddLine(ImVec2(a.x, b.y), b, rgb(kGold), S(1.5f)); }
    }

    // grid
    const float footer = S(172);   // two button rows + unsaved line + wrapped hint
    if (g_pgCompare) ImGui::BeginDisabled();
    ImGui::BeginChild("##pggrid", ImVec2(0, ImGui::GetContentRegionAvail().y - footer), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
    const float gap = S(8), availX = ImGui::GetContentRegionAvail().x - S(8);
    const int cols = std::clamp((int)((availX + gap) / (S(120) + gap)), 4, 7);   // 7 columns on a normal screen (11-04 look)
    const float gsz = std::floor((availX - gap * (cols - 1)) / cols);
    std::string hoverKey; std::string hoverName; int n = 0;
    auto next = [&]() { if (n % cols) ImGui::SameLine(0, gap); ++n; };
    if (w) {
        next(); { const int r = tile("orig", w->icon.c_str(), false, kept.mode.empty(), gsz);
            if (r == 1) pick_look(s, Look{});
            else if (r == 2) { hoverKey = "\x01orig"; hoverName = std::string(tr("Original")) + " - " + w->name; } }
        next(); { const int r = tile("hid", nullptr, true, kept.mode == "hidden", gsz);
            if (r == 1) pick_look(s, Look{ "hidden", "" });
            else if (r == 2) { hoverKey = "\x01hid"; hoverName = tr("Hidden"); } }
        std::string q = g_pgQ; for (auto& c : q) c = (char)tolower((unsigned char)c);
        auto it = g_cat.find(kSlots[s].equip);
        if (it != g_cat.end()) for (auto& c : it->second) {
            if (g_pgCat && cat_of(c.key) != g_pgCat) continue;
            if (!body_fits(c, g_pgAllBodies)) continue;
            if (!q.empty()) { std::string t = c.name + " " + c.key; for (auto& ch : t) ch = (char)tolower((unsigned char)ch); if (t.find(q) == std::string::npos) continue; }
            next();
            const int r = tile(c.key.c_str(), c.icon.c_str(), false, kept.mode == "item" && kept.donor == c.key, gsz);
            if (r == 1) pick_look(s, Look{ "item", c.key });
            else if (r == 2) { hoverKey = c.key; hoverName = c.name; }
        }
        if (!g_catReady) ImGui::TextDisabled("%s", tr("Reading the item table..."));
    }
    ImGui::EndChild();
    if (g_pgCompare) ImGui::EndDisabled();

    // hover = live preview (debounced); leaving = back to the kept look
    if (peek || g_pgCompare || g_pgConfirm) hoverKey.clear();
    if (!hoverKey.empty()) { if (hoverKey != g_pgHoverKey || g_pgHoverSlot != s) { g_pgHoverKey = hoverKey; g_pgHoverSlot = s; g_pgHoverAt = now; } g_pgLeftAt = 0; }
    else if (!g_pgHoverKey.empty()) { g_pgHoverKey.clear(); g_pgLeftAt = now; }
    if (w && !g_pgHoverKey.empty() && g_pgHoverSlot == s && now - g_pgHoverAt > 380 && g_pgShown != g_pgHoverKey) {
        Look L = g_pgHoverKey == "\x01orig" ? Look{} : g_pgHoverKey == "\x01hid" ? Look{ "hidden", "" } : Look{ "item", g_pgHoverKey };
        const bool same = L.mode == kept.mode && L.donor == kept.donor;
        if (!same) { show_look(s, L, false); g_pgShown = g_pgHoverKey; g_pgShownSlot = s; }
    }
    if (g_pgHoverKey.empty() && !g_pgShown.empty() && g_pgLeftAt && now - g_pgLeftAt > 300) {
        if (g_pgShownSlot >= 0) show_look(g_pgShownSlot, g_pgKept[g_pgShownSlot], false);
        g_pgShown.clear(); g_pgShownSlot = -1;
    }

    // name strip
    { const ImVec2 c = ImGui::GetCursorScreenPos(); dl->AddLine(c, ImVec2(c.x + W - S(68), c.y), rgb(kGold, .25f), 1.f); }
    ImGui::Dummy(ImVec2(0, S(2)));
    if (!hoverName.empty()) ImGui::TextColored(rgbv(kGoldHi), "%s", hoverName.c_str()); else ImGui::TextDisabled("%s", g_pgMsg.empty() ? tr("Hover to preview, click to keep.") : tr_msg(g_pgMsg).c_str());

    // presets
    ImGui::SetNextItemWidth(S(170));
    if (ImGui::BeginCombo("##pgpre", tr("Outfits..."))) {
        for (auto& [name, v] : g_presets.items()) if (ImGui::Selectable(name.c_str())) {
            auto want = looks_from(v); std::string e; sync_rows(want, e); g_live = want; refresh_all_worn();   // pending until Apply
            for (int i = 0; i < kNumSlots; ++i) g_pgKept[i] = kept_for(i);
            g_pgMsg = e.empty() ? "Outfit \"" + name + "\" on - press Apply to keep it" : e;
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(); ImGui::SetNextItemWidth(S(150)); ImGui::InputTextWithHint("##pgpn", tr("Outfit name"), g_pgPreset, sizeof g_pgPreset);
    ImGui::SameLine(); if (ImGui::Button(trl("Save outfit###pgsave").c_str()) && g_pgPreset[0]) { g_presets[g_pgPreset] = looks_json(g_live); save_cfg(); g_pgMsg = std::string("Saved outfit \"") + g_pgPreset + "\""; }
    // buttons
    if (ImGui::Button(trl("Revert###pgrevert").c_str(), ImVec2(S(110), 0))) {
        g_pgShown.clear(); g_pgShownSlot = -1; g_pgHoverKey.clear(); if (g_pgCompare) g_pgCompare = false;
        page_back_to_entry("Revert"); g_pgMsg = "Back to the applied looks";
    }
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, rgbv(0x3A2E14)); ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgbv(0x5A4720));
    const bool dirty = page_dirty();
    auto apply_now = [&]() {
        if (!g_pgShown.empty() && g_pgShownSlot >= 0) { show_look(g_pgShownSlot, g_pgKept[g_pgShownSlot], false); g_pgShown.clear(); g_pgShownSlot = -1; }   // never apply a hover
        if (g_pgCompare) { for (int i = 0; i < kNumSlots; ++i) show_look(i, g_pgKept[i], false); g_pgCompare = false; }
        g_saved = g_live; save_cfg(); g_pgEntry = g_live; open = false; g_pgConfirm = false; log("[transmog] page: Apply - looks saved");
    };
    if (ImGui::Button(dirty ? trl("Apply *###pgapply").c_str() : trl("Apply###pgapply").c_str(), ImVec2(S(130), 0))) apply_now();
    ImGui::PopStyleColor(2);
    ImGui::SameLine(); if (ImGui::Button(trl("Close###pgclose").c_str(), ImVec2(S(110), 0))) { if (dirty) g_pgConfirm = true; else open = false; }
    // second row (11-06: the single row was clipped on the right)
    if (g_pgCompare) { ImGui::PushStyleColor(ImGuiCol_Button, rgbv(0x3A2E14)); ImGui::PushStyleColor(ImGuiCol_Text, rgbv(kGoldHi)); }
    if (ImGui::Button(g_pgCompare ? trl("Compare: original###pgcmp").c_str() : trl("Compare###pgcmp").c_str(), ImVec2(S(150), 0))) {
        g_pgCompare = !g_pgCompare;
        if (!g_pgShown.empty() && g_pgShownSlot >= 0) { g_pgShown.clear(); g_pgShownSlot = -1; g_pgHoverKey.clear(); }
        for (int i = 0; i < kNumSlots; ++i) if (!g_pgKept[i].mode.empty()) show_look(i, g_pgCompare ? Look{} : g_pgKept[i], false);
    }
    if (g_pgCompare) ImGui::PopStyleColor(2);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Switch the character between your original gear and the picked looks."));
    ImGui::SameLine(); if (ImGui::Checkbox(trl("Show all bodies###pgbodies").c_str(), &g_pgAllBodies)) { g_anyBody = g_pgAllBodies; page_cfg_save(); }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Off: only looks made for this character's body (female pieces don't show on Kliff/Oongka)."));
    ImGui::SameLine(); { bool pv = g_pvAuto;   // 11-08: the preview camera (v2 framing) - replaces the dead dye-camera checkbox
        if (ImGui::Checkbox(trl("Preview camera###pgpvcam").c_str(), &pv)) { g_pvAuto = pv; page_cfg_save(); if (pv) { g_pvFrame = g_pvTune.auto_frame ? pv_preset_for_slot(g_pgSlot) : 0; g_pvReq = 1; } else g_pvReq = 2; } }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Frames Kliff in the preview window (the game camera; it goes back exactly when you close this page)."));
    if (dirty) ImGui::TextColored(rgbv(kGoldHi), "%s", tr("Unsaved changes - Apply to keep them, Close / Revert to undo"));
    ImGui::PushStyleColor(ImGuiCol_Text, rgbv(0x8C8676));
    ImGui::TextWrapped(tr("Alt / LT peek    Drag right side = turn    Q E / right stick orbit    X Original  Y Hidden    LB RB slot    Esc / B close    %s toggles this page"), g_pgKey == VK_F9 ? "F9" : tr("hotkey"));
    ImGui::PopStyleColor();
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
        if (g_pgConfirm) g_pgConfirm = false;          // Esc on the question = keep editing
        else if (dirty) g_pgConfirm = true;            // unapplied picks: ask first
        else open = false;
    }

    ImGui::End();
    if (g_pgConfirm && open) {   // 11-08: "discard unapplied changes?" box over the page
        ImGui::SetNextWindowPos(ImVec2(W * .5f, H * .5f), ImGuiCond_Always, ImVec2(.5f, .5f));
        ImGui::SetNextWindowSize(ImVec2(std::min(S(560), W - S(40)), 0));
        ImGui::SetNextWindowFocus();
        ImGui::PushStyleColor(ImGuiCol_WindowBg, rgbv(0x0E0F12, .98f)); ImGui::PushStyleColor(ImGuiCol_Border, rgbv(kGold, .6f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, S(1.f)); ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(26), S(22)));
        if (ImGui::Begin("##tm_confirm", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::SetWindowFontScale(kPageFont);
            ImGui::TextColored(rgbv(kGoldHi), "%s", tr("Keep your new looks?"));
            ImGui::Dummy(ImVec2(0, S(2)));
            ImGui::TextWrapped("%s", tr("You picked looks you haven't applied. Apply keeps them; Discard puts your applied looks back."));
            ImGui::Dummy(ImVec2(0, S(6)));
            ImGui::PushStyleColor(ImGuiCol_Button, rgbv(0x3A2E14)); ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgbv(0x5A4720));
            if (ImGui::Button(trl("Apply and close###cfapply").c_str(), ImVec2(S(170), 0))) apply_now();
            ImGui::PopStyleColor(2);
            ImGui::SameLine(); if (ImGui::Button(trl("Discard###cfdiscard").c_str(), ImVec2(S(120), 0))) { g_pgConfirm = false; open = false; }
            ImGui::SameLine(); if (ImGui::Button(trl("Keep editing###cfkeep").c_str(), ImVec2(S(150), 0))) g_pgConfirm = false;
        }
        ImGui::End();
        ImGui::PopStyleVar(2); ImGui::PopStyleColor(2);
    }
    ImGui::PopFont(); ImGui::PopStyleVar(7); ImGui::PopStyleColor(16);
    if (!open) page_close_now(visible);
    return true;
}
}  // namespace

bool transmog_page_draw(bool* visible) {   // panel.cpp calls this first: true = the page drew instead of the trainer window
    if (WB_PUBLIC) return false;           // public build: Transmog page off until the real transmog + dye system
    const bool drew = page_draw_impl(visible);
    // 11-06 11:05 mouse lock: the page edge lives in a shared mapping that survives hot reloads; whenever the page is NOT the
    // thing on screen (main trainer window), clear it every frame so the host never starts a camera drag over the trainer.
    if (!drew || !g_pgOpen) overlay_set_page_edge(0);
    return drew;
}
bool transmog_page_open() { return g_pgOpen.load(); }
void transmog_page_hotkey() {   // game thread: hotkey edge + camera requests
    static bool was = false; static bool loaded = false;
    if (!loaded) { loaded = true; std::lock_guard<std::recursive_mutex> lk(g_m); page_cfg_load(); }
    const bool fg = [] { DWORD pid = 0; HWND w = GetForegroundWindow(); if (w) GetWindowThreadProcessId(w, &pid); return pid == GetCurrentProcessId(); }();
    const bool down = !WB_PUBLIC && fg && g_pgKey > 0 && (GetAsyncKeyState(g_pgKey) & 0x8000) != 0;
    if (down && !was) { if (g_pgOpen) g_pgReq = 3; else { g_pgReq = 1; overlay_set_visible(true); } }   // 3 = ask first if picks aren't applied
    was = down;
    pv_tick();
    if (g_pgOpen && !overlay_visible() && !g_pgReq.load()) { std::lock_guard<std::recursive_mutex> lk(g_m); page_close_now(nullptr); }   // trainer key closed it
    cam_tick();
}
json transmog_page_call(const json& a) {
    const std::string act = a.value("action", a.value("open", true) ? std::string("open") : std::string("close"));
    if (a.value("camera", false)) return fail("NOT_AVAILABLE", "preview camera is disabled: the dye-house camera call faulted inside the game on every try (14:35-14:41)");
    if (a.contains("all_bodies")) { std::lock_guard<std::recursive_mutex> lk(g_m); g_pgAllBodies = a.value("all_bodies", false); g_anyBody = g_pgAllBodies; page_cfg_save(); }
    if (a.contains("key")) { std::lock_guard<std::recursive_mutex> lk(g_m); g_pgKey = a.value("key", VK_F9); page_cfg_save(); }
    if (a.contains("preview")) { std::lock_guard<std::recursive_mutex> lk(g_m); g_pvAuto = a.value("preview", true); page_cfg_save();
                                 if (g_pgOpen) { if (g_pvAuto) { g_pvFrame = g_pvTune.auto_frame ? pv_preset_for_slot(g_pgSlot) : 0; g_pvReq = 1; } else g_pvReq = 2; } }
    if (a.contains("tune")) { std::lock_guard<std::recursive_mutex> lk(g_m); pv_tune_apply(g_pvTune, a["tune"]); page_cfg_save(); }   // live fix of a guessed field
    try {
        if (a.contains("orbit")) g_pvYawStep = g_pvYawStep.load() + (float)a["orbit"].get<double>();   // radians, relative
        if (a.contains("yaw")) g_pvYawSet = (float)a["yaw"].get<double>();                              // radians, absolute
        if (a.contains("zoom")) g_pvZoomSet = std::clamp((float)a["zoom"].get<double>(), kPvZoomMin, kPvZoomMax);   // 0 in .. 8 out
        if (a.contains("zoom_step")) g_pvZoomStep = g_pvZoomStep.load() + (float)a["zoom_step"].get<double>();
    } catch (...) { return fail("BAD_ARGS", "orbit / yaw / zoom / zoom_step must be numbers"); }
    if (a.contains("frame")) {
        const int fi = a["frame"].is_string() ? pv_preset_index(a["frame"].get<std::string>()) : -1;
        if (fi < 0) return fail("BAD_ARGS", "frame: level | above | below | feet");
        g_pvFrame = fi; g_pvReq = 4;
    }
    if (a.value("reset_view", false) || a.value("face", false)) g_pvReq = 3;   // Kliff faces the camera + slot framing
    if (act == "open") { g_pgReq = 1; overlay_set_visible(true); }
    else if (act == "close") g_pgReq = 2;
    else if (act != "status") return fail("BAD_ARGS", "action: open | close | status (+ key vk, preview bool, orbit/yaw radians, zoom 0..8, zoom_step, frame level|above|below|feet, face, reset_view, tune{...})");
    json pv = { {"on", g_pvAuto}, {"saved", g_pvSaved.load()}, {"writes", g_pvWrites.load()}, {"error", g_pvErr}, {"tune", pv_tune_json(g_pvTune)},
                {"restore_pending", g_pvRestoreUntil != 0} };
    { std::lock_guard<std::mutex> lk(g_pvStM); pv["live"] = g_pvSt; }
    return ok({ {"open", g_pgOpen.load()}, {"requested", act}, {"camera_wanted", g_pgCamWanted}, {"camera_on", g_camIn.load()}, {"camera_error", g_camErr}, {"key", g_pgKey},
                {"confirm_open", g_pgConfirm}, {"preview", pv} },
              act == "open" ? "opening the Transmog page (draws on the next frame)" : act == "close" ? "closing" : "status");
}
void transmog_page_off() {   // reload / panic: leave the camera, close the page
    if (g_camIn) { std::string w; cam_seh(2, w); g_camIn = false; }
    if (g_pvSaved) { g_pvReq = 2; g_pvYawStep = 0.f; g_pvZoomStep = 0.f; pv_tick(); }   // every camera field back (reload / panic)
    g_pgOpen = false; g_pgReq = 0;
}

// ------------------------------------------------------------------ panel: Items > TRANSMOG
json ui_panel_call(const std::string& fn, const json& a);   // uipanel.cpp
void draw_transmog() {
    using namespace ui;
    static ULONGLONG t0 = 0; static json st; static int sel = 0; static char q[64] = ""; static json looks; static std::string lastq = "~"; static int lastSel = -1; static std::string msg;
    const ULONGLONG now = GetTickCount64();
    if (now - t0 > 1000) { t0 = now; st = transmog_call("transmog.status", json::object()).value("data", json::object()); }
    label(tr("Transmog - your own looks (no other modder's code)"));
    if (primary(tr("Open Transmog page"), S(220))) transmog_page_call({ {"action", "open"} });
    ImGui::SameLine(); ImGui::TextDisabled("%s", tr("game-style page, works anywhere (also F9)"));
    {   // TEST: open the game's own Dye / Barber page with no NPC (uipanel.cpp)
        static std::string pmsg;
        if (ghost(tr("Open Dye page (test)"), S(200))) pmsg = ui_panel_call("ui.open_panel", { {"name", "DyeView"} }).value("message", std::string());
        ImGui::SameLine();
        if (ghost(tr("Open Barber page (test)"), S(200))) pmsg = ui_panel_call("ui.open_panel", { {"name", "BarberShopView"} }).value("message", std::string());
        if (!pmsg.empty()) ImGui::TextDisabled("%s", tr_msg(pmsg).c_str());
    }
    ImGui::TextDisabled("%s", tr("Pick a slot, then a look. The item keeps its stats. Re-equip the piece to see the new look."));
    const json bar = st.value("barber", json::object());
    bool bon = bar.value("wanted", false);
    if (ImGui::Checkbox(tr("Barber tab (experimental): adds a Transmog part to the game's barber page"), &bon)) {
        json r = transmog_call("transmog.barber", { {"on", bon} }); msg = r.value("message", std::string());
    }
    if (!bar.value("error", std::string()).empty()) ImGui::TextColored(rgbv(0xE0A040), "%s", tr_msg(bar.value("error", std::string())).c_str());
    if (!msg.empty()) ImGui::TextDisabled("%s", tr_msg(msg).c_str());
    for (int i = 0; i < kNumSlots; ++i) { if (i) ImGui::SameLine(); ImGui::PushID(i); if (chip(tr(kSlots[i].name), sel == i)) sel = i; ImGui::PopID(); }
    const json worn = st.value("worn", json::array());
    const json* w = nullptr; for (auto& x : worn) if (x.value("equip_type", -1) == kSlots[sel].equip) { w = &x; break; }
    if (!w) ImGui::TextDisabled("%s", tr("Nothing worn in this slot (or equipment not read yet)."));
    else {
        ImGui::Text(tr("Wearing: %s"), w->value("name", std::string()).c_str());
        if (w->contains("look")) { const json& L = (*w)["look"]; ImGui::SameLine(); ImGui::TextColored(rgbv(0x60C080), "  %s %s", tr("look:"), L.value("mode", std::string()) == "hidden" ? tr("Hidden") : L.value("donor_name", std::string()).c_str()); }
        if (ghost(tr("Original"))) msg = transmog_call("transmog.preview", { {"slot", sel}, {"original", true}, {"save", true} }).value("message", std::string());
        ImGui::SameLine(); if (ghost(tr("Hidden"))) msg = transmog_call("transmog.preview", { {"slot", sel}, {"hidden", true}, {"save", true} }).value("message", std::string());
    }
    ImGui::SetNextItemWidth(-1); ImGui::InputTextWithHint("##tmq", tr("Search looks..."), q, sizeof q);
    if (lastq != q || lastSel != sel || looks.is_null() || now % 3000 < 20) {
        json r = transmog_call("transmog.list", { {"slot", sel}, {"q", q}, {"max", 300} });
        if (r.value("ok", false)) { looks = r["data"].value("looks", json::array()); lastq = q; lastSel = sel; }
        else looks = json::array();
    }
    ImGui::BeginChild("##tmlist", ImVec2(0, S(300)), ImGuiChildFlags_Borders);
    if (looks.empty()) ImGui::TextDisabled("%s", st.value("catalog_ready", false) ? tr("No looks match.") : tr("Reading the item table..."));
    for (auto& L : looks) {
        char l[200]; sprintf_s(l, "%s##tm%d", L.value("name", std::string()).c_str(), L.value("type", 0));
        if (ImGui::Selectable(l, false) && w) msg = transmog_call("transmog.preview", { {"slot", sel}, {"item", L.value("key", std::string())}, {"save", true} }).value("message", std::string());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L.value("key", std::string()).c_str());
    }
    ImGui::EndChild();
    if (ghost(tr("Clear all looks"))) msg = transmog_call("transmog.clear", { {"all", true} }).value("message", std::string());
}

// ------------------------------------------------------------------ APPEARANCE PAGE (2026-11-27)
// RipXic: one plain page inside the trainer (like the Dragon's Dogma 2 transmog window) instead of the game-style F9 page.
// Left: the five armor slots with what you wear and the look on it. Right: LOOK (search + icon grid, own look, hide) and
// COLOR (the dye editor for that worn piece, dye_tab.cpp). Bottom: outfits (save / wear / delete all five looks at once).
// Everything goes through transmog_call (the same doorway the AI uses) and the Dye module.
bool draw_dye_for_tag(uint16_t tag);   // dye_tab.cpp
static void appearance_outfits(json& presets, std::string& msg, ULONGLONG& t0) {
    using namespace ui;
    static char outfit[48] = "My outfit";
    ImGui::Spacing();
    label(tr("Outfits - save all five looks and wear them again later"));
    ImGui::SetNextItemWidth(S(200)); ImGui::InputText("##apout", outfit, sizeof outfit); ImGui::SameLine();
    if (primary(tr("Save outfit"), S(140))) { msg = transmog_call("transmog.save", { {"name", std::string(outfit)} }).value("message", std::string()); t0 = 0; }
    ImGui::SameLine();
    if (ghost(tr("All slots to own look"), S(190))) msg = transmog_call("transmog.clear", { {"all", true} }).value("message", std::string());
    if (!presets.is_object()) return;
    std::string del;
    for (auto it = presets.begin(); it != presets.end(); ++it) {
        ImGui::PushID(it.key().c_str());
        ImGui::BulletText("%s", it.key().c_str()); ImGui::SameLine();
        if (ImGui::SmallButton(tr("Wear"))) msg = transmog_call("transmog.load", { {"name", it.key()} }).value("message", std::string());
        ImGui::SameLine();
        if (ImGui::SmallButton(tr("Delete"))) del = it.key();
        ImGui::PopID();
    }
    if (!del.empty()) { msg = transmog_call("transmog.delete_preset", { {"name", del} }).value("message", std::string()); t0 = 0; }
}

void draw_appearance_page() {
    using namespace ui;
    static ULONGLONG t0 = 0, tl = 0; static json st, presets = json::object();
    static int sel = 1, mode = 0, lastSel = -1; static char q[64] = ""; static bool allBodies = false, lastAll = false;
    static json looks = json::array(); static std::string lastq = "~", msg;
    static std::map<std::string, std::string> iconOf;   // look key -> icon (for the slot list)
    const ULONGLONG now = GetTickCount64();
    if (now - t0 > 700) {
        t0 = now; st = transmog_call("transmog.status", json::object()).value("data", json::object());
        presets = transmog_call("transmog.presets", json::object()).value("data", json::object());
    }
    const json live = st.value("live_refresh", json::object()), pws = st.value("wrapper_swap", json::object()), vis = st.value("hidden_parts", json::object());
    const bool liveOk = live.value("ready", false), hideOk = vis.value("state", 0) > 0, catOk = st.value("catalog_ready", false);

    // status
    pill(liveOk ? tr("Looks change at once") : tr("Looks show after a re-equip"), liveOk ? kGreen : kAmber); ImGui::SameLine(0, S(6));
    pill(catOk ? tr("Look list ready") : tr("Reading the item table"), catOk ? kBlue : kAmber); ImGui::SameLine(0, S(6));
    pill(trinity::game::Dye::Ready() ? tr("Dye ready") : tr("Dye waiting"), trinity::game::Dye::Ready() ? kGreen : kAmber);
    if (!liveOk && !live.value("error", std::string()).empty()) ImGui::TextColored(rgbv(0xE0A040), "%s", tr_msg(live.value("error", std::string())).c_str());
    if (!pws.value("ready", false) && !pws.value("error", std::string()).empty()) ImGui::TextColored(rgbv(0xE0A040), "%s", tr_msg(pws.value("error", std::string())).c_str());
    ImGui::TextDisabled("%s", tr("Pick a slot on the left. Looks keep your item's stats. Colors are the game's own dye and stay in your save."));

    const json worn = st.value("worn", json::array());
    auto worn_for_slot = [&](int s) -> const json* { for (auto& x : worn) if (x.value("equip_type", -1) == kSlots[s].equip) return &x; return nullptr; };

    const float avail = ImGui::GetContentRegionAvail().x, leftW = std::min(S(300), avail * .38f), rowH = S(58);
    // ---- left: slots
    ImGui::BeginChild("##apslots", ImVec2(leftW, rowH * kNumSlots + S(16)), ImGuiChildFlags_Borders);
    for (int s = 0; s < kNumSlots; ++s) {
        const json* w = worn_for_slot(s);
        ImGui::PushID(s);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##slot", sel == s, 0, ImVec2(0, rowH - S(4)))) sel = s;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float ic = rowH - S(10);
        const ImVec2 ia(p.x + S(2), p.y + S(2)), ib(p.x + S(2) + ic, p.y + S(2) + ic);
        tile_bg(dl, ia, ib, false);
        std::string lookName; bool hasLook = false, hidden = false;
        if (w && w->contains("look")) {
            const json& L = (*w)["look"]; hasLook = true; hidden = L.value("mode", std::string()) == "hidden";
            lookName = hidden ? tr("Hidden") : L.value("donor_name", std::string());
        }
        if (w) {
            std::string icon = w->value("icon", std::string());
            if (hasLook && !hidden) { auto f = iconOf.find((*w)["look"].value("donor", std::string())); if (f != iconOf.end()) icon = f->second; }
            if (hidden) hidden_glyph(dl, ImVec2(ia.x + S(5), ia.y + S(5)), ImVec2(ib.x - S(5), ib.y - S(5)), rgb(ui::kBone, .85f));
            else if (!icon.empty()) trinity::ui::DrawItemIcon(dl, icon.c_str(), ImVec2(ia.x + S(4), ia.y + S(4)), ImVec2(ib.x - S(4), ib.y - S(4)));
        }
        if (hasLook) frame_gold(dl, ImVec2(ia.x + 1, ia.y + 1), ImVec2(ib.x - 1, ib.y - 1), S(1.5f), 1.f);
        const float tx = ib.x + S(8);
        dl->PushClipRect(ImVec2(tx, p.y), ImVec2(p.x + leftW - S(10), p.y + rowH), true);
        dl->AddText(ImVec2(tx, p.y + S(3)), rgb(ui::kGoldHi), tr(kSlots[s].name));
        dl->AddText(ImVec2(tx, p.y + S(21)), rgb(ui::kBone, .75f), w ? w->value("name", std::string()).c_str() : tr("(nothing worn)"));
        if (hasLook) dl->AddText(ImVec2(tx, p.y + S(38)), rgb(ui::kGreen), (std::string(tr("Look:")) + " " + lookName).c_str());
        dl->PopClipRect();
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::SameLine();

    // ---- right: the selected slot
    ImGui::BeginChild("##apedit", ImVec2(0, S(560)), ImGuiChildFlags_Borders);
    const json* w = worn_for_slot(sel);
    ImGui::TextUnformatted(tr(kSlots[sel].name));
    if (!w) ImGui::TextDisabled("%s", tr("Nothing worn in this slot - put a piece on first."));
    else {
        ImGui::SameLine(); ImGui::TextDisabled("%s", w->value("name", std::string()).c_str());
        const char* modes[] = { tr("LOOK"), tr("COLOR") };
        ui::tabs(modes, 2, &mode);
        if (mode == 1) {
            if (w->contains("look") && (*w)["look"].value("mode", std::string()) == "item")
                ImGui::TextColored(rgbv(0xE0A040), "%s", tr("This slot shows another look. Colors change your real item; you see them when the slot is back to its own look."));
            draw_dye_for_tag((uint16_t)w->value("tag", 0xFFFF));
        } else {
            if (ghost(tr("Own look"), S(120))) msg = transmog_call("transmog.preview", { {"slot", sel}, {"original", true}, {"save", true} }).value("message", std::string());
            ImGui::SameLine();
            ImGui::BeginDisabled(!hideOk);
            if (ghost(tr("Hide"), S(120))) msg = transmog_call("transmog.preview", { {"slot", sel}, {"hidden", true}, {"save", true} }).value("message", std::string());
            ImGui::EndDisabled();
            if (!hideOk && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", tr("Hiding a piece does not work on this game version yet."));
            ImGui::SameLine(); ImGui::Checkbox(tr("Show looks made for other bodies"), &allBodies);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Most NPC outfits have no model for your character and show up as a plain shirt."));
            ImGui::SetNextItemWidth(-1); ImGui::InputTextWithHint("##apq", tr("Search looks..."), q, sizeof q);
            if (lastq != q || lastSel != sel || lastAll != allBodies || now - tl > 3000) {
                tl = now;
                json r = transmog_call("transmog.list", { {"slot", sel}, {"q", std::string(q)}, {"max", 600}, {"all_bodies", allBodies} });
                if (r.value("ok", false)) { looks = r["data"].value("looks", json::array()); lastq = q; lastSel = sel; lastAll = allBodies; }
                else looks = json::array();
                for (auto& L : looks) iconOf[L.value("key", std::string())] = L.value("icon", std::string());
            }
            if (!msg.empty()) ImGui::TextDisabled("%s", tr_msg(msg).c_str());
            const std::string cur = w->contains("look") ? (*w)["look"].value("donor", std::string()) : std::string();
            const float tsz = S(64), gap = S(6);
            ImGui::BeginChild("##aplooks", ImVec2(0, 0), ImGuiChildFlags_None);
            if (looks.empty()) ImGui::TextDisabled("%s", catOk ? tr("No looks match.") : tr("Reading the item table..."));
            const int perRow = std::max(1, (int)((ImGui::GetContentRegionAvail().x + gap) / (tsz + gap)));
            int k = 0;
            for (auto& L : looks) {
                const std::string key = L.value("key", std::string());
                if (k % perRow) ImGui::SameLine(0, gap);
                ++k;
                const int t = tile(key.c_str(), L.value("icon", std::string()).c_str(), false, key == cur, tsz);
                if (t == 2) ImGui::SetTooltip("%s", L.value("name", std::string()).c_str());
                if (t == 1) msg = transmog_call("transmog.preview", { {"slot", sel}, {"item", key}, {"save", true} }).value("message", std::string());
            }
            ImGui::EndChild();
        }
    }
    ImGui::EndChild();
    appearance_outfits(presets, msg, t0);
}

} // namespace wb
