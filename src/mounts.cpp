// Crimson Bridge - mounts (hand-written, client module, hot-reloadable). Research: analysis\mounts\REPORT.md.
// Static table edits only (never the clan / save records). Every write goes through gated_write and every
// original is kept, so off / all-off / retire puts back exactly what was found.
//   mount_no_cooldown : CharacterInfo +0x158 _callMercenaryCoolTime -> 0 on every mount row (MercenaryInfo
//                       category Vehicle* / Wagon). Horses are already 0; special 300, dragon/war machines 3600, balloons 9000.
//   mount_limits      : MercenaryInfo +0x50 _defaultLimitHireCount / +0x54 _maxLimitHireCount (only limited values,
//                       -1 = unlimited is left alone) raised to the stable limit; +0x58 _defaultLimitSummonCount raised
//                       to the summon count when that is set (0 = leave alone). Rows: Vehicle*, Wagon, Pet, Dokev.
//   mount god mode    : wb::g_mountGod, read by the Trinity damage / stat hooks (port_sources patch_mount_god).
//   pet slot (Trinity): mount_pet_slot_tick() replaces Trinity's UpdatePetSlotCapacity (patch_pet_slot_2_04).
//   mount_bond        : "Mounts: fast leveling + full trust" - friendly (bond = exp) records of owned mounts raised to
//                       max, other mount gains x mult. Hook side via port_sources patch_mount_bond (see the section below).
// AI doorway: ENGINE.CALL mount.status / mount.config {limit, summon, god}, mount.bond_status / mount.bond_config.
#include "common.h"
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <cmath>
#include "trinity/game/inventory.h"
#include "trinity/game/player.h"
#include "trinity/game/friendly.h"

