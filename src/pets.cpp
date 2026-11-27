// Crimson Bridge - pets: "Add pet" through the game's OWN grant path (hand-written client module, hot-reloadable).
// Research: analysis\pets\REPORT.md section 4 (b) + live10/live11 (read-only, exe 1.0.0.3479).
//
// How it works:
//   A carrier item's use runs a DropSet whose Mercenary entry hires one CharacterInfo row into the clan.
//   DropSetInfo row (global game+0x71BCC70 on 3479, FindTableGlobal("dropsetinfo") first):
//     +0x08 u32 row key, +0xD0 u8 "has mercenary" (1), +0xD8 u32 mercenary CharacterInfo KEY. Row size 0xE0.
//     Verified live: DropSet_Pet_Phoenix (170506) +0xD8 = 1001618, Drops_Ocean_Parrot_PetBox (1016669) +0xD8 = 30082.
//   pets.grant temporarily points that +0xD8 key at the chosen Pet row (one 4-byte gated_write, original kept), adds ONE
//   carrier item with the proven Inventory::AddItem path, and arms a watch. RipXic uses the item; the game's own
//   drop -> hire code makes the clan record, MercenaryNo and save entry itself. Nothing in the clan / save is written here.
//   The original key is put back as soon as the clan gains a record of the chosen row (or the phoenix, if the game
//   cached the drop), after 10 minutes, if the item add fails, and on every off path (engine_all_off / engine_retire).
// Carriers: "sigil" = Sigil of Solidarity (Phoenix) Pet_Phoenix_Amulet (type 2800; its use also casts the skill
//   Active_Hire_Pet_Phoenix_Amulet) - default. "chest" = Chitty-Chatty Companion Chest Item_Ocean_Parrot_PetBox (type 6122,
//   use = drop set only, but it is a DLC01 reward item: usability without the DLC is NOT verified).
// Guards: verified build 3479; target must be MercenaryInfo category "Pet" (CharacterInfo +0xA6); BlackWolf / placed town
//   uniques / NPC-quest variants blocked; legendary Phoenix / unique Macaw / Iron Eagle allowed with a warning; a row the
//   clan already holds is refused (allow_duplicate:true lets a generic non-unique breed through).
// DIRECT carrier (default, 2026-11-02, analysis\pets\REPORT.md section 8): no item at all. The game's own server function
//   ServerMercenaryClan::DropDefaultMercenary (game+0x2E33160 on 3479, (clan, &err)) hires the CharacterInfo ROW stored in the
//   shared static config u16 [[[[game+0x71B6FE8]]+8]+0x28]+0x10A (live = 13, the default mercenary he already owns) through the
//   same core the taming hire uses (0x29AC5F0). It needs a SERVER worker thread (per-thread scratch pool [tls+0x250] and TLS byte
//   0x1EB = 1; live 2026-11-02: only 3 worker threads have it, the hkMoveUpdate game thread does NOT). So the request is fired from
//   small MinHook detours on server-side handlers (installed lazily on the first direct request): the GamePlay/User once-timer
//   process repeat-timer handlers (0x29AB930 / 0x29AB900) and the TrocTrMoveActorReq decoder (0x2BE6DD0). After the original runs,
//   the detour fires the queued request if THIS thread has the pool and 0x1EB = 1. There we borrow that u16 for ONE call: save, write the pet row, switch the thread's realm flag to server (exactly like the proven
//   Inventory add path), call, restore realm + u16 in __finally. The game refuses rows the clan already owns (err 0, nothing).
// AI doorway: ENGINE.CALL pets.list {q, max, all} | pets.grant {row|key, carrier direct|sigil|chest, allow_duplicate} |
//   pets.status | pets.cancel (restore now) | pets.restore (force both carriers back to vanilla) |
//   pets.dropset_probe {key} (READ-ONLY: a DropSetInfo row's mercenary entry) | pets.direct_probe (READ-ONLY: direct path checks).
// EXPERIMENTAL (2026-11-02): pets.list_all {q, group pet|mounts|dragons|other, max, blocked} | pets.grant_any {row|key, ack} |
//   pets.release {row|key, confirm:true} (game's own FireMercenary). Guard save backup before every grant_any / release.
#include "common.h"
#include "MinHook.h"
#include "imgui.h"
#include "ui_kit.h"
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <algorithm>
#include "trinity/game/inventory.h"
#include "trinity/game/player.h"

