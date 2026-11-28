// Crimson Bridge - native features (things that need code: hooks on game functions).
// Each feature registers {name, label, needs:[sigs], on_enable, on_disable, tick}. A feature whose
// signatures did not resolve on this build stays unavailable (shown greyed in the panel, never armed).
// Every memory change a feature makes goes through gated_write("feature:<name>") so the 298648703
// guard can queue it during transactions and auto-disable the feature if the error ever fires.
#include "common.h"
#include <map>
#include "MinHook.h"
#include <array>
#include "trinity/game/inventory.h"
#include "trinity/game/player.h"
#include "trinity/game/stat_view.h"
#include "trinity/game/teleport.h"
#include <Xinput.h>
#include <thread>
#include <fstream>
#include <algorithm>

namespace wb {
void keep_items_set(bool on);
void snap_aim_set(bool on);
void snap_aim_objects(bool on);
bool mount_cd_enable(std::string& err); void mount_cd_disable(); bool mount_lim_enable(std::string& err); void mount_lim_disable();   // mounts.cpp
bool mount_bond_enable(std::string& err); void mount_bond_disable();   // mounts.cpp (fast leveling + full trust)
bool mount_town_enable(std::string& err); void mount_town_disable();   // mount_town.cpp (EXPERIMENTAL ride dragon / mounts in town)
bool dispatch_short_enable(std::string& err); void dispatch_short_disable();   // dispatch.cpp
bool stealth_enable(std::string& err); void stealth_disable();   // stealth.cpp (super invisibility)


struct Feature {
    std::string name, label, desc;
    std::vector<std::string> needs;
    std::function<bool(std::string&)> enable;   // install / arm; false + err on failure
    std::function<void()> disable;
    std::function<void()> tick;                 // main thread, ~every 15 ms while on
    bool on = false, available = false;
    std::string why_unavailable;
};

static std::mutex g_f_mtx;
static std::map<std::string, Feature> g_features;

static void reg(Feature f) { std::lock_guard<std::mutex> lk(g_f_mtx); g_features[f.name] = std::move(f); }

bool feature_on(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_f_mtx);
    auto it = g_features.find(name);
    return it != g_features.end() && it->second.on;
}

json feature_set(const std::string& name, const json& value) {
    std::lock_guard<std::mutex> lk(g_f_mtx);
    auto it = g_features.find(name);
    if (it == g_features.end()) return fail("NOT_FOUND", "No feature '" + name + "' (FEATURE.LIST)");
    Feature& f = it->second;
    bool want = value.is_boolean() ? value.get<bool>() : value.is_number() ? value.get<double>() != 0 : !f.on;
    if (want == f.on) return ok({ {"name", name}, {"on", f.on} });
    if (want && !f.available) return fail("UNAVAILABLE", f.label + " is unavailable on this game build: " + f.why_unavailable);
    if (want) {
        std::string err;
        if (f.enable && !f.enable(err)) return fail("ENABLE_FAILED", f.label + ": " + err);
        f.on = true;
    } else {
        if (f.disable) f.disable();
        f.on = false;
    }
    log("[feature] %s %s", name.c_str(), f.on ? "ON" : "off");
    return ok({ {"name", name}, {"on", f.on} });
}

json feature_list() {
    json arr = json::array();
    std::lock_guard<std::mutex> lk(g_f_mtx);
    for (auto& kv : g_features) {
        auto& f = kv.second;
        json j = { {"name", f.name}, {"label", f.label}, {"on", f.on}, {"available", f.available}, {"needs", f.needs}, {"desc", f.desc} };
        if (!f.available) j["why"] = f.why_unavailable;
        arr.push_back(j);
    }
    return ok(arr);
}