namespace wb {
std::string game_build_id();
bool feature_on(const std::string& name);
json feature_set(const std::string& name, const json& value);

std::atomic<bool> g_mountGod{false};
std::atomic<int> g_mountLimit{200}, g_mountSummon{0};
static void grow_restore_locked();   // Level of Growth section below
static std::atomic<bool> g_bondOn{false};   // mount_bond armed (see the mount bond section below)

// CharacterInfo / MercenaryInfo offsets are written for 3479 and translated by field name on newer games (heal.cpp heal_fo)
#define kCI_Merc (heal_fo("CharacterInfo", 0xA6))     // _mercenaryInfo (0xA4 on 3840)
#define kCI_Cool (heal_fo("CharacterInfo", 0x158))    // _callMercenaryCoolTime
#define kCI_Unique (heal_fo("CharacterInfo", 0x48))   // _isUnique (0x44 on 3840)
#define kMI_Key (heal_fo("MercenaryInfo", 0x08))      // row key (+0 on 3840)
#define kMI_Hire (heal_fo("MercenaryInfo", 0x50))     // _defaultLimitHireCount
#define kMI_MaxHire (heal_fo("MercenaryInfo", 0x54))  // _maxLimitHireCount
#define kMI_Summon (heal_fo("MercenaryInfo", 0x58))   // _defaultLimitSummonCount
static std::recursive_mutex g_m;

static bool verified_build(std::string* why) {
    // 3527: CharacterInfo / MercenaryInfo field map identical to 3479 (analysis\port3527\fmap.json), vtables by RTTI name
    if (heal_table_build(game_build()) && (game_build() == 3479 || game_build() == 3527)) return true;
    // other builds: self-heal must have verified the CharacterInfo / MercenaryInfo field map and the four vtables (heal.cpp)
    if (!heal_table_build(game_build()) && heal_layout_ok("CharacterInfo") && heal_layout_ok("MercenaryInfo") &&
        heal_rva("vt.clan") && heal_rva("vt.merc_actor") && heal_rva("vt.srv_friendly") && heal_rva("vt.cli_friendly")) return true;
    if (why) *why = "mount table offsets not verified on game " + game_version() + " (auto-heal could not verify them)";
    return false;
}
struct Tbl { uintptr_t g = 0, tbl = 0, defs = 0; uint32_t cnt = 0; };
static bool table(const char* name, Tbl& t, uint32_t maxRows) {
    static std::map<std::string, uintptr_t> cache;
    uintptr_t g = cache[name];
    if (!g) { g = trinity::game::Inventory::FindTableGlobal(name); cache[name] = g; }
    t.g = g;
    return g && read_as(g, t.tbl) && t.tbl > 0x10000 && read_as(t.tbl + 8, t.cnt) && t.cnt && t.cnt <= maxRows &&
           read_as(t.tbl + 0x58, t.defs) && t.defs > 0x10000;
}
static uintptr_t row(const Tbl& t, uint32_t i) { uintptr_t r = 0; return i < t.cnt && read_as(t.defs + 8ull * i, r) && r > 0x10000000 ? r : 0; }
static std::string row_name(uintptr_t r) {
    uintptr_t w = 0, c = 0; char b[64]{};
    if (!r || !tbl_row_w(r, w) || !w) return {};
    if (read_as(w, c) && c && safe_read(c, b, sizeof b - 1) && b[0] > 0x20 && b[0] < 0x7F) return std::string(b, strnlen(b, sizeof b - 1));
    return {};
}
// MercenaryInfo rows by category name
static bool is_mount_cat(const std::string& n) { return n.rfind("Vehicle", 0) == 0 || n == "Wagon"; }
static bool is_limit_cat(const std::string& n) { return is_mount_cat(n) || n == "Pet" || n == "Dokev"; }

// ---------------------------------------------------------------- pet slot (Trinity replacement)
static std::atomic<int> g_pet_req{0};   // pet slot value the player asked for (0 = off); the Mounts limit never goes below it
static uintptr_t g_pet_addr = 0; static int32_t g_pet_orig = 0; static bool g_pet_saved = false; static ULONGLONG g_pet_try = 0;
static void pet_restore_locked() {
    if (g_pet_saved && g_pet_addr) { gated_write(g_pet_addr, &g_pet_orig, 4, "feature:pet_slot"); log("[mounts] pet slot limit restored to %d", g_pet_orig); }
    g_pet_saved = false;
}
void mount_pet_slot_tick(bool on, int val) {
    g_pet_req = (on && val >= 30) ? val : 0;
    if (feature_on("mount_limits")) return;                      // the Mounts limit owns the Pet row while it is on (checked before g_m: lock order g_f_mtx -> g_m)
    std::unique_lock<std::recursive_mutex> lk(g_m, std::try_to_lock); if (!lk.owns_lock()) return;
    if (!on || val < 30) { pet_restore_locked(); return; }
    if (!verified_build(nullptr) || tx_active()) return;
    if (!g_pet_addr) {
        const ULONGLONG now = GetTickCount64(); if (now - g_pet_try < 10000) return; g_pet_try = now;
        Tbl t; if (!table("MercenaryInfo", t, 64)) return;
        for (uint32_t i = 0; i < t.cnt; ++i) { uintptr_t r = row(t, i); uint16_t k = 0; if (r && read_as(r + kMI_Key, k) && k == 0x43 && row_name(r) == "Pet") { g_pet_addr = r + kMI_Hire; break; } }
        if (!g_pet_addr) return;
    }
    int32_t cur = 0; if (!read_as(g_pet_addr, cur)) return;
    if (!g_pet_saved) { if (cur <= 0 || cur > 100000) return; g_pet_orig = cur; g_pet_saved = true; }
    const int32_t want = (std::max)(g_pet_orig, (int32_t)val);
    if (cur != want && gated_write(g_pet_addr, &want, 4, "feature:pet_slot")) log("[mounts] pet slot limit %d -> %d", cur, want);
}

// ---------------------------------------------------------------- no summon cooldown
static std::map<uintptr_t, int64_t> g_cd_orig;
bool mount_cd_enable(std::string& err) {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    if (!verified_build(&err)) return false;
    Tbl mi, ci;
    if (!table("MercenaryInfo", mi, 64)) { err = "MercenaryInfo table not found"; return false; }
    if (!table("characterinfo", ci, 20000)) { err = "CharacterInfo table not found"; return false; }
    std::set<uint16_t> cats;
    for (uint32_t i = 0; i < mi.cnt; ++i) if (is_mount_cat(row_name(row(mi, i)))) cats.insert((uint16_t)i);
    if (cats.size() < 4) { err = "mount categories not recognised"; return false; }
    g_cd_orig.clear(); int bad = 0;
    for (uint32_t i = 0; i < ci.cnt; ++i) {
        uintptr_t r = row(ci, i); uint16_t m = 0xFFFF; int64_t cd = 0;
        if (!r || !read_as(r + kCI_Merc, m) || !cats.count(m) || !read_as(r + kCI_Cool, cd) || cd == 0) continue;
        if (cd < 0 || cd > 1000000) { ++bad; continue; }
        g_cd_orig[r + kCI_Cool] = cd;
    }
    if (bad > 3) { g_cd_orig.clear(); err = "cooldown field looks wrong on this build (" + std::to_string(bad) + " odd values) - nothing changed"; return false; }
    const int64_t zero = 0; int n = 0;
    for (auto& kv : g_cd_orig) if (gated_write(kv.first, &zero, 8, "feature:mount_no_cooldown")) ++n;
    log("[mounts] no summon cooldown: %d mount rows set to 0", n);
    toast("No mount summon cooldown (" + std::to_string(n) + " mounts)");
    return true;
}
void mount_cd_disable() {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    int n = 0; for (auto& kv : g_cd_orig) if (gated_write(kv.first, &kv.second, 8, "feature:mount_no_cooldown")) ++n;
    log("[mounts] no summon cooldown: %d rows restored", n); g_cd_orig.clear();
}

// ---------------------------------------------------------------- stable / pet limits
static std::map<uintptr_t, int32_t> g_lim_orig;
static void lim_restore_locked() {
    int n = 0; for (auto& kv : g_lim_orig) if (gated_write(kv.first, &kv.second, 4, "feature:mount_limits")) ++n;
    if (!g_lim_orig.empty()) log("[mounts] limits: %d values restored", n);
    g_lim_orig.clear();
}
bool mount_lim_enable(std::string& err) {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    if (!verified_build(&err)) return false;
    pet_restore_locked();                                         // capture vanilla values, not the pet-slot ones
    Tbl mi; if (!table("MercenaryInfo", mi, 64)) { err = "MercenaryInfo table not found"; return false; }
    if (!g_lim_orig.empty()) lim_restore_locked();
    const int32_t lim = (std::max)(30, (std::min)(999, g_mountLimit.load())), sum = (std::max)(0, (std::min)(50, g_mountSummon.load()));
    int n = 0;
    for (uint32_t i = 0; i < mi.cnt; ++i) {
        uintptr_t r = row(mi, i); if (!r || !is_limit_cat(row_name(r))) continue;
        auto bump = [&](uintptr_t a, int32_t want) {
            int32_t cur = 0; if (!read_as(a, cur) || cur <= 0 || cur > 100000 || cur >= want) return;   // -1 = unlimited: leave it
            g_lim_orig[a] = cur; if (gated_write(a, &want, 4, "feature:mount_limits")) ++n;
        };
        const int32_t limHere = row_name(r) == "Pet" ? (std::max)(lim, (int32_t)(std::min)(999, g_pet_req.load())) : lim;
        bump(r + kMI_Hire, limHere); bump(r + kMI_MaxHire, limHere);
        if (sum > 0) bump(r + kMI_Summon, sum);
    }
    log("[mounts] limits: %d values raised (stable %d, summon %d)", n, lim, sum);
    toast("Stable / pet limit " + std::to_string(lim));
    return true;
}
void mount_lim_disable() { std::lock_guard<std::recursive_mutex> lk(g_m); lim_restore_locked(); }

void mounts_all_off() {
    g_mountGod = false;
    g_bondOn = false;   // mount_bond: nothing static to restore (features_all_off normally turned it off already)
    std::lock_guard<std::recursive_mutex> lk(g_m);
    pet_restore_locked();
    grow_restore_locked();   // mount_bond: game level exp back (features_all_off normally did it already)
}

// ---------------------------------------------------------------- mount bond: fast leveling + full trust (feature mount_bond)
// Research 2026-11-02 (analysis\mounts\REPORT.md section 8): a mount's bond IS its "exp" - the friendly record
// (FriendlyElementSaveData._exp, i64 rec+0x08, 0..100, 100 = max / tame complete) in the player's friendly map
// (server [[owner+0x68]+0x140] +0x18, client self copy). No mount level / exp table exists on 1.0.0.3479 and the clan
// records hold no level/exp field. A horse gets a record only through the game's own SetPet path (feeding / bonding).
//  - hook side (cb_mount_bond_pet, called first in hkSetPet - port_sources patch_mount_bond): for records whose group
//    (CharacterInfo row) is a mount category: confirmed OWNED mount -> value raised to the cap (also on the record the
//    game creates on the first feed); any other mount (wild horse being tamed, unconfirmed) -> the gain is multiplied
//    (g_mountBondMult, default 10x). The generic trust multiplier is skipped for those records (no double scaling).
//  - game-thread tick (mount_bond_tick, from trust_tick): refreshes the owned list (clan comp [[owner+0x68]+0x110])
//    every 3 s and raises existing records of confirmed owned mounts to the cap on both friendly copies (only +0x08,
//    only upwards, like trust.max_all). Nothing static is changed, so off has nothing to restore; raised trust is save
//    data by design (RipXic asked), the same as trust.max_all.
// "Owned" = the row is a unique (single-record) row of a mount in the clan list, or the record key is the actor key of
// a spawned mount whose MercenaryNo is in the clan list, or the key IS a clan MercenaryNo (generic breed rows are shared
// with wild horses of the breed, so a generic-row record with an unknown key is only multiplied, never maxed).
std::atomic<float> g_mountBondMult{10.0f};
static std::atomic<bool> g_bondMaxReq{false}, g_bondAnyKey{false};   // g_bondOn is declared at the top
static std::atomic<long long> g_bondCap{100};
static std::mutex g_bm;                                    // everything below; never held while calling into g_m / features
static Tbl g_bCI, g_bMI; static bool g_bTbl = false;
static std::set<uint16_t> g_bCats;                         // MercenaryInfo row indices that are mount categories
static std::map<uint16_t, uint8_t> g_bRowKind;             // CharacterInfo row -> 0 not mount, 1 mount, 2 mount + single
struct BondMount { uint32_t no = 0; uint16_t row = 0; std::string name, cat; bool single = false; };
static std::vector<BondMount> g_bOwned;
static std::set<uint16_t> g_bOwnedRows;
static std::set<uint32_t> g_bOwnedNos;
static std::map<uint32_t, uint32_t> g_bOwnedKeys;          // spawned owned mount actor key -> MercenaryNo (session)
struct BondEvt { int64_t v = 0, inc = 0; ULONGLONG t = 0; };
static std::unordered_map<uint64_t, BondEvt> g_bLast;      // (group,key) -> last event (server/client duplicate detection)
static struct { long long hook = 0, mount = 0, full = 0, scaled = 0, dup = 0, above = 0, tickRaised = 0, refresh = 0; int64_t maxSeen = -1; std::string last; } g_bs;
static ULONGLONG g_bRefreshAt = 0, g_bClientAt = 0; static uintptr_t g_bClient = 0;
uintptr_t friendly_server_comp(); uintptr_t friendly_client_comp();   // trust_extra.cpp
// vtables per build (3527 matched offline by RTTI type name, analysis\port3527\port3527.json "E")
static uintptr_t mvt(int i) {
    static const uintptr_t k3479[4] = { 0x5EEDAF8, 0x5EEDDB8, 0x5ED7A80, 0x5928B28 }, k3527[4] = { 0x5EF3DD8, 0x5EF4020, 0x5EDDCB0, 0x592EB48 };
    const int b = game_build(); if (heal_table_build(b)) return b == 3527 ? k3527[i] : b == 3479 ? k3479[i] : 0;
    static const char* kHeal[4] = { "vt.clan", "vt.merc_actor", "vt.srv_friendly", "vt.cli_friendly" };   // RTTI by name (self-heal)
    return heal_rva(kHeal[i]);
}
#define kVT_Clan mvt(0)
#define kVT_MercActor mvt(1)
#define kVT_SrvFriendly mvt(2)
#define kVT_CliFriendly mvt(3)

static bool vt_is(uintptr_t o, uintptr_t rva) { uintptr_t vt = 0; return rva && o > 0x10000 && read_as(o, vt) && vt == game_base() + rva; }
static uint8_t bond_row_kind_locked(uint16_t r) {
    auto it = g_bRowKind.find(r); if (it != g_bRowKind.end()) return it->second;
    uint8_t k = 0; uintptr_t p = g_bTbl ? row(g_bCI, r) : 0; uint16_t m = 0xFFFF; uint8_t single = 0;
    if (p && read_as(p + kCI_Merc, m) && g_bCats.count(m)) { read_as(p + kCI_Unique, single); k = single ? 2 : 1; }
    if (p) g_bRowKind[r] = k;                                // unreadable rows are not cached (asked again later)
    return k;
}
static bool bond_owned_locked(uint16_t group, uint32_t key) {
    if (!g_bOwnedRows.count(group)) return false;
    if (g_bondAnyKey || bond_row_kind_locked(group) == 2) return true;
    return g_bOwnedKeys.count(key) != 0 || g_bOwnedNos.count(key) != 0;   // spawned actor key, or the MercenaryNo itself
}
static void bond_refresh_locked() {          // game thread
    ++g_bs.refresh;
    if (!g_bTbl) return;
    const uintptr_t owner = trinity::game::Player::GetControlledOwner();
    uintptr_t comps = 0, clan = 0, arr = 0; uint32_t n = 0;
    if (owner < 0x10000 || !read_as(owner + 0x68, comps) || !read_as(comps + 0x110, clan) || !vt_is(clan, kVT_Clan) ||
        !read_as(clan + 0x18, arr) || !arr || !read_as(clan + 0x20, n) || n > 2048) return;   // keep the last good list
    std::vector<BondMount> owned; std::set<uint16_t> rows; std::set<uint32_t> nos;
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t p = 0; uint16_t r = 0xFFFF; uint32_t no = 0;
        if (!read_as(arr + 8ull * i, p) || p < 0x10000 || !read_as(p + 0x24, r) || !read_as(p + 0x28, no)) continue;
        const uint8_t k = bond_row_kind_locked(r); if (!k) continue;
        BondMount b; b.no = no; b.row = r; b.single = k == 2; b.name = row_name(row(g_bCI, r));
        uint16_t m = 0xFFFF; uintptr_t cp = row(g_bCI, r); if (cp && read_as(cp + kCI_Merc, m)) b.cat = row_name(row(g_bMI, m));
        owned.push_back(b); rows.insert(r); nos.insert(no);
    }
    g_bOwned.swap(owned); g_bOwnedRows.swap(rows); g_bOwnedNos.swap(nos);
    const int nm = trinity::game::Player::GetTrackedMountCount();   // spawned mounts -> actor key (owner+0x60)
    for (int i = 0; i < nm && i < 16; ++i) {
        trinity::game::Player::MountDescriptor d{};
        if (!trinity::game::Player::GetMountDescriptor(i, &d) || d.owner < 0x10000) continue;
        uintptr_t c = 0, mc = 0; uint32_t key = 0, no = 0;
        if (!read_as(d.owner + 0x68, c) || !read_as(c + 0x118, mc) || !vt_is(mc, kVT_MercActor) || !read_as(mc + 0x20, no) ||
            !read_as(d.owner + 0x60, key) || !key || !g_bOwnedNos.count(no)) continue;
        g_bOwnedKeys[key] = no;
    }
}
template <class F> static void bond_each_record(uintptr_t comp, F f) {
    uint32_t n = 0; uintptr_t ents = 0;
    if (!read_as(comp + 0x1C, n) || n > 20000 || !read_as(comp + 0x30, ents) || !ents) return;
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t e = 0, vec = 0; uint32_t cnt = 0;
        if (!read_as(ents + 8ull * i, e) || !e || !read_as(e + 8, vec) || !vec || !read_as(e + 0x10, cnt) || cnt > 4096) continue;
        for (uint32_t k = 0; k < cnt; ++k) f(vec + 0x78ull * k);
    }
}
static bool bond_existing(uintptr_t comp, uintptr_t record, uint16_t group, uint32_t key, int64_t* v) {
    bool found = false;
    bond_each_record(comp, [&](uintptr_t r) {
        if (found || r == record) return; uint16_t g = 0; uint32_t k = 0; int64_t x = 0;
        if (read_as(r + 0x64, g) && g == group && read_as(r + 0x60, k) && k == key && read_as(r + 0x08, x)) { *v = x; found = true; }
    });
    return found;
}
static int bond_max_comp_locked(uintptr_t comp, int64_t cap) {
    int n = 0;
    bond_each_record(comp, [&](uintptr_t r) {
        uint16_t g = 0; uint32_t k = 0; int64_t v = 0;
        if (!read_as(r + 0x64, g) || !read_as(r + 0x60, k) || !read_as(r + 0x08, v) || !bond_owned_locked(g, k)) return;
        if (v > g_bs.maxSeen) g_bs.maxSeen = v;
        if (v > cap) { ++g_bs.above; return; }
        if (v >= 0 && v < cap && safe_write(r + 0x08, &cap, 8)) ++n;
    });
    return n;
}
static bool grow_apply_locked(std::string& err); static float grow_mult_applied();
void mount_bond_tick() {     // game thread (trust_tick, Trinity pump, never during a game transaction)
    {   // 2026-11-02: the panel writes g_mountBondMult directly; re-apply the growth table when it changed (once a second)
        static ULONGLONG lastChk = 0; const ULONGLONG t = GetTickCount64();
        if (t - lastChk > 1000) { lastChk = t;
            const float want = (std::max)(1.0f, (std::min)(100.0f, g_mountBondMult.load()));
            if (fabsf(want - grow_mult_applied()) > 0.01f && feature_on("mount_bond")) {
                std::lock_guard<std::recursive_mutex> lk(g_m); std::string err;
                if (!grow_apply_locked(err)) log("[mounts] growth re-apply failed: %s", err.c_str()); } } }
    if (!g_bondOn) return;
    const ULONGLONG now = GetTickCount64();
    const bool req = g_bondMaxReq.exchange(false);
    std::lock_guard<std::mutex> lk(g_bm);
    if (!req && now - g_bRefreshAt < 3000) return;
    g_bRefreshAt = now;
    bond_refresh_locked();
    const int64_t cap = g_bondCap.load();
    const uintptr_t s = friendly_server_comp();
    if (!vt_is(g_bClient, kVT_CliFriendly) && now - g_bClientAt > 15000) { g_bClientAt = now; g_bClient = friendly_client_comp(); }
    int n = 0;
    if (vt_is(s, kVT_SrvFriendly)) n += bond_max_comp_locked(s, cap);
    if (vt_is(g_bClient, kVT_CliFriendly)) n += bond_max_comp_locked(g_bClient, cap);
    if (n) { g_bs.tickRaised += n; log("[mounts] bond: %d owned-mount record(s) raised to %lld", n, (long long)cap); }
    if (req) toast(n ? "Mount bond maxed (" + std::to_string(n) + ")" : "Mounts: full trust on (feed a horse once if it has no bond yet)");
}

