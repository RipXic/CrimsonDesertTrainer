// Crimson Bridge - engine layer: brings up the Trinity game modules (src\trinity, MIT) and exposes them
// to the data-driven panel and the dev link:
//   * every trinity::State field by name   ->  panel action {"kind":"state","field":"godMode"}
//   * module operations as named calls      ->  panel action {"kind":"native","fn":"world.set_time","args":{"hour":"{v}"}}
//                                              dev link: ENGINE.CALL {fn, args} / ENGINE.STATE {field, value}
#include "common.h"
#include <climits>
#include <fstream>
#include <thread>
#include <map>
#include "trinity/core/state.h"
#include "trinity/core/version_detect.h"
#include "trinity/game/player.h"
#include "trinity/game/native_character_identity.h"
#include "trinity/game/offsets.h"
#include "trinity/game/stat_view.h"
#include "trinity/game/teleport.h"
#include "trinity/game/inventory.h"
#include "trinity/game/world.h"
#include "trinity/game/dye.h"
#include "trinity/game/equipment.h"
#include "trinity/game/friendly.h"
#include "trinity/hooks/dualsense.h"
namespace trinity::game { int HitTraceRead(int64_t* delta, uint64_t* src, uint32_t* flags, uint16_t* status, uint64_t* tick, int maxRows, uint64_t* owners, int64_t* outs); }
namespace trinity::game { int OutTraceRead(int64_t* in, int64_t* out, int64_t* hp, uint32_t* bits, uint32_t* flags, uint64_t* tick, int maxRows, uint32_t* ids, uint64_t* rets); }
#include <map>
#include <thread>
#include <map>

using namespace trinity;
using namespace trinity::game;

namespace trinity::hooks { extern std::atomic<int> g_forceRY; extern std::atomic<bool> g_forceAlways; }   // xinput_hook.cpp
namespace wb {

// ------------------------------------------------------------------ Crimson Bridge features read by the engine layer
std::atomic<bool> g_autoParry{false}, g_autoEvade{false}, g_autoCounter{false}, g_glideFlight{false}, g_autoBlock{false};
std::atomic<float> g_glideSpeed{2.0f}, g_glideLift{0.0f};
std::atomic<bool> g_flightClassic{false};    // 2026-11-27: off = true / free flight open the game's own glide (cloak wings); on = the old floating pose
std::atomic<float> g_flightSmooth{1.0f};
extern std::atomic<bool> g_flightNoLean;   // flight_pose.cpp
int flight_trace(char* out, int cap, int on);
std::string support_report_make();   // public_info.cpp
void flight_pose_init(); void flight_pose_off(); json flight_pose_call(const json& a);     // momentum: 0 = instant (old feel), 1 = normal, 2 = heavy
std::atomic<bool> g_mountSpeedOn{false};                   // separate horse / mount speed (teleport.cpp hkLocoStep)
std::atomic<float> g_mountSpeedMult{2.0f};
std::atomic<bool> g_runSprintOnly{true};                  // super run only while sprinting (teleport.cpp hkLocoStep)
std::atomic<float> g_runSprintMin{2.4f}   // 2.06 (11/27): jog ~5, sprint ~10 m/s (11/01 build: walk ~2.4, jog ~11-14, sprint ~18-19)
                                       , g_lastRunSpeed{0.0f};
std::atomic<bool> g_trueFlight{false}, g_trueFlightActive{false};
std::atomic<int> g_counterVk{VK_LBUTTON};
bool nexus_usable(); extern std::atomic<bool> g_tpNexus; extern std::atomic<int> g_nexusCooldownMs; json nexus_call(const std::string& fn, const json& a); void nexus_all_off();   // nexus.cpp
extern std::atomic<bool> g_markerTpClassic;   // places.cpp: map-marker teleport classic method (default off = Places method)
extern std::atomic<bool> g_tpLandDirect, g_tpLandSync; extern std::atomic<float> g_tpLandLift, g_tpLandFallM;   // tp_land.cpp
extern std::atomic<int> g_tpLandGuardMs, g_tpLandHoldMs, g_tpLandPinMs; json tpland_call(const std::string& fn, const json& a); void tpland_all_off();
extern std::atomic<bool> g_ctrMeOnly, g_ctrFace, g_ctrUnblock;   // auto counter v2 (counter.cpp)
extern std::atomic<int> g_ctrGapMs, g_ctrCooldownMs;
void counter_on_field(const std::string& f); void counter_all_off(); json counter_call(const std::string& fn, const json& a);
extern std::atomic<bool> g_mountGod; extern std::atomic<int> g_mountLimit, g_mountSummon; void mounts_all_off(); json mount_call(const std::string& fn, const json& a);   // mounts.cpp
extern std::atomic<float> g_mountBondMult;   // mounts.cpp (mount_bond multiplier)
extern std::atomic<bool> g_superRunLegacy;   // speed.cpp: Super run legacy (all movement)
std::atomic<uintptr_t> g_justCand[4]{}, g_justLastMgr{0}, g_justClient[3]{};
// distinct (manager, call site) pairs the parry/evade evaluator ran on - diagnostics for auto parry
struct JustRec { std::atomic<uintptr_t> mgr{0}, ret{0}; std::atomic<unsigned> n{0}, guard{0}, hits{0}, player{0}; };
static JustRec g_justRec[48];
void just_record(uintptr_t mgr, uintptr_t ret, int guard, int result, bool player) {
    for (auto& r : g_justRec) {
        uintptr_t m = r.mgr.load(std::memory_order_relaxed);
        if (!m) { uintptr_t z = 0; if (!r.mgr.compare_exchange_strong(z, mgr)) { if (z != mgr) continue; } else r.ret.store(ret); m = mgr; }
        if (m == mgr && r.ret.load(std::memory_order_relaxed) == ret) {
            r.n.fetch_add(1, std::memory_order_relaxed); if (guard) r.guard.fetch_add(1, std::memory_order_relaxed);
            if (result) r.hits.fetch_add(1, std::memory_order_relaxed); if (player) r.player.store(1, std::memory_order_relaxed);
            return;
        }
    }
} std::atomic<int> g_justWhich{-1};
std::atomic<unsigned> g_justCalls[2]{}, g_justPlayer[2]{}, g_justForced[2]{};

std::atomic<int> g_blockVk{VK_RBUTTON};   // 1.0.12: Settings > Combat keys (block key the game uses; Discord: block not on right-click)
// press + release one key or mouse button (keyboard keys by scan code too, so games reading scan codes see it)
void send_vk_tap(int vk, int holdMs) {
    INPUT in[2] = {};
    if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2) {
        in[0].type = in[1].type = INPUT_MOUSE;
        switch (vk) {
        case VK_LBUTTON: in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;   in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP; break;
        case VK_RBUTTON: in[0].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;  in[1].mi.dwFlags = MOUSEEVENTF_RIGHTUP; break;
        case VK_MBUTTON: in[0].mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN; in[1].mi.dwFlags = MOUSEEVENTF_MIDDLEUP; break;
        default: in[0].mi.dwFlags = MOUSEEVENTF_XDOWN; in[1].mi.dwFlags = MOUSEEVENTF_XUP;
                 in[0].mi.mouseData = in[1].mi.mouseData = vk == VK_XBUTTON1 ? XBUTTON1 : XBUTTON2; break;
        }
    } else {
        in[0].type = in[1].type = INPUT_KEYBOARD; in[0].ki.wVk = in[1].ki.wVk = (WORD)vk;
        in[0].ki.wScan = in[1].ki.wScan = (WORD)MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    }
    SendInput(1, &in[0], sizeof(INPUT)); Sleep(holdMs); SendInput(1, &in[1], sizeof(INPUT));
}
static void tap(int vk, int holdMs) { send_vk_tap(vk, holdMs); }
std::atomic<unsigned> g_justAutoFires{0};
// An attacker's perfect-guard moment just opened (called from the evaluator hook, game thread - never block here).
void just_window_open() {
    const bool blk = g_autoBlock.load(std::memory_order_relaxed), ctr = g_autoCounter.load(std::memory_order_relaxed);
    if (!blk && !ctr) return;
    static std::atomic<ULONGLONG> last{0};
    const ULONGLONG now = GetTickCount64();
    if (now - last.load(std::memory_order_relaxed) < 700) return;
    if (overlay_visible()) return;
    DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid != GetCurrentProcessId()) return;
    last = now; g_justAutoFires.fetch_add(1);
    std::thread([blk, ctr]() {
        if (blk) tap(g_blockVk.load(), 220);        // guard inside the window = perfect parry
        if (ctr) { if (blk) Sleep(120); tap(g_counterVk.load(), 60); }   // attack: counter (or parry thrust after the parry)
    }).detach();
}