// 1.0.6: a queued Add item normally runs from the player's move update (teleport.cpp). Some players never see it run
// (Nexus, 1.0.4/1.0.5). The game's update and its window messages run on one thread here (checked: the move hook's
// thread == the main-tick thread), so a single add that has waited 6 s is also run from the main tick - only when no
// game commit is in flight, and never when the move hook is known to run on another thread.
void queued_add_main_tick() {
    using namespace trinity::game;
    {   // 1.0.6: start the item catalog early (it builds on a worker thread) so the Items page is ready when opened
        static ULONGLONG s_catTry = 0; const ULONGLONG now = GetTickCount64();
        if (now - s_catTry > 2000) { s_catTry = now; Inventory::CatalogReady(); }
    }
    const DWORD moveTid = Teleport::MoveHookThread(), mainTid = GetCurrentThreadId();
    static bool s_told = false;
    if (!s_told && moveTid) { s_told = true; log("[items] move update thread %lu, main tick thread %lu (%s)", moveTid, mainTid, moveTid == mainTid ? "same" : "different"); }
    if (moveTid && moveTid != mainTid) return;
    if (tx_in_flight()) return;
    static char via[96];
    const ULONGLONG last = Teleport::MoveHookLastMs();
    snprintf(via, sizeof via, "main tick; move update last ran %s", !last ? "never" : (GetTickCount64() - last < 1000 ? "<1 s ago" : "over 1 s ago"));
    Inventory::TickQueuedAddsOnly(6000, via);
}

void feature_tick() {
    std::vector<std::function<void()>> ticks;
    { std::lock_guard<std::mutex> lk(g_f_mtx); for (auto& kv : g_features) if (kv.second.on && kv.second.tick) ticks.push_back(kv.second.tick); }
    for (auto& t : ticks) t();
}

static void check_availability() {
    std::lock_guard<std::mutex> lk(g_f_mtx);
    for (auto& kv : g_features) {
        auto& f = kv.second; f.available = true; f.why_unavailable.clear();
        for (auto& s : f.needs) if (!sig_addr(s)) { f.available = false; f.why_unavailable += (f.why_unavailable.empty() ? "" : ", ") + s + " not found"; }
    }
}

// ------------------------------------------------------------------ registrations
// Features are added here once their signatures are verified live on the current build
// (see analysis\verify_log.md). Nothing is registered blind.
// ---- No item cooldowns (TU 2.04): ItemInfo +0x1D8 -> cooldown block {i64 ms, i64 ms, i64 ms}; Great Thief's
// Gloves carry 1800000 (30 min) in all three (same values the "True Thief Gloves" JSON mod patches in iteminfo).
// Only blocks whose three values are equal and between 1 s and 7 days are touched; originals are restored on off.
#define kItemDef_CooldownBlock (0x1D8 + itemdef_shift())   // _cooltime: TU 2.04 0x1D8 (verified live 2026-10-31, type 5942); 0x1E0 on exe 3527
static std::map<uintptr_t, std::array<int64_t, 3>> g_cd_orig;
static bool cd_enable(std::string& err) {
    if (!itemdef_verified()) { err = "ItemInfo layout not verified on this game version (auto-heal) - nothing changed"; return false; }
    const uintptr_t g = trinity::game::Inventory::FindTableGlobal("iteminfo");
    uintptr_t tbl = 0, defs = 0; uint32_t cnt = 0;
    if (!g || !read_as(g, tbl) || !tbl || !read_as(tbl + 8, cnt) || !cnt || cnt > 65535 || !read_as(tbl + 0x58, defs) || !defs) { err = "item table not found"; return false; }
    g_cd_orig.clear();
    for (uint32_t t = 0; t < cnt; ++t) {
        uintptr_t d = 0, p = 0; std::array<int64_t, 3> v{};
        if (!read_as(defs + 8ull * t, d) || d < 0x10000000 || !read_as(d + kItemDef_CooldownBlock, p) || p < 0x10000000) continue;
        if (g_cd_orig.count(p) || !safe_read(p, v.data(), sizeof v)) continue;
        if (v[0] != v[1] || v[1] != v[2] || v[0] <= 1000 || v[0] > 7ll * 24 * 3600 * 1000) continue;   // food/material 1 s eat timers left alone
        g_cd_orig[p] = v;
    }
    if (g_cd_orig.empty()) { err = "no item cooldowns found (layout changed?)"; return false; }
    int n = 0; const int64_t one[3] = { 1000, 1000, 1000 };   // 1 s floor: near-zero timers can loop (mod-author report)
    for (auto& kv : g_cd_orig) if (gated_write(kv.first, one, sizeof one, "feature:no_item_cooldown")) ++n;
    log("[feature] no_item_cooldown: %d cooldown block(s) set to 1 s", n);
    toast("No item cooldowns: " + std::to_string(n) + " gear abilities ready again after 1 s");
    return true;
}
static void cd_disable() {
    int n = 0;
    for (auto& kv : g_cd_orig) if (gated_write(kv.first, kv.second.data(), sizeof(int64_t) * 3, "feature:no_item_cooldown")) ++n;
    log("[feature] no_item_cooldown: %d cooldown block(s) restored", n);
    g_cd_orig.clear();
}

