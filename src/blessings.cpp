// Crimson Bridge - Blessings: the game's own utility perks (equip buffs) added to an item RipXic is WEARING,
// through the Forge perk writer (forge.cpp list 4 = EnchantData +0x58 _equipBuffs, every refine level).
// Hand-written client module (hot-reloadable). Research: analysis\ideas\REPORT.md idea 1.
//
// - Each blessing is stored as a Forge recipe entry [4, perk, level] on the carrier item's key (bin\forge.json), so
//   Forge re-applies it at start and forge.restore {key} / {all} removes it like any other Forge edit.
//   bin\blessings.json only remembers which item carried which perk (so "off" also finds unworn carriers).
// - Perk ids were checked against the live forge.perks list (exe 3479); the level is that perk's highest level in
//   the game's own item data (forge.perks max_level), never a made-up value.
// - Dev / QA item rows 6191-6258 are refused (forge.set on 6198 crashed the game twice).
// - The perk applies once the item is re-equipped (take it off and on), same as every Forge edit.
// AI doorway: ENGINE.CALL blessings.status | blessings.set {id | "all", on, key | slot}
#include "common.h"
#include "imgui.h"
#include "ui_kit.h"
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <fstream>
#include <algorithm>

namespace wb {
json forge_call(const std::string& fn, const json& a);
json forge_recipe(const std::string& key);
bool forge_on();
bool forge_edits_unsafe();   // forge.cpp safe-fail flag (2026-11-02)
bool custom_is_dev_base(int t);

struct Blessing { const char* id; const char* label; const char* desc; std::vector<uint16_t> perks; };
static const std::vector<Blessing> kBless = {
    { "arrows",   "Infinite arrows",           "Arrows are not used up when you shoot (Socket BlockAmmoConsume).", { 177 } },
    { "autoreel", "Fishing auto-reel",         "The line reels itself in when a fish bites (Fishing Autoreel - the game puts it on a fishing rod, untested on armor).", { 243 } },
    { "fastfish", "Faster fishing",            "Fish bite sooner and the catch is quicker (FishingSpeed + ReduceFishingTime).", { 14, 121 } },
    { "gather",   "Gathering yield",           "More from ore, plants, animals, logs, felling and mining (CollectDrop / Drop perks).", { 183, 184, 185, 186, 187, 188, 189 } },
    { "craft",    "Fewer crafting materials",  "Crafting uses fewer materials (ReduceCraftMaterial).", { 172 } },
    { "drops",    "More money and gear drops", "Enemies drop more silver and gear (AddMoneyDropRate + EquipDropRate).", { 178, 191 } },
    { "exp",      "Skill and contribution exp","More skill-point exp and faction contribution exp.", { 168, 167 } },
    { "bond",     "Trust, pet bond, horse exp","Trust with people, pet bond and horse exp grow faster.", { 180, 182, 181 } },
    { "breath",   "Underwater breath",         "Much longer breath under water (Ocean BreathMax).", { 335 } },
};
static const char* kSlotPref[] = { "Cloak", "Chest", "Helmet", "Gloves", "Boots", "Earring 1", "Ring 1", "Bracelet" };

static std::recursive_mutex g_bm;
static json g_carriers = json::object();     // perk (string) -> item key that carries it (blessings.json)
static bool g_loaded = false;
static std::string path() { return g_cfg.root + "\\blessings.json"; }
static void load() {
    if (g_loaded) return; g_loaded = true;
    std::ifstream f(path()); if (!f) return; json j; try { f >> j; } catch (...) { return; }
    if (j.contains("carriers") && j["carriers"].is_object()) g_carriers = j["carriers"];
}
static void save() { std::ofstream(path()) << json({ {"carriers", g_carriers}, {"note", "which item carries each blessing perk; the perks themselves are Forge recipes in forge.json"} }).dump(1); }

static std::map<uint16_t, int> perk_levels() {           // live forge.perks: key -> max level in game data
    static std::map<uint16_t, int> cache;
    if (cache.empty()) {
        json r = forge_call("forge.perks", json::object());
        if (r.value("ok", false)) for (auto& p : r["data"]) cache[(uint16_t)p.value("key", 0)] = std::clamp(p.value("max_level", 1), 1, 100);
    }
    return cache;
}
static json equipped() {
    json r = forge_call("forge.equipped", json::object());
    return r.value("ok", false) && r["data"].is_array() ? r["data"] : json::array();
}
static bool usable(const json& e) { return e.value("levels", 0) > 0 && !custom_is_dev_base(e.value("type", 0)) && !e.value("key", std::string()).empty(); }
static int recipe_level(const std::string& key, uint16_t perk) {
    json r = forge_recipe(key); if (r.is_null()) return 0;
    for (auto& b : r["bonus"]) if (b[0].get<int>() == 4 && b[1].get<int>() == perk) return (int)b[2].get<int64_t>();
    return 0;
}
static const Blessing* find_b(const std::string& id) { for (auto& b : kBless) if (id == b.id) return &b; return nullptr; }

// pick the item to carry the perks: explicit key/slot, else the last carrier if still worn, else cloak > chest > ...
static json pick_carrier(const json& eq, const json& a, std::string& err) {
    const std::string key = a.value("key", std::string()), slot = a.value("slot", std::string());
    if (!key.empty() || !slot.empty()) {
        for (auto& e : eq) if ((!key.empty() && e.value("key", std::string()) == key) || (!slot.empty() && _stricmp(e.value("slot", std::string()).c_str(), slot.c_str()) == 0)) {
            if (custom_is_dev_base(e.value("type", 0))) { err = "that is a dev/QA item row (6191-6258) - blessings refuse these"; return nullptr; }
            if (!usable(e)) { err = "that item has no stat levels, so it can't carry perks"; return nullptr; }
            return e;
        }
        err = "that item is not equipped"; return nullptr;
    }
    std::set<std::string> prev; for (auto& kv : g_carriers.items()) prev.insert(kv.value().get<std::string>());
    for (auto& e : eq) if (usable(e) && prev.count(e.value("key", std::string()))) return e;
    for (const char* s : kSlotPref) for (auto& e : eq) if (usable(e) && e.value("slot", std::string()) == s) return e;
    for (auto& e : eq) if (usable(e)) return e;
    err = "no equipped item can carry perks (wear a cloak or armor piece)"; return nullptr;
}

static json status_locked(const json& eq) {
    load();
    std::map<std::string, std::string> worn;   // key -> "slot: name"
    for (auto& e : eq) worn[e.value("key", std::string())] = e.value("slot", std::string()) + ": " + e.value("name", std::string());
    std::string err; json car = pick_carrier(eq, json::object(), err);
    auto lv = perk_levels();
    json arr = json::array();
    for (auto& b : kBless) {
        int have = 0; json on_items = json::array(), unworn = json::array(), perks = json::array();
        for (uint16_t p : b.perks) {
            bool worn_has = false;
            for (auto& kv : worn) if (recipe_level(kv.first, p) > 0) { worn_has = true; if (std::find(on_items.begin(), on_items.end(), kv.second) == on_items.end()) on_items.push_back(kv.second); }
            const std::string ck = g_carriers.value(std::to_string(p), std::string());
            if (!ck.empty() && !worn.count(ck) && recipe_level(ck, p) > 0 && std::find(unworn.begin(), unworn.end(), ck) == unworn.end()) unworn.push_back(ck);
            if (worn_has) ++have;
            perks.push_back({ {"perk", p}, {"level", lv.count(p) ? lv[p] : 0}, {"in_game_data", lv.count(p) != 0}, {"worn", worn_has} });
        }
        arr.push_back({ {"id", b.id}, {"label", b.label}, {"desc", b.desc}, {"on", have == (int)b.perks.size()}, {"partial", have > 0 && have < (int)b.perks.size()},
                        {"worn_on", on_items}, {"saved_on_unworn_items", unworn}, {"perks", perks} });
    }
    json carriers = json::array();
    for (auto& e : eq) if (usable(e)) carriers.push_back({ {"slot", e.value("slot", std::string())}, {"name", e.value("name", std::string())}, {"key", e.value("key", std::string())}, {"type", e.value("type", 0)} });
    return { {"forge_on", forge_on()}, {"carrier", car.is_null() ? json() : json({ {"slot", car.value("slot", std::string())}, {"name", car.value("name", std::string())}, {"key", car.value("key", std::string())} })},
             {"carrier_error", err}, {"carriers", carriers}, {"blessings", arr},
             {"note", "stored as Forge recipes (forge.json); forge.restore {key} removes them. Re-equip the item to apply."} };
}

static json set_locked(const json& a) {
    load();
    const std::string id = a.value("id", std::string());
    bool on = a.value("on", true); if (a.contains("on") && a["on"].is_number()) on = a["on"].get<double>() != 0;
    std::vector<const Blessing*> list;
    if (id == "all") { if (on) return fail("BAD_ARG", "id 'all' only turns blessings off"); for (auto& b : kBless) list.push_back(&b); }
    else if (auto* b = find_b(id)) list.push_back(b);
    else return fail("BAD_ARG", "unknown blessing '" + id + "' (arrows, autoreel, fastfish, gather, craft, drops, exp, bond, breath, all)");
    log("blessings.set: start id '%s' on %d (thread %lu%s)", id.c_str(), (int)on, GetCurrentThreadId(), GetCurrentThreadId() == main_thread_id() ? " = game main" : "");
    if (on && !forge_edits_unsafe()) {   // 2026-11-02: ticking Infinite arrows (perk 177 on the cloak) closed the game
        log("blessings.set: REFUSED - Forge perks disabled (safe-fail)");
        return fail("DISABLED", "Forge perks disabled until the crash is fixed");
    }
    if (tx_active()) return fail("BUSY", "the game is saving - try again in a second");
    log("blessings.set: equipped");
    const json eq = equipped();
    log("blessings.set: equipped done (%d items)", (int)eq.size());
    if (on) {
        std::string err; json car = pick_carrier(eq, a, err);
        if (car.is_null()) return fail("NO_CARRIER", err);
        const std::string key = car.value("key", std::string());
        log("blessings.set: carrier '%s' type %d", key.c_str(), car.value("type", 0));
        auto lv = perk_levels();
        log("blessings.set: perk levels (%d)", (int)lv.size());
        json bonus = json::array(); std::vector<std::string> missing;
        for (uint16_t p : list[0]->perks) {
            if (!lv.count(p)) { missing.push_back(std::to_string(p)); continue; }
            bonus.push_back({ 4, p, lv[p] });
        }
        if (bonus.empty()) return fail("NOT_IN_GAME", "none of this blessing's perks exist in this game version's item data");
        guard_note_feature("blessings:set");
        log("blessings.set: forge.set %s", bonus.dump().c_str());
        json r = forge_call("forge.set", { {"key", key}, {"bonus", bonus} });
        log("blessings.set: forge.set returned ok=%d", (int)r.value("ok", false));
        if (!r.value("ok", false)) return fail("FORGE_FAILED", r.value("message", std::string("forge.set failed")));
        for (auto& b : bonus) g_carriers[std::to_string(b[1].get<int>())] = key;
        save();
        log("[blessings] %s ON -> %s (%s)", list[0]->id, key.c_str(), car.value("name", std::string()).c_str());
        json st = status_locked(eq);
        st["applied_to"] = car; if (!missing.empty()) st["skipped_perks"] = missing;
        return ok(st, std::string(list[0]->label) + " added to " + car.value("name", key) + " - re-equip it to apply");
    }
    // off: every worn item + every remembered carrier that holds the perk in its recipe
    std::set<std::string> keys; for (auto& e : eq) keys.insert(e.value("key", std::string()));
    for (auto* b : list) for (uint16_t p : b->perks) { std::string k = g_carriers.value(std::to_string(p), std::string()); if (!k.empty()) keys.insert(k); }
    int removed = 0;
    for (auto& k : keys) {
        if (k.empty()) continue;
        json bonus = json::array();
        for (auto* b : list) for (uint16_t p : b->perks) if (recipe_level(k, p) > 0) bonus.push_back({ 4, p, 0 });
        if (bonus.empty()) continue;
        guard_note_feature("blessings:set");
        json r = forge_call("forge.set", { {"key", k}, {"bonus", bonus} });
        if (r.value("ok", false)) removed += (int)bonus.size();
    }
    for (auto* b : list) for (uint16_t p : b->perks) g_carriers.erase(std::to_string(p));
    save();
    log("[blessings] %s off (%d perk entries removed)", id.c_str(), removed);
    json st = status_locked(eq); st["removed"] = removed;
    return ok(st, "removed - re-equip to drop the perk");
}

json blessings_call(const std::string& fn, const json& a) {
    std::lock_guard<std::recursive_mutex> lk(g_bm);
    if (fn == "blessings.status") return ok(status_locked(equipped()));
    if (fn == "blessings.set") return set_locked(a);
    return fail("NOT_FOUND", "no blessings call '" + fn + "'");
}

// ---------------------------------------------------------------- UI (Items > BLESSINGS)
extern float g_ui_scale;
static float S(float v) { return v * g_ui_scale; }
static std::mutex g_ui_m; static json g_ui_st; static std::atomic<bool> g_ui_busy{false}, g_ui_set{false}; static ULONGLONG g_ui_t = 0;
static std::string g_ui_key;
static void ui_request(const std::string& fn, json args) {
    const bool isSet = fn != "blessings.status";
    if (isSet) { if (g_ui_set.exchange(true)) return; }        // one change at a time (the checkboxes are disabled meanwhile)
    else if (g_ui_busy.load()) return;                          // a status read is already running
    std::thread([fn, args, isSet]() {
        while (g_ui_busy.exchange(true)) Sleep(20);             // never two engine calls from this tab at once
        json r = engine_call(fn, args);           // game thread (same path as ENGINE.CALL)
        if (fn != "blessings.status") toast(r.value("ok", false) ? r.value("message", std::string("done")) : "Blessing: " + r.value("message", std::string("failed")));
        json s = fn == "blessings.status" ? r : engine_call("blessings.status", json::object());
        { std::lock_guard<std::mutex> lk(g_ui_m); if (s.value("ok", false)) g_ui_st = s["data"]; }
        g_ui_busy = false; if (isSet) g_ui_set = false;
    }).detach();
}
void draw_blessings() {
    const ULONGLONG now = GetTickCount64();
    if (now - g_ui_t > 2500) { g_ui_t = now; ui_request("blessings.status", json::object()); }
    json st; { std::lock_guard<std::mutex> lk(g_ui_m); st = g_ui_st; }
    ui::label(tr("Blessings - the game's own utility perks on the gear you wear"));
    ImGui::TextDisabled("%s", tr("Each one is a Forge perk on one worn item (stored in forge.json; Forge > Reset or forge.restore removes it)."));
    ImGui::TextDisabled("%s", tr("Take the item off and put it back on for a change to apply."));
    if (st.is_null()) { ImGui::TextDisabled("%s", tr("Reading your equipped gear...")); return; }
    if (!st.value("forge_on", true)) ui::pill(tr("Forge is OFF - perks are saved but not applied"), ui::kAmber);
    if (!forge_edits_unsafe()) ui::pill(tr("Forge perks disabled until the crash is fixed - adding blessings is off (removing still works)"), ui::kAmber);
    // carrier picker
    const json& cs = st["carriers"];
    if (g_ui_key.empty() && st["carrier"].is_object()) g_ui_key = st["carrier"].value("key", std::string());
    std::string cur = tr("(none)");
    for (auto& c : cs) if (c.value("key", std::string()) == g_ui_key) cur = tr(c.value("slot", std::string())) + ": " + c.value("name", std::string());
    ImGui::SetNextItemWidth(S(360));
    if (ImGui::BeginCombo(trl("Add new blessings to###blesscarrier").c_str(), cur.c_str())) {
        for (auto& c : cs) {
            const std::string k = c.value("key", std::string()), l = tr(c.value("slot", std::string())) + ": " + c.value("name", std::string());
            if (ImGui::Selectable(l.c_str(), k == g_ui_key)) g_ui_key = k;
        }
        ImGui::EndCombo();
    }
    if (!st.value("carrier_error", std::string()).empty()) ImGui::TextColored(ui::rgbv(ui::kAmber), "%s", tr_msg(st.value("carrier_error", std::string())).c_str());
    ImGui::Dummy(ImVec2(0, S(4)));
    const bool busy = g_ui_set.load() || tx_active();
    ImGui::BeginDisabled(busy);
    for (auto& b : st["blessings"]) {
        const std::string id = b.value("id", std::string());
        bool on = b.value("on", false);
        ImGui::PushID(id.c_str());
        const bool lockOn = !on && !forge_edits_unsafe();   // safe-fail: can't tick a new one, can still untick
        ImGui::BeginDisabled(lockOn);
        const bool clicked = ImGui::Checkbox(tr(b.value("label", id)).c_str(), &on);
        ImGui::EndDisabled();
        if (clicked) {
            json args = { {"id", id}, {"on", on} }; if (on && !g_ui_key.empty()) args["key"] = g_ui_key;
            ui_request("blessings.set", args);
        }
        if (ImGui::IsItemHovered()) {
            std::string tip = tr(b.value("desc", std::string())) + "\n" + tr("Perks:");
            for (auto& p : b["perks"]) tip += " " + std::to_string(p.value("perk", 0)) + " (L" + std::to_string(p.value("level", 0)) + ")";
            ImGui::SetTooltip("%s", tip.c_str());
        }
        ImGui::SameLine(S(300));
        if (b.value("partial", false)) ImGui::TextColored(ui::rgbv(ui::kAmber), "%s", tr("partly on"));
        else if (!b["worn_on"].empty()) { std::string w; for (auto& x : b["worn_on"]) w += (w.empty() ? "" : ", ") + x.get<std::string>(); ImGui::TextColored(ui::rgbv(ui::kGreen), tr("on %s"), w.c_str()); }
        else if (!b["saved_on_unworn_items"].empty()) ImGui::TextDisabled("%s", tr("saved on an item you're not wearing"));
        else ImGui::TextDisabled("%s", tr(b.value("desc", std::string())).c_str());
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0, S(6)));
    if (ui::ghost(tr("Remove all blessings"))) ui_request("blessings.set", { {"id", "all"}, {"on", false} });
    ImGui::EndDisabled();
}
}  // namespace wb