// After a perfect parry the game opens a counter window: press attack for the player ~180 ms later.
void auto_counter_fire() {
    static std::atomic<ULONGLONG> last{0};
    ULONGLONG now = GetTickCount64();
    if (now - last.load() < 450) return;
    last = now;
    int vk = g_counterVk.load();
    std::thread([vk]() { Sleep(180); send_vk_tap(vk, 50); }).detach();
}

// ------------------------------------------------------------------ State reflection
enum class FT { B, F, I, U, AB, AF, AI };
struct Field { FT t; void* p; };
static std::map<std::string, Field> g_fields;

static void build_fields() {
    State& s = State::Get();
#define FB(n) g_fields[#n] = { FT::B, &s.n };
#define FF(n) g_fields[#n] = { FT::F, &s.n };
#define FI(n) g_fields[#n] = { FT::I, &s.n };
#define FU(n) g_fields[#n] = { FT::U, &s.n };
    FB(godMode) FB(oneHitKill) FB(infDurability) FB(noFallDamage) FB(infStamina) FB(infMountStamina) FB(infSpirit)
    FB(easyParry) FB(easyEvade) FB(noBounty) FB(superGlideCompat) FB(bypassStatCommit)
    FF(dmgOutMult) FF(dmgInMult)
    FB(superRun) FF(superRunMult) FB(superJump) FF(superJumpMult)
    FB(freeFlight) FF(flightSpeed) FI(flyUpKeyVk) FI(flyDownKeyVk) FU(flyUpPadMask) FU(flyDownPadMask)
    FI(markerTeleportKeyVk) FU(markerTeleportPadMask) FF(markerFallbackHeight)
    FB(trustMult) FF(trustMultVal) FB(petSlotLimit) FI(petSlotLimitVal)
    FB(gameSpeed) FF(gameSpeedMult) FB(timeFrozen)
    FB(forceClearSky) FF(rainIntensity) FF(snowIntensity) FF(dustIntensity) FF(windMultiplier) FF(windGust) FF(windTurbLift) FB(noWind)
    FF(cloudThick) FF(cloudTop) FF(cloudBase) FF(cloudScrollSpeed) FF(fogA) FF(fogB) FB(clearDistantFog) FI(weatherPreset)
    FB(invSlotSize) FI(invSlotSizeVal) FB(invStackSize) FI(invStackSizeVal)
    FB(showFps) FB(perfLogging)
    g_fields["autoParry"] = { FT::AB, &g_autoParry }; g_fields["autoEvade"] = { FT::AB, &g_autoEvade };
    g_fields["autoCounter"] = { FT::AB, &g_autoCounter }; g_fields["glideFlight"] = { FT::AB, &g_glideFlight };
    g_fields["mountGodMode"] = { FT::AB, &g_mountGod }; g_fields["mountLimit"] = { FT::AI, &g_mountLimit }; g_fields["mountSummon"] = { FT::AI, &g_mountSummon };
    g_fields["mountBondMult"] = { FT::AF, &g_mountBondMult };
    g_fields["mountSpeed"] = { FT::AB, &g_mountSpeedOn }; g_fields["mountSpeedMult"] = { FT::AF, &g_mountSpeedMult };
    g_fields["markerTpClassic"] = { FT::AB, &g_markerTpClassic };
    g_fields["tpNexus"] = { FT::AB, &g_tpNexus }; g_fields["nexusCooldownMs"] = { FT::AI, &g_nexusCooldownMs };   // Nexus travel (nexus.cpp)
    g_fields["tpLandDirect"] = { FT::AB, &g_tpLandDirect }; g_fields["tpLandSync"] = { FT::AB, &g_tpLandSync };   // teleport landing (tp_land.cpp)
    g_fields["tpLandLift"] = { FT::AF, &g_tpLandLift }; g_fields["tpLandFallM"] = { FT::AF, &g_tpLandFallM };
    g_fields["tpLandGuardMs"] = { FT::AI, &g_tpLandGuardMs }; g_fields["tpLandHoldMs"] = { FT::AI, &g_tpLandHoldMs }; g_fields["tpLandPinMs"] = { FT::AI, &g_tpLandPinMs };
    g_fields["superRunLegacy"] = { FT::AB, &g_superRunLegacy };   // speed.cpp: old dt method (off = per-actor)
    g_fields["runSprintOnly"] = { FT::AB, &g_runSprintOnly }; g_fields["runSprintMin"] = { FT::AF, &g_runSprintMin }; g_fields["lastRunSpeed"] = { FT::AF, &g_lastRunSpeed };
    g_fields["flightClassic"] = { FT::AB, &g_flightClassic }; g_fields["flightNoLean"] = { FT::AB, &g_flightNoLean }; g_fields["flightSmooth"] = { FT::AF, &g_flightSmooth };
    g_fields["glideSpeed"] = { FT::AF, &g_glideSpeed }; g_fields["glideLift"] = { FT::AF, &g_glideLift };
    g_fields["counterMeOnly"] = { FT::AB, &g_ctrMeOnly }; g_fields["counterFace"] = { FT::AB, &g_ctrFace }; g_fields["counterUnblock"] = { FT::AB, &g_ctrUnblock };
    g_fields["counterGapMs"] = { FT::AI, &g_ctrGapMs }; g_fields["counterCooldownMs"] = { FT::AI, &g_ctrCooldownMs };
    g_fields["counterVk"] = { FT::AI, &g_counterVk }; g_fields["blockVk"] = { FT::AI, &g_blockVk }; g_fields["trueFlight"] = { FT::AB, &g_trueFlight }; g_fields["autoBlock"] = { FT::AB, &g_autoBlock };
#undef FB
#undef FF
#undef FI
#undef FU
}