// ---- Health regen: each party character's HP (stat type 0) climbs toward its maximum (entry +0x18) at a set % of
// max per second. Writes the same current-HP field (+0x08) god mode pins. Never revives (HP 0 left alone).
// 1.0.4: all tracked party slots, not only slot 0 - on game 2.06 slot 0 stays Kliff after a character switch, so
// Damiane / Oongka never regenerated (Nexus report).
static std::atomic<int> g_regen_pct{ 2 };          // % of max HP per second (1..50)
static ULONGLONG g_regen_last = 0;
static double g_regen_carry[3] = {};
static void regen_one(int slot, uintptr_t owner, double dt) {
    using namespace trinity::game;
    if (owner < 0x10000000) { g_regen_carry[slot] = 0; return; }
    const StatView v = ReadStatView(owner);
    for (uint32_t i = 0; i < v.count && i < 64; ++i) {
        const uintptr_t e = v.array + i * kSizeof_StatEntry;
        int32_t t = -1; if (!read_as(e + kOff_StatEntry_Type, t) || t != 0) continue;
        int64_t cur = 0, mx = 0;
        if (!read_as(e + kOff_StatEntry_Current, cur) || !read_as(e + kOff_StatEntry_Base, mx)) return;
        if (cur <= 0 || mx <= 0 || cur >= mx) { g_regen_carry[slot] = 0; return; }
        g_regen_carry[slot] += mx * (g_regen_pct.load() / 100.0) * dt;
        const int64_t add = (int64_t)g_regen_carry[slot]; if (add <= 0) return;
        g_regen_carry[slot] -= add;
        const int64_t nv = (std::min)(mx, cur + add);
        gated_write(e + kOff_StatEntry_Current, &nv, sizeof nv, "feature:hp_regen");
        return;
    }
}
static void regen_tick() {
    const ULONGLONG now = GetTickCount64();
    if (now - g_regen_last < 200) return;
    const double dt = g_regen_last ? (std::min)(1.0, (now - g_regen_last) / 1000.0) : 0.2;
    g_regen_last = now;
    using namespace trinity::game;
    uintptr_t seen[3] = {};
    for (int s = 0; s < 3; ++s) {
        const uintptr_t owner = s == 0 ? Player::GetControlledOwner() : Player::GetOwner(s);
        bool dup = false; for (int k = 0; k < s; ++k) dup |= (owner && seen[k] == owner);
        seen[s] = owner;
        if (!dup) regen_one(s, owner, dt);
    }
}
static std::string regen_file() { return g_cfg.root + "\\hp_regen.json"; }
static void regen_load() { std::ifstream f(regen_file()); if (!f) return; try { json j = json::parse(f); g_regen_pct = std::clamp(j.value("pct", 2), 1, 50); } catch (...) {} }
static bool regen_enable(std::string&) { regen_load(); g_regen_last = 0; for (auto& c : g_regen_carry) c = 0; return true; }
json feature_regen_rate(const json& a) {
    if (a.contains("pct")) { g_regen_pct = std::clamp((int)a["pct"].get<double>(), 1, 50); std::ofstream f(regen_file(), std::ios::trunc); f << json{ {"pct", g_regen_pct.load()} }.dump(); }
    else regen_load();
    return ok({ {"pct", g_regen_pct.load()} });
}