// ---------------------------------------------------------------- Level of Growth (the real mount leveling, live-verified 2026-11-02)
// CharacterInfo +0x3C0 _characterLevelDataList (ptr) / +0x3C8 count; CharacterLevelData stride 0x88:
//   +0x00 u32 _level (1..n), +0x08 i64 _experience = growth exp needed to reach the next level (0 on the last level),
//   +0x10 _dropExperience, +0x18 4x u32 _statDataLevel (move / acc / rotation / jump level), +0x38 _learnSkillList ...
// Rokade (row 4111): 16 / 42 / 94 / 324 / 0, stat levels 3,2,3,3 -> 3,3,3,4 -> 4,4,4,4 (matched his Lv2 -> Lv3 in game).
// The feature divides _experience by the multiplier (ceil, min 1) on every mount-category row; originals kept, restored on
// off / all-off / retire. Static data only - nothing saved. The live growth exp of each horse was NOT located (not in the
// clan record, the horse's stat arrays, status / merc / vehicle comps); it is not needed for this.
#define kCI_LevelList (heal_fo("CharacterInfo", 0x3C0))   // _characterLevelDataList
#define kCLD (0x88 + heal_fo("CharacterLevelData", 0x80) - 0x80)   // CharacterLevelData stride: 0x88, 0x80 on 3840 (_frameEventAttrGroupInfoName dropped)
static std::map<uintptr_t, int64_t> g_growOrig;
static int g_growRows = 0, g_growSkipped = 0; static float g_growMultApplied = 0;
static std::atomic<bool> g_bondWanted{false};   // friendly-record bond part (horses have none on 3479) - off unless asked
static void grow_restore_locked() {
    int n = 0; for (auto& kv : g_growOrig) if (gated_write(kv.first, &kv.second, 8, "feature:mount_bond")) ++n;
    if (!g_growOrig.empty()) log("[mounts] growth: %d level exp values restored", n);
    g_growOrig.clear(); g_growRows = 0; g_growMultApplied = 0;
}
static float grow_mult_applied() { return g_growMultApplied; }
static bool grow_apply_locked(std::string& err) {   // g_m held
    grow_restore_locked();                          // always start from the game's own values
    Tbl mi, ci;
    if (!table("MercenaryInfo", mi, 64)) { err = "MercenaryInfo table not found"; return false; }
    if (!table("characterinfo", ci, 20000)) { err = "CharacterInfo table not found"; return false; }
    std::set<uint16_t> cats;
    for (uint32_t i = 0; i < mi.cnt; ++i) if (is_mount_cat(row_name(row(mi, i)))) cats.insert((uint16_t)i);
    if (cats.size() < 4) { err = "mount categories not recognised"; return false; }
    std::map<uintptr_t, int64_t> found; int rows = 0, skipped = 0;
    for (uint32_t i = 0; i < ci.cnt; ++i) {
        const uintptr_t r = row(ci, i); uint16_t m = 0xFFFF; uintptr_t lst = 0; uint32_t n = 0;
        if (!r || !read_as(r + kCI_Merc, m) || !cats.count(m) || !read_as(r + kCI_LevelList, lst) || !read_as(r + kCI_LevelList + 8, n) || !lst || !n) continue;
        if (n > 50 || lst < 0x10000) { ++skipped; continue; }
        bool good = true; std::vector<std::pair<uintptr_t, int64_t>> v;
        for (uint32_t k = 0; k < n && good; ++k) {
            const uintptr_t e = lst + kCLD * k; uint32_t lv = 0; int64_t ex = -1;
            if (!read_as(e, lv) || !read_as(e + 8, ex) || lv != k + 1 || ex < 0 || ex > 100000000) good = false;
            else if (ex > 0) v.push_back({ e + 8, ex });
        }
        if (!good) { ++skipped; continue; }
        if (v.empty()) continue;
        ++rows; for (auto& x : v) found[x.first] = x.second;
    }
    g_growSkipped = skipped;
    if (found.empty()) { err = "no mount level data found on this build - nothing changed"; return false; }
    if (skipped > rows / 10 + 3) { err = "mount level data looks wrong on this build (" + std::to_string(skipped) + " odd rows) - nothing changed"; return false; }
    const float mult = (std::max)(1.0f, (std::min)(100.0f, g_mountBondMult.load()));
    int w = 0;
    for (auto& kv : found) {
        const int64_t want = (std::max)((int64_t)1, (int64_t)std::ceil((double)kv.second / mult));
        g_growOrig[kv.first] = kv.second;
        if (want != kv.second && gated_write(kv.first, &want, 8, "feature:mount_bond")) ++w;
    }
    g_growRows = rows; g_growMultApplied = mult;
    log("[mounts] growth: %d mount rows, %d level exp values / %.1f (%d written, %d odd rows skipped)", rows, (int)found.size(), mult, w, skipped);
    return true;
}
static json grow_status() {   // g_m taken here
    std::lock_guard<std::recursive_mutex> lk(g_m);
    json j = { {"rows", g_growRows}, {"values_changed", g_growOrig.size()}, {"mult_applied", g_growMultApplied}, {"odd_rows_skipped", g_growSkipped} };
    Tbl ci;
    if (table("characterinfo", ci, 20000)) {
        json smp = json::array();
        for (uint16_t rr : { (uint16_t)4111, (uint16_t)4130, (uint16_t)3776 }) {
            const uintptr_t r = row(ci, rr); uintptr_t lst = 0; uint32_t n = 0;
            if (!r || !read_as(r + kCI_LevelList, lst) || !read_as(r + kCI_LevelList + 8, n) || !lst || n > 50) continue;
            json lv = json::array();
            for (uint32_t k = 0; k < n; ++k) {
                const uintptr_t e = lst + kCLD * k; int64_t ex = 0; uint32_t s[4]{}; read_as(e + 8, ex); safe_read(e + 0x18, s, 16);
                auto it = g_growOrig.find(e + 8);
                lv.push_back({ {"level", k + 1}, {"exp_to_next", ex}, {"game", it != g_growOrig.end() ? it->second : ex}, {"stat_levels", {s[0], s[1], s[2], s[3]}} });
            }
            smp.push_back({ {"row", rr}, {"name", row_name(r)}, {"levels", lv} });
        }
        j["sample"] = smp;
    }
    return j;
}