bool engine_state_get(const std::string& field, double& v) {
    auto it = g_fields.find(field); if (it == g_fields.end()) return false;
    switch (it->second.t) {
        case FT::B: v = *(bool*)it->second.p ? 1 : 0; break;
        case FT::F: v = *(float*)it->second.p; break;
        case FT::I: v = *(int*)it->second.p; break;
        case FT::U: v = *(unsigned*)it->second.p; break;
        case FT::AB: v = ((std::atomic<bool>*)it->second.p)->load() ? 1 : 0; break;
        case FT::AF: v = ((std::atomic<float>*)it->second.p)->load(); break;
        case FT::AI: v = ((std::atomic<int>*)it->second.p)->load(); break;
    }
    return true;
}

// Side effects some fields need beyond the flag itself (Trinity's menu did these on change).
static void on_state_changed(const std::string& f) {
    State& s = State::Get();
    if (f == "noBounty") Inventory::SetNoBounty(s.noBounty);
    else if (f == "invSlotSize" || f == "invSlotSizeVal") Inventory::SetAllSlotSizes(s.invSlotSize, s.invSlotSizeVal);
    else if (f == "invStackSize" || f == "invStackSizeVal") Inventory::SetAllMaxStackSizes(s.invStackSize, s.invStackSizeVal);
    else if (f == "clearDistantFog") World::SetClearDistantFog(s.clearDistantFog);
    else if (f == "weatherPreset") World::SetWeatherPreset(s.weatherPreset);
    else if (f.rfind("counter", 0) == 0) counter_on_field(f);
}

bool engine_state_set(const std::string& field, double v) {
    if (field == "trueFlight" && v != 0) { State::Get().freeFlight = false; g_glideFlight = false; }
    if ((field == "freeFlight" || field == "glideFlight") && v != 0) g_trueFlight = false;
    auto it = g_fields.find(field); if (it == g_fields.end()) return false;
    State& s = State::Get();
    // the game's own safe limits (Trinity research): slot expansion past 700 / the table max is rejected
    // by the validator with 298648703, so the value is clamped here no matter what the panel sends
    if (field == "invSlotSizeVal" && v > trinity::kInvSlotCapMax) v = trinity::kInvSlotCapMax;
    if (field == "trustMultVal" && v > 25) v = 25;
    if (field == "mountBondMult") v = v < 1 ? 1 : v > 100 ? 100 : v;
    if (field == "counterGapMs") v = v < 100 ? 100 : v > 1500 ? 1500 : v;
    if (field == "counterCooldownMs") v = v < 150 ? 150 : v > 3000 ? 3000 : v;
    switch (it->second.t) {
        case FT::B: *(bool*)it->second.p = v != 0; break;
        case FT::F: *(float*)it->second.p = (float)v; break;
        case FT::I: *(int*)it->second.p = (int)v; break;
        case FT::U: *(unsigned*)it->second.p = (unsigned)v; break;
        case FT::AB: ((std::atomic<bool>*)it->second.p)->store(v != 0); break;
        case FT::AF: ((std::atomic<float>*)it->second.p)->store((float)v); break;
        case FT::AI: ((std::atomic<int>*)it->second.p)->store((int)v); break;
    }
    guard_note_feature("state:" + field);
    if (tx_active() && (field.rfind("inv", 0) == 0 || field == "noBounty")) {
        std::string f = field; post_main([f]() { on_state_changed(f); });   // re-run after the commit
    } else on_state_changed(field);
    (void)s;
    return true;
}

json engine_state_cmd(const json& a) {
    if (a.contains("field") && a.contains("value")) {
        double v = a["value"].is_boolean() ? (a["value"].get<bool>() ? 1 : 0) : a["value"].get<double>();
        if (!engine_state_set(a["field"].get<std::string>(), v)) return fail("NOT_FOUND", "no State field '" + a["field"].get<std::string>() + "'");
    }
    json all = json::object();
    for (auto& kv : g_fields) { double v; engine_state_get(kv.first, v); all[kv.first] = v; }
    return ok(all);
}

// ------------------------------------------------------------------ named module calls
using Fn = std::function<json(const json&)>;
static std::map<std::string, std::pair<std::string, Fn>> g_calls;
static void def(const char* name, const char* desc, Fn fn) { g_calls[name] = { desc, std::move(fn) }; }

static int64_t num(const json& a, const char* k, int64_t d) {
    if (!a.contains(k)) return d;
    if (a[k].is_string()) return _atoi64(a[k].get<std::string>().c_str());
    return a[k].get<int64_t>();
}
static json res(bool okv, const char* what) { return okv ? ok({}, what) : fail("FAILED", std::string(what) + " failed (see BRIDGE.LOG)"); }

