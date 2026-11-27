// Crimson Bridge - EXPERIMENTAL "Ride dragon / mounts in town" (feature mount_town). Hand-written client module.
// Research (read-only, exe 1.0.0.3479): analysis\towns\REPORT.md. What the game does:
//  - RegionInfo (global game+0x71B7BE0, 1169 rows, deserializer 0x17237A0): +0x08 u16 key, +0x0E _isTown, +0x10 _limitVehicleRun,
//    +0x68 _forbiddenMercenaryKeyList {u16* (MercenaryInfo rows), u32 count}. 177 rows are towns; NONE forbids a mount category.
//    15 town cores (Hernand_Town, Calphade_Town, Delesyia_Town, BeighenVillage, churches, manors ...) have _limitVehicleRun = 1:
//    0x3B4418 -> 0x1937080 (any current region with +0x10 set) => the ridden vehicle may not run (walk only).
//    Only Region_Abyss (row 731) forbids categories (Vehicle, Horse, Dragon, WarMachine, Raptor, Special).
//  - Call-vehicle check (client) 0xAE25B0 -> err out (rdx): ... actor vfunc +0x308 true => eErrNoCallVehicleMercenaryRideLimit
//    ("can't call right now", PlayerActionLimit ride limit from game/stage triggers) at 0xAE26D7; then vfunc +0x4E8 / 0xAE2FA0
//    (position, indoor 0xAE357E, roof 0xAE35DB, altitude, obstacles). 0xAE2800 = region check: 0x18AD0D0 walks the current
//    regions + parents against the forbidden lists => eErrNoCallVehicleMercenaryRegion (0xAE2951).
// Parts (each restorable, nothing saved):
//   run   : RegionInfo +0x10 _limitVehicleRun 1 -> 0 on every row that has it (static table; originals kept).
//   call  : 1-byte code patch at 0xAE26D7 (je -> jmp): the call-vehicle check skips ONLY the ride-limit refusal. The vfunc itself,
//           the sequencer-evade check (0xAE2A18, protects cutscenes), indoor / roof / altitude / obstacle checks are untouched.
//   abyss : (opt-in, default off) 1-byte patch at 0xAE2951: the call-vehicle region check ignores _forbiddenMercenaryKeyList.
//           The static list is NOT edited (quest/AI condition 0x243B050 and the follower check 0x22996AE also read it).
//   diag  : MinHook on 0xAE25B0 (call original, then record the refusal code by name). Disable-only on off.
// Never touches quest conditions, save data or the clan records. Doorways: ENGINE.CALL mount.town_status / mount.town_config.
#include "common.h"
#include <map>
#include <mutex>
#include <atomic>
#include "MinHook.h"
#include "trinity/game/inventory.h"