bool mount_bond_enable(std::string& err) {
    if (!verified_build(&err)) return false;
    Tbl ci, mi;
    { std::lock_guard<std::recursive_mutex> lk(g_m);     // table() cache lives under g_m
      if (!grow_apply_locked(err)) return false;
      if (!table("MercenaryInfo", mi, 64)) { err = "MercenaryInfo table not found"; return false; }
      if (!table("characterinfo", ci, 20000)) { err = "CharacterInfo table not found"; return false; } }
    std::set<uint16_t> cats;
    for (uint32_t i = 0; i < mi.cnt; ++i) if (is_mount_cat(row_name(row(mi, i)))) cats.insert((uint16_t)i);
    if (cats.size() < 4) { err = "mount categories not recognised"; return false; }
    {
        std::lock_guard<std::mutex> lk(g_bm);
        g_bCI = ci; g_bMI = mi; g_bCats = cats; g_bTbl = true; g_bRowKind.clear(); g_bLast.clear(); g_bs = {};
    }
    const bool hook = trinity::game::Friendly::Ready();
    g_bondOn = g_bondWanted.load(); g_bondMaxReq = g_bondOn.load();
    guard_note_feature("mount:bond");
    toast("Mount growth x" + std::to_string((int)g_growMultApplied) + " (" + std::to_string(g_growRows) + " mounts)");
    log("[mounts] bond on: cap %lld, mult %.1fx, %zu mount categories, friendly hook %s", (long long)g_bondCap.load(), g_mountBondMult.load(), cats.size(), hook ? "ready" : "MISSING (only existing records are raised)");
    return true;
}
void mount_bond_disable() {
    g_bondOn = false;
    { std::lock_guard<std::recursive_mutex> lk(g_m); grow_restore_locked(); }
    std::lock_guard<std::mutex> lk(g_bm); g_bLast.clear();
    log("[mounts] growth / bond off (level exp restored; any trust already raised stays - save data)");
}