// ---- No guard tackle: every faction's TribeInfo._wantedCrimeType (row +0x12, values 4/5/7 on 2.04.03) is set to 0
// ("not a crime"), so guards don't chase / tackle you. Originals restored on off. Break free: F8 or LB + D-pad Up
// lifts you 1.5 m out of a grab (also a panel button / ENGINE.CALL player.break_free).
#define kTribe_WantedCrimeType (heal_fo("TribeInfo", 0x12))   // 0x12 up to 3576, 0x0E on 3840 (field by name, heal.cpp)   // TU 2.04.03 deserializer (TribeInfo field order)
static std::map<uintptr_t, uint8_t> g_tribe_orig;
static bool notackle_enable(std::string& err) {
    const uintptr_t g = trinity::game::Inventory::FindTableGlobal("tribeinfo");
    uintptr_t tbl = 0, defs = 0; uint32_t cnt = 0;
    if (!g || !read_as(g, tbl) || !tbl || !read_as(tbl + 8, cnt) || !cnt || cnt > 4096 || !read_as(tbl + 0x58, defs) || !defs) { err = "faction table not found"; return false; }
    g_tribe_orig.clear();
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t r = 0; uint8_t v = 0;
        if (!read_as(defs + 8ull * i, r) || r < 0x10000000 || !read_as(r + kTribe_WantedCrimeType, v)) continue;
        if (v == 0 || v > 15) continue;          // only plausible crime-type values
        g_tribe_orig[r + kTribe_WantedCrimeType] = v;
    }
    if (g_tribe_orig.empty()) {   // already zero (a reload while it was on): keep it applied; originals return on the next game start
        log("[feature] no_guard_tackle: faction crime types already cleared - left as is");
        return true;
    }
    const uint8_t zero = 0; int n = 0;
    for (auto& kv : g_tribe_orig) if (gated_write(kv.first, &zero, 1, "feature:no_guard_tackle")) ++n;
    log("[feature] no_guard_tackle: %d faction crime types cleared", n);
    toast("No guard tackle: " + std::to_string(n) + " factions ignore crimes. Break free: F8 or LB + D-pad Up");
    return true;
}
static void notackle_disable() {
    int n = 0;
    for (auto& kv : g_tribe_orig) if (gated_write(kv.first, &kv.second, 1, "feature:no_guard_tackle")) ++n;
    log("[feature] no_guard_tackle: %d faction crime types restored", n);
    g_tribe_orig.clear();
}
json player_break_free() {
    json p = engine_call("teleport.position", json::object());
    if (!p.value("ok", false)) return fail("NOT_READY", "no player position");
    const json d = p["data"];
    json r = engine_call("teleport.to", { {"x", d["x"]}, {"y", d["y"].get<double>() + 1.5}, {"z", d["z"]} });
    return r.value("ok", false) ? ok({}, "broke free") : r;
}
static bool g_bf_down = false;
static void notackle_tick() {
    bool key = (GetAsyncKeyState(VK_F8) & 0x8000) != 0 && [] { DWORD pid = 0; HWND w = GetForegroundWindow(); if (w) GetWindowThreadProcessId(w, &pid); return pid == GetCurrentProcessId(); }();
    XINPUT_STATE xs{};
    for (DWORD u = 0; u < 4 && !key; ++u)
        if (XInputGetState(u, &xs) == ERROR_SUCCESS && (xs.Gamepad.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) && (xs.Gamepad.wButtons & XINPUT_GAMEPAD_DPAD_UP)) key = true;
    if (key && !g_bf_down && !overlay_visible()) { std::thread([] { json r = player_break_free(); toast(r.value("ok", false) ? "Broke free" : "Break free: " + r.value("message", std::string())); }).detach(); }
    g_bf_down = key;
}
// ---- Ghost mode: every DetectInfo row (44 on 2.04.03: Npc, Monster_Air, ..._Boss) gets its detection distances set
// to 0 - +0x14 _targetLostDistance and the sense ranges in _detectSenseData (+0x18 sight, +0x24, +0x2C, +0x34; angles at
// +0x1C/+0x20 left alone). Enemies don't notice you until you hit them. Originals restored on off.
#define kDetect_Dist { heal_fo("DetectInfo", 0x14), heal_fo("DetectInfo", 0x18), heal_fo("DetectInfo", 0x24), heal_fo("DetectInfo", 0x28), heal_fo("DetectInfo", 0x2C), heal_fo("DetectInfo", 0x34) }   // _targetLostDistance (0x14 -> 0x10 on 3840) + _detectSenseData (same)   // +0x28 = close all-around sense (2 m NPC .. 20 m boss)
static std::map<uintptr_t, float> g_detect_orig;
static bool ghost_enable(std::string& err) {
    const uintptr_t g = trinity::game::Inventory::FindTableGlobal("detectinfo");
    uintptr_t tbl = 0, defs = 0; uint32_t cnt = 0;
    if (!g || !read_as(g, tbl) || !tbl || !read_as(tbl + 8, cnt) || !cnt || cnt > 1024 || !read_as(tbl + 0x58, defs) || !defs) { err = "detection table not found"; return false; }
    g_detect_orig.clear();
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t r = 0; if (!read_as(defs + 8ull * i, r) || r < 0x10000000) continue;
        for (uintptr_t o : kDetect_Dist) { float f = 0; if (read_as(r + o, f) && f > 0.5f && f < 2000.f) g_detect_orig[r + o] = f; }
    }
    if (g_detect_orig.empty()) { log("[feature] ghost_mode: detection ranges already zero - left as is"); return true; }
    const float zero = 0.f; int n = 0;
    for (auto& kv : g_detect_orig) if (gated_write(kv.first, &zero, sizeof zero, "feature:ghost_mode")) ++n;
    log("[feature] ghost_mode: %d detection ranges in %u rows set to 0", n, cnt);
    toast("Ghost mode: enemies won't notice you until you attack");
    return true;
}
static void ghost_disable() {
    int n = 0;
    for (auto& kv : g_detect_orig) if (gated_write(kv.first, &kv.second, sizeof kv.second, "feature:ghost_mode")) ++n;
    log("[feature] ghost_mode: %d detection ranges restored", n);
    g_detect_orig.clear();
}
static void register_all() {
    reg({ "no_item_cooldown", "No item cooldowns", "Gear with a use timer (Great Thief's Gloves 30 min, Shadow Gloves 10 min, Seal of Greed 2 h, ...) is ready again after 1 second. Off restores the original timers.",
          {}, cd_enable, cd_disable, nullptr });
    reg({ "hp_regen", "Health regen", "Your health refills by itself at the set % of max health per second. Never revives you.", {}, regen_enable, nullptr, regen_tick });
    // ghost_mode and super_invisibility write the same DetectInfo fields, so only one is on at a time. These enable
    // lambdas run inside feature_set (g_f_mtx held) - they touch g_features directly, never feature_on/feature_set.
    reg({ "ghost_mode", "Ghost mode", "Enemies and guards don't see or hear you, so they won't start a fight. Hitting them still starts one.", {},
          [](std::string& err) { auto s = g_features.find("super_invisibility"); if (s != g_features.end() && s->second.on) { err = "Super invisibility is on and already covers this"; return false; } return ghost_enable(err); },
          ghost_disable, nullptr });
    reg({ "super_invisibility", "Super invisibility", "Nobody notices you: enemies, guards, townsfolk and wild animals (approach wild horses without spooking them). Uses the game's own sneaking ranges, shrunk to nothing. Hitting someone still starts a fight. Off puts every sense back.", {},
          [](std::string& err) {
              auto gm = g_features.find("ghost_mode");
              if (gm != g_features.end() && gm->second.on) { ghost_disable(); gm->second.on = false; log("[feature] ghost_mode off (super invisibility replaces it)"); }
              return stealth_enable(err); },
          stealth_disable, nullptr });
    reg({ "snap_aim", "Bow snap to target", "While you aim the bow, your aim is pulled onto the nearest enemy or animal near the crosshair. Set cone and strength below.", {},
          [](std::string&) { snap_aim_set(true); return true; }, [] { snap_aim_set(false); }, nullptr });
    reg({ "snap_aim_objects", "Also snap to objects (archery boards)", "Lets snap aim pick objects too - use it in the archery minigame. Off for normal play (it would grab barrels and crates).", {},
          [](std::string&) { snap_aim_objects(true); return true; }, [] { snap_aim_objects(false); }, nullptr });
    reg({ "keep_items", "Items don't decrease", "Stackable items you donate, deliver, craft with or use come straight back. Gear and quest items are left alone.", {},
          [](std::string&) { keep_items_set(true); return true; }, [] { keep_items_set(false); }, nullptr });
    reg({ "mount_no_cooldown", "No mount summon cooldown", "Special mounts, the dragon, war machines and balloons can be called again right away (horses never had one). Only the game's mount data in memory changes; off puts the timers back.", {}, mount_cd_enable, mount_cd_disable, nullptr });
    reg({ "mount_limits", "Bigger stable / pet limits", "Raises how many horses, special mounts, ships, wagons and pets you can keep (and, if set, how many can be out at once). Unlimited categories stay unlimited. Off restores the game's limits.", {}, mount_lim_enable, mount_lim_disable, nullptr });
    reg({ "mount_town", "Ride dragon / mounts in town (EXPERIMENTAL)", "Horses and mounts can gallop in towns (the game makes them walk in 15 town cores), and the call-mount / Call Dragon check no longer refuses with 'can't call right now' (ride limit). Indoor, roof, altitude, obstacle and cutscene checks stay. NPCs may react, quest / cutscene areas may misbehave, a big mount can get stuck on buildings. Off puts everything back.", {}, mount_town_enable, mount_town_disable, nullptr });
    reg({ "mount_bond", "Mounts: fast leveling + full trust", "Your horses and mounts reach the next Level of Growth faster: the growth needed per level is divided by the multiplier below (10 = ten times faster). Level-ups then unlock their skills and stat levels the normal way. Only the game's level data in memory changes; off puts it back. (Horses have no separate trust in this version.)", {}, mount_bond_enable, mount_bond_disable, nullptr });
    reg({ "short_missions", "Short dispatch missions", "Camp dispatch missions you START while this is on take 1 in-game day. Missions already running keep their time. Only the game's mission data in memory changes; off puts the original durations back. On game 1.0.0.3479 every mission already takes 1 day, so this changes nothing there.", {}, dispatch_short_enable, dispatch_short_disable, nullptr });
    reg({ "no_guard_tackle", "No guard tackle", "Guards and factions treat nothing you do as a crime, so they don't chase or tackle you. Break free from a grab: F8 or LB + D-pad Up.", {}, notackle_enable, notackle_disable, notackle_tick });
}