namespace wb {
std::string game_build_id();
bool feature_on(const std::string& name);
json feature_set(const std::string& name, const json& value);

static std::recursive_mutex g_t;
static std::atomic<bool> g_wantRun{true}, g_wantCall{true}, g_wantAbyss{false}, g_wantDiag{true};
static bool g_active = false;                                   // feature armed (enable ran, disable not yet)

static uintptr_t kRVA_RegionGlobal = 0x71B7BE0;            // 3479; set per build in mt_select_build()
// RegionInfo fields, 3479 offsets translated by field name on newer games (heal.cpp heal_fo; 3840: key +0, -2 / -8)
#define kRI_Key (heal_fo("RegionInfo", 0x08))
#define kRI_Town (heal_fo("RegionInfo", 0x0E))
#define kRI_LimitRun (heal_fo("RegionInfo", 0x10))
#define kRI_Forbid (heal_fo("RegionInfo", 0x68))
struct Patch { const char* name; uintptr_t rva; uint8_t sig[24]; int at; uint8_t orig, want; bool applied; };
static Patch g_pRide  = { "ride_limit", 0xAE26C9, {0x49,0x8B,0x06,0x49,0x8B,0xCE,0xFF,0x90,0x08,0x03,0x00,0x00,0x84,0xC0,0x74,0x0D,0x8B,0x05,0xB1,0x02,0x66,0x06,0x89,0x06}, 0x0E, 0x74, 0xEB, false };
static Patch g_pAbyss = { "region_forbidden", 0xAE2942, {0x48,0x8D,0x55,0x88,0x48,0x8B,0x49,0x38,0xE8,0x81,0xA7,0xDC,0x00,0x84,0xC0,0x74,0x7D,0x8B,0x05,0x2F,0x00,0x66,0x06,0x89}, 0x0F, 0x74, 0xEB, false };
static const uint8_t kSigCallCheck[16] = {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,0x57};
static uintptr_t kRVA_CallCheck = 0xAE25B0;               // 3479; set per build in mt_select_build()
static uintptr_t g_errDelta = 0;                          // error-code globals: 3527 = 3479 + 0x72A0 (6 of them checked by rip refs)
// 3527 (offline 2026-11-04, analysis\port3527\port3527.json "C"): call check 0xAE38D0 (same code), patch sites below;
// RegionInfo global 0x71BEE80 (10 refs, same opcodes as 3479); RegionInfo field map identical (fmap.json).
static const uint8_t kRide3527[24] = { 0x49,0x8b,0x06,0x49,0x8b,0xce,0xff,0x90,0x08,0x03,0x00,0x00,0x84,0xc0,0x74,0x0d,0x8b,0x05,0x31,0x62,0x66,0x06,0x89,0x06 };
static const uint8_t kAbyss3527[24] = { 0x48,0x8d,0x55,0x88,0x48,0x8b,0x49,0x38,0xe8,0x21,0xac,0xdc,0x00,0x84,0xc0,0x74,0x7d,0x8b,0x05,0xaf,0x5f,0x66,0x06,0x89 };
static bool g_mtHealed = false;
// other builds (self-heal, src/heal.cpp): call check / both patch sites = unique pattern + same code as a verified build,
// error-code delta from the rip operand of the ride site (eErrNoCallVehicleMercenaryRideLimit, 3479 game+0x7142990),
// RegionInfo field map unchanged. The 24 bytes compared before patching are the ones the heal verified (read now) and the
// patched byte must still be the jz (0x74).
static bool mt_heal_select() {
    if (heal_table_build(game_build()) || !heal_layout_ok("RegionInfo")) return false;
    const uintptr_t cc = heal_rva("mount_town.call_check"), ride = heal_rva("mount_town.ride"), aby = heal_rva("mount_town.abyss"), err = heal_rva("mount_town.err_ride_limit");
    if (!ride || !aby || !err) return false;   // call check (diag hook only) may be unknown: 3840 folded it into a bigger function
    uint8_t r[24]{}, b[24]{}; const uintptr_t g = game_base();
    if (!safe_read(g + ride, r, 24) || !safe_read(g + aby, b, 24) || r[g_pRide.at] != g_pRide.orig || b[g_pAbyss.at] != g_pAbyss.orig) return false;
    g_pRide.rva = ride; memcpy(g_pRide.sig, r, 24); g_pAbyss.rva = aby; memcpy(g_pAbyss.sig, b, 24);
    kRVA_CallCheck = cc; kRVA_RegionGlobal = heal_rva("mount_town.region_global"); g_errDelta = err - 0x7142990;
    log("[town] game %s: town-ride sites self-healed (call check game+%llx, ride +%llx, abyss +%llx)", game_version().c_str(), (unsigned long long)cc, (unsigned long long)ride, (unsigned long long)aby);
    return true;
}
static void mt_select_build() {
    static bool done = false; if (done) return; done = true;
    if (!heal_table_build(game_build())) { g_mtHealed = mt_heal_select(); return; }
    if (game_build() != 3527) return;
    g_pRide.rva = 0xAE39E9; memcpy(g_pRide.sig, kRide3527, 24);
    g_pAbyss.rva = 0xAE3C62; memcpy(g_pAbyss.sig, kAbyss3527, 24);
    kRVA_CallCheck = 0xAE38D0; kRVA_RegionGlobal = 0x71BEE80; g_errDelta = 0x72A0;
}

static bool verified_build(std::string* why) {
    if (heal_table_build(game_build()) && (game_build() == 3479 || game_build() == 3527)) { mt_select_build(); return true; }
    if (!heal_table_build(game_build())) { mt_select_build(); if (g_mtHealed) return true; }
    if (why) *why = "town ride offsets/patches not verified on game " + game_version() + " (hand-ported: 3479 / 3527; auto-heal could not verify them)";
    return false;
}

// ------------------------------------------------------------------ RegionInfo table
struct RTbl { uintptr_t g = 0, tbl = 0, defs = 0; uint32_t cnt = 0; };
static bool region_table(RTbl& t) {
    static uintptr_t g = 0;
    if (!g) { g = trinity::game::Inventory::FindTableGlobal("regioninfo"); if (!g && verified_build(nullptr) && kRVA_RegionGlobal) g = game_base() + kRVA_RegionGlobal; }
    t.g = g;
    return g && read_as(g, t.tbl) && t.tbl > 0x10000 && read_as(t.tbl + 8, t.cnt) && t.cnt >= 500 && t.cnt <= 5000 &&
           read_as(t.tbl + 0x58, t.defs) && t.defs > 0x10000;
}
static uintptr_t rrow(const RTbl& t, uint32_t i) { uintptr_t r = 0; return i < t.cnt && read_as(t.defs + 8ull * i, r) && r > 0x10000000 ? r : 0; }
static std::string rname(uintptr_t r) {
    uintptr_t w = 0, c = 0; char b[80]{};
    if (!r || !tbl_row_w(r, w) || !w) return {};
    if (read_as(w, c) && c && safe_read(c, b, sizeof b - 1) && b[0] > 0x20 && b[0] < 0x7F) return std::string(b, strnlen(b, sizeof b - 1));
    return {};
}
static std::map<uintptr_t, uint8_t> g_runOrig;                 // address of +0x10 -> original byte (1)
static std::vector<std::string> g_runNames;

static bool run_apply_locked(std::string& err) {
    if (!g_runOrig.empty()) return true;
    RTbl t; if (!region_table(t)) { err = "RegionInfo table not found"; return false; }
    int odd = 0; std::vector<uintptr_t> rows;
    for (uint32_t i = 0; i < t.cnt; ++i) {
        const uintptr_t r = rrow(t, i); uint8_t v = 0, town = 0;
        if (!r || !read_as(r + kRI_LimitRun, v) || !read_as(r + kRI_Town, town)) continue;
        if (v > 1 || town > 1) ++odd; else if (v == 1) rows.push_back(r);
    }
    if (odd > 5 || rows.empty() || rows.size() > 60) { err = "RegionInfo layout looks different (" + std::to_string(odd) + " odd rows, " + std::to_string(rows.size()) + " limit-run rows) - nothing changed"; return false; }
    const uint8_t zero = 0; g_runNames.clear();
    for (uintptr_t r : rows) if (gated_write(r + kRI_LimitRun, &zero, 1, "feature:mount_town")) { g_runOrig[r + kRI_LimitRun] = 1; g_runNames.push_back(rname(r)); }
    log("[town] gallop in town: _limitVehicleRun cleared on %d regions", (int)g_runOrig.size());
    return true;
}
static void run_restore_locked() {
    int n = 0; for (auto& kv : g_runOrig) if (gated_write(kv.first, &kv.second, 1, "feature:mount_town")) ++n;
    if (!g_runOrig.empty()) log("[town] gallop in town: %d regions restored", n);
    g_runOrig.clear(); g_runNames.clear();
}

// ------------------------------------------------------------------ 1-byte code patches
static bool patch_bytes_ok(const Patch& p, bool patched) {
    uint8_t b[24]{}; if (!safe_read(game_base() + p.rva, b, sizeof b)) return false;
    uint8_t want[24]; memcpy(want, p.sig, sizeof want); if (patched) want[p.at] = p.want;
    return memcmp(b, want, sizeof b) == 0;
}
static bool patch_apply_locked(Patch& p, std::string& err) {
    if (p.applied) return true;
    if (!patch_bytes_ok(p, false)) { err = std::string(p.name) + ": game code bytes differ from the verified build - not patched"; return false; }
    const uint8_t v = p.want;
    if (!gated_write(game_base() + p.rva + p.at, &v, 1, "feature:mount_town")) { err = std::string(p.name) + ": write failed"; return false; }
    p.applied = true; log("[town] patch %s on (%s)", p.name, hexstr(game_base() + p.rva + p.at).c_str());
    return true;
}
static void patch_restore_locked(Patch& p) {
    if (!p.applied) return;
    uint8_t cur = 0; const uintptr_t a = game_base() + p.rva + p.at;
    if (read_as(a, cur) && cur == p.want) gated_write(a, &p.orig, 1, "feature:mount_town");
    p.applied = false; log("[town] patch %s off", p.name);
}

// ------------------------------------------------------------------ diagnostic hook on the call-vehicle check
using CallCheckFn = uint32_t* (__fastcall*)(void*, uint32_t*, void*, void*, uint64_t);
static void* g_ccOrig = nullptr; static bool g_ccCreated = false, g_ccOn = false; static std::string g_ccErr;
static std::atomic<uint64_t> g_ccCalls{0}, g_ccRefused{0};
static std::mutex g_dm;                                         // diag data only (try_lock in the detour)
static std::map<uint32_t, uint64_t> g_ccByCode;
static struct { uint32_t code = 0; uint64_t merc = 0; ULONGLONG t = 0; } g_ccLast;
struct ErrName { uintptr_t rva; const char* name; };
static const ErrName kErrs[] = {
    {0x7142930, "eErrSameCharacterInfoMercenaryAlreadyHired"}, {0x7142938, "eErrNoCantMoreSummonMercneary"}, {0x714293C, "eErrNoExceedSummonLimit"},
    {0x7142940, "eErrNoFailToSummon"}, {0x714294C, "eErrNotExistVehicle"}, {0x7142950, "eErrNoCallVehicleInvalid"},
    {0x7142954, "eErrNoCallVehicleInvalidQuickSlot"}, {0x7142958, "eErrNoCallVehicleInvalidAir"}, {0x714295C, "eErrNoCallVehicleInvalidAltitude"},
    {0x7142960, "eErrNoCallVehicleBlockedSpawnPositionByObstacle"}, {0x7142964, "eErrNoCallVehicleInvalidPosition"},
    {0x7142968, "eErrNoCallVehicleInvalidPosition_sequencerEvade"}, {0x714296C, "eErrNoCallVehicleInvalidLimitRide"},
    {0x7142970, "eErrNoCallVehicleInvalidWater"}, {0x7142974, "eErrNoCallVehicleInvalidGround"}, {0x7142978, "eErrNoCallVehicleCoolTimeExist"},
    {0x714297C, "eErrNoInvalidCallVehicleCoolTimeData"}, {0x7142980, "eErrNoCallVehicleMercenaryIndoor"}, {0x7142984, "eErrNoCallVehicleMercenaryOnRoof"},
    {0x7142988, "eErrNoCallVehicleMercenaryRegion"}, {0x714298C, "eErrNoCallVehicleMercenaryMovableNavigation"},
    {0x7142990, "eErrNoCallVehicleMercenaryRideLimit"}, {0x7142CD0, "eErrNoForbiddenMercenary"}, {0x7142D28, "eErrNoNotMovableRegionMercenary"},
    {0x7142C70, "eErrNoCanRideVehicleFailed"},
};
static std::string err_name(uint32_t code) {
    if (!code) return "ok";
    for (auto& e : kErrs) { uint32_t v = 0; if (read_as(game_base() + e.rva + g_errDelta, v) && v == code) return e.name; }
    return "code " + hexstr(code);
}
static uint32_t* __fastcall hk_call_check(void* self, uint32_t* err, void* mercNo, void* actor, uint64_t a5) {
    uint32_t* r = ((CallCheckFn)g_ccOrig)(self, err, mercNo, actor, a5);
    g_ccCalls.fetch_add(1, std::memory_order_relaxed);
    uint32_t code = 0;
    if (r && safe_read((uintptr_t)r, &code, 4) && code) {
        g_ccRefused.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock<std::mutex> lk(g_dm, std::try_to_lock);
        if (lk.owns_lock()) { ++g_ccByCode[code]; g_ccLast.code = code; g_ccLast.merc = 0; safe_read((uintptr_t)mercNo, &g_ccLast.merc, 8); g_ccLast.t = GetTickCount64(); }
    }
    return r;
}
static void diag_on_locked() {
    if (g_ccOn) return;
    if (!verified_build(nullptr)) { g_ccErr = "game build not verified - diag hook not installed"; return; }
    const uintptr_t a = game_base() + kRVA_CallCheck;
    if (!g_ccCreated) {
        uint8_t b[16]{};
        if (!safe_read(a, b, 16) || memcmp(b, kSigCallCheck, 16) != 0) { g_ccErr = "call-vehicle check code differs - diag hook not installed"; return; }
        if (MH_CreateHook((void*)a, (void*)&hk_call_check, &g_ccOrig) != MH_OK) { g_ccErr = "MinHook create failed"; return; }
        g_ccCreated = true;
    }
    if (MH_EnableHook((void*)a) != MH_OK) { g_ccErr = "MinHook enable failed"; return; }
    g_ccOn = true; g_ccErr.clear(); log("[town] diag hook on call-vehicle check %s", hexstr(a).c_str());
}
static void diag_off_locked() {
    if (!g_ccOn) return;
    MH_DisableHook((void*)(game_base() + kRVA_CallCheck));     // disable-only (never removed while the game runs)
    g_ccOn = false; log("[town] diag hook off");
}

// ------------------------------------------------------------------ apply / restore
static bool apply_locked(std::string& err) {
    std::string e2;
    if (g_wantRun) { if (!run_apply_locked(e2)) { err = e2; return false; } } else run_restore_locked();
    if (g_wantCall) { if (!patch_apply_locked(g_pRide, e2)) { err = e2; run_restore_locked(); return false; } } else patch_restore_locked(g_pRide);
    if (g_wantAbyss) { if (!patch_apply_locked(g_pAbyss, e2)) { err = e2; run_restore_locked(); patch_restore_locked(g_pRide); return false; } } else patch_restore_locked(g_pAbyss);
    if (g_wantDiag) diag_on_locked(); else diag_off_locked();
    return true;
}
static void restore_all_locked() { run_restore_locked(); patch_restore_locked(g_pRide); patch_restore_locked(g_pAbyss); diag_off_locked(); }

bool mount_town_enable(std::string& err) {                      // called by feature_set (holds the feature mutex: no feature_* calls here)
    std::lock_guard<std::recursive_mutex> lk(g_t);
    if (!verified_build(&err)) return false;
    if (!g_wantRun && !g_wantCall && !g_wantAbyss) { err = "no part selected (mount.town_config {run, call, abyss})"; return false; }
    if (!apply_locked(err)) return false;
    g_active = true;
    std::string parts = std::string(g_wantRun ? "gallop in town" : "") + (g_wantCall ? (g_wantRun ? " + call anywhere" : "call anywhere") : "") + (g_wantAbyss ? " + Abyss" : "");
    toast("Ride in town ON (" + parts + ") - EXPERIMENTAL");
    return true;
}
void mount_town_disable() {
    std::lock_guard<std::recursive_mutex> lk(g_t);
    restore_all_locked(); g_active = false;
}
void mount_town_all_off() { std::lock_guard<std::recursive_mutex> lk(g_t); restore_all_locked(); g_active = false; }

// ------------------------------------------------------------------ doorways
static json status_locked() {
    json j; std::string why; const bool vb = verified_build(&why);
    j["on"] = g_active; j["verified_build"] = vb; if (!vb) j["why"] = why;
    j["parts_wanted"] = { {"run", g_wantRun.load()}, {"call", g_wantCall.load()}, {"abyss", g_wantAbyss.load()}, {"diag", g_wantDiag.load()} };
    RTbl t; json reg;
    if (region_table(t)) {
        int towns = 0; json lr = json::array(), fb = json::array();
        for (uint32_t i = 0; i < t.cnt; ++i) {
            const uintptr_t r = rrow(t, i); if (!r) continue;
            uint8_t town = 0, run = 0; uintptr_t vp = 0; uint32_t vn = 0;
            read_as(r + kRI_Town, town); read_as(r + kRI_LimitRun, run); read_as(r + kRI_Forbid, vp); read_as(r + kRI_Forbid + 8, vn);
            towns += town == 1;
            const bool ours = g_runOrig.count(r + kRI_LimitRun) != 0;
            if (run || ours) lr.push_back({ {"row", i}, {"name", rname(r)}, {"town", town}, {"limit_run_now", run}, {"cleared_by_us", ours} });
            if (vp && vn && vn < 64) { json c = json::array(); for (uint32_t k = 0; k < vn; ++k) { uint16_t m = 0; read_as(vp + 2ull * k, m); c.push_back(m); } fb.push_back({ {"row", i}, {"name", rname(r)}, {"forbidden_merc_rows", c} }); }
        }
        reg = { {"global", hexstr(t.g)}, {"rows", t.cnt}, {"towns", towns}, {"limit_vehicle_run_rows", lr}, {"forbidden_rows", fb} };
    } else reg = { {"error", "RegionInfo table not found"} };
    j["region_info"] = reg;
    auto pj = [](const Patch& p) { return json{ {"addr", hexstr(game_base() + p.rva + p.at)}, {"applied", p.applied}, {"vanilla_bytes_ok", patch_bytes_ok(p, false)}, {"patched_bytes_ok", patch_bytes_ok(p, true)} }; };
    j["call_patch_ride_limit"] = pj(g_pRide); j["abyss_patch_region"] = pj(g_pAbyss);
    json d = { {"hook_on", g_ccOn}, {"err", g_ccErr}, {"calls", g_ccCalls.load()}, {"refusals", g_ccRefused.load()} };
    { std::lock_guard<std::mutex> lk(g_dm);
      json by = json::object(); for (auto& kv : g_ccByCode) by[err_name(kv.first)] = kv.second; d["refusals_by_reason"] = by;
      if (g_ccLast.t) d["last_refusal"] = { {"reason", err_name(g_ccLast.code)}, {"code", hexstr(g_ccLast.code)}, {"mercenary_no", hexstr(g_ccLast.merc)}, {"seconds_ago", (GetTickCount64() - g_ccLast.t) / 1000} }; }
    j["diag"] = d;
    j["notes"] = "run = towns' _limitVehicleRun (walk-only) cleared; call = call-vehicle check skips only the ride-limit refusal; abyss = region forbidden-list "
                 "check skipped (opt-in). Indoor / roof / altitude / obstacle / cutscene checks always stay. diag counts every refusal of the call-vehicle check by name.";
    return j;
}
static bool getb(const json& v) { return v.is_boolean() ? v.get<bool>() : v.is_number() ? v.get<double>() != 0 : v.is_string() ? (v.get<std::string>() == "1" || v.get<std::string>() == "true") : false; }

json mount_town_call(const std::string& fn, const json& a) {
    if (fn == "mount.town_status") { std::lock_guard<std::recursive_mutex> lk(g_t); return ok(status_locked()); }
    if (fn == "mount.town_config") {
        if (a.contains("mode")) {                                 // panel buttons: both | mounts | dragon
            const std::string m = a["mode"].is_string() ? a["mode"].get<std::string>() : "";
            if (m == "both") { g_wantRun = true; g_wantCall = true; }
            else if (m == "mounts") { g_wantRun = true; g_wantCall = false; }
            else if (m == "dragon") { g_wantRun = false; g_wantCall = true; }
            else return fail("BAD_ARGS", "mode must be both | mounts | dragon");
        }
        if (a.contains("run")) g_wantRun = getb(a["run"]);
        if (a.contains("call")) g_wantCall = getb(a["call"]);
        if (a.contains("abyss")) g_wantAbyss = getb(a["abyss"]);
        if (a.contains("diag")) g_wantDiag = getb(a["diag"]);
        if (a.contains("reset_diag") && getb(a["reset_diag"])) { std::lock_guard<std::mutex> lk(g_dm); g_ccByCode.clear(); g_ccLast = {}; g_ccCalls = 0; g_ccRefused = 0; }
        if (a.contains("on")) { json r = feature_set("mount_town", getb(a["on"])); if (!r.value("ok", false)) return r; }
        else if (feature_on("mount_town")) {
            std::lock_guard<std::recursive_mutex> lk(g_t);
            if (!g_wantRun && !g_wantCall && !g_wantAbyss) { restore_all_locked(); }
            else { std::string err; if (!apply_locked(err)) return fail("FAILED", err); }
        }
        const bool isOn = feature_on("mount_town");                 // before g_t (lock order: feature mutex -> g_t)
        std::lock_guard<std::recursive_mutex> lk(g_t);
        return ok(status_locked(), isOn ? "applied" : "mount_town is off: settings kept, nothing applied");
    }
    return fail("NOT_FOUND", "unknown " + fn);
}
}  // namespace wb