json knowledge_call(const std::string& fn, const json& a);
void knowledge_all_off();
void knowledge_init();
json forge_call(const std::string& fn, const json& a);
void forge_init();
json camp_call(const std::string& fn, const json& a);
json aim_call(const std::string& fn, const json& a);
json trust_call(const std::string& fn, const json& a);
json tbl_call(const std::string& fn, const json& a);   // tables.cpp
void snap_aim_init();
void forge_all_off();
json custom_call(const std::string& fn, const json& a);
void custom_init();
void custom_all_off();
json abyss_call(const std::string& fn, const json& a);
json ui_panel_call(const std::string& fn, const json& a);   // uipanel.cpp (open a game page by id - test)   // abyss.cpp (Abyss Links / skill points per character)
json transmog_call(const std::string& fn, const json& a); void transmog_init(); void transmog_all_off();   // transmog.cpp (own transmog + barber tab)
void features_all_off();
json dispatch_call(const std::string& fn, const json& a); void dispatch_all_off();   // dispatch.cpp
json blessings_call(const std::string& fn, const json& a);   // blessings.cpp
json places_call(const std::string& fn, const json& a);      // places.cpp
json stealth_call(const std::string& fn, const json& a); void stealth_all_off();   // stealth.cpp (super invisibility)
json ground_call(const std::string& fn, const json& a); void ground_init();   // ground.cpp (terrain heightmap, read-only)
json speed_call(const std::string& fn, const json& a);   // speed.cpp (per-actor super run / mount speed)
json pets_call(const std::string& fn, const json& a); void pets_init(); void pets_all_off();
json mount_town_call(const std::string& fn, const json& a); void mount_town_all_off();   // mount_town.cpp (EXPERIMENTAL ride dragon / mounts in town)   // pets.cpp (Add pet via the game's own drop->hire path)
json feature_regen_rate(const json& a);
json panel_favorites(const json& a);   // panel.cpp: Home favorites
json player_break_free();
static void build_calls() {
    def("ui.favorites", "Trainer Home favorites {action: list|add|remove, id: panel item id}", [](const json& a) { return panel_favorites(a); });
    def("player.regen_rate", "Health regen speed {pct: % of max HP per second, 1-50}", [](const json& a) { return feature_regen_rate(a); });
    def("player.break_free", "Lift the player 1.5 m out of a grab / tackle", [](const json&) { return player_break_free(); });
    // skill lending (knowledge.cpp)
    for (const char* k : { "knowledge.status", "knowledge.catalog", "knowledge.level", "knowledge.trace", "knowledge.trace_get", "knowledge.asked", "knowledge.lend", "knowledge.exclude" }) {
        std::string name = k; def(k, "Skill lending / IsLearned tracer (see src/knowledge.cpp)", [name](const json& a) { return knowledge_call(name, a); });
    }
    // forge (forge.cpp): per item type rarity / durability / stat bonuses, in memory, re-applied each start
    for (const char* k : { "forge.status", "forge.item", "forge.equipped", "forge.owned", "forge.perks", "forge.set", "forge.restore", "forge.on", "forge.unsafe" }) {
        std::string name = k; def(k, "Forge item editor (see src/forge.cpp)", [name](const json& a) { return forge_call(name, a); });
    }
    // custom item (custom_item.cpp): repurpose an unused dev item row - own name/desc + a donor item's look
    for (const char* k : { "custom.status", "custom.candidates", "custom.donors", "custom.set", "custom.restore", "custom.getname" }) {
        std::string name = k; def(k, "Custom item {base|key, name, desc, donor} (see src/custom_item.cpp)", [name](const json& a) { return custom_call(name, a); });
    }
    // transmog (transmog.cpp): our own look swap per worn slot + EXPERIMENTAL barber "Transmog" part
    for (const char* k : { "transmog.status", "transmog.slots", "transmog.list", "transmog.preview", "transmog.apply", "transmog.revert", "transmog.clear",
                           "transmog.save", "transmog.load", "transmog.presets", "transmog.delete_preset", "transmog.barber", "transmog.refresh_catalog", "transmog.hidden_unsafe", "transmog.refresh", "transmog.live_refresh", "transmog.wrapper_swap", "transmog.page", "barber.tabs" }) {
        std::string name = k; def(k, "Transmog: status | slots | list {slot,q,max} | preview {slot, item|hidden|original, save} | apply | revert | clear {slot|all} | save/load {name} | presets | barber {on, autosave, icon_type} | refresh_catalog | refresh {slot|all} | live_refresh {on} | page {action open|close|status, camera bool, key vk} | barber.tabs (src/transmog.cpp)", [name](const json& a) { return transmog_call(name, a); });
    }
    def("flight.pose", "Flight body lean: state | {on} | {test: degrees} (src/flight_pose.cpp)", [](const json& a) { return flight_pose_call(a); });
    // Open a game page by id (uipanel.cpp, test)
    for (const char* k : { "ui.open_panel", "ui.panel_status" }) {
        std::string name = k; def(k, "TEST open a game page by id the game's own way: ui.open_panel {name DyeView|BarberShopView, any:true allows other ids} (save backup first, game thread; Esc closes) | ui.panel_status", [name](const json& a) { return ui_panel_call(name, a); });
    }
    // Abyss Links (abyss.cpp)
    for (const char* k : { "abyss.status", "abyss.set", "abyss.add" }) {
        std::string name = k; def(k, "Abyss Links (skill points) per character: status | set {char kliff|oongka|damiane|0-2, amount} | add {char, amount (negative = remove)} - save backup first", [name](const json& a) { return abyss_call(name, a); });
    }
    // camp (camp_tab.cpp)
    for (const char* k : { "camp.status", "camp.set", "camp.add", "camp.fill", "inventory.dump", "inventory.set_total" }) {
        std::string name = k; def(k, "Greymane camp resources {key: Money_Camp_Money|Food|Wood|Stone|Weapon, qty|amount}", [name](const json& a) { return camp_call(name, a); });
    }
    for (const char* k : { "tables.status", "tables.row" }) {
        std::string name = k; def(k, "Lazy StaticInfo tables (game 3840+, src/tables.cpp): status {all} | row {name, index} (row pointer + key; loads and pins the table)", [name](const json& a) { return tbl_call(name, a); });
    }
    for (const char* k : { "trust.max_all", "trust.list" }) {
        std::string name = k; def(k, "Trust: max everyone you have met (game thread) / list records", [name](const json& a) { return trust_call(name, a); });
    }
    for (const char* k : { "counter.status", "counter.config" }) {
        std::string name = k; def(k, "Auto counter v2 {on, block, me_only, face, unblockable, gap_ms 100-1500, cooldown_ms, counter_vk, face_manual, face_quat 0xA4|0xDC, face_sign, face_off_deg, reset_calibration}", [name](const json& a) { return counter_call(name, a); });
    }
    for (const char* k : { "heal.status", "heal.report", "heal.probe", "heal.dry_run" }) {
        std::string name = k; def(k, "Self-heal after game updates (src/heal.cpp): status (each feature healed / off + reason), report {full}, probe (ItemInfo live data check), dry_run (live re-check, report only)", [name](const json& a) { return heal_call(name, a); });
    }
    for (const char* k : { "mount.status", "mount.config" }) {
        std::string name = k; def(k, "Mounts {limit 30-999, summon 0-50 (0 = leave), god, no_cooldown, limits} - static tables only (src/mounts.cpp)", [name](const json& a) { return mount_call(name, a); });
    }
    for (const char* k : { "mount.bond_status", "mount.bond_config" }) {
        std::string name = k; def(k, "Mounts: fast leveling (Level of Growth: CharacterLevelData _experience / mult, restorable) + optional friendly-record bond: bond_status (growth rows + Rokade/Tiuta/Ayut level tables, owned mounts, bond records, hook stats) | bond_config {on, mult 1-100 (re-applies), bond (friendly-record part, default off), cap, any_key, max_now} (src/mounts.cpp)", [name](const json& a) { return mount_call(name, a); });
    }
    for (const char* k : { "mount.town_status", "mount.town_config" }) {
        std::string name = k; def(k, "EXPERIMENTAL ride dragon / mounts in town (feature mount_town): town_status (RegionInfo limit-run / forbidden rows, patch state, diag: call-vehicle refusals by name) | town_config {on, mode both|mounts|dragon, run (gallop in town: RegionInfo _limitVehicleRun cleared), call (skip only the ride-limit refusal of the call-vehicle check), abyss (opt-in: skip the region forbidden-list refusal), diag, reset_diag} - all restorable (src/mount_town.cpp)", [name](const json& a) { return mount_town_call(name, a); });
    }
    for (const char* k : { "places.search", "places.go", "places.frame" }) {
        std::string name = k; def(k, "Places (FactionNodeInfo, world coords): search {q, max, sort near|name} | go {id} = teleport.to(world - floating origin) | frame {rebuild} (src/places.cpp)", [name](const json& a) { return places_call(name, a); });
    }
    for (const char* k : { "blessings.status", "blessings.set" }) {
        std::string name = k; def(k, "Blessings: game utility perks on WORN gear via Forge recipes (list 4) {id arrows|autoreel|fastfish|gather|craft|drops|exp|bond|breath|all, on, key|slot} (src/blessings.cpp)", [name](const json& a) { return blessings_call(name, a); });
    }
    for (const char* k : { "dispatch.status", "dispatch.finish", "dispatch.config" }) {
        std::string name = k; def(k, "Camp dispatch missions: status | finish {hours 1-72, default skip_hours} = clock skip FORWARD (whole world) | config {skip_hours, short} (src/dispatch.cpp)", [name](const json& a) { return dispatch_call(name, a); });
    }
    for (const char* k : { "ground.height", "ground.check", "ground.status" }) {
        std::string name = k; def(k, "READ-ONLY terrain height from the game's own heightmap files (chunk 0015 height16f + heighttable): height {x, z WORLD, local} | check (player y vs terrain under him) | status (src/ground.cpp)", [name](const json& a) { return ground_call(name, a); });
    }
    for (const char* k : { "speed.status", "speed.config" }) {
        std::string name = k; def(k, "Per-actor speed: super run only on the character you control (on foot, >= runSprintMin), mount speed only on your mount, classified by the actor key at proxy+0x190. status (keys, riding + why, counters, last diagnostic window, read-only MoveSpeedRate stats) | config {super_run, mult 1-10, sprint_only, sprint_min, mount, mount_mult 1-4, legacy, diag, diag_ms, ride_xz, ride_y, mount_ridden_only, reset} (src/speed.cpp)", [name](const json& a) { return speed_call(name, a); });
    }
    for (const char* k : { "pets.list", "pets.grant", "pets.status", "pets.cancel", "pets.restore", "pets.dropset_probe", "pets.direct_probe", "pets.list_all", "pets.grant_any", "pets.release" }) {
        std::string name = k; def(k, "Add pet via the game's own grant path: a carrier item's drop set (sigil 2800 / chest 6122) is pointed at the chosen Pet row (DropSetInfo +0xD8, restorable), 1 carrier added, the game hires the pet when it is used; restored on hire / 10 min / off. list {q, max, all} | grant {row|key, carrier sigil|chest, allow_duplicate} | status | cancel | restore (both carriers back to vanilla) | dropset_probe {key} READ-ONLY | direct_probe READ-ONLY | EXPERIMENTAL list_all {q, group pet|mounts|dragons|other, max, blocked} (every creature row: category, spawn type, tier ok/needs_ack/blocked + why, where it appears) | grant_any {row|key, ack} (guard save backup, then the direct hire) | release {row|key, confirm:true} (guard save backup, then the game's own FireMercenary) (src/pets.cpp)", [name](const json& a) { return pets_call(name, a); });
    }
    for (const char* k : { "stealth.status", "stealth.config" }) {
        std::string name = k; def(k, "Super invisibility (DetectInfo + DetectDetailInfo sense ranges -> 0.05 m, restorable): status {row: DetectInfo name, default WildAnimal_Near -> live values} | config {on, people, animals, objects} (src/stealth.cpp)", [name](const json& a) { return stealth_call(name, a); });
    }    for (const char* k : { "aim.config", "aim.status" }) {
        std::string name = k; def(k, "Bow snap aim {on, cone 1-45 deg, strength 1-100, range m, head 0-1, npcs, animals, objects}", [name](const json& a) { return aim_call(name, a); });
    }
    // world
    def("world.set_time", "Set time of day {hour 0-23}", [](const json& a) { return res(World::SetTimeOfDay((int)num(a, "hour", 12)), "set time"); });
    def("world.advance", "Advance the clock {hours}", [](const json& a) { return res(World::AdvanceTimeOfDayHours((int)num(a, "hours", 1)), "advance time"); });
    def("world.weather", "Weather preset {preset 0 dynamic,1 clear,2 overcast,3 rain,4 storm,5 fog}", [](const json& a) {
        State::Get().weatherPreset = (int)num(a, "preset", 0); return res(World::SetWeatherPreset((int)num(a, "preset", 0)), "weather"); });
    def("world.time", "Current day/hour/minute", [](const json&) { int d, h, m; if (!World::GetCurrentTimeOfDay(&d, &h, &m)) return fail("NOT_READY", "time of day not ready"); return ok({ {"day", d}, {"hour", h}, {"minute", m} }); });
    // teleport
    // map marker (RipXic 11/02): default = Places method (places.cpp marker_go: pin world - origin, y + 3 m, teleport.to,
    // game settles); classic Trinity method (sky height markerFallbackHeight + fall protection) via field markerTpClassic
    // or {classic:true}; classic is also the automatic fallback when the pin has no height or the origin is unknown.
    def("teleport.marker", "Teleport to the map marker {classic, nexus: true|false (defaults: fields markerTpClassic / tpNexus; nexus = the game's Nexus travel with loading screen)}", [](const json& a) {
        const bool hasC = a.is_object() && a.contains("classic") && a["classic"].is_boolean();
        const bool hasN = a.is_object() && a.contains("nexus") && a["nexus"].is_boolean();
        const bool nexus = hasN ? a["nexus"].get<bool>() : (!(hasC && a["classic"].get<bool>()) && g_tpNexus.load() && nexus_usable());
        const bool classic = !nexus && (hasC ? a["classic"].get<bool>() : g_markerTpClassic.load());
        if (!classic) {
            json r = places_call("places.marker", json{ {"nexus", nexus} });
            if (r.value("code", std::string()) != "USE_CLASSIC") return r;
            log("[marker] places method not possible (%s) - classic", r.value("message", std::string()).c_str());
        }
        auto r = Teleport::TeleportToMarker(State::Get().markerFallbackHeight);
        return ok({ {"status", (int)r}, {"mode", "classic"} }); });
    def("teleport.marker_classic", "Teleport to the map marker, classic Trinity method (sky height + fall protection)", [](const json&) {
        auto r = Teleport::TeleportToMarker(State::Get().markerFallbackHeight); return ok({ {"status", (int)r}, {"mode", "classic"} }); });
    def("teleport.marker_info", "Read-only: marker pin (world), origin, destination the Places method would use, mode", [](const json&) {
        return places_call("places.marker", { {"dry", true} }); });
    // teleport landing (tp_land.cpp, 11/02): hold mode (lift 0.5 m + fall-through guard) / direct (old +3 m); every teleport logs "[tp] settled in N ms"
    def("teleport.land_status", "Teleport landing: config, active landing, last 3 results (settle ms, lowest vs ground, re-places)", [](const json& a) { return tpland_call("teleport.land_status", a); });
    def("teleport.land_log", "Teleport landing: last results with the settle curve [t ms, y vs ground, m from dest] every ~100 ms {n 1-8, samples}", [](const json& a) { return tpland_call("teleport.land_log", a); });
    def("teleport.land_config", "Teleport landing {direct (old +3 m method), lift 0-5 m, fall_m, guard_ms, hold_ms (estimated heights), pin_ms, sync (EXPERIMENTAL game physics sync), log, marker_tol, place_tol}", [](const json& a) { return tpland_call("teleport.land_config", a); });
    def("teleport.land_probe", "READ-ONLY: player proxy fields used by the landing (pos, target, velocities, body id, transform rows, layout check)", [](const json& a) { return tpland_call("teleport.land_probe", a); });
    def("teleport.to", "Teleport to coordinates {x,y,z} (local frame, like teleport.position) {nexus: true|false, default field tpNexus = the game's Nexus travel}", [](const json& a) {
        const bool nexus = (a.is_object() && a.contains("nexus") && a["nexus"].is_boolean()) ? a["nexus"].get<bool>() : (g_tpNexus.load() && nexus_usable());
        if (nexus) return nexus_call("teleport.nexus_to", json{ {"x", a.value("x", 0.f)}, {"y", a.value("y", 0.f)}, {"z", a.value("z", 0.f)}, {"local", true}, {"label", "teleport.to"} });
        return res(Teleport::TeleportToCoordinates(a.value("x", 0.f), a.value("y", 0.f), a.value("z", 0.f)), "teleport"); });
    // Nexus travel (nexus.cpp, 11/02): the game's own Abyss Nexus fast travel (loading screen, clean landing) to any coordinates
    def("teleport.nexus", "Nexus travel to a REAL nexus node {scene, node} (see teleport.nexus_list) - the game's own fast travel", [](const json& a) { return nexus_call("teleport.nexus", a); });
    def("teleport.nexus_to", "Nexus travel to any coordinates {x,y,z WORLD (or local:true), yaw deg} - borrows nexus scene 6 node 0 for one call", [](const json& a) { return nexus_call("teleport.nexus_to", a); });
    def("teleport.nexus_list", "Read-only: nexus nodes (useTeleport scenes) nearest first {scene, q, max} - unlocked state not read yet (null)", [](const json& a) { return nexus_call("teleport.nexus_list", a); });
    def("teleport.nexus_status", "Nexus travel: ready, method, cooldown, queued/travelling, last request, last 8 landings", [](const json& a) { return nexus_call("teleport.nexus_status", a); });
    def("teleport.method", "Teleport method for places.go / teleport.marker / teleport.to {nexus: true|false, cooldown_ms} (field tpNexus, default off = instant)", [](const json& a) { return nexus_call("teleport.method", a); });
    def("teleport.position", "Current player position", [](const json&) { float x, y, z; if (!Teleport::GetLastPosition(&x, &y, &z)) return fail("NOT_READY", "no position yet"); return ok({ {"x", x}, {"y", y}, {"z", z} }); });
    def("teleport.save_location", "Bookmark the current position {name}", [](const json& a) {
        float x, y, z; if (!Teleport::GetLastPosition(&x, &y, &z)) return fail("NOT_READY", "no position yet");
        State::SavedLocation l; strncpy_s(l.name, a.value("name", std::string("Location")).c_str(), _TRUNCATE); l.x = x; l.y = y; l.z = z;
        State::Get().savedLocations.push_back(l); return ok({ {"count", State::Get().savedLocations.size()} }); });
    def("teleport.locations", "Saved locations", [](const json&) { json arr = json::array(); for (auto& l : State::Get().savedLocations) arr.push_back({ {"name", l.name}, {"x", l.x}, {"y", l.y}, {"z", l.z} }); return ok(arr); });
    def("teleport.goto_saved", "Teleport to saved location {index}", [](const json& a) {
        auto& v = State::Get().savedLocations; size_t i = (size_t)num(a, "index", 0); if (i >= v.size()) return fail("BAD_ARG", "no such location");
        return res(Teleport::TeleportToCoordinates(v[i].x, v[i].y, v[i].z), "teleport"); });
    // equipment
    def("equipment.repair_all", "Repair every equipped item", [](const json&) { int n = 0; bool r = Equipment::RepairAll(&n); return r ? ok({ {"repaired", n} }) : fail("FAILED", "repair failed"); });
    def("equipment.refine_all", "Refine all equipped gear {level 1-10}", [](const json& a) { int n = 0; bool r = Equipment::RefineAll((int)num(a, "level", 10), &n); return r ? ok({ {"refined", n} }) : fail("FAILED", "refine failed"); });
    def("equipment.unlock_all_gears", "Unlock all abyss sockets on equipped gear", [](const json&) { int n = 0; bool r = Equipment::UnlockAllGears(&n); return r ? ok({ {"unlocked", n} }) : fail("FAILED", "unlock failed"); });
    def("equipment.character", "Pick the character for equipment edits {index 0 Kliff,1 Damiane,2 Oongka}", [](const json& a) { Equipment::SetActiveCharacter((int)num(a, "index", 0)); return ok(); });
    // inventory / money (all of these run the game's own item paths; Trinity's validator rules apply inside)
    def("inventory.set_silver", "Set silver to an amount {amount}", [](const json& a) { return res(Inventory::SetDirectSilver(num(a, "amount", 0)), "set silver"); });
    def("inventory.add_silver", "Add silver {amount}", [](const json& a) { return res(Inventory::AddDirectSilver(num(a, "amount", 0)), "add silver"); });
    def("inventory.silver_pouches", "Spawn silver pouches {count}", [](const json& a) { return res(Inventory::SpawnSilverPouches(num(a, "count", 1)), "silver pouches"); });
    def("inventory.cash_in_pouches", "Turn all silver pouches into silver", [](const json&) { int64_t n = 0; bool r = Inventory::CashInAllSilverPouches(&n); return r ? ok({ {"silver_added", n} }) : fail("FAILED", "cash in failed"); });
    def("inventory.camp_currency", "Add camp currency {amount}", [](const json& a) { return res(Inventory::AddCampCurrency(num(a, "amount", 0)), "camp currency"); });
    def("inventory.add_item_key", "Add an item by its key {key, count}", [](const json& a) { return res(Inventory::AddItemByKey(a.value("key", "").c_str(), num(a, "count", 1)), "add item"); });
    def("inventory.add_item", "Add an item by type id {type, count}", [](const json& a) { return res(Inventory::AddItem((uint16_t)num(a, "type", 0), num(a, "count", 1)), "add item"); });
    def("inventory.sealed_artifacts", "Add missing sealed artifacts (1-150)", [](const json&) { return ok({ {"added", Inventory::AddMissingSealedArtifacts(150)} }); });
    def("inventory.unlock_bag_sockets", "Open all sockets on gear in the bag", [](const json&) { int n = 0; bool r = Inventory::UnlockAllBagSockets(5, &n); return r ? ok({ {"modified", n} }) : fail("FAILED", "failed"); });
    def("inventory.refine_bag", "Refine all gear in the bag {level}", [](const json& a) { int n = 0; bool r = Inventory::RefineAllBagEquipment((int)num(a, "level", 10), &n); return r ? ok({ {"modified", n} }) : fail("FAILED", "failed"); });
    def("inventory.restore_lost", "Restore every lost/sold quest item", [](const json&) { return ok({ {"restored", Inventory::RestoreAllLostItems()} }); });
    def("inventory.consolidate", "Merge split stacks", [](const json&) { return ok({ {"merged", Inventory::ConsolidateAllItems()} }); });
    def("inventory.refresh", "Re-read the inventory", [](const json&) { Inventory::ForceRefresh(); return ok(); });
    def("inventory.find_key", "Item type id for a key {key}", [](const json& a) { return ok({ {"type", Inventory::FindTypeIdByKey(a.value("key", "").c_str())} }); });
    def("inventory.name", "Display name of a type id {type}", [](const json& a) { char n[256]{}; Inventory::NameForTypeId((uint16_t)num(a, "type", 0), n, sizeof n); return ok({ {"name", n} }); });
    def("inventory.catalog_search", "Search the item catalog {q, max}", [](const json& a) {
        std::string q = a.value("q", ""); for (auto& c : q) c = (char)tolower(c);
        json arr = json::array(); size_t maxn = (size_t)num(a, "max", 40);
        for (int c = 0; c < Inventory::CatalogCategoryCount() && arr.size() < maxn; ++c)
            for (int i = 0; i < Inventory::CatalogItemCount(c) && arr.size() < maxn; ++i) {
                Inventory::ItemInfo it{}; if (!Inventory::GetCatalogItem(c, i, &it)) continue;
                std::string n = it.name ? it.name : "", k = it.key ? it.key : "", nl = n, kl = k; for (auto& ch : nl) ch = (char)tolower(ch); for (auto& ch : kl) ch = (char)tolower(ch);
                if (q.empty() || nl.find(q) != std::string::npos || kl.find(q) != std::string::npos)
                    arr.push_back({ {"name", n}, {"key", k}, {"type", it.typeId}, {"category", Inventory::CatalogCategoryName(c)} });
            }
        return ok(arr); });
    def("combat.just_stats", "How often the perfect-parry/dodge check ran: all fighters vs you, and how often it was forced", [](const json&) {
        return ok({ {"guard_all", g_justCalls[1].load()}, {"guard_player", g_justPlayer[1].load()}, {"guard_forced", g_justForced[1].load()},
                    {"evade_all", g_justCalls[0].load()}, {"evade_player", g_justPlayer[0].load()}, {"evade_forced", g_justForced[0].load()},
                    {"matched_by", g_justWhich.load()}, {"auto_fires", g_justAutoFires.load()},
                    {"client_mgr", { hexstr(g_justClient[0].load()), hexstr(g_justClient[1].load()), hexstr(g_justClient[2].load()) }},
                    {"seen", [] { json a = json::array(); for (auto& r : g_justRec) { if (!r.mgr.load()) break;
                        a.push_back({ {"mgr", hexstr(r.mgr.load())}, {"site", hexstr(r.ret.load() - game_base())}, {"n", r.n.load()}, {"guard", r.guard.load()}, {"windows", r.hits.load()}, {"player", r.player.load()} }); } return a; }()}, {"last_mgr", hexstr(g_justLastMgr.load())},
                    {"cand", { hexstr(g_justCand[0].load()), hexstr(g_justCand[1].load()), hexstr(g_justCand[2].load()), hexstr(g_justCand[3].load()) }} }); });
    def("player.ready", "Whether the player's stat entries are resolved", [](const json&) { return ok({ {"ready", Player::Ready()}, {"character", Player::GetActiveCharacterIdx()} }); });
    def("player.stats", "Live stat entries of the controlled character (type, current, base, floor, cap) {index 0-2}", [](const json& a) {
        using namespace trinity::game;
        const int idx = a.value("index", 0);
        const uintptr_t owner = idx == 0 ? Player::GetControlledOwner() : Player::GetOwner(idx);
        if (owner < 0x10000000) return fail("NOT_READY", "player not resolved");
        const StatView v = ReadStatView(owner);
        if (!v.count) return fail("NO_STATS", "stat view did not resolve for owner " + hexstr(owner));
        json arr = json::array();
        for (uint32_t i = 0; i < v.count && i < 64; ++i) {
            const uintptr_t e = v.array + i * kSizeof_StatEntry;
            int32_t t = 0; int64_t cur = 0, base = 0, fl = 0, cap = 0;
            if (!read_as(e + kOff_StatEntry_Type, t)) break;
            read_as(e + kOff_StatEntry_Current, cur); read_as(e + kOff_StatEntry_Base, base);
            read_as(e + kOff_StatEntry_Floor, fl); read_as(e + kOff_StatEntry_Cap, cap);
            arr.push_back({ {"i", i}, {"type", t}, {"cur", cur}, {"base", base}, {"floor", fl}, {"cap", cap}, {"addr", hexstr(e)} });
        }
        return ok({ {"owner", hexstr(owner)}, {"actor", hexstr(v.actor)}, {"root", hexstr(v.root)}, {"array", hexstr(v.array)}, {"count", v.count}, {"stats", arr} });
    });
    def("items.cooldowns", "Items with a use cooldown (ItemInfo+0x1D8 block, 3 equal values 1 s..7 d): type, name, ms {max}", [](const json& a) {
        if (!itemdef_verified()) return fail("NOT_VERIFIED", "ItemInfo layout not verified on this game version (auto-heal)");
        const uintptr_t g = Inventory::FindTableGlobal("iteminfo");
        uintptr_t tbl = 0, defs = 0; uint32_t cnt = 0;
        if (!g || !read_as(g, tbl) || !tbl || !read_as(tbl + 8, cnt) || !read_as(tbl + 0x58, defs)) return fail("NO_TABLE", "item table not found");
        json arr = json::array(); std::map<int64_t, int> hist; const size_t maxn = (size_t)num(a, "max", 2000);
        for (uint32_t t = 0; t < cnt && t < 65535; ++t) {
            uintptr_t d = 0, p = 0; int64_t v[6]{};
            if (!read_as(defs + 8ull * t, d) || d < 0x10000000 || !read_as(d + 0x1D8 + itemdef_shift(), p) || p < 0x10000000 || !safe_read(p, v, sizeof v)) continue;
            if (v[0] != v[1] || v[1] != v[2] || v[0] < 1000 || v[0] > 7ll * 24 * 3600 * 1000) continue;
            ++hist[v[0]];
            if (arr.size() < maxn) { char n[128]{}; Inventory::NameForTypeId((uint16_t)t, n, sizeof n);
                arr.push_back({ {"type", t}, {"name", n}, {"ms", v[0]}, {"next", { v[3], v[4], v[5] }} }); }
        }
        json h = json::object(); for (auto& kv : hist) h[std::to_string(kv.first)] = kv.second;
        return ok({ {"count", arr.size()}, {"by_ms", h}, {"items", arr} });
    });
    def("engine.version", "Game version as detected by the engine layer", [](const json&) { return ok({ {"version", core::GetGameVersionDisplay()} }); });
}