// Hot reload: switch every feature off in THIS copy so it restores what it changed (the new copy re-enables from panel state).
static void reload_trace(const std::string& s) { std::ofstream f(g_cfg.root + "\\reload_trace.log", std::ios::app); SYSTEMTIME t; GetLocalTime(&t); char b[32]; sprintf_s(b, "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond); f << b << s << "\n"; }
void features_all_off() {
    keep_items_set(false);
    snap_aim_set(false);
    reload_trace("features_all_off start");
    std::vector<std::pair<std::string, std::function<void()>>> offs;
    { std::lock_guard<std::mutex> lk(g_f_mtx); for (auto& kv : g_features) if (kv.second.on) { offs.push_back({ kv.first, kv.second.disable }); kv.second.on = false; } }
    for (auto& o : offs) { if (o.second) o.second(); log("[reload] feature %s restored", o.first.c_str()); reload_trace("restored " + o.first); }
    reload_trace("features_all_off done (" + std::to_string(offs.size()) + " on)");
}

void features_init() {
    register_all();
    check_availability();
    sigs_on_change([]() { check_availability(); });
    int n = 0, avail = 0;
    { std::lock_guard<std::mutex> lk(g_f_mtx); for (auto& kv : g_features) { ++n; if (kv.second.available) ++avail; } }
    log("[feature] %d registered, %d available on this build", n, avail);
}

// Wolcen panel compatibility

} // namespace wb