static json bond_status() {
    const bool on = feature_on("mount_bond");
    std::lock_guard<std::mutex> lk(g_bm);
    json j = { {"on", on}, {"armed", g_bondOn.load()}, {"mult", g_mountBondMult.load()}, {"cap", g_bondCap.load()}, {"any_key", g_bondAnyKey.load()},
               {"friendly_hook", trinity::game::Friendly::Ready()},
               {"stats", { {"hook_calls", g_bs.hook}, {"mount_calls", g_bs.mount}, {"full", g_bs.full}, {"scaled", g_bs.scaled}, {"dup", g_bs.dup},
                           {"above_cap", g_bs.above}, {"max_seen", g_bs.maxSeen}, {"tick_raised", g_bs.tickRaised}, {"refreshes", g_bs.refresh}, {"last", g_bs.last}}} };
    std::map<uint16_t, json> recs;   // group -> records (server copy)
    const uintptr_t s = friendly_server_comp();
    if (vt_is(s, kVT_SrvFriendly) && g_bTbl)
        bond_each_record(s, [&](uintptr_t r) {
            uint16_t g = 0; uint32_t k = 0; int64_t v = 0;
            if (!read_as(r + 0x64, g) || !read_as(r + 0x60, k) || !read_as(r + 0x08, v) || !bond_row_kind_locked(g)) return;
            if (!recs.count(g)) recs[g] = json::array();
            recs[g].push_back({ {"key", hexstr(k)}, {"bond", v}, {"owned", bond_owned_locked(g, k)} });
        });
    json owned = json::array();
    for (auto& b : g_bOwned) {
        json o = { {"mercenary_no", hexstr(b.no)}, {"row", b.row}, {"name", b.name}, {"category", b.cat}, {"unique_row", b.single} };
        if (recs.count(b.row)) o["records"] = recs[b.row]; else o["records"] = nullptr, o["note"] = "no bond record yet - feed it once (the game creates it, full trust is applied then)";
        owned.push_back(o);
    }
    json other = json::array();
    for (auto& kv : recs) if (!g_bOwnedRows.count(kv.first)) other.push_back({ {"row", kv.first}, {"name", row_name(row(g_bCI, kv.first))}, {"records", kv.second} });
    json keys = json::object(); for (auto& kv : g_bOwnedKeys) keys[hexstr(kv.first)] = hexstr(kv.second);
    j["owned_mounts"] = owned; j["other_mount_records"] = other; j["owned_actor_keys"] = keys;
    j["server_comp"] = hexstr(s); j["client_comp"] = hexstr(g_bClient);
    if (!g_bTbl) j["note"] = "turn the option on once to resolve the tables (status reads nothing before that)";
    return j;
}
} // namespace wb