// Gear edits that did not sync between the client and server copies on TU 2.03 (left broken item data that
// crashed the game in the inventory insert path, 2026-10-20). Refused until rebuilt and verified on this build.
// Refine (bag + equipped) is back: levels are now clamped to each item's own refine table.
static const char* kDisabled[] = { "equipment.repair_all", "equipment.unlock_all_gears",
                                   "inventory.unlock_bag_sockets" };

json engine_call(const std::string& fn, const json& args) {
    for (auto d : kDisabled) if (fn == d) return fail("DISABLED", fn + " is disabled on this game version (gear edits do not sync on 2.03 - see NOTES.md)");
    auto it = g_calls.find(fn);
    if (it == g_calls.end()) return fail("NOT_FOUND", "no engine call '" + fn + "' (ENGINE.CALLS)");
    guard_note_feature("call:" + fn);
    // anything that touches items/money/gear waits for a quiet moment, then runs on the game thread
    bool inv = fn.rfind("inventory.", 0) == 0 || fn.rfind("equipment.", 0) == 0;
    if (inv) for (int i = 0; i < 100 && tx_active(); ++i) Sleep(20);
    Fn f = it->second.second;
    return run_on_main([f, args]() { return f(args); }, 10000);
}

json engine_calls_cmd(const json&) {
    json arr = json::array();
    for (auto& kv : g_calls) arr.push_back({ {"fn", kv.first}, {"desc", kv.second.first} });
    return ok(arr);
}