namespace wb {
std::string game_build_id();

// 3479 offsets, translated by field name on newer games (heal.cpp heal_fo). DropSetInfo: the hired pet sits in the drop set's
// first entry - inline in the row up to 3576 (+0xD0 flag, +0xD8 CharacterInfo key), on 3840 the row's list holds pointers to the
// entries ([[row+0x18]] = first entry: +0x78 flag, +0x80 key; live-measured on DropSet_Pet_Phoenix / Drops_Ocean_Parrot_PetBox).
#define kDS_Key (heal_fo("DropSetInfo", 0x08))
static uintptr_t ds_entry(uintptr_t r) {   // where the merc flag / key are counted from
    if (!tbl_lazy()) return r + 0xD0;
    uintptr_t lst = 0, e = 0; uint32_t n = 0;
    const uintptr_t lo = heal_fo("DropSetInfo", 0x20);   // _list (0x18 on 3840)
    if (!r || !read_as(r + lo, lst) || lst < 0x10000 || !read_as(r + lo + 8, n) || !n || !read_as(lst, e) || e < 0x10000) return 0;
    return e + 0x78;
}
#define kDS_MercFlag_At(r) (ds_entry(r))
#define kDS_MercKey_At(r) (ds_entry(r) ? ds_entry(r) + 8 : 0)
#define kCI_Key (heal_fo("CharacterInfo", 0x08))
#define kCI_Single (heal_fo("CharacterInfo", 0x48))
#define kCI_Merc (heal_fo("CharacterInfo", 0xA6))
#define kCI_Name (heal_fo("CharacterInfo", 0x110))
static constexpr ULONGLONG kWatchMs = 10ull * 60 * 1000;
// direct path (3479): DropDefaultMercenary + its static config field. Prologue bytes are checked before every call.
static uintptr_t cfg_default_row_off();   // read from DropDefaultMercenary itself (0x10A up to 3576, 0xDA on 3840)
#define kCfg_DefaultMercRow (cfg_default_row_off())
// TLS slots (2026-11-26): measured from the game's code at start (heal.cpp tls_realm_flag / tls_server_flag). Up to 3576 the
// realm flag was 510, the server-thread flag 0x1EB (491) and the scratch pool 0x250; on 3840 all three moved +16 (526 / 507 / 0x260).
static uintptr_t tls_scratch_off() { return 0x250 + (tls_realm_flag() - 510); }   // per-thread scratch pool the function uses (no null check)
static const uint8_t kDropDefPrologue[0x60] = {
    0x48,0x89,0x5c,0x24,0x08,0x55,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x8d,0x6c,0x24,0xa0,0x48,0x81,0xec,
    0x60,0x01,0x00,0x00,0x48,0x8b,0xf2,0x4c,0x8b,0xe9,0x45,0x33,0xc0,0x65,0x48,0x8b,0x04,0x25,0x58,0x00,0x00,0x00,0x4c,0x8b,
    0x38,0xb9,0xeb,0x01,0x00,0x00,0x48,0x8b,0x05,0x4b,0x3e,0x38,0x04,0x46,0x38,0x04,0x39,0x48,0x0f,0x45,0x05,0x47,0x3e,0x38,
    0x04,0x48,0x8b,0x00,0x48,0x8b,0x48,0x08,0x48,0x8b,0x41,0x28,0x44,0x0f,0xb7,0xa0,0x0a,0x01,0x00,0x00,0xb8,0xff,0xff,0x00 };
static constexpr ULONGLONG kDirectWatchMs = 60ull * 1000;
static constexpr uint32_t kPhoenixKey = 1001618, kMacawKey = 1003916, kEagleKey = 1003949, kBlackWolfKey = 85001;
// EXPERIMENTAL any creature + release (2026-11-02, analysis\pets\REPORT.md section 9).
// Release = the game's own pet-menu release: TrocTrFireMercenaryReq decoder 0x2CB6EF0 -> 0x2EE85D0 -> 0x2E2F0F0 =
// ServerMercenaryClan::FireMercenary(clan, &err, u64 MercenaryNo (record +0x28), u8 1). Same server-thread model as the hire.
static const uint8_t kFirePrologue[0x30] = {
    0x48,0x89,0x5c,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x48,0x89,0x7c,0x24,0x20,0x55,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,
    0x48,0x8d,0x6c,0x24,0xd0,0x48,0x81,0xec,0x30,0x01,0x00,0x00,0x45,0x0f,0xb6,0xe9,0x49,0x8b,0xd8,0x48,0x8b,0xf2,0x4c,0x8b };
#define kCI_Hirable (heal_fo("CharacterInfo", 0x16))
#define kCI_SpawnType (heal_fo("CharacterInfo", 0x3E))
#define kCI_Veh (heal_fo("CharacterInfo", 0xA0))
static constexpr uintptr_t kMgr_MercTable = 0x178;   // [[[[game+0x71B6FE8]]+8]+0x178] = the table the hire core sizes its category buckets by
static constexpr uint32_t kBlackstarKey = 1000799;
// 2026-11-02 Blackstar research (analysis\pets\REPORT.md section 10): 0x2B3DB5EB = eErrNoCantFireMercenary (global game+0x71429E0,
// "this mercenary cannot be released"). Raised by 0x29BB1CA when FireMercenary's u8 is 1 and CharacterInfo +0x21 _mercenaryFireableType
// is not 1/2 (also 0x2311AD0 via 0x29AF710). The u8 (stored as ctx+0x70 / arg13 of 0x29BB000) gates BOTH checks; 0 = system release.
#define kCI_Fireable (heal_fo("CharacterInfo", 0x21))
// ---- per-build addresses (3479: research above; 3527: re-found offline 2026-11-04, analysis\port3527\port3527.json + pass2.json:
//      functions identical instruction for instruction, globals = same rip-reference count/opcodes, vtable by RTTI name)
static const uint8_t kDropDefPrologue3527[0x60] = { 0x48,0x89,0x5c,0x24,0x08,0x55,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x8d,0x6c,0x24,0xa0,0x48,0x81,0xec,0x60,0x01,0x00,0x00,0x48,0x8b,0xf2,0x4c,0x8b,0xe9,0x45,0x33,0xc0,0x65,0x48,0x8b,0x04,0x25,0x58,0x00,0x00,0x00,0x4c,0x8b,0x38,0xb9,0xeb,0x01,0x00,0x00,0x48,0x8b,0x05,0x6b,0x57,0x38,0x04,0x46,0x38,0x04,0x39,0x48,0x0f,0x45,0x05,0x67,0x57,0x38,0x04,0x48,0x8b,0x00,0x48,0x8b,0x48,0x08,0x48,0x8b,0x41,0x28,0x44,0x0f,0xb7,0xa0,0x0a,0x01,0x00,0x00,0xb8,0xff,0xff,0x00 };
static const uint8_t kFirePrologue3527[0x30] = { 0x48,0x89,0x5c,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x48,0x89,0x7c,0x24,0x20,0x55,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x8d,0x6c,0x24,0xd0,0x48,0x81,0xec,0x30,0x01,0x00,0x00,0x45,0x0f,0xb6,0xe9,0x49,0x8b,0xd8,0x48,0x8b,0xf2,0x4c,0x8b };
static const uint8_t kSrvSig3479[3][16] = {
    {0x33,0xC9,0x89,0x0A,0x8B,0x05,0x2E,0x99,0x84,0x04,0x85,0xC0,0x7E,0x0C,0xFF,0xC8}, {0x33,0xC9,0x89,0x0A,0x8B,0x05,0x62,0x99,0x84,0x04,0x85,0xC0,0x7E,0x0C,0xFF,0xC8},
    {0x48,0x89,0x5C,0x24,0x08,0x55,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57} };
static const uint8_t kSrvSig3527[3][16] = { { 0x33,0xc9,0x89,0x0a,0x8b,0x05,0xee,0xd0,0x84,0x04,0x85,0xc0,0x7e,0x0c,0xff,0xc8 }, { 0x33,0xc9,0x89,0x0a,0x8b,0x05,0x22,0xd1,0x84,0x04,0x85,0xc0,0x7e,0x0c,0xff,0xc8 }, { 0x48,0x89,0x5c,0x24,0x08,0x55,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57 } };
struct PetBuild { int build; uintptr_t dropSet, dropDef, fire, cfgC, cfgS, errCantFire, vtClan, srv[3]; const uint8_t* dropDefPro; const uint8_t* firePro; const uint8_t (*srvSig)[16]; };
static const PetBuild kPetBuilds[] = {
    { 3479, 0x71BCC70, 0x2E33160, 0x2E2F0F0, 0x71B6FE8, 0x71B6FF0, 0x71429E0, 0x5EEDAF8, { 0x29AB930, 0x29AB900, 0x2BE6DD0 }, kDropDefPrologue, kFirePrologue, kSrvSig3479 },
    // 3527: dropsetinfo global not proven offline (fallback 0 = by-name lookup only); cfg globals decoded from DropDefaultMercenary itself
    { 3527, 0,         0x2E38AE0, 0x2E34930, 0x71BE288, 0x71BE290, 0x7149C80, 0x5EF3DD8, { 0x29AF4C0, 0x29AF490, 0x2BEC5C0 }, kDropDefPrologue3527, kFirePrologue3527, kSrvSig3527 },
};
// Builds without a table above: every address comes from the self-heal (src/heal.cpp: unique pattern + same code as a verified
// build; cfg globals decoded from DropDefaultMercenary itself; clan vtable by RTTI name) and the CharacterInfo / MercenaryInfo
// field maps must be unchanged. The prologue bytes compared before every call / hook are the ones the heal verified (read now).
static PetBuild g_healPB; static uint8_t g_healDrop[0x60], g_healFire[0x30], g_healSrv[3][16];
static bool g_petsHealed = false;
static const PetBuild* healed_pb() {
    if (heal_table_build(game_build()) || !heal_layout_ok("CharacterInfo") || !heal_layout_ok("MercenaryInfo")) return nullptr;
    const uintptr_t d = heal_rva("pets.drop_default"), f = heal_rva("pets.fire"), c1 = heal_rva("pets.cfg_client"), c2 = heal_rva("pets.cfg_server"),
                    e = heal_rva("pets.err_cant_fire"), vt = heal_rva("vt.clan"), s0 = heal_rva("pets.srv0"), s1 = heal_rva("pets.srv1"), s2 = heal_rva("pets.srv2");
    if (!d || !f || !c1 || !c2 || !e || !vt || !s0 || !s1 || !s2) return nullptr;
    const uintptr_t g = game_base();
    if (!safe_read(g + d, g_healDrop, sizeof g_healDrop) || !safe_read(g + f, g_healFire, sizeof g_healFire) ||
        !safe_read(g + s0, g_healSrv[0], 16) || !safe_read(g + s1, g_healSrv[1], 16) || !safe_read(g + s2, g_healSrv[2], 16)) return nullptr;
    g_healPB = { game_build(), 0, d, f, c1, c2, e, vt, { s0, s1, s2 }, g_healDrop, g_healFire, g_healSrv };
    g_petsHealed = true;
    log("[pets] game %s: pet addresses self-healed (DropDefaultMercenary game+%llx)", game_version().c_str(), (unsigned long long)d);
    return &g_healPB;
}
static const PetBuild* pb() { static const PetBuild* c = nullptr; static bool done = false;
    if (!done) { if (heal_table_build(game_build())) for (auto& b : kPetBuilds) if (b.build == game_build()) c = &b; if (!c) c = healed_pb(); done = true; } return c; }
#define kRVA_DropSetGlobal   (pb() ? pb()->dropSet : 0)
#define kRVA_DropDefaultMerc (pb() ? pb()->dropDef : 0)
#define kRVA_StaticMgrClient (pb() ? pb()->cfgC : 0)
#define kRVA_StaticMgrServer (pb() ? pb()->cfgS : 0)
#define kRVA_FireMerc        (pb() ? pb()->fire : 0)
#define kRVA_ErrCantFire     (pb() ? pb()->errCantFire : 0)
#define kVT_Clan             (pb() ? pb()->vtClan : 0)
static constexpr uint16_t kCallDragonIdx = 5133;

struct Carrier { const char* id; const char* label; uint16_t type; const char* itemKey; uint32_t dropKey; uint32_t origMerc; const char* note; };
static const Carrier kCarriers[] = {
    { "sigil", "Sigil of Solidarity (Phoenix)", 2800, "Pet_Phoenix_Amulet", 170506, kPhoenixKey,
      "Base-game item. Its use also casts the phoenix hire skill (untested with another pet)." },
    { "chest", "Chitty-Chatty Companion Chest", 6122, "Item_Ocean_Parrot_PetBox", 1016669, 30082,
      "DLC01 reward item (drop set only, no skill). Not verified that it can be used without the DLC." },
};
static const Carrier* carrier_by_id(const std::string& id) { for (auto& c : kCarriers) if (id == c.id) return &c; return nullptr; }

static std::recursive_mutex g_pm;
static std::recursive_mutex& pets_mutex() { return g_pm; }

static bool verified_build(std::string* why) {
    if (pb()) return true;
    if (why) *why = "pet grant offsets not verified on game " + game_version();
    return false;
}
struct Tbl { uintptr_t g = 0, tbl = 0, defs = 0; uint32_t cnt = 0; };
static bool table(const char* name, Tbl& t, uint32_t maxRows, uintptr_t fallbackRva = 0) {
    static std::map<std::string, uintptr_t> cache;
    uintptr_t g = cache[name];
    if (!g) {
        g = trinity::game::Inventory::FindTableGlobal(name);
        if (!g && fallbackRva && verified_build(nullptr)) g = game_base() + fallbackRva;
        cache[name] = g;
    }
    t.g = g;
    return g && read_as(g, t.tbl) && t.tbl > 0x10000 && read_as(t.tbl + 8, t.cnt) && t.cnt && t.cnt <= maxRows &&
           read_as(t.tbl + 0x58, t.defs) && t.defs > 0x10000;
}
static uintptr_t row(const Tbl& t, uint32_t i) { uintptr_t r = 0; return i < t.cnt && read_as(t.defs + 8ull * i, r) && r > 0x10000000 ? r : 0; }
static std::string row_name(uintptr_t r) {
    uintptr_t w = 0, c = 0; char b[96]{};
    if (!r || !tbl_row_w(r, w) || !w) return {};
    if (read_as(w, c) && c && safe_read(c, b, sizeof b - 1) && b[0] > 0x20 && b[0] < 0x7F) return std::string(b, strnlen(b, sizeof b - 1));
    return {};
}
static bool loc_text(uintptr_t field, std::string& out) {     // 32-byte localised field: +0 provider, provider+0x18 pool offset
    static uintptr_t lg = 0;
    if (!lg) {
        const uintptr_t a = sig_addr("loc_string_get"); uint8_t b[3] = {}; int32_t rel = 0;
        if (a && safe_read(a + 3, b, 3) && b[0] == 0x48 && b[1] == 0x8B && b[2] == 0x0D && read_as(a + 6, rel)) lg = a + 3 + 7 + rel;
    }
    if (!lg) return false;
    uintptr_t prov = 0, mgr = 0, pool = 0; uint32_t off = 0, size = 0; char buf[128]{};
    if (!read_as(field, prov) || prov < 0x10000000 || !read_as(prov + 0x18, off)) return false;
    if (!read_as(lg, mgr) || mgr < 0x10000000 || !read_as(mgr + 0x58, pool) || !read_as(mgr + 0x60, size) || !pool || off >= size) return false;
    if (!safe_read(pool + off, buf, sizeof buf - 1)) return false;
    out = std::string(buf, strnlen(buf, sizeof buf - 1)); return !out.empty();
}
static std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// ---------------------------------------------------------------- pet catalog (CharacterInfo rows of category Pet)
struct PetRow { uint32_t row = 0, key = 0; std::string name, loc; bool single = false; int guard = 0; std::string why; };   // guard 0 ok, 1 warn, 2 block
static std::vector<PetRow> g_pets; static std::map<uint32_t, size_t> g_petByKey, g_petByRow; static int g_petCat = -1;
static std::string g_catErr;
static void classify(PetRow& p) {
    if (p.key == kPhoenixKey || p.key == kMacawKey || p.key == kEagleKey) {
        p.guard = 1; p.why = "Legendary animal: getting it this way may leave its legendary quest unfinished."; return; }
    if (p.key == kBlackWolfKey || p.name.find("BlackWolf") != std::string::npos || p.name.find("Black_Wolf") != std::string::npos) {
        p.guard = 2; p.why = "Story companion - blocked."; return; }
    if (p.name.find("_Unique_") != std::string::npos || p.name.find("Unique") != std::string::npos) {
        p.guard = 2; p.why = "Placed town / NPC pet (unique row) - blocked."; return; }
    if (p.name.find("Trained_Dog") != std::string::npos || p.name.find("Bagpack") != std::string::npos) {
        p.guard = 2; p.why = "NPC / quest variant - blocked."; return; }
}
static bool build_catalog_locked() {
    if (!g_pets.empty()) return true;
    Tbl mi, ci;
    if (!table("MercenaryInfo", mi, 64)) { g_catErr = "MercenaryInfo table not found"; return false; }
    if (!table("characterinfo", ci, 20000)) { g_catErr = "CharacterInfo table not found"; return false; }
    g_petCat = -1;
    for (uint32_t i = 0; i < mi.cnt; ++i) if (row_name(row(mi, i)) == "Pet") { g_petCat = (int)i; break; }
    if (g_petCat < 0) { g_catErr = "MercenaryInfo 'Pet' category not found"; return false; }
    std::vector<PetRow> v;
    for (uint32_t i = 0; i < ci.cnt; ++i) {
        const uintptr_t r = row(ci, i); uint16_t m = 0xFFFF; if (!r || !read_as(r + kCI_Merc, m) || m != (uint16_t)g_petCat) continue;
        PetRow p; p.row = i; read_as(r + kCI_Key, p.key); p.name = row_name(r);
        uint8_t s = 0; read_as(r + kCI_Single, s); p.single = s != 0;
        if (!loc_text(r + kCI_Name, p.loc)) p.loc.clear();
        if (!p.key || p.name.empty()) continue;
        classify(p); v.push_back(p);
    }
    if (v.size() < 20) { g_catErr = "only " + std::to_string(v.size()) + " Pet rows found - layout looks wrong"; return false; }
    g_pets.swap(v); g_petByKey.clear(); g_petByRow.clear();
    for (size_t i = 0; i < g_pets.size(); ++i) { g_petByKey[g_pets[i].key] = i; g_petByRow[g_pets[i].row] = i; }
    log("[pets] catalog: %zu Pet rows (category %d)", g_pets.size(), g_petCat);
    return true;
}

// ---------------------------------------------------------------- clan (owned) - read-only
static bool clan_rows(std::map<uint16_t, int>& out, uint32_t* total = nullptr) {
    out.clear();
    const uintptr_t owner = trinity::game::Player::GetControlledOwner();
    uintptr_t comps = 0, clan = 0, arr = 0, vt = 0; uint32_t n = 0;
    if (owner < 0x10000 || !read_as(owner + 0x68, comps) || !read_as(comps + 0x110, clan) || clan < 0x10000 ||
        !read_as(clan, vt) || vt != game_base() + kVT_Clan || !read_as(clan + 0x18, arr) || !arr || !read_as(clan + 0x20, n) || n > 2048) return false;
    for (uint32_t i = 0; i < n; ++i) { uintptr_t p = 0; uint16_t r = 0xFFFF; if (read_as(arr + 8ull * i, p) && p > 0x10000 && read_as(p + 0x24, r)) ++out[r]; }
    if (total) *total = n;
    return true;
}

// ---------------------------------------------------------------- direct path (no item)
struct DirectEnv { bool ok = false; std::string why; uintptr_t fn = 0, clan = 0, cfg = 0, flag = 0, tls = 0, scratch = 0;
                   uint16_t defRow = 0xFFFF; uint8_t realm = 0xFF, serverThread = 0xFF; };
static uintptr_t clan_comp() {
    const uintptr_t owner = trinity::game::Player::GetControlledOwner();
    uintptr_t comps = 0, clan = 0, vt = 0;
    if (owner < 0x10000 || !read_as(owner + 0x68, comps) || !read_as(comps + 0x110, clan) || clan < 0x10000 ||
        !read_as(clan, vt) || vt != game_base() + kVT_Clan) return 0;
    return clan;
}
static uintptr_t static_cfg(uintptr_t mgrGlobal) {
    uintptr_t p = 0, m = 0, s = 0, c = 0;
    if (!mgrGlobal) return 0;
    if (!read_as(game_base() + mgrGlobal, p) || p < 0x10000 || !read_as(p, m) || m < 0x10000 || !read_as(m + 8, s) || s < 0x10000 ||
        !read_as(s + 0x28, c) || c < 0x10000) return 0;
    return c;
}
// Everything the direct call needs, checked read-only. Realm/TLS parts are per thread: only meaningful on the game thread.
static DirectEnv direct_env(bool needThread) {
    DirectEnv e; std::string why;
    if (!verified_build(&why)) { e.why = why; return e; }
    e.fn = game_base() + kRVA_DropDefaultMerc;
    uint8_t code[sizeof kDropDefPrologue]{};
    if (!safe_read(e.fn, code, sizeof code) || memcmp(code, pb()->dropDefPro, sizeof code) != 0) { e.why = "DropDefaultMercenary code bytes differ - path disabled"; return e; }
    const uintptr_t c1 = static_cfg(kRVA_StaticMgrClient), c2 = static_cfg(kRVA_StaticMgrServer);
    if (!c1 || c1 != c2) { e.why = "static config not resolved (client " + hexstr(c1) + " / server " + hexstr(c2) + ")"; return e; }
    e.cfg = c1;
    if (!read_as(e.cfg + kCfg_DefaultMercRow, e.defRow)) { e.why = "config field unreadable"; return e; }
    e.clan = clan_comp();
    if (!e.clan) { e.why = "clan component not readable yet - load into the world first"; return e; }
    if (needThread) {
        e.flag = trinity::game::Inventory::RealmFlagAddress(&e.realm);
        if (!e.flag) { e.why = "realm flag not resolved on this thread"; return e; }
        e.tls = e.flag - tls_realm_flag();
        uint8_t st = 0xFF; if (safe_read(e.tls + tls_server_flag(), &st, 1)) e.serverThread = st;
        uintptr_t probe = 0;
        if (!read_as(e.tls + tls_scratch_off(), e.scratch) || e.scratch < 0x10000 || !read_as(e.scratch + 0xE0, probe)) {
            e.why = "thread scratch pool missing on this thread - not calling"; return e; }
    }
    e.ok = true; return e;
}
using DropDefFn = uint32_t* (__fastcall*)(uintptr_t clan, uint32_t* err);
// No C++ objects in here (SEH). Returns 0 ok, -1 write failed, -2 exception (state restored).
static int direct_call_seh(uintptr_t fn, uintptr_t clan, uintptr_t cfgField, uint16_t row, uint16_t orig, uintptr_t flag, uint32_t* err) {
    volatile uint8_t* rf = reinterpret_cast<volatile uint8_t*>(flag);
    volatile uint16_t* f = reinterpret_cast<volatile uint16_t*>(cfgField);
    uint8_t prevRealm = 0;
    int rc = 0;
    __try {
        prevRealm = *rf;
        *f = row;
        if (*f != row) { *f = orig; return -1; }
        __try {
            *rf = 1;                                   // server realm, as the game's own server timer / Inventory add path
            reinterpret_cast<DropDefFn>(fn)(clan, err);
        } __finally {
            *rf = prevRealm;
            *f = orig;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try { *rf = prevRealm; *f = orig; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        rc = -2;
    }
    return rc;
}
struct DirectReq { bool pending = false; uint32_t row = 0, key = 0; int before = 0; std::string name; ULONGLONG at = 0; int kind = 0; uint64_t mercNo = 0; uint8_t fireFlag = 1; };
struct DirectWatch { bool on = false; uint32_t row = 0, key = 0; int before = 0; std::string name; ULONGLONG t0 = 0; int kind = 0; };
static DirectReq g_dreq; static DirectWatch g_dwatch;
static std::atomic<DWORD> g_petsTid{0};
static std::atomic<int> g_dseq{0};
static json g_dlast = json::object();
static void note_locked(const std::string& s);
// EXPERIMENTAL catalog (every CharacterInfo creature row) - see the block above pets_call.
struct AnyRow { uint32_t row = 0, key = 0; std::string name, loc; uint16_t merc = 0xFFFF, veh = 0xFFFF; uint8_t st = 0, hir = 0;
                bool single = false; int group = 3; int tier = 0; std::string warn, why; uint8_t fire = 0xFF; };     // tier 0 ok, 1 needs ack, 2 blocked
static std::vector<AnyRow> g_any; static std::map<uint32_t, size_t> g_anyByRow, g_anyByKey;
static std::vector<std::string> g_mercNames; static uint32_t g_bucketCnt = 0; static std::string g_anyErr;
static int g_anyHumans = 0, g_anyObjects = 0;
static std::atomic<int> g_anyGen{0}, g_anyStage{0};      // stage 1 = save backup running before a queued request
static std::string g_anyBackup;

// ---- release (FireMercenary) - server thread, same model as the hire
using FireFn = uint32_t* (__fastcall*)(uintptr_t clan, uint32_t* err, uint64_t mercNo, uint8_t byPlayer);
static int fire_call_seh(uintptr_t fn, uintptr_t clan, uint64_t mercNo, uintptr_t flag, uint32_t* err, uint8_t byPlayer) {
    volatile uint8_t* rf = reinterpret_cast<volatile uint8_t*>(flag);
    uint8_t prevRealm = 0; int rc = 0;
    __try {
        prevRealm = *rf;
        __try { *rf = 1; reinterpret_cast<FireFn>(fn)(clan, err, mercNo, byPlayer); }
        __finally { *rf = prevRealm; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try { *rf = prevRealm; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        rc = -2;
    }
    return rc;
}
// First clan record of a CharacterInfo row: its MercenaryNo (+0x28 u64) and how many records that row has. Read-only.
static bool clan_record(uintptr_t clan, uint16_t rowWant, uint64_t* mercNo, int* count) {
    uintptr_t arr = 0; uint32_t n = 0; int c = 0; bool found = false;
    if (count) *count = 0;
    if (!clan || !read_as(clan + 0x18, arr) || !arr || !read_as(clan + 0x20, n) || n > 2048) return false;
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t p = 0; uint16_t r = 0xFFFF; uint64_t no = 0;
        if (read_as(arr + 8ull * i, p) && p > 0x10000 && read_as(p + 0x24, r) && r == rowWant) {
            ++c; if (!found && read_as(p + 0x28, no) && no != ~0ull) { *mercNo = no; found = true; } }
    }
    if (count) *count = c;
    return found;
}
static bool fire_code_ok() { const PetBuild* pv = pb(); uint8_t b[sizeof kFirePrologue]{}; return pv && safe_read(game_base() + pv->fire, b, sizeof b) && memcmp(b, pv->firePro, sizeof b) == 0; }
static void release_fire_locked(const DirectReq& r) {     // server thread
    json res = { {"kind", "release"}, {"target", r.name}, {"row", r.row}, {"key", r.key}, {"mercenary_no", hexstr(r.mercNo)} };
    auto done = [&](const std::string& msg) { res["message"] = msg; g_dlast = res; ++g_dseq; note_locked(msg); };
    if (GetTickCount64() - r.at > 30000) { done("Release request expired - nothing done"); return; }
    if (tx_active()) { done("Release skipped: the game is saving - try again"); return; }
    DirectEnv e = direct_env(true);
    if (!e.ok) { done("Release refused: " + e.why); return; }
    if (e.serverThread != 1) { done("Release refused: not a server worker thread (server-thread flag != 1) - not calling"); return; }
    if (!fire_code_ok()) { done("Release refused: FireMercenary code bytes differ - path disabled"); return; }
    uint64_t no = 0; int have = 0;
    if (!clan_record(e.clan, (uint16_t)r.row, &no, &have) || no != r.mercNo) { done(r.name + " is no longer in your clan (or its record changed) - nothing done"); return; }
    uint32_t err = 0xFFFFFFFF;
    const int rc = fire_call_seh(game_base() + kRVA_FireMerc, e.clan, no, e.flag, &err, r.fireFlag);
    uint8_t realmAfter = 0xFF; safe_read(e.flag, &realmAfter, 1);
    res["rc"] = rc; res["err"] = hexstr(err); res["realm_after"] = realmAfter;
    log("[pets] release: FireMercenary(clan %s, MercenaryNo %s, row %u key %u '%s', u8 %u) rc %d err 0x%X | realm %u -> %u", hexstr(e.clan).c_str(), hexstr(no).c_str(),
        r.row, r.key, r.name.c_str(), (unsigned)r.fireFlag, rc, err, (unsigned)e.realm, (unsigned)realmAfter);
    uint32_t cantFire = 0; read_as(game_base() + kRVA_ErrCantFire, cantFire);
    if (rc == 0 && err != 0 && cantFire && err == cantFire) {
        done("Release: the game forbids releasing " + r.name + " (eErrNoCantFireMercenary - its CharacterInfo marks it not releasable). Nothing changed."
             + (r.fireFlag ? " pets.release {row, confirm:true, force:true} uses the game's system release instead (untested)." : "")); return; }
    if (rc == -2) { done("Release: the game call raised an exception (realm restored) - do NOT retry, report bridge.log"); return; }
    if (err != 0) { char b[96]; sprintf_s(b, "Release: the game refused (error 0x%X) - nothing changed", err); done(b); return; }
    int now = 0; uint64_t tmp = 0; clan_record(e.clan, (uint16_t)r.row, &tmp, &now);
    if (now < have) { log("[pets] released %s (row %u) - clan record gone immediately", r.name.c_str(), r.row); done("Released " + r.name + " (game's own release)"); return; }
    g_dwatch = DirectWatch{ true, r.row, r.key, have, r.name, GetTickCount64(), 1 };
    done("Release sent for " + r.name + " (game returned OK) - waiting for the clan record to go");
}
static void direct_fire_locked(DirectReq r) {           // server thread (kind 0 hire, kind 1 release)
    if (r.kind == 1) { release_fire_locked(r); return; }
    json res = { {"target", r.name}, {"row", r.row}, {"key", r.key} };
    auto done = [&](const std::string& msg) { res["message"] = msg; g_dlast = res; ++g_dseq; note_locked(msg); };
    if (GetTickCount64() - r.at > 30000) { done("Direct hire request expired - nothing done"); return; }
    if (tx_active()) { done("Direct hire skipped: the game is saving - try again"); return; }
    DirectEnv e = direct_env(true);
    res["realm_before"] = e.realm; res["server_thread_flag"] = e.serverThread;
    if (!e.ok) { done("Direct hire refused: " + e.why); return; }
    if (e.serverThread != 1) { done("Direct hire refused: not a server worker thread (server-thread flag != 1) - not calling"); return; }
    if (e.defRow == 0xFFFF) { done("Direct hire refused: config default row is empty (0xFFFF)"); return; }
    std::map<uint16_t, int> rows; clan_rows(rows);
    const int have = rows.count((uint16_t)r.row) ? rows[(uint16_t)r.row] : 0;
    if (have > 0) { done(r.name + " is already in your clan - nothing done"); return; }
    uint32_t err = 0xFFFFFFFF;
    const int rc = direct_call_seh(e.fn, e.clan, e.cfg + kCfg_DefaultMercRow, (uint16_t)r.row, e.defRow, e.flag, &err);
    uint16_t after = 0; read_as(e.cfg + kCfg_DefaultMercRow, after);
    uint8_t realmAfter = 0xFF; safe_read(e.flag, &realmAfter, 1);
    res["rc"] = rc; res["err"] = hexstr(err); res["config_restored"] = after == e.defRow; res["realm_after"] = realmAfter;
    log("[pets] direct: DropDefaultMercenary(clan %s, row %u '%s') rc %d err 0x%X | config %u -> %u (orig %u) | realm %u -> %u, tls+0x1EB %u",
        hexstr(e.clan).c_str(), r.row, r.name.c_str(), rc, err, (unsigned)e.defRow, (unsigned)after, (unsigned)e.defRow,
        (unsigned)e.realm, (unsigned)realmAfter, (unsigned)e.serverThread);
    if (rc == -1) { done("Direct hire: config write did not stick - nothing called"); return; }
    if (rc == -2) { done("Direct hire: the game call raised an exception (state restored) - do NOT retry, report bridge.log"); return; }
    if (err != 0) { char b[96]; sprintf_s(b, "Direct hire: the game refused (error 0x%X) - nothing hired", err); done(b); return; }
    rows.clear(); clan_rows(rows);
    const int now = rows.count((uint16_t)r.row) ? rows[(uint16_t)r.row] : 0;
    if (now > have) {
        log("[pets] hired %s (row %u, key %u) via direct - clan record appeared immediately", r.name.c_str(), r.row, r.key);
        done("Hired " + r.name + " via direct (game's own default-mercenary hire) - check your pet menu"); return;
    }
    g_dwatch = DirectWatch{ true, r.row, r.key, have, r.name, GetTickCount64() };
    done("Direct hire sent for " + r.name + " (game returned OK) - waiting for the clan record");
}
static void direct_watch_locked() {
    if (!g_dwatch.on) return;
    std::map<uint16_t, int> rows;
    if (g_dwatch.kind == 1) {                                   // release watch
        if (clan_rows(rows)) {
            const int n = rows.count((uint16_t)g_dwatch.row) ? rows[(uint16_t)g_dwatch.row] : 0;
            if (n < g_dwatch.before) { log("[pets] released %s (row %u) - clan record gone after %llu ms", g_dwatch.name.c_str(), g_dwatch.row,
                                           (unsigned long long)(GetTickCount64() - g_dwatch.t0));
                note_locked("Released " + g_dwatch.name + " - gone from your clan"); g_dwatch = DirectWatch{}; return; }
        }
        if (GetTickCount64() - g_dwatch.t0 > kDirectWatchMs) {
            log("[pets] release: %s still in the clan after 60 s", g_dwatch.name.c_str());
            note_locked("Release: " + g_dwatch.name + " is still in your clan after 60 s - the game did not release it");
            g_dwatch = DirectWatch{};
        }
        return;
    }
    if (clan_rows(rows)) {
        const int n = rows.count((uint16_t)g_dwatch.row) ? rows[(uint16_t)g_dwatch.row] : 0;
        if (n > g_dwatch.before) {
            log("[pets] hired %s (row %u, key %u) via direct - clan record appeared after %llu ms", g_dwatch.name.c_str(), g_dwatch.row, g_dwatch.key,
                (unsigned long long)(GetTickCount64() - g_dwatch.t0));
            note_locked("Hired " + g_dwatch.name + " via direct - check your pet menu");
            g_dwatch = DirectWatch{}; return;
        }
    }
    if (GetTickCount64() - g_dwatch.t0 > kDirectWatchMs) {
        log("[pets] direct: no clan record for %s after 60 s", g_dwatch.name.c_str());
        note_locked("Direct: no clan record for " + g_dwatch.name + " after 60 s - the game did not hire it (nothing changed)");
        g_dwatch = DirectWatch{};
    }
}
static std::recursive_mutex& pets_mutex();
// ---- server-thread fire points (MinHook detours, installed lazily). Each detour: original first, then pets_server_hook(i).
static std::atomic<bool> g_dqueued{false};
struct SrvHook { const char* name; uintptr_t rva; uint8_t sig[16]; void* orig; std::atomic<uint64_t> hits; std::atomic<uint64_t> poolHits;
                 std::atomic<DWORD> lastTid; bool on; std::string err; };
static SrvHook g_sh[3] = {
    { "GamePlayOnceTimerProcess repeat timer", 0x29AB930, {0x33,0xC9,0x89,0x0A,0x8B,0x05,0x2E,0x99,0x84,0x04,0x85,0xC0,0x7E,0x0C,0xFF,0xC8}, nullptr, {0}, {0}, {0}, false, {} },
    { "UserOnceTimerProcess repeat timer",     0x29AB900, {0x33,0xC9,0x89,0x0A,0x8B,0x05,0x62,0x99,0x84,0x04,0x85,0xC0,0x7E,0x0C,0xFF,0xC8}, nullptr, {0}, {0}, {0}, false, {} },
    { "TrocTrMoveActorReq decoder",            0x2BE6DD0, {0x48,0x89,0x5C,0x24,0x08,0x55,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57}, nullptr, {0}, {0}, {0}, false, {} },
};
using SrvFn = uint32_t* (__fastcall*)(void*, uint32_t*, void*, void*);
static void pets_server_hook(int i) {
    g_sh[i].hits.fetch_add(1, std::memory_order_relaxed);
    if (!g_dqueued.load(std::memory_order_acquire)) return;
    g_sh[i].lastTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    uint8_t realm = 0xFF; const uintptr_t flag = trinity::game::Inventory::RealmFlagAddress(&realm);
    if (!flag) return;
    const uintptr_t tls = flag - tls_realm_flag(); uint8_t st = 0; uintptr_t pool = 0, probe = 0;
    if (!safe_read(tls + tls_server_flag(), &st, 1) || st != 1 || !read_as(tls + tls_scratch_off(), pool) || pool < 0x10000 || !read_as(pool + 0xE0, probe)) return;
    g_sh[i].poolHits.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock<std::recursive_mutex> lk(pets_mutex(), std::try_to_lock);
    if (!lk.owns_lock() || !g_dreq.pending) return;
    DirectReq r = g_dreq; g_dreq.pending = false; g_dqueued.store(false, std::memory_order_release);
    log("[pets] direct: firing on server thread %lu from '%s'", GetCurrentThreadId(), g_sh[i].name);
    direct_fire_locked(r);
}
static uint32_t* __fastcall hk_srv0(void* a, uint32_t* b, void* c, void* d) { uint32_t* r = ((SrvFn)g_sh[0].orig)(a, b, c, d); pets_server_hook(0); return r; }
static uint32_t* __fastcall hk_srv1(void* a, uint32_t* b, void* c, void* d) { uint32_t* r = ((SrvFn)g_sh[1].orig)(a, b, c, d); pets_server_hook(1); return r; }
static uint32_t* __fastcall hk_srv2(void* a, uint32_t* b, void* c, void* d) { uint32_t* r = ((SrvFn)g_sh[2].orig)(a, b, c, d); pets_server_hook(2); return r; }
static int install_server_hooks() {                      // returns number of hooks active
    std::string why; if (!verified_build(&why)) return 0;
    void* det[3] = { (void*)&hk_srv0, (void*)&hk_srv1, (void*)&hk_srv2 };
    int n = 0;
    for (int i = 0; i < 3; ++i) {
        SrvHook& h = g_sh[i];
        if (h.on) { ++n; continue; }
        h.rva = pb()->srv[i]; memcpy(h.sig, pb()->srvSig[i], 16);     // per build (kPetBuilds)
        const uintptr_t a = game_base() + h.rva; uint8_t b[16]{};
        if (!safe_read(a, b, 16) || memcmp(b, h.sig, 16) != 0) { h.err = "code bytes differ - not hooked"; continue; }
        if (MH_CreateHook((void*)a, det[i], &h.orig) != MH_OK || MH_EnableHook((void*)a) != MH_OK) { h.err = "MinHook failed"; continue; }
        h.on = true; h.err.clear(); ++n;
        log("[pets] server hook on %s (%s)", h.name, hexstr(a).c_str());
    }
    return n;
}
static json server_hooks_json() {
    json a = json::array();
    for (auto& h : g_sh) a.push_back({ {"name", h.name}, {"addr", hexstr(game_base() + h.rva)}, {"on", h.on}, {"err", h.err}, {"hits", h.hits.load()},
                                       {"server_thread_hits_while_queued", h.poolHits.load()}, {"last_tid", (uint64_t)h.lastTid.load()} });
    return a;
}
void pets_game_tick() {                                 // game thread (nexus_tick, hkMoveUpdate): watch + expiry only
    g_petsTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    static ULONGLONG last = 0; const ULONGLONG now = GetTickCount64();
    if (now - last < 500) return; last = now;
    std::unique_lock<std::recursive_mutex> lk(pets_mutex(), std::try_to_lock);
    if (!lk.owns_lock()) return;
    if (g_dreq.pending && now - g_dreq.at > 30000) {
        g_dreq.pending = false; g_dqueued.store(false);
        std::string hs; for (auto& h : g_sh) hs += std::string(hs.empty() ? "" : ", ") + h.name + " " + std::to_string(h.hits.load()) + "/" + std::to_string(h.poolHits.load());
        log("[pets] direct: no server-thread fire point ran in 30 s (hits/server-thread hits: %s)", hs.c_str());
        g_dlast = { {"message", "Direct hire not fired: no server thread picked it up in 30 s - nothing done"}, {"hooks", server_hooks_json()} }; ++g_dseq;
        note_locked("Direct hire not fired: no server thread picked it up in 30 s (walk around and try again) - nothing done");
    }
    direct_watch_locked();
}

// ---------------------------------------------------------------- drop set entry
static uintptr_t dropset_row(uint32_t key) {
    static std::map<uint32_t, uintptr_t> cache;
    auto it = cache.find(key);
    if (it != cache.end()) { uint32_t k = 0; if (read_as(it->second + kDS_Key, k) && k == key) return it->second; cache.erase(it); }
    Tbl t; if (!table("dropsetinfo", t, 100000, kRVA_DropSetGlobal)) return 0;
    for (uint32_t i = 0; i < t.cnt; ++i) { const uintptr_t r = row(t, i); uint32_t k = 0; if (r && read_as(r + kDS_Key, k) && k == key) { cache[key] = r; return r; } }
    return 0;
}

// ---------------------------------------------------------------- armed state
struct Armed {
    bool on = false; const Carrier* car = nullptr; uintptr_t addr = 0; uint32_t orig = 0, target = 0; uint32_t targetRow = 0, origRow = 0xFFFFFFFF;
    int before = 0, beforeOrig = 0; ULONGLONG t0 = 0; bool addDone = false; std::string targetName;
};
static Armed g_arm; static std::string g_last = "Nothing done yet."; static std::vector<std::string> g_hist;
static void note_locked(const std::string& s) { g_last = s; g_hist.push_back(s); if (g_hist.size() > 8) g_hist.erase(g_hist.begin()); log("[pets] %s", s.c_str()); }
static bool restore_locked(const std::string& why) {
    if (!g_arm.on) return true;
    uint32_t cur = 0; bool okw = true;
    if (read_as(kDS_MercKey_At(g_arm.addr), cur) && cur != g_arm.orig) okw = gated_write(kDS_MercKey_At(g_arm.addr), &g_arm.orig, 4, "feature:pets_grant");
    uint32_t after = 0; read_as(kDS_MercKey_At(g_arm.addr), after);
    note_locked(why + (okw ? "" : " (restore write was queued/failed - check pets.status)") + " | carrier key back to " + std::to_string(after));
    g_arm = Armed{};
    return okw;
}
void pets_all_off() { std::lock_guard<std::recursive_mutex> lk(g_pm); g_dreq = DirectReq{}; g_dwatch = DirectWatch{}; g_dqueued.store(false); ++g_anyGen;
    if (g_arm.on) restore_locked("Off / reload: carrier drop set restored"); }

static void pets_tick() {            // game thread
    static ULONGLONG last = 0; const ULONGLONG now = GetTickCount64();
    if (now - last < 500) return; last = now;
    std::lock_guard<std::recursive_mutex> lk(g_pm);
    if (!g_arm.on) return;
    if (!g_arm.addDone) {
        const auto st = trinity::game::Inventory::AddStatus();
        if (st == trinity::game::Inventory::AddState::Added) { g_arm.addDone = true; note_locked(std::string("Added 1 ") + g_arm.car->label + " - use it from your bag to receive " + g_arm.targetName); }
        else if (st == trinity::game::Inventory::AddState::Failed) { restore_locked("Adding the carrier item failed - nothing changed"); return; }
    }
    std::map<uint16_t, int> rows;
    if (clan_rows(rows)) {
        const int n = rows.count((uint16_t)g_arm.targetRow) ? rows[(uint16_t)g_arm.targetRow] : 0;
        if (n > g_arm.before) { restore_locked("Hired " + g_arm.targetName + " into your clan (game's own path)"); return; }
        if (g_arm.origRow != 0xFFFFFFFF && g_arm.origRow != g_arm.targetRow) {
            const int no = rows.count((uint16_t)g_arm.origRow) ? rows[(uint16_t)g_arm.origRow] : 0;
            if (no > g_arm.beforeOrig) { restore_locked("The game gave the carrier's original pet instead (drop was cached)"); return; }
        }
    }
    if (now - g_arm.t0 > kWatchMs) restore_locked("10 minutes passed without a hire - restored. A carrier still in your bag now gives its normal pet");
}

// ---------------------------------------------------------------- calls (game thread via ENGINE.CALL)
static int geti(const json& a, const char* k, int d) { if (!a.is_object() || !a.contains(k)) return d; const json& v = a[k];
    return v.is_string() ? atoi(v.get<std::string>().c_str()) : v.is_boolean() ? (v.get<bool>() ? 1 : 0) : v.is_number() ? (int)v.get<double>() : d; }
static json pet_json(const PetRow& p, const std::map<uint16_t, int>& owned) {
    auto it = owned.find((uint16_t)p.row); const int n = it == owned.end() ? 0 : it->second;
    return { {"row", p.row}, {"key", p.key}, {"name", p.loc.empty() ? p.name : p.loc}, {"id", p.name}, {"unique", p.single},
             {"owned", n}, {"guard", p.guard == 0 ? "ok" : p.guard == 1 ? "warn" : "blocked"}, {"why", p.why} };
}
static json status_locked() {
    json j = { {"armed", g_arm.on}, {"last", g_last}, {"history", g_hist} };
    std::string why; j["verified_build"] = verified_build(&why); if (!why.empty()) j["why"] = why;
    json cars = json::array();
    for (auto& c : kCarriers) {
        const uintptr_t r = dropset_row(c.dropKey); uint32_t cur = 0; uint8_t f = 0;
        if (r) { read_as(kDS_MercKey_At(r), cur); read_as(kDS_MercFlag_At(r), f); }
        cars.push_back({ {"id", c.id}, {"label", c.label}, {"item_type", c.type}, {"drop_set", c.dropKey}, {"row", hexstr(r)},
                         {"merc_flag", f}, {"original_key", c.origMerc}, {"current_key", cur}, {"vanilla", r && cur == c.origMerc}, {"note", c.note} });
    }
    j["carriers"] = cars;
    {
        DirectEnv e = direct_env(false);
        j["direct"] = { {"ready", e.ok}, {"why", e.why}, {"fn", hexstr(e.fn)}, {"config", hexstr(e.cfg)}, {"config_default_row", e.defRow},
                        {"queued", g_dreq.pending}, {"watching", g_dwatch.on}, {"watch_target", g_dwatch.name}, {"last", g_dlast},
                        {"game_thread_seen", g_petsTid.load() != 0}, {"server_hooks", server_hooks_json()} };
    }
    j["experimental"] = { {"stage", g_anyStage.load() == 1 ? "backing_up" : "idle"}, {"last_backup", g_anyBackup}, {"catalog_rows", g_any.size()},
                          {"category_count", g_bucketCnt}, {"error", g_anyErr}, {"release_code_ok", fire_code_ok()} };
    if (g_arm.on) {
        j["carrier"] = g_arm.car->id; j["target_key"] = g_arm.target; j["target_row"] = g_arm.targetRow; j["target"] = g_arm.targetName;
        j["original_key"] = g_arm.orig; uint32_t cur = 0; read_as(kDS_MercKey_At(g_arm.addr), cur); j["current_key"] = cur;
        j["item_added"] = g_arm.addDone; j["seconds_left"] = (long long)((kWatchMs - (std::min)(kWatchMs, GetTickCount64() - g_arm.t0)) / 1000);
        j["hint"] = g_arm.addDone ? std::string("Use the ") + g_arm.car->label + " in your bag to receive your pet" : std::string("Adding the item...");
    }
    return j;
}
static json grant_locked(const json& a) {
    std::string why;
    if (!verified_build(&why)) return fail("UNVERIFIED", why);
    // healed game version: direct hire needs no drop set; a carrier grant only when both carriers' drop sets read back their
    // vanilla pet (flag 1 + original CharacterInfo key) where this version keeps them - that proves the DropSetInfo layout
    if (g_petsHealed && a.value("carrier", std::string("direct")) != "direct") {
        for (const auto& c : kCarriers) {
            const uintptr_t r = dropset_row(c.dropKey); uint8_t f = 0; uint32_t k = 0;
            if (!r || !read_as(kDS_MercFlag_At(r), f) || f != 1 || !read_as(kDS_MercKey_At(r), k) || k != c.origMerc)
                return fail("UNVERIFIED", std::string("carrier-item grant: the ") + c.label + " drop set does not look as expected on this game version - use Direct hire");
        }
    }
    if (g_arm.on) return fail("BUSY", "A pet grant is already armed (" + g_arm.targetName + "): use the item first, or pets.cancel");
    if (tx_active()) return fail("BUSY", "The game is saving - try again in a moment");
    if (!build_catalog_locked()) return fail("NO_TABLE", g_catErr);
    const std::string carId = a.value("carrier", std::string("direct"));
    const Carrier* car = carId == "direct" ? nullptr : carrier_by_id(carId);
    if (carId != "direct" && !car) return fail("BAD_ARG", "carrier must be direct, sigil or chest");
    // target
    const PetRow* p = nullptr;
    if (a.contains("row")) { auto it = g_petByRow.find((uint32_t)geti(a, "row", -1)); if (it != g_petByRow.end()) p = &g_pets[it->second]; }
    else if (a.contains("key")) { auto it = g_petByKey.find((uint32_t)geti(a, "key", 0)); if (it != g_petByKey.end()) p = &g_pets[it->second]; }
    if (!p) return fail("NOT_PET", "That row/key is not a Pet-category CharacterInfo row");
    if (p->guard == 2) return fail("BLOCKED", p->why);
    std::map<uint16_t, int> owned; uint32_t total = 0;
    if (!clan_rows(owned, &total)) return fail("NOT_READY", "Clan (owned pets) not readable yet - load into the world first");
    const int have = owned.count((uint16_t)p->row) ? owned[(uint16_t)p->row] : 0;
    if (have > 0 && (p->single || !geti(a, "allow_duplicate", 0) || !car))
        return fail("OWNED", (p->loc.empty() ? p->name : p->loc) + " is already in your clan" +
                    (!car ? std::string(" (the direct path cannot add a second one of the same row - use carrier sigil + allow_duplicate)")
                          : p->single ? std::string() : std::string(" (allow_duplicate:true adds another of this breed)")));
    if (!car) {                                                   // ---- direct: queue for the game thread
        if (g_dreq.pending) return fail("BUSY", "A direct hire is already queued (" + g_dreq.name + ")");
        if (g_dwatch.on) return fail("BUSY", "Still waiting for " + g_dwatch.name + " to appear (up to 60 s)");
        DirectEnv e = direct_env(false);
        if (!e.ok) return fail("NOT_READY", "direct path: " + e.why);
        if (install_server_hooks() == 0) return fail("NO_HOOK", "direct path: no server-thread fire point could be hooked - see pets.status direct.server_hooks");
        DirectReq r; r.pending = true; r.row = p->row; r.key = p->key; r.before = have; r.name = p->loc.empty() ? p->name : p->loc; r.at = GetTickCount64();
        g_dreq = r; g_dqueued.store(true, std::memory_order_release);
        guard_note_feature("pets:grant_direct");
        note_locked("Direct hire queued: " + r.name + " (row " + std::to_string(r.row) + ", key " + std::to_string(r.key) + ")");
        json j = status_locked(); j["queued"] = true; j["wait_direct"] = true;
        if (p->guard == 1) j["warning"] = p->why;
        return ok(j, "Direct hire of " + r.name + " queued - it fires on the next server tick (see pets.status / bridge.log [pets])");
    }
    // carrier entry
    const uintptr_t r = dropset_row(car->dropKey);
    uint8_t flag = 0; uint32_t cur = 0;
    if (!r || !read_as(kDS_MercFlag_At(r), flag) || !read_as(kDS_MercKey_At(r), cur)) return fail("NO_TABLE", "carrier drop set not found");
    if (flag != 1) return fail("LAYOUT", "carrier drop set has no mercenary entry at +0xD0 (flag " + std::to_string(flag) + ") - nothing changed");
    if (cur != car->origMerc) return fail("NOT_VANILLA", "carrier drop set key is " + std::to_string(cur) + ", expected " + std::to_string(car->origMerc) + " - run pets.restore first");
    uint16_t type = trinity::game::Inventory::FindTypeIdByKey(car->itemKey);
    if (!type) type = car->type;
    if (type != car->type) log("[pets] %s type id is %u (expected %u) - using %u", car->itemKey, type, car->type, type);
    // arm
    Armed A; A.on = true; A.car = car; A.addr = r; A.orig = cur; A.target = p->key; A.targetRow = p->row; A.before = have;
    A.targetName = p->loc.empty() ? p->name : p->loc; A.t0 = GetTickCount64();
    { auto it = g_petByKey.find(car->origMerc); if (it != g_petByKey.end()) { A.origRow = g_pets[it->second].row; A.beforeOrig = owned.count((uint16_t)A.origRow) ? owned[(uint16_t)A.origRow] : 0; } }
    if (p->key != cur) {
        if (!gated_write(kDS_MercKey_At(r), &p->key, 4, "feature:pets_grant")) return fail("WRITE", "repoint write refused by the guard - nothing changed");
    }
    g_arm = A;
    guard_note_feature("pets:grant");
    if (!trinity::game::Inventory::AddItem(type, 1)) { restore_locked("Add item request refused (another add pending?)"); return fail("ADD", g_last); }
    uint32_t now = 0; read_as(kDS_MercKey_At(r), now);
    note_locked("Armed: " + std::string(car->label) + " now gives " + A.targetName + " (key " + std::to_string(p->key) + ", drop set key " + std::to_string(now) + ")");
    json j = status_locked();
    if (p->guard == 1) j["warning"] = p->why;
    return ok(j, "Use the " + std::string(car->label) + " in your bag to receive " + A.targetName);
}
// ---------------------------------------------------------------- EXPERIMENTAL: any creature (Direct) + release
// REPORT section 9 (read-only RE, 3479). The hire core 0x29AC5F0 -> 0x29AC8F0 -> 0x29ACA90 checks every entry:
//  - 0x2E4B640: CharacterInfo +0x3E _spawnActorType must be 4, 5 or 6, else a clean error (nothing hired);
//  - 0x29ACD5C: bucket[+0xA6 _mercenaryInfo] in a vector sized by the MercenaryInfo count (21) - NO bounds check. A row with no category
//    (0xFFFF) that passes the spawn-type check (turtles: type 6, unique humans: type 4) would write ~1 MB past it = heap corruption.
// So only rows with a real category and spawn type 4/5/6 can be offered; humans (type 4 / NHM_ / NHW_) and objects are not listed at all.
static const char* kGroupNames[] = { "Pet", "Mounts & special", "Dragons", "Other creatures" };
static std::string merc_name(uint16_t m) { return m < g_mercNames.size() ? g_mercNames[m] : m == 0xFFFF ? std::string("none") : "#" + std::to_string(m); }
static const char* merc_where(uint16_t m) {
    switch (m) {
    case 1: return "Stable / horse list (Summon Mount).";
    case 2: return "NOT in the Special Mounts list (Vehicle_Dragon is not a selectable-spawn category). Called only with the Call Dragon skill (knowledge 5133, story-locked): lend it in the Skills tab or with the button below.";
    case 3: case 4: return "Mount menu (war machines).";
    case 5: return "Mount menu (special mounts: bears, wolves, wyverns ...).";
    case 6: return "Clan only - NOT summonable: category 'Vehicle' has no owner summon (_summonOwnerOption 0) and is in no menu. It cannot be ridden by the player.";
    case 7: return "Wagon list.";
    case 8: return "Ship list.";
    case 9: return "Pet menu.";
    case 10: return "Dokev slot (UI unknown).";
    case 11: return "Farm / camp animals.";
    case 12: case 13: return "Fish / insect collection (UI unknown).";
    default: return "Unknown.";
    }
}
static bool starts_with(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
static bool human_category(uint16_t m) {
    if (m >= g_mercNames.size()) return false;
    const std::string& n = g_mercNames[m];
    return starts_with(n, "Mercenary_") || n == "Observer" || n == "RecoveryItem";
}
static uintptr_t cfg_default_row_off() {
    static uintptr_t s_off = 0; if (s_off) return s_off;
    uint8_t b[8]{}; const uintptr_t f = kRVA_DropDefaultMerc;
    if (f && safe_read(game_base() + f + 0x54, b, 8) && b[0] == 0x44 && b[1] == 0x0F && b[2] == 0xB7 && b[3] == 0xA0) { uint32_t d = 0; memcpy(&d, b + 4, 4); if (d && d < 0x1000) return s_off = d; }
    return 0x10A;
}
static uint32_t hire_bucket_count() {
    if (tbl_lazy()) { uintptr_t g = tbl_compat_global("mercenaryinfo"), m = 0; uint32_t n = 0; return g && read_as(g, m) && m && read_as(m + 8, n) ? n : 0; }   // 3840+          // the count the hire core sizes its per-category vector with (live 21)
    uintptr_t p = 0, m = 0, s = 0, t = 0; uint32_t n = 0;
    if (!kRVA_StaticMgrClient) return 0;
    if (!read_as(game_base() + kRVA_StaticMgrClient, p) || p < 0x10000 || !read_as(p, m) || m < 0x10000 || !read_as(m + 8, s) || s < 0x10000 ||
        !read_as(s + kMgr_MercTable, t) || t < 0x10000 || !read_as(t + 8, n)) return 0;
    return n;
}
static void classify_any(AnyRow& a) {
    const std::string lo = lower(a.name);
    if (a.merc == 9) a.group = 0;
    else if (a.merc == 2 || lo.find("dragon") != std::string::npos || lo.find("wyvern") != std::string::npos || lo.find("drake") != std::string::npos) a.group = 2;
    else if (a.merc == 1 || a.merc == 3 || a.merc == 4 || a.merc == 5 || a.merc == 7 || a.merc == 8) a.group = 1;
    else a.group = 3;
    const bool hasCat = a.merc != 0xFFFF && a.merc < g_bucketCnt;
    if (!hasCat) {
        a.tier = 2;
        a.why = (a.st == 4 || a.st == 5 || a.st == 6)
            ? "No mercenary category: the hire core would index its 21-entry category table with 0xFFFF and write outside it (memory corruption / crash). Never offered."
            : "Not a hireable actor (spawn type " + std::to_string(a.st) + ", no mercenary category): the game's own check refuses it, and forcing it would put a "
              "category-less record in your save that the same code would mis-index on load. Never offered.";
        return;
    }
    if (a.st != 4 && a.st != 5 && a.st != 6) { a.tier = 2; a.why = "Spawn type " + std::to_string(a.st) + ": the game's hire check refuses it (nothing would happen)."; return; }
    if (a.key == kBlackWolfKey || lo.find("blackwolf") != std::string::npos || lo.find("black_wolf") != std::string::npos) { a.tier = 2; a.why = "Story companion - blocked."; return; }
    if (lo.find("unique") != std::string::npos || a.name == "MainVehicle") { a.tier = 2; a.why = "Unique story / quest / NPC-owned row - blocked."; return; }
    if (lo.find("trained_dog") != std::string::npos || lo.find("bagpack") != std::string::npos) { a.tier = 2; a.why = "NPC / quest variant - blocked."; return; }
    a.tier = (a.merc == 2 || a.merc == 6 || a.merc == 10 || a.merc == 12 || a.merc == 13) ? 1 : 0;
    if (a.key == kPhoenixKey || a.key == kMacawKey || a.key == kEagleKey) a.warn = "Legendary animal: getting it this way may leave its legendary quest unfinished.";
    if (a.key == kBlackstarKey || a.name == "Riding_Dragon_1") {
        a.tier = 1; a.warn = "Blackstar (Riding_Dragon_1) is story-locked (Call Dragon): getting it early may conflict with the story and its quest may not complete."; }
    if (starts_with(a.name, "Boss_")) { a.tier = 1; a.warn = "Boss row: its AI was made to fight you - as a companion it may idle, not follow, or act oddly."; }
    if (a.merc == 6 && a.warn.empty()) a.warn = "Category 'Vehicle' = creatures NPCs ride; the game never gives one to the player.";
}
static bool build_any_locked() {
    if (!g_any.empty()) return true;
    Tbl mi, ci;
    if (!table("MercenaryInfo", mi, 64)) { g_anyErr = "MercenaryInfo table not found"; return false; }
    if (!table("characterinfo", ci, 20000)) { g_anyErr = "CharacterInfo table not found"; return false; }
    g_bucketCnt = hire_bucket_count();
    if (!g_bucketCnt || g_bucketCnt != mi.cnt) {
        g_anyErr = "hire core category count " + std::to_string(g_bucketCnt) + " != MercenaryInfo rows " + std::to_string(mi.cnt) + " - layout changed, disabled";
        g_bucketCnt = 0; return false; }
    g_mercNames.clear(); for (uint32_t i = 0; i < mi.cnt; ++i) g_mercNames.push_back(row_name(row(mi, i)));
    std::vector<AnyRow> v; g_anyHumans = g_anyObjects = 0;
    for (uint32_t i = 0; i < ci.cnt; ++i) {
        const uintptr_t r = row(ci, i); if (!r) continue;
        AnyRow a; a.row = i; read_as(r + kCI_Key, a.key); a.name = row_name(r);
        if (!a.key || a.name.empty()) continue;
        read_as(r + kCI_Merc, a.merc); read_as(r + kCI_Veh, a.veh); read_as(r + kCI_SpawnType, a.st); read_as(r + kCI_Hirable, a.hir); read_as(r + kCI_Fireable, a.fire);
        uint8_t s = 0; read_as(r + kCI_Single, s); a.single = s != 0;
        const std::string lo = lower(a.name);
        if (a.st == 0 || a.st == 1 || a.st == 7 || starts_with(a.name, "Object_")) { ++g_anyObjects; continue; }
        if (a.st == 4 || human_category(a.merc) || starts_with(a.name, "NHM_") || starts_with(a.name, "NHW_") || starts_with(a.name, "NPC") ||
            lo.find("_clone") != std::string::npos || starts_with(a.name, "Kliff") || starts_with(a.name, "Damian") || starts_with(a.name, "Oongka")) { ++g_anyHumans; continue; }
        if (a.merc != 0xFFFF) loc_text(r + kCI_Name, a.loc);
        classify_any(a); v.push_back(std::move(a));
    }
    if (v.size() < 200) { g_anyErr = "only " + std::to_string(v.size()) + " creature rows - layout looks wrong"; return false; }
    g_any.swap(v); g_anyByRow.clear(); g_anyByKey.clear();
    for (size_t i = 0; i < g_any.size(); ++i) { g_anyByRow[g_any[i].row] = i; g_anyByKey[g_any[i].key] = i; }
    int ok0 = 0; for (auto& x : g_any) if (x.tier != 2) ++ok0;
    log("[pets] experimental catalog: %zu creature rows (%d offerable), %d humans/NPC + %d objects not listed, %u categories",
        g_any.size(), ok0, g_anyHumans, g_anyObjects, g_bucketCnt);
    return true;
}
// Exact match only: row -> that row; key -> the one row whose CharacterInfo key equals it (a duplicated key is refused);
// row AND key -> both must name the same row. Nothing is guessed from names (both Blackstar rows are called "Blackstar").
static const AnyRow* find_any(const json& a, std::string* why = nullptr) {
    const AnyRow* byRow = nullptr; const AnyRow* byKey = nullptr;
    if (a.contains("row")) { auto it = g_anyByRow.find((uint32_t)geti(a, "row", -1)); if (it == g_anyByRow.end()) { if (why) *why = "row not in the creature catalog"; return nullptr; } byRow = &g_any[it->second]; }
    if (a.contains("key")) {
        const uint32_t k = (uint32_t)geti(a, "key", 0); int n = 0;
        for (auto& x : g_any) if (x.key == k) { ++n; byKey = &x; }
        if (n == 0) { if (why) *why = "no creature row has key " + std::to_string(k); return nullptr; }
        if (n > 1) { if (why) *why = "key " + std::to_string(k) + " is used by " + std::to_string(n) + " rows - pass row instead"; return nullptr; }
    }
    if (byRow && byKey && byRow != byKey) { if (why) *why = "row " + std::to_string(byRow->row) + " has key " + std::to_string(byRow->key) + ", not " + std::to_string(byKey->key); return nullptr; }
    return byRow ? byRow : byKey;
}
static json any_json(const AnyRow& r, const std::map<uint16_t, int>& owned) {
    auto it = owned.find((uint16_t)r.row); const int n = it == owned.end() ? 0 : it->second;
    return { {"row", r.row}, {"key", r.key}, {"name", r.loc.empty() ? r.name : r.loc}, {"id", r.name}, {"group", kGroupNames[r.group]},
             {"merc_category", merc_name(r.merc)}, {"merc_row", r.merc == 0xFFFF ? -1 : (int)r.merc}, {"spawn_type", r.st},
             {"vehicle_row", r.veh == 0xFFFF ? -1 : (int)r.veh}, {"unique", r.single}, {"owned", n},
             {"tier", r.tier == 0 ? "ok" : r.tier == 1 ? "needs_ack" : "blocked"}, {"why", r.why}, {"warning", r.warn},
             {"appears_in", r.tier == 2 ? "" : merc_where(r.merc)}, {"fireable_type", r.fire},
             {"release", (r.fire == 1 || r.fire == 2) ? "normal" : "force_only"} };
}
static json list_all_locked(const json& a) {
    if (!build_any_locked()) return fail("NO_TABLE", g_anyErr);
    const std::string q = lower(a.value("q", std::string()));
    int grp = -1;
    if (a.contains("group")) {
        if (a["group"].is_string()) { const std::string g = lower(a["group"].get<std::string>());
            grp = g == "pet" || g == "pets" ? 0 : starts_with(g, "mount") ? 1 : starts_with(g, "dragon") ? 2 : starts_with(g, "other") ? 3 : -1; }
        else grp = geti(a, "group", -1);
    }
    const size_t maxn = (size_t)(std::max)(1, geti(a, "max", 300)); const bool withBlocked = geti(a, "blocked", 1) != 0;
    std::map<uint16_t, int> owned; const bool clanOk = clan_rows(owned);
    json arr = json::array(); size_t matched = 0; int cnt[4]{};
    for (auto& r : g_any) if (r.tier != 2) ++cnt[r.group];
    for (int pass = 0; pass < 2; ++pass)
        for (auto& r : g_any) {
            if ((r.tier == 2) != (pass == 1)) continue;
            if (grp >= 0 && r.group != grp) continue;
            if (!withBlocked && r.tier == 2) continue;
            if (!q.empty() && lower(r.loc).find(q) == std::string::npos && lower(r.name).find(q) == std::string::npos && std::to_string(r.key) != q &&
                lower(merc_name(r.merc)).find(q) == std::string::npos) continue;
            ++matched; if (arr.size() < maxn) arr.push_back(any_json(r, owned));
        }
    return ok({ {"count", arr.size()}, {"matched", matched}, {"creature_rows", g_any.size()},
                {"offerable_by_group", { {"Pet", cnt[0]}, {"Mounts & special", cnt[1]}, {"Dragons", cnt[2]}, {"Other creatures", cnt[3]} }},
                {"not_listed_humans_npcs", g_anyHumans}, {"not_listed_objects", g_anyObjects}, {"categories", g_mercNames}, {"clan_read", clanOk},
                {"rows", arr}, {"note", "tier ok = add freely, needs_ack = pets.grant_any {ack:true}, blocked = never (see why). A guard save backup is made before every grant/release."} });
}
// Guard save backup FIRST (worker thread), then queue for the server-thread fire point. Nothing is called if the backup fails.
static void any_backup_then_queue(DirectReq r) {
    const int gen = g_anyGen.load();
    json b;
    for (int i = 0; i < 20; ++i) {
        b = guard_cmd_backup(json{ {"reason", r.kind == 1 ? "pets_release" : "pets_any"} });
        if (b.value("code", std::string()) != "BUSY") break;
        Sleep(500);
    }
    std::lock_guard<std::recursive_mutex> lk(g_pm);
    g_anyStage = 0;
    auto finish = [&](const std::string& m) { g_dlast = { {"kind", r.kind == 1 ? "release" : "hire"}, {"target", r.name}, {"message", m} }; ++g_dseq; note_locked(m); };
    if (gen != g_anyGen.load()) { finish("Experimental request dropped (off / reload during the save backup) - nothing done"); return; }
    if (!b.value("ok", false)) { finish("Save backup FAILED (" + b.value("message", std::string("?")) + ") - " + r.name + " NOT " + (r.kind ? "released" : "hired")); return; }
    g_anyBackup = b.contains("data") ? b["data"].value("path", std::string()) : std::string();
    log("[pets] experimental: save backup before %s %s -> %s", r.kind == 1 ? "release of" : "hire of", r.name.c_str(), g_anyBackup.c_str());
    if (g_dreq.pending || g_dwatch.on) { finish("Another direct request is running - " + r.name + " not queued (backup kept)"); return; }
    r.pending = true; r.at = GetTickCount64();
    g_dreq = r; g_dqueued.store(true, std::memory_order_release);
    note_locked(std::string(r.kind == 1 ? "Release" : "Experimental hire") + " queued: " + r.name + " (backup " + g_anyBackup + ")");
}
static json any_common_checks() {
    std::string why;
    if (!verified_build(&why)) return fail("UNVERIFIED", why);
    if (tx_active()) return fail("BUSY", "The game is saving - try again in a moment");
    if (g_anyStage.load() || g_dreq.pending || g_dwatch.on) return fail("BUSY", "Another direct hire / release is in progress - see pets.status");
    if (g_arm.on) return fail("BUSY", "An item-carrier grant is armed - use the item or pets.cancel first");
    if (!build_any_locked()) return fail("NO_TABLE", g_anyErr);
    return json();
}
static json grant_any_locked(const json& a) {
    json c = any_common_checks(); if (!c.is_null()) return c;
    const AnyRow* p = find_any(a);
    if (!p) return fail("BLOCKED", "Not a creature row: humans, NPC characters, objects and unknown rows are blocked");
    const std::string nm = p->loc.empty() ? p->name : p->loc;
    if (p->tier == 2) return fail("BLOCKED", nm + ": " + p->why);
    if (p->tier == 1 && !geti(a, "ack", 0))
        return fail("NEEDS_ACK", nm + " is risky (" + merc_name(p->merc) + (p->warn.empty() ? std::string() : ": " + p->warn) +
                                  ") - pass ack:true = 'I understand this may break my save'");
    std::map<uint16_t, int> owned;
    if (!clan_rows(owned)) return fail("NOT_READY", "Clan not readable yet - load into the world first");
    const int have = owned.count((uint16_t)p->row) ? owned[(uint16_t)p->row] : 0;
    if (have > 0) return fail("OWNED", nm + " is already in your clan (the direct path cannot add a second one)");
    DirectEnv e = direct_env(false);
    if (!e.ok) return fail("NOT_READY", "direct path: " + e.why);
    if (install_server_hooks() == 0) return fail("NO_HOOK", "direct path: no server-thread fire point could be hooked - see pets.status direct.server_hooks");
    DirectReq r; r.row = p->row; r.key = p->key; r.before = have; r.name = nm; r.kind = 0;
    g_anyStage = 1; guard_note_feature("pets:grant_any");
    note_locked("Experimental: backing up saves, then hiring " + nm + " (" + merc_name(p->merc) + ", row " + std::to_string(p->row) + ")");
    std::thread([r]() { any_backup_then_queue(r); }).detach();
    json j = status_locked(); j["target"] = any_json(*p, owned); j["queued"] = true;
    if (!p->warn.empty()) j["warning"] = p->warn;
    return ok(j, "Backing up saves, then hiring " + nm + " via direct (fires on the next server tick). Appears in: " + merc_where(p->merc));
}
static json release_locked(const json& a) {
    json c = any_common_checks(); if (!c.is_null()) return c;
    std::string fwhy; const AnyRow* p = find_any(a, &fwhy);
    if (!p) return fail("BLOCKED", "No exact creature row: " + (fwhy.empty() ? std::string("pass row or key") : fwhy) + " (only creature rows can be released, not humans / NPC / objects)");
    const std::string nm = (p->loc.empty() ? p->name : p->loc) + " [" + p->name + " row " + std::to_string(p->row) + " key " + std::to_string(p->key) + "]";
    if (p->tier == 2) return fail("BLOCKED", nm + ": story / unique / non-hireable row - not released by the trainer (" + p->why + ")");
    const bool fireable = p->fire == 1 || p->fire == 2, force = geti(a, "force", 0) != 0;
    if (!fireable && !force)
        return fail("GAME_FORBIDS", nm + ": the game marks it NOT releasable (CharacterInfo _mercenaryFireableType " + std::to_string(p->fire) +
                    "; the player release returns eErrNoCantFireMercenary 0x2B3DB5EB). force:true uses the game's own system release (FireMercenary u8 0, "
                    "which skips only that check) - untested; a save backup is made first. Alternative: restore the save backup taken before the hire.");
    if (!fire_code_ok()) return fail("CODE", "FireMercenary code bytes differ on this build - release disabled");
    uint64_t no = 0; int have = 0;
    if (!clan_record(clan_comp(), (uint16_t)p->row, &no, &have)) return fail("NOT_OWNED", nm + " is not in your clan");
    if (!geti(a, "confirm", 0))
        return fail("NEEDS_CONFIRM", "pets.release removes " + nm + " (MercenaryNo " + hexstr(no) + ") from your clan with the game's own release - pass confirm:true");
    DirectEnv e = direct_env(false);
    if (!e.ok) return fail("NOT_READY", "direct path: " + e.why);
    if (install_server_hooks() == 0) return fail("NO_HOOK", "no server-thread fire point could be hooked");
    DirectReq r; r.row = p->row; r.key = p->key; r.before = have; r.name = nm; r.kind = 1; r.mercNo = no; r.fireFlag = fireable ? 1 : 0;
    g_anyStage = 1; guard_note_feature("pets:release");
    note_locked("Release: backing up saves, then releasing " + nm + " (MercenaryNo " + hexstr(no) + ")");
    std::thread([r]() { any_backup_then_queue(r); }).detach();
    json j = status_locked(); j["queued"] = true; j["mercenary_no"] = hexstr(no);
    return ok(j, "Backing up saves, then releasing " + nm + " (game's own release)");
}
json pets_call(const std::string& fn, const json& a) {
    if (fn == "pets.grant") {
        int seq0 = 0; json r;
        { std::lock_guard<std::recursive_mutex> lk(g_pm); seq0 = g_dseq.load(); r = grant_locked(a.is_object() ? a : json::object()); }
        const bool queued = r.value("ok", false) && r.contains("data") && r["data"].value("wait_direct", false);
        // On the game thread (panel / ENGINE.CALL) never wait - the request fires on this thread's next tick (nexus fix 09:50).
        if (!queued || GetCurrentThreadId() == g_petsTid.load() || GetCurrentThreadId() == main_thread_id() || !g_petsTid.load()) return r;
        for (int i = 0; i < 80 && g_dseq.load() == seq0; ++i) Sleep(50);
        std::lock_guard<std::recursive_mutex> lk(g_pm);
        json j = status_locked();
        return g_dseq.load() != seq0 ? ok(j, g_dlast.value("message", std::string("done"))) : ok(j, "queued - not fired yet");
    }
    std::lock_guard<std::recursive_mutex> lk(g_pm);
    if (fn == "pets.status") return ok(status_locked());
    if (fn == "pets.direct_probe") {                // READ-ONLY
        DirectEnv e = direct_env(GetCurrentThreadId() == g_petsTid.load());
        return ok({ {"ready", e.ok}, {"why", e.why}, {"fn", hexstr(e.fn)}, {"clan", hexstr(e.clan)}, {"config", hexstr(e.cfg)},
                    {"config_default_row", e.defRow}, {"realm_flag", hexstr(e.flag)}, {"realm", e.realm}, {"tls_1EB", e.serverThread},
                    {"scratch_250", hexstr(e.scratch)}, {"on_game_thread", GetCurrentThreadId() == g_petsTid.load()},
                    {"thread", (uint64_t)GetCurrentThreadId()}, {"game_thread", (uint64_t)g_petsTid.load()}, {"main_thread", (uint64_t)main_thread_id()},
                    {"server_hooks", server_hooks_json()} });
    }
    if (fn == "pets.cancel") { if (!g_arm.on) return ok(status_locked(), "nothing armed"); restore_locked("Cancelled - carrier drop set restored"); return ok(status_locked()); }
    if (fn == "pets.restore") {
        if (g_arm.on) restore_locked("pets.restore: armed grant cancelled");
        int n = 0;
        for (auto& c : kCarriers) {
            const uintptr_t r = dropset_row(c.dropKey); uint32_t cur = 0; uint8_t f = 0;
            if (r && read_as(kDS_MercFlag_At(r), f) && f == 1 && read_as(kDS_MercKey_At(r), cur) && cur != c.origMerc &&
                gated_write(kDS_MercKey_At(r), &c.origMerc, 4, "feature:pets_grant")) ++n;
        }
        note_locked("pets.restore: " + std::to_string(n) + " carrier key(s) put back to vanilla");
        return ok(status_locked());
    }
    if (fn == "pets.dropset_probe") {               // READ-ONLY
        const uint32_t key = (uint32_t)geti(a, "key", 170506);
        const uintptr_t r = dropset_row(key);
        if (!r) return fail("NOT_FOUND", "no DropSetInfo row with key " + std::to_string(key));
        Tbl t; table("dropsetinfo", t, 100000, kRVA_DropSetGlobal);
        uint8_t f = 0, raw[0xE0]{}; uint32_t mk = 0; read_as(kDS_MercFlag_At(r), f); read_as(kDS_MercKey_At(r), mk); safe_read(r, raw, sizeof raw);
        json j = { {"global", hexstr(t.g)}, {"global_rva", hexstr(t.g ? t.g - game_base() : 0)}, {"rows", t.cnt}, {"row", hexstr(r)}, {"name", row_name(r)},
                   {"merc_flag_D0", f}, {"merc_key_D8", mk}, {"row_hex", to_hex(raw, sizeof raw)} };
        Tbl ci; if (mk && table("characterinfo", ci, 20000))
            for (uint32_t i = 0; i < ci.cnt; ++i) { const uintptr_t c = row(ci, i); uint32_t k = 0; if (c && read_as(c + kCI_Key, k) && k == mk) {
                std::string l; loc_text(c + kCI_Name, l); uint16_t m = 0; read_as(c + kCI_Merc, m);
                j["merc_character"] = { {"row", i}, {"id", row_name(c)}, {"name", l}, {"merc_category", m} }; break; } }
        return ok(j);
    }
    if (fn == "pets.list_all") return list_all_locked(a.is_object() ? a : json::object());
    if (fn == "pets.grant_any") return grant_any_locked(a.is_object() ? a : json::object());
    if (fn == "pets.release") return release_locked(a.is_object() ? a : json::object());
    if (fn == "pets.list") {
        if (!build_catalog_locked()) return fail("NO_TABLE", g_catErr);
        const std::string q = lower(a.value("q", std::string())); const size_t maxn = (size_t)(std::max)(1, geti(a, "max", 400));
        const bool all = geti(a, "all", 1) != 0;   // include blocked rows (greyed in the panel)
        std::map<uint16_t, int> owned; const bool clanOk = clan_rows(owned);
        json arr = json::array(), mine = json::array();
        for (auto& p : g_pets) {
            if (owned.count((uint16_t)p.row)) mine.push_back(p.loc.empty() ? p.name : p.loc);
            if (!all && p.guard == 2) continue;
            if (!q.empty() && lower(p.loc).find(q) == std::string::npos && lower(p.name).find(q) == std::string::npos && std::to_string(p.key) != q) continue;
            if (arr.size() < maxn) arr.push_back(pet_json(p, owned));
        }
        return ok({ {"count", arr.size()}, {"pet_rows", g_pets.size()}, {"clan_read", clanOk}, {"owned_pets", mine}, {"pets", arr} });
    }
    return fail("NOT_FOUND", "no pets call '" + fn + "'");
}
void pets_init() { add_main_tick(pets_tick); }

// ---------------------------------------------------------------- UI (Items > PETS)
static std::mutex g_ui_m; static json g_ui_list, g_ui_st; static std::atomic<bool> g_ui_busy{false}, g_ui_act{false};
static ULONGLONG g_ui_t = 0; static char g_ui_q[64] = {}; static std::string g_ui_lastq = "\x01"; static int g_ui_sel = -1, g_ui_car = 0;
static void ui_job(std::function<void()> f, bool action) {
    if (action) { if (g_ui_act.exchange(true)) return; } else if (g_ui_busy.load()) return;
    std::thread([f, action]() {
        while (g_ui_busy.exchange(true)) Sleep(20);
        try { f(); } catch (...) {}
        g_ui_busy = false; if (action) g_ui_act = false;
    }).detach();
}
static void ui_refresh(const std::string& q) {
    ui_job([q]() {
        json l = engine_call("pets.list", { {"q", q}, {"max", 400} }); json s = engine_call("pets.status", json::object());
        std::lock_guard<std::mutex> lk(g_ui_m); if (l.value("ok", false)) g_ui_list = l["data"]; if (s.value("ok", false)) g_ui_st = s["data"];
    }, false);
}
// ---- EXPERIMENTAL section (collapsible, above the normal list)
static json g_ax_list; static char g_ax_q[64] = {}; static std::string g_ax_key = "\x01"; static int g_ax_group = 0, g_ax_sel = -1;
static bool g_ax_blocked = false, g_ax_ack = false, g_ax_force = false; static ULONGLONG g_ax_t = 0, g_ax_relArm = 0;
static void draw_any(const json& st) {
    using namespace ui;
    ImGui::PushStyleColor(ImGuiCol_Header, rgbv(0x5A1A20)); ImGui::PushStyleColor(ImGuiCol_HeaderHovered, rgbv(0x7A2028));
    const bool open = ImGui::CollapsingHeader(trl("EXPERIMENTAL - any creature (Direct)##pany").c_str());
    ImGui::PopStyleColor(2);
    if (!open) return;
    const ULONGLONG now = GetTickCount64();
    static const char* kGrp[] = { "All", "Pet", "Mounts & special", "Dragons", "Other creatures" };
    const std::string key = std::string(g_ax_q) + "|" + std::to_string(g_ax_group) + "|" + (g_ax_blocked ? "1" : "0");
    if ((key != g_ax_key || now - g_ax_t > 2500) && !g_ui_busy.load()) {
        g_ax_key = key; g_ax_t = now;
        const std::string q = g_ax_q; const int grp = g_ax_group - 1; const bool bl = g_ax_blocked;
        ui_job([q, grp, bl]() {
            json l = engine_call("pets.list_all", { {"q", q}, {"group", grp}, {"max", 300}, {"blocked", bl} });
            std::lock_guard<std::mutex> lk(g_ui_m); g_ax_list = l.value("ok", false) ? l["data"] : json{ {"error", l.value("message", std::string("failed"))} };
        }, false);
    }
    json L; { std::lock_guard<std::mutex> lk(g_ui_m); L = g_ax_list; }
    ImGui::TextColored(rgbv(kAmber), "%s", tr("Creatures the game never offers as pets, hired through the same Direct path. A save backup is made before every add / release."));
    ImGui::TextDisabled("%s", tr("Never offered: rows with no mercenary category (the hire code would corrupt memory), humans / NPCs, story & unique rows."));
    const char* grp_tr[5]; for (int i = 0; i < 5; ++i) grp_tr[i] = tr(kGrp[i]);
    ImGui::SetNextItemWidth(S(170)); ImGui::Combo("##axg", &g_ax_group, grp_tr, 5); ImGui::SameLine();
    ImGui::SetNextItemWidth(S(240)); ImGui::InputTextWithHint("##axq", tr("Search (name, id, key, category)..."), g_ax_q, sizeof g_ax_q); ImGui::SameLine();
    ImGui::Checkbox(tr("Show blocked / not hireable"), &g_ax_blocked);
    const float avail = ImGui::GetContentRegionAvail().x, side = (std::max)(S(360), avail * 0.45f), left = avail - side - S(8), h = S(300);
    const json rows = L.is_object() ? L.value("rows", json::array()) : json::array();
    ImGui::BeginChild("##axlist", ImVec2(left, h), ImGuiChildFlags_Borders);
    if (L.is_null()) ImGui::TextDisabled("%s", tr("Reading the creature table..."));
    else if (L.contains("error")) ImGui::TextColored(rgbv(kAmber), "%s", tr_msg(L.value("error", std::string())).c_str());
    for (auto& p : rows) {
        const int r = p.value("row", -1); const std::string t = p.value("tier", std::string("ok"));
        const std::string tg1 = p.value("owned", 0) ? std::string("  ") + tr("[owned]") : std::string();
        const std::string tg2 = t == "needs_ack" ? std::string("  ") + tr("[risky]") : t == "blocked" ? std::string("  ") + tr("[blocked]") : std::string();
        char l[400]; snprintf(l, sizeof l, "%s   (%s)  [%s]%s%s%s##ax%d", p.value("name", std::string()).c_str(), p.value("id", std::string()).c_str(),
                              p.value("merc_category", std::string()).c_str(), tg1.c_str(),
                              tg2.c_str(), p.value("warning", std::string()).empty() ? "" : "  [!]", r);
        ImGui::BeginDisabled(t == "blocked");
        if (ImGui::Selectable(l, g_ax_sel == r)) { if (g_ax_sel != r) { g_ax_ack = false; g_ax_force = false; } g_ax_sel = r; }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            const std::string tip = t == "blocked" ? p.value("why", std::string()) : p.value("warning", std::string());
            if (!tip.empty()) ImGui::SetTooltip("%s", tr_msg(tip).c_str());
        }
    }
    if (L.is_object() && L.value("matched", 0) > (int)rows.size()) ImGui::TextDisabled(tr("... %d more - refine the search"), L.value("matched", 0) - (int)rows.size());
    ImGui::EndChild();
    ImGui::SameLine();
    card_begin("##axcard", ImVec2(side, h));
    const json* sel = nullptr; for (auto& p : rows) if (p.value("row", -1) == g_ax_sel) { sel = &p; break; }
    const bool busy = st.is_object() && st.contains("experimental") && st["experimental"].value("stage", std::string()) == "backing_up";
    const bool inprog = busy || (st.is_object() && st.contains("direct") && (st["direct"].value("queued", false) || st["direct"].value("watching", false)));
    if (sel) {
        const std::string t = sel->value("tier", std::string());
        label(tr("Selected")); ImGui::TextWrapped("%s", sel->value("name", std::string()).c_str());
        ImGui::TextDisabled(tr("%s - key %u - row %d - category %s - spawn type %d"), sel->value("id", std::string()).c_str(), sel->value("key", 0u),
                            sel->value("row", 0), sel->value("merc_category", std::string()).c_str(), sel->value("spawn_type", 0));
        if (!sel->value("appears_in", std::string()).empty()) { label(tr("Where it will appear")); ImGui::TextWrapped("%s", sel->value("appears_in", std::string()).c_str()); }
        if (!sel->value("warning", std::string()).empty()) ImGui::TextColored(rgbv(kAmber), "%s", tr_msg(sel->value("warning", std::string())).c_str());
        const bool owned = sel->value("owned", 0) > 0;
        if (t == "needs_ack") ImGui::Checkbox(tr("I understand this may break my save"), &g_ax_ack);
        ImGui::BeginDisabled(t == "blocked" || owned || (t == "needs_ack" && !g_ax_ack) || g_ui_act.load() || tx_active() || inprog);
        if (primary(tr("ADD (Direct)"))) {
            const int r = g_ax_sel; const bool ack = g_ax_ack;
            ui_job([r, ack]() { json res = engine_call("pets.grant_any", { {"row", r}, {"ack", ack} });
                toast(res.value("ok", false) ? res.value("message", std::string("Queued")) : "Add: " + res.value("message", std::string("failed"))); g_ax_t = 0; g_ui_t = 0; }, true);
            g_ax_ack = false;
        }
        ImGui::EndDisabled();
        if (owned && sel->value("merc_row", -1) == 2) {     // Vehicle_Dragon: summoned only by Call Dragon (knowledge 5133)
            ImGui::BeginDisabled(g_ui_act.load());
            if (primary(tr("Lend Call Dragon (skill 5133)"))) {
                ui_job([]() { json res = engine_call("knowledge.lend", { {"index", (int)kCallDragonIdx}, {"level", 1} });
                    const bool on = res.value("ok", false) && res["data"].value("lend_on", false);
                    toast(!res.value("ok", false) ? "Call Dragon: " + res.value("message", std::string("failed"))
                          : on ? std::string("Call Dragon lent - use the dragon call. Quests still see it as NOT learned.")
                               : std::string("Call Dragon lent, but skill lending is OFF - turn it on in the Skills tab")); }, true);
            }
            ImGui::EndDisabled();
            ImGui::SameLine(); ImGui::TextDisabled("%s", tr("(undo: Skills tab / knowledge.lend level 0)"));
        }
        if (owned) {
            ImGui::TextColored(rgbv(kAmber), "%s", tr("Already in your clan."));
            const bool forceOnly = sel->value("release", std::string("normal")) == "force_only";
            if (forceOnly) { ImGui::TextColored(rgbv(kAmber), "%s", tr("The game marks this creature NOT releasable."));
                ImGui::Checkbox(tr("Force: game's system release (untested)"), &g_ax_force); }
            const bool armedRel = now - g_ax_relArm < 4000;
            ImGui::BeginDisabled(g_ui_act.load() || tx_active() || inprog || (forceOnly && !g_ax_force));
            if (danger(armedRel ? tr("Click again to RELEASE (undo)") : tr("Release (undo) - game's own release"))) {
                if (!armedRel) g_ax_relArm = now;
                else { g_ax_relArm = 0; const int r = g_ax_sel; const uint32_t k = sel->value("key", 0u); const bool f = forceOnly && g_ax_force; g_ax_force = false;
                    ui_job([r, k, f]() { json res = engine_call("pets.release", { {"row", r}, {"key", k}, {"confirm", true}, {"force", f} });
                        toast(res.value("ok", false) ? res.value("message", std::string("Releasing")) : "Release: " + res.value("message", std::string("failed"))); g_ax_t = 0; g_ui_t = 0; }, true); }
            }
            ImGui::EndDisabled();
        }
        if (t == "blocked") ImGui::TextColored(rgbv(kAmber), "%s", tr_msg(sel->value("why", std::string())).c_str());
    } else ImGui::TextDisabled("%s", tr("Pick a creature on the left."));
    if (inprog) ImGui::TextColored(rgbv(kGreen), "%s", busy ? tr("Backing up your saves...") : tr("Direct request in progress..."));
    if (st.is_object() && st.contains("experimental")) {
        const std::string b = st["experimental"].value("last_backup", std::string());
        if (!b.empty()) ImGui::TextDisabled(tr("Last backup: %s"), b.c_str());
    }
    if (L.is_object() && L.contains("offerable_by_group")) {
        const json& g = L["offerable_by_group"];
        ImGui::TextDisabled(tr("Offerable: %d pets, %d mounts, %d dragons, %d other  |  not listed: %d humans/NPC, %d objects"),
            g.value("Pet", 0), g.value("Mounts & special", 0), g.value("Dragons", 0), g.value("Other creatures", 0),
            L.value("not_listed_humans_npcs", 0), L.value("not_listed_objects", 0));
    }
    card_end();
    ImGui::Dummy(ImVec2(0, S(6)));
}
void draw_pets() {
    using namespace ui;
    const ULONGLONG now = GetTickCount64();
    const std::string q = g_ui_q;
    if (q != g_ui_lastq || now - g_ui_t > 2000) { if (!g_ui_busy.load()) { g_ui_lastq = q; g_ui_t = now; ui_refresh(q); } }
    json L, st; { std::lock_guard<std::mutex> lk(g_ui_m); L = g_ui_list; st = g_ui_st; }
    label(tr("Add a pet - the game's own hire path"));
    ImGui::TextDisabled("%s", tr("Pick a pet, press Add. Direct: the game hires it straight into your pet menu. Item carriers: use the item from your bag."));
    draw_any(st);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float side = (std::max)(S(360), avail * 0.45f), left = avail - side - S(8);
    // ---- left: search + list
    ImGui::BeginChild("##petlist", ImVec2(left, 0), ImGuiChildFlags_Borders);
    ImGui::SetNextItemWidth(-1); ImGui::InputTextWithHint("##petq", tr("Search pets (name, id or key)..."), g_ui_q, sizeof g_ui_q);
    const json pets = L.is_object() ? L.value("pets", json::array()) : json::array();
    if (L.is_null()) ImGui::TextDisabled("%s", tr("Reading the pet table..."));
    for (auto& p : pets) {
        const int r = p.value("row", -1); const std::string g = p.value("guard", std::string("ok"));
        const int own = p.value("owned", 0);
        const std::string tg1 = own ? std::string("  ") + tr("[owned]") : std::string();
        const std::string tg2 = g == "warn" ? std::string("  ") + tr("[legendary]") : std::string();
        const std::string tg3 = g == "blocked" ? std::string("  ") + tr("[blocked]") : std::string();
        char l[400]; snprintf(l, sizeof l, "%s   (%s)%s%s%s##pr%d", p.value("name", std::string()).c_str(), p.value("id", std::string()).c_str(),
                              tg1.c_str(), tg2.c_str(), tg3.c_str(), r);
        ImGui::BeginDisabled(g == "blocked");
        if (ImGui::Selectable(l, g_ui_sel == r)) g_ui_sel = r;
        ImGui::EndDisabled();
        if (g == "blocked" && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", tr_msg(p.value("why", std::string())).c_str());
    }
    ImGui::EndChild();
    ImGui::SameLine();
    // ---- right: card
    card_begin("##petcard", ImVec2(side, 0));
    const json* sel = nullptr; for (auto& p : pets) if (p.value("row", -1) == g_ui_sel) { sel = &p; break; }
    if (L.is_object()) {
        std::string mine; for (auto& m : L.value("owned_pets", json::array())) mine += (mine.empty() ? "" : ", ") + m.get<std::string>();
        label(tr("Your pets")); ImGui::TextWrapped("%s", mine.empty() ? tr("(none read yet)") : mine.c_str());
    }
    label(tr("Carrier item"));
    const char* cars[] = { tr("Direct - straight to your pet menu (no item)"), tr("Sigil of Solidarity (Phoenix) - item"), tr("Companion Chest (DLC01, unverified) - item") };
    ImGui::SetNextItemWidth(-1); ImGui::Combo("##petcar", &g_ui_car, cars, 3);
    if (g_ui_car == 0) ImGui::TextDisabled("%s", tr("Uses the game's own default-companion hire. No item, works before any story point."));
    if (g_ui_car == 1) ImGui::TextColored(rgbv(kAmber), "%s", tr("The sigil cannot be used before the Phoenix story point."));
    if (g_ui_car == 2) ImGui::TextColored(rgbv(kAmber), "%s", tr("The chest is a DLC reward item - it may not open without the DLC."));
    ImGui::Dummy(ImVec2(0, S(4)));
    if (sel) {
        label(tr("Selected"));
        ImGui::Text("%s", sel->value("name", std::string()).c_str());
        ImGui::TextDisabled(tr("%s  -  key %u  -  row %d%s"), sel->value("id", std::string()).c_str(), sel->value("key", 0u), sel->value("row", 0), sel->value("unique", false) ? (std::string("  -  ") + tr("unique")).c_str() : "");
        if (sel->value("guard", std::string()) == "warn") ImGui::TextColored(rgbv(kAmber), "%s", tr("Warning: legendary animal - it may leave its legendary quest unfinished."));
        if (sel->value("owned", 0) > 0) ImGui::TextColored(rgbv(kAmber), "%s", tr("Already in your clan."));
    } else ImGui::TextDisabled("%s", tr("Pick a pet on the left."));
    const bool armed = st.is_object() && st.value("armed", false);
    ImGui::BeginDisabled(!sel || armed || g_ui_act.load() || tx_active() || (sel && sel->value("owned", 0) > 0));
    if (primary(tr("ADD PET"))) {
        const int r = g_ui_sel; const std::string c = g_ui_car == 2 ? "chest" : g_ui_car == 1 ? "sigil" : "direct";
        ui_job([r, c]() {
            json res = engine_call("pets.grant", { {"row", r}, {"carrier", c} });
            toast(res.value("ok", false) ? res.value("message", std::string("Armed")) : "Add pet: " + res.value("message", std::string("failed")));
            g_ui_t = 0;
        }, true);
    }
    ImGui::EndDisabled();
    if (armed) {
        ImGui::TextColored(rgbv(kGreen), "%s", tr_msg(st.value("hint", std::string())).c_str());
        ImGui::TextDisabled(tr("Pet: %s  -  restores itself in %lld s or right after the hire"), st.value("target", std::string()).c_str(), st.value("seconds_left", 0ll));
        if (ghost(tr("Reset carrier (item stays)"))) ui_job([]() { engine_call("pets.cancel", json::object()); g_ui_t = 0; }, true);
        ImGui::TextDisabled("%s", tr("Puts the carrier back to normal. An item already in your bag stays and then gives its usual pet."));
    }
    if (st.is_object() && st.contains("direct") && (st["direct"].value("queued", false) || st["direct"].value("watching", false)))
        ImGui::TextColored(rgbv(kGreen), "%s", tr("Direct hire in progress..."));
    if (st.is_object()) { label(tr("Last")); ImGui::TextWrapped("%s", tr_msg(st.value("last", std::string())).c_str()); }
    card_end();
}
} // namespace wb