// Called first in Trinity's hkSetPet (port_sources patch_mount_bond), game thread, inside the hook's __try.
// true = this was a mount record and was handled here (the generic trust multiplier then skips it).
bool cb_mount_bond_pet(void* comp, void* record) {
    using namespace wb;
    if (!g_bondOn.load(std::memory_order_relaxed)) return false;
    const uintptr_t r = reinterpret_cast<uintptr_t>(record), c = reinterpret_cast<uintptr_t>(comp);
    uint32_t key = 0; uint16_t group = 0; int64_t inc = 0;
    if (r < 0x10000 || !read_as(r + 0x60, key) || !read_as(r + 0x64, group) || !read_as(r + 0x08, inc)) return false;
    if (!vt_is(c, kVT_SrvFriendly) && !vt_is(c, kVT_CliFriendly)) return false;
    std::lock_guard<std::mutex> lk(g_bm);
    ++g_bs.hook;
    if (!g_bTbl || !bond_row_kind_locked(group)) return false;
    ++g_bs.mount;
    if (inc > g_bs.maxSeen) g_bs.maxSeen = inc;
    const int64_t cap = g_bondCap.load();
    char buf[160];
    if (inc < 0 || inc > cap) {
        ++g_bs.above; sprintf_s(buf, "row %u key %08X incoming %lld outside 0..%lld - untouched", group, key, (long long)inc, (long long)cap);
        g_bs.last = buf; log("[mounts] bond: %s", buf); return true;
    }
    const uint64_t ck = (uint64_t(group) << 32) | key; const ULONGLONG now = GetTickCount64();
    if (!bond_owned_locked(group, key) && g_bOwnedRows.count(group) && now - g_bRefreshAt > 1000) { g_bRefreshAt = now; bond_refresh_locked(); }   // a just-summoned owned horse: learn its key now
    const bool owned = bond_owned_locked(group, key);
    int64_t nv = inc; const char* why = "pass";
    auto it = g_bLast.find(ck);
    if (it != g_bLast.end() && now - it->second.t < 3000 && (inc == it->second.inc || inc == it->second.v)) {
        nv = (std::max)(inc, it->second.v); why = "copy"; ++g_bs.dup;          // second copy (server/client) of the same event
    } else if (owned) {
        nv = cap; why = "full"; ++g_bs.full;
    } else {
        int64_t old = 0; bond_existing(c, r, group, key, &old);                 // no record yet: starts from 0
        const int64_t gain = inc - old; const float m = g_mountBondMult.load();
        if (gain > 0 && m > 1.0f) { nv = old + (int64_t)((double)gain * m + 0.5); if (nv > cap) nv = cap; if (nv < inc) nv = inc; why = "scaled"; ++g_bs.scaled; }
    }
    if (nv != inc) safe_write(r + 0x08, &nv, 8);
    g_bLast[ck] = { nv, inc, now };
    sprintf_s(buf, "%s row %u key %08X %s: %lld -> %lld", vt_is(c, kVT_SrvFriendly) ? "server" : "client", group, key, why, (long long)inc, (long long)nv);
    g_bs.last = buf;
    if (nv != inc) log("[mounts] bond: %s", buf);
    return true;
}
namespace wb {

// ---------------------------------------------------------------- AI doorway
static int geti(const json& v) { return v.is_string() ? atoi(v.get<std::string>().c_str()) : v.is_boolean() ? (v.get<bool>() ? 1 : 0) : v.is_number() ? (int)v.get<double>() : 0; }
static double getd(const json& v) { return v.is_string() ? atof(v.get<std::string>().c_str()) : v.is_number() ? v.get<double>() : v.is_boolean() ? (v.get<bool>() ? 1 : 0) : 0; }
json mount_call(const std::string& fn, const json& a) {
    if (fn == "mount.bond_status") { json g = grow_status(); json j = bond_status(); j["growth"] = g; j["bond_wanted"] = g_bondWanted.load(); return ok(j); }
    if (fn == "mount.bond_config") {
        bool regrow = false;
        if (a.contains("mult")) { double m = getd(a["mult"]); g_mountBondMult = (float)(m < 1 ? 1 : m > 100 ? 100 : m); regrow = true; }
        if (a.contains("bond")) { g_bondWanted = geti(a["bond"]) != 0; if (feature_on("mount_bond")) { g_bondOn = g_bondWanted.load(); g_bondMaxReq = g_bondOn.load(); } }
        if (regrow && feature_on("mount_bond")) { std::lock_guard<std::recursive_mutex> lk(g_m); std::string err; if (!grow_apply_locked(err)) return fail("FAILED", err); }
        if (a.contains("cap")) { long long c = (long long)getd(a["cap"]); g_bondCap = c < 1 ? 1 : c > 100000 ? 100000 : c; }
        if (a.contains("any_key")) g_bondAnyKey = geti(a["any_key"]) != 0;
        if (a.contains("on")) { json r = feature_set("mount_bond", a["on"]); if (!r.value("ok", false)) return r; }
        if (a.contains("max_now") && geti(a["max_now"])) g_bondMaxReq = true;   // next game frame (feature must be on)
        { json g = grow_status(); json j = bond_status(); j["growth"] = g; j["bond_wanted"] = g_bondWanted.load();
          return ok(j, feature_on("mount_bond") ? "ok" : "mount_bond is off: settings kept, nothing applied"); }
    }
    if (fn == "mount.config") {
        bool relim = false;
        if (a.contains("limit")) { g_mountLimit = (std::max)(30, (std::min)(999, geti(a["limit"]))); relim = true; }
        if (a.contains("summon")) { g_mountSummon = (std::max)(0, (std::min)(50, geti(a["summon"]))); relim = true; }
        if (a.contains("god")) g_mountGod = geti(a["god"]) != 0;
        if (relim && feature_on("mount_limits")) { std::string err; if (!mount_lim_enable(err)) return fail("FAILED", err); }
        if (a.contains("no_cooldown")) { json r = feature_set("mount_no_cooldown", a["no_cooldown"]); if (!r.value("ok", false)) return r; }
        if (a.contains("limits")) { json r = feature_set("mount_limits", a["limits"]); if (!r.value("ok", false)) return r; }
    }
    if (fn != "mount.status" && fn != "mount.config") return fail("NOT_FOUND", fn);
    const bool cdOn = feature_on("mount_no_cooldown"), limOn = feature_on("mount_limits");   // before g_m (lock order)
    std::lock_guard<std::recursive_mutex> lk(g_m);
    std::string why; const bool vb = verified_build(&why);
    json j = { {"verified_build", vb}, {"god", g_mountGod.load()}, {"limit", g_mountLimit.load()}, {"summon", g_mountSummon.load()},
               {"no_cooldown_on", cdOn}, {"cooldown_rows_changed", g_cd_orig.size()},
               {"limits_on", limOn}, {"limit_values_changed", g_lim_orig.size()},
               {"pet_slot_saved", g_pet_saved}, {"pet_slot_orig", g_pet_orig} };
    if (!vb) j["why"] = why;
    Tbl mi;
    if (vb && table("MercenaryInfo", mi, 64)) {
        json cats = json::array();
        for (uint32_t i = 0; i < mi.cnt; ++i) {
            uintptr_t r = row(mi, i); const std::string n = row_name(r); if (!r || !is_limit_cat(n)) continue;
            int32_t h = 0, mh = 0, s = 0; read_as(r + kMI_Hire, h); read_as(r + kMI_MaxHire, mh); read_as(r + kMI_Summon, s);
            cats.push_back({ {"row", i}, {"name", n}, {"hire", h}, {"max_hire", mh}, {"summon", s} });
        }
        j["categories"] = cats;
    }
    json mounts = json::array();
    const int nm = trinity::game::Player::GetTrackedMountCount();
    for (int i = 0; i < nm && i < 16; ++i) {
        trinity::game::Player::MountDescriptor d{};
        if (trinity::game::Player::GetMountDescriptor(i, &d))
            mounts.push_back({ {"label", d.label}, {"ridden", d.isRidden}, {"distance", d.distance}, {"owner", hexstr(d.owner)}, {"gear", d.gearSummary} });
    }
    j["tracked_mounts"] = mounts;
    return ok(j);
}
} // namespace wb