// ------------------------------------------------------------------ bring-up
static bool trinity_tx() { return Inventory::IsTransactionActive(); }
static bool seh_install(bool (*fn)()) { __try { return fn(); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }

void engine_init() {
    build_fields();
    build_calls();
    core::GetGameVersion();
    log("[engine] game version: %s", core::GetGameVersionDisplay());
    struct M { const char* n; bool (*install)(); } mods[] = {
        { "Player", &Player::Install }, { "Teleport", &Teleport::Install }, { "Inventory", &Inventory::Install },
        { "World", &World::Install }, { "Dye", &Dye::Install }, { "Equipment", &Equipment::Install }, { "Friendly", &Friendly::Install },
    };
    for (auto& m : mods) {
        bool r = seh_install(m.install);
        log("[engine] %s %s", m.n, r ? "installed" : "NOT installed (its features stay off)");
    }
    guard_set_external_tx(&trinity_tx);
    knowledge_init();
    forge_init();
    custom_init();
    flight_pose_init();   // flight body lean (flight_pose.cpp)
    transmog_init();   // own transmog: re-applies saved looks, barber tab if enabled (src/transmog.cpp)
    snap_aim_init();
    pets_init();       // Add pet: grant watch tick (src/pets.cpp)
    ground_init();     // terrain file list on a worker thread (marker teleport ground height, src/ground.cpp)
    // hot reload: put back the engine values the previous copy had (after the panel has re-applied its own state)
    std::thread([] {
        const std::string p = g_cfg.root + "\\reload_engine_state.json";
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (!GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &fa)) return;
        FILETIME now; GetSystemTimeAsFileTime(&now);
        const ULONGLONG age = ((ULARGE_INTEGER{ now.dwLowDateTime, now.dwHighDateTime }.QuadPart) - (ULARGE_INTEGER{ fa.ftLastWriteTime.dwLowDateTime, fa.ftLastWriteTime.dwHighDateTime }.QuadPart)) / 10000000ull;
        if (age > 180) { DeleteFileA(p.c_str()); return; }   // stale: from an older session
        Sleep(6000);
        json j; { std::ifstream f(p); try { f >> j; } catch (...) { return; } }
        int n = 0;
        for (auto& [k, v] : j.items()) {
            if (!v.is_number()) continue;
            double cur = 0; if (!engine_state_get(k, cur)) continue;
            if (cur != v.get<double>() && engine_state_set(k, v.get<double>())) { ++n; log("[reload] carried over %s = %g (was %g)", k.c_str(), v.get<double>(), cur); }
        }
        DeleteFileA(p.c_str());
        log("[reload] %d engine value(s) carried over from the previous copy", n);
    }).detach();
}

// ------------------------------------------------------------------ hot reload
void engine_all_off() {
    for (auto& kv : g_fields) {
        if (kv.second.t == FT::B || kv.second.t == FT::AB) engine_state_set(kv.first, 0.0);
    }
    knowledge_all_off();
    features_all_off();
    forge_all_off();
    custom_all_off();
    transmog_all_off();
    flight_pose_off();
    counter_all_off();
    mounts_all_off();
    dispatch_all_off();
    stealth_all_off();
    tpland_all_off();
    nexus_all_off();
    pets_all_off();
    mount_town_all_off();
    log("[reload] engine toggles off");
}
void engine_retire() {
    // runs on the reload thread itself (the old copy's main-thread queue isn't serviced in a reloaded copy)
    knowledge_all_off();
    features_all_off();
    forge_all_off();
    custom_all_off();
    transmog_all_off();
    flight_pose_off();
    counter_all_off();   // unblockable byte patch back to the original bytes
    dispatch_all_off();  // short missions: original _operationDay values back
    stealth_all_off();   // super invisibility: detection ranges back (features_all_off normally did it already)
    mounts_all_off();    // pet slot limit back (features_all_off covers mount_no_cooldown / mount_limits)
    nexus_all_off();     // Nexus travel queue / landing watch off
    tpland_all_off();    // teleport landing guard off (the old copy's move-update hook is retired anyway)
    pets_all_off();      // Add pet: carrier drop-set key back to the original
    mount_town_all_off(); // ride in town: RegionInfo bytes + call-check patches back, diag hook disabled
    // Nothing to tear down by hand: the engine layer's MinHook hooks are retired (restored / pass-through) by
    // MH_RetireAll. Teleport-to-marker's inline hooks and the DualSense reader stay with this copy (harmless);
    // removing them while the game runs crashed (2026-10-20). The marker hook comes back on the next restart.
    log("[reload] engine layer retired (marker teleport returns after the next game restart)");
}


} // namespace wb

