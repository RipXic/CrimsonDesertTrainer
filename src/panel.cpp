// Crimson Bridge - data-driven panel (from Crimson Bridge). Everything shown comes from panel.json,
// which you can edit; PANEL.RELOAD or the Reload button applies it live.
//
// Item types:  toggle | int | float | button | text | input
// Action kinds: mem | patch | console | call | multi | local
//   mem     {"addr":"expr","vtype":"i32|i64|f32|f64|u8","on":1,"off":0,"freeze":false}
//   patch   {"addr":"expr","bytes":"90 90"}                        (toggle: restores original on off)
//   console {"cmd":"..."} | {"on_cmd":"...","off_cmd":"..."} | {"cmd":"cvar {v}"}  ({v} = value)
//   call    {"addr":"expr","args":[...],"ret":"u64"}
//   multi   {"actions":[...]}                                      (runs each in order)
//   local   {}                                                     (value only kept in the panel)
#include "common.h"
#ifndef WB_PUBLIC
#define WB_PUBLIC 1
#endif
// dev build: PANEL.PUBLIC_LOOK draws the panel exactly like the public build (screenshots for the release page)
static bool g_pubLook = false;
#define PUB_LOOK (WB_PUBLIC || g_pubLook)
#define kLastPageName "Settings"   // was Info (public) / Bridge (dev): language, panel key, display, look, about
#include "ui_kit.h"
#include "trinity/gui/icons.h"   // painted skin pieces: DrawItemIcon("skin:...")
#include "trinity/game/player.h" // Player::Ready(): saved options that need the world wait for it
#include <fstream>
#include <map>
#include <algorithm>
#include <thread>
#include <cmath>
#include "imgui.h"
#include "imgui_internal.h"

namespace wb {

extern ImFont* g_font_body;
extern ImFont* g_font_bold;
extern ImFont* g_font_title;
extern float g_ui_scale;
#define S(x) ((x) * g_ui_scale)

struct Item {
    std::string id, label, type, desc;
    std::string hotkey;         // panel.json "hotkey": "F5" -> badge in the painted skin
    json action;
    double minv = 0, maxv = 100, step = 1;
    bool persist = true;
    // live state
    bool on = false;
    bool lock = false;          // freeze for value items
    double val = 0;
    char text[512] = {};
    std::vector<uint8_t> patch_orig;
    std::string last_err;
    bool pending_reapply = false;
    std::vector<std::string> options;   // 'select' items
    std::string live_str;       // cvar items: value cached by the main-thread tick
    bool live_ok = false;
};
struct Section { std::string name; std::vector<Item> items; };
struct Tab { std::string name; std::vector<Section> sections; bool settings = false; };   // settings: drawn on the Settings page, not listed

static std::recursive_mutex g_mtx;
static std::vector<Tab> g_tabs;
// panel.json tabs marked "settings": true sit at the end of g_tabs and are drawn on the Settings page instead of being
// listed. Pages = the listed tabs, then Items, Skills, Camp, Guard, Settings.
static int vis_tabs() { int n = 0; for (auto& t : g_tabs) if (!t.settings) ++n; return n; }
static std::string g_title = "CRIMSON BRIDGE";
static std::string g_load_msg;
static int g_tab = 0;
static char g_search[128] = {};
static char g_console_line[512] = {};
static std::vector<std::string> g_console_hist;
static ULONGLONG g_reapply_deadline = 0;

static std::string panel_path() { return g_cfg.root + "\\panel.json"; }
static std::string state_path() { return g_cfg.root + "\\panel_state.json"; }

// ------------------------------------------------------------------ value io
static size_t vsize(const std::string& t) { return t == "i64" || t == "f64" ? 8 : t == "u8" ? 1 : 4; }

// XOR-encoded stats (Wolcen anti-tamper): value = enc ^ key, enc == 0 means 0.
static bool xor_read(const json& a, double& out, std::string& err, int bytes) {
    uintptr_t va, ka;
    if (!eval_addr(a.value("addr", ""), va, &err) || !eval_addr(a.value("key", ""), ka, &err)) return false;
    uint32_t e = 0, k = 0;
    if (!safe_read(va, &e, bytes) || !safe_read(ka, &k, bytes)) { err = "unreadable " + hexstr(va); return false; }
    out = e ? (double)(int64_t)(bytes == 2 ? (uint16_t)(e ^ k) : (int32_t)(e ^ k)) : 0;
    return true;
}
static bool xor_write(const json& a, double v, std::string& err, int bytes) {
    uintptr_t va, ka;
    if (!eval_addr(a.value("addr", ""), va, &err) || !eval_addr(a.value("key", ""), ka, &err)) return false;
    uint32_t k = 0; if (!safe_read(ka, &k, bytes)) { err = "unreadable key"; return false; }
    uint32_t want = bytes == 2 ? (uint16_t)(int64_t)v : (uint32_t)(int32_t)(int64_t)v;
    uint32_t e = 0;
    if (want) {
        e = want ^ k;
        if (bytes == 2) e &= 0xFFFF;
        if (e == 0) {                                  // value equals key: pick a new key so enc stays non-zero
            k = (k + 0x1357) & (bytes == 2 ? 0xFFFF : 0xFFFFFFFF);
            if (!safe_write(ka, &k, bytes)) { err = "key write failed"; return false; }
            e = want ^ k;
        }
    }
    if (!safe_write(va, &e, bytes)) { err = "write failed " + hexstr(va); return false; }
    return true;
}

static bool mem_read_value(const json& a, double& out, std::string& err) {
    if (a.value("vtype", "") == "x32") return xor_read(a, out, err, 4);
    if (a.value("vtype", "") == "x16") return xor_read(a, out, err, 2);
    uintptr_t addr; if (!eval_addr(a.value("addr", ""), addr, &err)) return false;
    std::string t = a.value("vtype", "i32");
    uint8_t b[8]{};
    if (!safe_read(addr, b, vsize(t))) { err = "unreadable " + hexstr(addr); return false; }
    if (t == "i32") { int32_t v; memcpy(&v, b, 4); out = v; }
    else if (t == "i64") { int64_t v; memcpy(&v, b, 8); out = (double)v; }
    else if (t == "f32") { float v; memcpy(&v, b, 4); out = v; }
    else if (t == "f64") { double v; memcpy(&v, b, 8); out = v; }
    else { out = b[0]; }
    return true;
}

static bool mem_write_value(const json& a, double v, std::string& err) {
    if (a.value("vtype", "") == "x32") return xor_write(a, v, err, 4);
    if (a.value("vtype", "") == "x16") return xor_write(a, v, err, 2);
    uintptr_t addr; if (!eval_addr(a.value("addr", ""), addr, &err)) return false;
    std::string t = a.value("vtype", "i32");
    uint8_t b[8]{};
    if (t == "i32") { int32_t x = (int32_t)v; memcpy(b, &x, 4); }
    else if (t == "i64") { int64_t x = (int64_t)v; memcpy(b, &x, 8); }
    else if (t == "f32") { float x = (float)v; memcpy(b, &x, 4); }
    else if (t == "f64") { memcpy(b, &v, 8); }
    else { b[0] = (uint8_t)v; }
    if (!gated_write(addr, b, vsize(t), "panel:" + a.value("addr", std::string()))) { err = "write failed " + hexstr(addr); return false; }
    return true;
}

static std::string fill_value(std::string cmd, double v, bool is_int) {
    char num[64];
    if (is_int) sprintf_s(num, "%lld", (long long)v); else sprintf_s(num, "%g", v);
    size_t p;
    while ((p = cmd.find("{v}")) != std::string::npos) cmd.replace(p, 3, num);
    return cmd;
}

static Item* find_item(const std::string& id);
static std::string item_value_str(const Item& it) {
    if (it.type == "select" || it.type == "input") return it.text;
    if (it.type == "toggle") return it.on ? "1" : "0";
    char b[64]; if (it.type == "int") sprintf_s(b, "%lld", (long long)it.val); else sprintf_s(b, "%g", it.val); return b;
}
static std::string resolve_refs(std::string code) {
    size_t p = 0;
    while ((p = code.find("{@", p)) != std::string::npos) {
        size_t e = code.find('}', p); if (e == std::string::npos) break;
        Item* ref = find_item(code.substr(p + 2, e - p - 2));
        std::string v = ref ? item_value_str(*ref) : "";
        code.replace(p, e - p + 1, v); p += v.size();
    }
    return code;
}

// Runs one action. "phase": "on" | "off" | "value" | "press". Returns false + err on failure.
static bool run_action(Item& it, const json& a, const std::string& phase, std::string& err) {
    std::string kind = a.value("kind", "local");
    if (kind == "local") return true;
    if (kind == "multi") {
        for (auto& sub : a.value("actions", json::array())) if (!run_action(it, sub, phase, err)) return false;
        return true;
    }
    if (kind == "mem") {
        if (phase == "on" && a.contains("on")) return mem_write_value(a, a["on"].get<double>(), err);
        if (phase == "off" && a.contains("off")) return mem_write_value(a, a["off"].get<double>(), err);
        if (phase == "value") return mem_write_value(a, it.val, err);
        return true;
    }
    if (kind == "patch") {
        uintptr_t addr; if (!eval_addr(a.value("addr", ""), addr, &err)) return false;
        std::vector<uint8_t> bytes;
        std::string hx = a.value("bytes", "");
        for (size_t i = 0; i < hx.size();) {
            if (hx[i] == ' ') { ++i; continue; }
            bytes.push_back((uint8_t)strtoul(hx.substr(i, 2).c_str(), nullptr, 16)); i += 2;
        }
        if (bytes.empty()) { err = "patch has no bytes"; return false; }
        if (phase == "on") {
            it.patch_orig.resize(bytes.size());
            if (!safe_read(addr, it.patch_orig.data(), bytes.size())) { err = "unreadable " + hexstr(addr); return false; }
            if (a.contains("expect")) {
                char hb[4]; std::string cur;
                for (size_t i = 0; i < it.patch_orig.size(); ++i) { sprintf_s(hb, "%02X", it.patch_orig[i]); if (i) cur += ' '; cur += hb; }
                if (_stricmp(cur.c_str(), a["expect"].get<std::string>().c_str()) != 0) { err = "bytes differ from expected (" + cur + ") - not patched"; return false; }
            }
            return gated_write(addr, bytes.data(), bytes.size(), "patch:" + it.id) || (err = "write failed", false);
        }
        if (phase == "off" && !it.patch_orig.empty()) {
            bool w = safe_write(addr, it.patch_orig.data(), it.patch_orig.size());
            it.patch_orig.clear();
            return w || (err = "restore failed", false);
        }
        return true;
    }
    if (kind == "cvar") {
        std::string name = a.value("name", ""), cmd;
        auto num = [&](const json& v) { return v.is_string() ? v.get<std::string>() : fill_value("{v}", v.get<double>(), v.is_number_integer()); };
        if (phase == "on" && a.contains("on")) cmd = name + " " + num(a["on"]);
        else if (phase == "off" && a.contains("off")) cmd = name + " " + num(a["off"]);
        else if (phase == "value") cmd = name + " " + fill_value("{v}", it.val, it.type == "int");
        if (cmd.empty()) return true;
        post_main([cmd]() { console_exec(cmd); });
        return true;
    }
    if (kind == "state") {
        std::string f = a.value("field", "");
        double v = phase == "on" ? a.value("on", 1.0) : phase == "off" ? a.value("off", 0.0) : phase == "press" ? a.value("value", 1.0) : it.val;
        if (!engine_state_set(f, v)) { err = "no State field '" + f + "'"; return false; }
        return true;
    }
    if (kind == "ini") {
        // companion settings: {"file":"companions\\X\\x.ini","section":"Helm","set":{"Enabled":"true","DefaultHidden":"{on}"}}
        std::string file = g_cfg.root + "\\" + a.value("file", std::string()), sec = a.value("section", std::string());
        std::string onv = phase == "off" ? a.value("off", std::string("false")) : a.value("on", std::string("true"));
        const json set_ = a.value("set", json::object());   // keep it alive: items() of a temporary dangles
        for (auto& kv : set_.items()) {
            std::string v = kv.value().is_string() ? kv.value().get<std::string>() : kv.value().dump();
            if (v == "{on}") v = onv;
            if (v == "{v}") { char b[64]; sprintf_s(b, it.type == "int" ? "%.0f" : "%g", it.val); v = b; }
            if (!WritePrivateProfileStringA(sec.c_str(), kv.key().c_str(), (" " + v).c_str(), file.c_str())) { err = "cannot write " + file; return false; }
        }
        return true;
    }
    if (kind == "key") {
        // press a key for another mod's hotkey: {"vk":36,"close_panel":true}
        const bool off_ = phase == "off";
        int vk = a.value(off_ ? "off_vk" : "vk", 0); bool close = a.value("close_panel", true);
        if (!vk) return true;
        std::vector<WORD> mods;
        for (auto& m : a.value(off_ ? "off_mods" : "mods", json::array())) { std::string s = m.is_string() ? m.get<std::string>() : std::string(); mods.push_back(s == "ctrl" ? VK_CONTROL : s == "alt" ? VK_MENU : VK_SHIFT); }
        std::thread([vk, close, mods]() {
            if (close) { overlay_set_visible(false); Sleep(120); }
            INPUT in[2] = {}; in[0].type = in[1].type = INPUT_KEYBOARD;
            in[0].ki.wVk = in[1].ki.wVk = (WORD)vk; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
            if (vk == VK_HOME || vk == VK_END || vk == VK_INSERT || vk == VK_DELETE || vk == VK_PRIOR || vk == VK_NEXT) in[0].ki.dwFlags |= KEYEVENTF_EXTENDEDKEY, in[1].ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
            auto mod_ = [&](bool up) { for (WORD m : mods) { INPUT x{}; x.type = INPUT_KEYBOARD; x.ki.wVk = m; if (up) x.ki.dwFlags = KEYEVENTF_KEYUP; SendInput(1, &x, sizeof(INPUT)); } };
            mod_(false); if (!mods.empty()) Sleep(30);
            SendInput(1, &in[0], sizeof(INPUT)); Sleep(60); SendInput(1, &in[1], sizeof(INPUT));
            if (!mods.empty()) Sleep(30); mod_(true);
        }).detach();
        return true;
    }
    if (kind == "native") {
        if (phase == "off" && !a.contains("off_fn")) return true;
        std::string fn = phase == "off" ? a.value("off_fn", std::string()) : a.value("fn", std::string());
        json args = a.value("args", json::object());
        for (auto& kv : args.items()) {
            if (!kv.value().is_string()) continue;
            std::string s = kv.value().get<std::string>();
            if (s == "{v}") { kv.value() = it.type == "int" ? json((int64_t)it.val) : json(it.val); continue; }
            if (s.find("{@") != std::string::npos) {
                s = resolve_refs(s); char* e = nullptr; double d = strtod(s.c_str(), &e);
                kv.value() = (e && *e == 0 && !s.empty()) ? (d == (int64_t)d ? json((int64_t)d) : json(d)) : json(s);
            }
        }
        std::string label = it.label;
        std::thread([fn, args, label]() { json r = engine_call(fn, args); toast(label + (r["ok"].get<bool>() ? " - done" : " - " + r["message"].get<std::string>())); }).detach();
        return true;
    }
    if (kind == "feature") {
        std::string name = a.value("name", "");
        if (phase == "on" || phase == "off") { json r = feature_set(name, phase == "on"); if (!r["ok"].get<bool>()) { err = r["message"].get<std::string>(); return false; } }
        return true;
    }
    if (kind == "lua") {
        std::string code;
        if (phase == "on") code = a.value("on", "");
        else if (phase == "off") code = a.value("off", "");
        else if (phase == "value") code = fill_value(a.value("set", ""), it.val, it.type == "int");
        else code = a.value("code", "");
        if (code.empty()) return true;
        code = resolve_refs(code);
        post_main([code]() { lua_exec(code, false); });
        return true;
    }
    if (kind == "console") {
        std::string cmd;
        if (phase == "on") cmd = a.value("on_cmd", a.value("cmd", ""));
        else if (phase == "off") cmd = a.value("off_cmd", "");
        else if (phase == "value") cmd = fill_value(a.value("cmd", ""), it.val, it.type == "int");
        else cmd = a.value("cmd", "");
        if (cmd.empty()) return true;
        post_main([cmd]() { json r = console_exec(cmd); if (!r["ok"].get<bool>()) log("console '%s' failed: %s", cmd.c_str(), r["message"].get<std::string>().c_str()); });
        return true;
    }
    if (kind == "call") {
        if (phase == "off") return true;
        uintptr_t fn; if (!eval_addr(a.value("addr", ""), fn, &err)) return false;
        std::vector<uint64_t> args;
        for (auto& v : a.value("args", json::array())) {
            if (v.is_number_float()) { double d = v.get<double>(); uint64_t q; memcpy(&q, &d, 8); args.push_back(q); }
            else if (v.is_number()) args.push_back(v.get<uint64_t>());
            else if (v.is_string() && v.get<std::string>() == "{v}") args.push_back((uint64_t)(int64_t)it.val);
            else if (v.is_string()) { uintptr_t x; if (!eval_addr(v.get<std::string>(), x, &err)) return false; args.push_back(x); }
        }
        std::string ret = a.value("ret", "u64"), label = it.label;
        post_main([fn, args, ret, label]() { json r = guarded_call(fn, args, ret); log("%s -> %s", label.c_str(), r.dump().c_str()); });
        return true;
    }
    err = "unknown action kind '" + kind + "'";
    return false;
}

static void apply(Item& it, const std::string& phase) {
    std::string err;
    it.last_err = run_action(it, it.action, phase, err) ? "" : err;
    if (!it.last_err.empty()) log("[panel] %s (%s): %s", it.label.c_str(), phase.c_str(), it.last_err.c_str());
}

// ------------------------------------------------------------------ load / save
static void save_state() {
    json s = json::object();
    for (auto& t : g_tabs) for (auto& sec : t.sections) for (auto& it : sec.items) {
        if (!it.persist) continue;
        if (it.type == "toggle") s[it.id] = { {"on", it.on} };
        else if (it.type == "int" || it.type == "float") s[it.id] = { {"val", it.val}, {"lock", it.lock} };
        else if (it.type == "input" || it.type == "select") s[it.id] = { {"text", it.text} };
    }
    std::ofstream f(state_path()); f << s.dump(2);
}

static json starter_panel() {
    return json::parse(R"({
  "title": "CRIMSON BRIDGE",
  "tabs": [
    { "name": "Start", "sections": [
      { "name": "Welcome", "items": [
        { "id": "info_1", "type": "text", "label": "Panel is driven by panel.json", "desc": "Edit panel.json to change the panel." }
      ]}
    ]}
  ]
})");
}

json panel_reload() {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    json j;
    std::ifstream f(panel_path());
    if (!f) { j = starter_panel(); std::ofstream o(panel_path()); o << j.dump(2); }
    else {
        try { j = json::parse(f); }
        catch (std::exception& e) { g_load_msg = std::string("panel.json error: ") + e.what(); log("%s", g_load_msg.c_str()); return fail("BAD_PANEL", g_load_msg); }
    }
    json saved = json::object();
    { std::ifstream sf(state_path()); if (sf) try { saved = json::parse(sf); } catch (...) {} }

    // keep live state (patch originals, toggles) for items that survive a reload
    std::map<std::string, Item> old;
    for (auto& t : g_tabs) for (auto& s : t.sections) for (auto& it : s.items) old[it.id] = it;

    std::vector<Tab> tabs; int count = 0;
    g_title = j.value("title", "CRIMSON BRIDGE");
    if (PUB_LOOK) g_title = "CRIMSON DESERT TRAINER";   // public release name (panel.json keeps the dev title)
    for (auto& jt : j.value("tabs", json::array())) {
        if (PUB_LOOK && jt.value("dev", false)) continue;   // dev-only page (Appearance until the real transmog + dye system)
        Tab t; t.name = jt.value("name", "Tab"); t.settings = jt.value("settings", false);
        for (auto& js : jt.value("sections", json::array())) {
            Section s; s.name = js.value("name", "");
            for (auto& ji : js.value("items", json::array())) {
                if (PUB_LOOK && ji.value("dev", false)) continue;   // dev-only item (reload, research tools)
                Item it;
                it.id = ji.value("id", t.name + "_" + std::to_string(count));
                it.label = ji.value("label", it.id); it.type = ji.value("type", "button");
                it.desc = ji.value("desc", ""); it.hotkey = ji.value("hotkey", std::string()); it.action = ji.value("action", json::object());
                it.minv = ji.value("min", 0.0); it.maxv = ji.value("max", 100.0); it.step = ji.value("step", 1.0);
                it.persist = ji.value("persist", it.type != "button");
                it.val = ji.value("default", it.minv);
                for (auto& o : ji.value("options", json::array())) if (o.is_string()) it.options.push_back(o.get<std::string>());
                if (ji.contains("options_file")) { std::ifstream of(g_cfg.root + "\\" + ji["options_file"].get<std::string>()); std::string ln; while (std::getline(of, ln)) { while (!ln.empty() && (ln.back() == 13 || ln.back() == 32)) ln.pop_back(); if (ln.size() >= 3 && (unsigned char)ln[0] == 0xEF) ln = ln.substr(3); if (!ln.empty()) it.options.push_back(ln); } }
                if (it.type == "select" && !it.options.empty()) strcpy_s(it.text, ji.value("default_text", it.options[0]).c_str());
                auto o = old.find(it.id);
                if (o != old.end()) { it.on = o->second.on; it.lock = o->second.lock; it.val = o->second.val; it.patch_orig = o->second.patch_orig; strcpy_s(it.text, o->second.text); }
                else if (saved.contains(it.id)) {
                    auto& sv = saved[it.id];
                    it.on = sv.value("on", false); it.lock = sv.value("lock", false); it.val = sv.value("val", it.val);
                    if (it.id == "run_sprint_min" && (it.val == 6.0 || it.val == 3.0)) it.val = 2.4;   // 1.0.1: 6 boosted only sprinting on 2.06. 1.0.30: on 2.07.03 a run asks for 2.6-3.0 m/s (walk 2.15, sprint 7-11), so 3 left running without the boost
                    strcpy_s(it.text, sv.value("text", std::string()).c_str());
                    // 1.0.13: a changed value of a trainer setting (kind state, e.g. a speed) is restored too, not only a
                    // locked one - before, the panel showed the game's default after a restart and saved it over yours
                    const bool stateVal = it.action.value("kind", "") == "state" && (it.type == "int" || it.type == "float") && sv.contains("val");
                    it.pending_reapply = it.persist && (it.on || it.lock || stateVal);
                }
                s.items.push_back(it); ++count;
            }
            t.sections.push_back(std::move(s));
        }
        tabs.push_back(std::move(t));
    }
    std::stable_partition(tabs.begin(), tabs.end(), [](const Tab& t) { return !t.settings; });
    g_tabs = std::move(tabs);
    g_reapply_deadline = GetTickCount64() + 20000;
    if (g_tab >= vis_tabs() + 5) g_tab = 0;
    item_catalog_load();
    g_load_msg = "Loaded " + std::to_string(count) + " items";
    log("[panel] %s", g_load_msg.c_str());
    return ok({ {"items", count}, {"tabs", g_tabs.size()} }, g_load_msg);
}

void panel_init() {
    panel_reload();
    add_main_tick(panel_main_tick);
}

// ------------------------------------------------------------------ main-thread tick: freezes + reapply
static ULONGLONG g_last_lua_poll = 0;
static void poll_lua_getters() {
    std::string chunk;
    for (auto& t : g_tabs) for (auto& s : t.sections) for (auto& it : s.items) {
        if (it.action.value("kind", "") != "lua" || !it.action.contains("get")) continue;
        chunk += "do local ok, v = pcall(function() return " + it.action["get"].get<std::string>() + " end) WB.report('" + it.id + "', ok and tostring(v) or 'ERR') end\n";
    }
    if (!chunk.empty()) lua_exec(chunk, false);
}

void panel_main_tick() {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    if (GetTickCount64() - g_last_lua_poll > 300) { g_last_lua_poll = GetTickCount64(); poll_lua_getters(); }
    // 1.0.13 (Discord, MysticBacon): saved options switched themselves off after a restart. Options of kind "feature"
    // need game data that only exists once the player is in the world (MercenaryInfo / faction / ItemInfo tables on
    // 3840+); the old code tried them once, 2 s after start, they failed, the panel showed them off and the next
    // click saved them off. Now they wait for the world, retry every 2 s for 90 s, and keep their tick meanwhile.
    const ULONGLONG now = GetTickCount64();
    static bool s_inWorld = false;
    if (!s_inWorld && trinity::game::Player::Ready()) { s_inWorld = true; g_reapply_deadline = std::max(g_reapply_deadline, now + 90000); }
    static ULONGLONG s_featTry = 0;
    const bool featTurn = s_inWorld && now - s_featTry >= 2000;
    if (featTurn) s_featTry = now;
    bool reapply_window = now < g_reapply_deadline || !s_inWorld;
    for (auto& t : g_tabs) for (auto& s : t.sections) for (auto& it : s.items) {
        const json& a = it.action;
        std::string kind = a.value("kind", "local");
        if (it.pending_reapply && !reapply_window) {   // gave up: the option really does not work right now
            it.pending_reapply = false;
            log("[panel] %s: could not switch back on after the restart: %s", it.label.c_str(), it.last_err.c_str());
        }
        if (it.pending_reapply && reapply_window) {
            if (kind == "feature") {
                if (featTurn && it.type == "toggle" && it.on) {
                    std::string err;
                    if (run_action(it, a, "on", err)) { it.last_err.clear(); it.pending_reapply = false; }
                    else it.last_err = err;   // retried until the deadline; logged once if it never works
                }
                if (it.pending_reapply) continue;   // keep the saved tick shown while waiting
            } else {
                std::string err; double probe;
                bool resolvable = kind != "mem" || mem_read_value(a, probe, err);
                if (resolvable) {
                    if (it.type == "toggle" && it.on) apply(it, "on");
                    else if (it.type == "int" || it.type == "float") apply(it, "value");
                    it.pending_reapply = false;
                }
            }
        }
        if (kind == "ini") {
            std::string file = g_cfg.root + "\\" + a.value("file", std::string()), sec = a.value("section", std::string());
            std::string key = a.value("live_key", std::string());
            if (!key.empty()) {
                char b[128] = {}; GetPrivateProfileStringA(sec.c_str(), key.c_str(), "", b, sizeof b, file.c_str());
                std::string v = b; while (!v.empty() && v.front() == ' ') v.erase(v.begin());
                if (it.type == "toggle") it.on = _stricmp(v.c_str(), a.value("on", std::string("true")).c_str()) == 0;
                else if (it.type == "int" || it.type == "float") it.val = atof(v.c_str());
            }
            continue;
        }
        if (kind == "state") {
            double lv;
            if (engine_state_get(a.value("field", std::string()), lv)) {
                if (it.type == "toggle") it.on = lv != 0;
                else if (it.type == "int" || it.type == "float") it.val = lv;
            }
            continue;
        }
        if (kind == "feature" && it.type == "toggle") { it.on = feature_on(a.value("name", "")); continue; }
        if (kind == "lua" && a.contains("get")) {
            it.live_ok = lua_live_value(it.id, it.live_str) && it.live_str != "ERR" && it.live_str != "nil";
            if (it.live_ok) {
                double lv = atof(it.live_str.c_str());
                if (it.type == "toggle") it.on = it.live_str == "true" || (lv != 0 && it.live_str != "false");
                if ((it.type == "int" || it.type == "float") && it.lock && fabs(lv - it.val) > 1e-6) apply(it, "value");
            }
            continue;
        }
        if (kind == "cvar") {
            it.live_ok = cvar_value(a.value("name", ""), it.live_str);
            if (it.live_ok) {
                double lv = atof(it.live_str.c_str());
                if (it.type == "toggle" && a.contains("on") && a["on"].is_number()) it.on = fabs(lv - a["on"].get<double>()) < 1e-6;
                if ((it.type == "int" || it.type == "float") && it.lock && fabs(lv - it.val) > 1e-6) apply(it, "value");
            }
            continue;
        }
        if (kind != "mem") continue;
        if (tx_active()) continue;
        if (it.type == "toggle" && it.on && a.value("freeze", false)) { std::string e; mem_write_value(a, a.value("on", 1.0), e); }
        if ((it.type == "int" || it.type == "float") && it.lock) { std::string e; mem_write_value(a, it.val, e); }
    }
}

// ------------------------------------------------------------------ widgets
static bool toggle_switch(const char* id, bool* v) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float h = ImGui::GetFrameHeight() * 0.78f, w = h * 1.85f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    p.y += (ImGui::GetFrameHeight() - h) * 0.5f;
    ImGui::InvisibleButton(id, ImVec2(w, ImGui::GetFrameHeight()));
    bool clicked = ImGui::IsItemClicked();
    if (clicked) *v = !*v;
    ImGuiStorage* st = ImGui::GetStateStorage();
    ImGuiID sid = ImGui::GetID(id);
    float t = st->GetFloat(sid, *v ? 1.f : 0.f);
    t += (*v ? 1.f : -1.f) * ImGui::GetIO().DeltaTime * 9.f; t = ImClamp(t, 0.f, 1.f);
    st->SetFloat(sid, t);
    ImU32 off = ui::rgb(0x2A2826), on = ui::rgb(ui::kGold);   /* ui-rework 2026-11-04 */
    ImVec4 a = ImGui::ColorConvertU32ToFloat4(off), b = ImGui::ColorConvertU32ToFloat4(on);
    ImU32 col = ImGui::GetColorU32(ImLerp(a, b, t));
    if (ImGui::IsItemHovered()) col = ImGui::GetColorU32(ImLerp(ImLerp(a, b, t), ImVec4(1, 1, 1, 1), 0.08f));
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col, h * 0.5f);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), ui::rgb(ui::kGold, .35f + .4f * t), h * 0.5f);
    float r = h * 0.5f - 2.5f;
    dl->AddCircleFilled(ImVec2(p.x + r + 2.5f + t * (w - 2 * r - 5), p.y + h * 0.5f), r, ui::rgb(t > .5f ? ui::kInk : ui::kBone));
    return clicked;
}

namespace sk { static bool on(); static void section(const char* name); }   // painted skin (below)
// name of the panel key for texts ("Insert", "F7"...), from the keyboard layout
std::string panel_key_name() {
    const int vk = g_cfg.toggle_key;
    UINT sc = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    switch (vk) { case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
                  case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: sc |= 0x100; break; }   // extended keys
    char b[64] = {};
    if (sc && GetKeyNameTextA((LONG)(sc << 16), b, sizeof b) > 0) return b;
    sprintf_s(b, "key %d", vk); return b;
}
static void section_header(const char* name) {
    if (sk::on()) { sk::section(name); return; }
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::PushFont(g_font_bold);
    ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kGoldHi));
    const std::string up = upper_utf8(tr(name));
    ImGui::TextUnformatted(up.c_str());
    ImGui::PopStyleColor(); ImGui::PopFont();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y - 3), ImVec2(p.x + std::min(S(120.f), ImGui::GetContentRegionAvail().x), p.y - 3), ui::rgb(ui::kGold), S(1.5f));
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x + std::min(S(120.f), ImGui::GetContentRegionAvail().x), p.y - 3), ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y - 3), ui::rgb(ui::kGold, .22f));
    ImGui::Dummy(ImVec2(0, 2));
}

static bool matches(const Item& it) {
    if (!g_search[0]) return true;
    const std::string a = lower_utf8(it.label + " " + it.desc + " " + tr(it.label) + " " + tr(it.desc)), b = lower_utf8(g_search);
    return a.find(b) != std::string::npos;
}


/* NAV_HOME_2026_11_06 */
// ---- Favorites (bin\config.json "favorites": [item ids]) + Home tab
static std::vector<std::string> g_favs;
static bool g_favs_loaded = false;
static json read_cfg_json() { std::ifstream f(g_cfg.root + "\\config.json"); if (f) { try { return json::parse(f); } catch (...) {} } return json::object(); }
static void favs_load() {
    g_favs_loaded = true; g_favs.clear();
    json j = read_cfg_json();
    if (j.contains("favorites") && j["favorites"].is_array()) for (auto& v : j["favorites"]) if (v.is_string()) g_favs.push_back(v.get<std::string>());
}
static void favs_save() {
    json j = read_cfg_json();                       // read-modify-write: keep every other config key
    j["favorites"] = g_favs;
    std::ofstream f(g_cfg.root + "\\config.json"); f << j.dump(2);
}
static bool is_fav(const std::string& id) { if (!g_favs_loaded) favs_load(); for (auto& f : g_favs) if (f == id) return true; return false; }
static void set_fav(const std::string& id, bool on) {
    if (!g_favs_loaded) favs_load();
    auto itr = std::find(g_favs.begin(), g_favs.end(), id);
    if (on && itr == g_favs.end()) g_favs.push_back(id);
    if (!on && itr != g_favs.end()) g_favs.erase(itr);
    favs_save();
}
// small gold star in front of each row label
static void fav_star(const std::string& id) {
    bool f = is_fav(id);
    const float sz = ImGui::GetFrameHeight() * 0.62f;
    ImVec2 p = ImGui::GetCursorScreenPos(); p.y += (ImGui::GetFrameHeight() - sz) * 0.5f;
    if (ImGui::InvisibleButton("##fav", ImVec2(sz, ImGui::GetFrameHeight()))) set_fav(id, !f);
    bool hov = ImGui::IsItemHovered();
    if (hov) ImGui::SetTooltip("%s", f ? tr("Remove from Favorites") : tr("Add to Favorites"));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 c(p.x + sz * 0.5f, p.y + sz * 0.5f); ImVec2 pts[10];
    for (int i = 0; i < 10; ++i) { float r = (i & 1) ? sz * 0.22f : sz * 0.5f; float a = -1.5707963f + i * 0.6283185f; pts[i] = ImVec2(c.x + cosf(a) * r, c.y + sinf(a) * r); }
    ImU32 col = f ? ui::rgb(ui::kGoldHi) : hov ? ui::rgb(ui::kBone) : ui::rgb(ui::kDim);
    if (f) dl->AddConvexPolyFilled(pts, 10, col); else dl->AddPolyline(pts, 10, col, ImDrawFlags_Closed, 1.2f);
    ImGui::SameLine(0, S(6));
}
static void draw_item(Item& it);
static Item* find_item(const std::string& id);
/* HOME2_2026_11_06 */
static void home_group(const char* title, const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kGoldHi)); ImGui::TextUnformatted(tr(title)); ImGui::PopStyleColor();
    ImGui::PushTextWrapPos(0.f); ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kBone)); ImGui::TextWrapped("%s", tr(text)); ImGui::PopStyleColor(); ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, S(6)));
}
static void draw_home_tab() {
    ImGui::PushTextWrapPos(0.f);
    ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kBone));
    ImGui::TextWrapped("%s", tr("Welcome to Crimson Desert Trainer, an in-game trainer for Crimson Desert. Everything runs inside the game: open it, flip what you want, and get back to playing. Your saves are backed up automatically before anything that touches them."));
    ImGui::PopStyleColor(); ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, S(6))); ui::gold_rule(.35f); ImGui::Dummy(ImVec2(0, S(6)));
    section_header("What it can do");
    home_group("Player", "God mode, infinite stamina, no fall damage, health regeneration, standing with factions and quality-of-life options.");
    home_group("Movement", "Super run and jump, free flight, per-character speed and mount speed, smooth landings after travel.");
    home_group("Combat", "Damage multipliers, perfect parry and evade, auto parry and auto counter, bow aim assist, stealth and invisibility.");
    home_group("World", "Time of day, time freeze, game speed, weather, wind, fog and clouds.");
    home_group("Travel", "Teleport to your map marker or to saved places, and travel through the Abyss Nexus to anywhere.");
    home_group("Inventory, Items & Forge", "Browse and add items, recover lost ones, expand slots, forge your own stats and perks, create custom items, no item cooldowns.");
    if (!PUB_LOOK) home_group("Transmog & Appearance", "Change the look of any armor piece without losing its stats, hide pieces, save outfits, and dye your gear.");
    home_group("Pets & Mounts", "Add pets and creatures straight to your menus, special mounts and dragons, faster mount growth and full bond.");
    home_group("Skills & Abyss Links", "Borrow skills and set each character's Abyss Links.");
    home_group("Camp", "Camp resources and instant dispatch missions.");
    home_group("Stays working after game updates", "When the game patches, the trainer checks itself at startup and switches back on everything it can verify. Anything it can't verify stays off until it is updated.");
    section_header("Quick tips");
    ImGui::PushTextWrapPos(0.f); ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kBone));
    ImGui::BulletText("%s", tr_msg(panel_key_name() + " opens and closes the trainer.").c_str());
    if (!PUB_LOOK) ImGui::BulletText("%s", tr("F9 opens the Transmog page."));
    ImGui::BulletText("%s", tr("Click the star next to any option to pin it to Favorites."));
    ImGui::BulletText("%s", tr("Hover any option to see what it does."));
    ImGui::PopStyleColor(); ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, S(10))); ui::gold_rule(.25f);
    if (PUB_LOOK) ImGui::TextDisabled(tr("Crimson Desert Trainer %s   |   game %s"), kVersion, game_version_label().c_str());
    else ImGui::TextDisabled("Crimson Bridge - build %s   |   Crimson Desert %s", __DATE__, game_version().c_str());
}
static void draw_favorites_tab() {
    if (!g_favs_loaded) favs_load();
    int shown = 0;
    for (auto fid : std::vector<std::string>(g_favs)) if (Item* it = find_item(fid)) { ImGui::PushID("fav"); draw_item(*it); ImGui::PopID(); ++shown; }
    if (!shown) { ImGui::Dummy(ImVec2(0, S(10))); ImGui::TextDisabled("%s", tr("Star any option with the \xE2\x98\x86 to pin it here.")); }
}
json panel_favorites(const json& a) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    if (!g_favs_loaded) favs_load();
    std::string act = a.value("action", std::string("list")), id = a.value("id", std::string());
    if (act == "add" || act == "remove") {
        if (id.empty()) return fail("BAD_ARGS", "id required (panel item id, see PANEL.STATE)");
        if (act == "add" && !find_item(id)) return fail("NOT_FOUND", "no panel item with that id");
        set_fav(id, act == "add");
    } else if (act != "list") return fail("BAD_ARGS", "action list|add|remove");
    return ok({ {"favorites", g_favs} });
}

/* SKIN_2026_11_10 */
// ------------------------------------------------------------------ painted skin (bin\skin\skin.json + PNGs, tools\make_skin_crimson.py)
// Pieces are drawn through trinity::ui::DrawItemIcon("skin:<spec>") -> skin.cpp in the host. The window keeps the art's
// width (scaled by K) and stretches only in height. No skin folder, "Classic look" on (Bridge tab), or a host from before
// the skin (needs one game restart) = the classic panel below, unchanged.
extern ImFont* g_font_skin;
extern ImFont* g_font_skin_big;
namespace sk {
struct Piece { std::string kind; float w = 0, h = 0, l = 0, t = 0, r = 0, b = 0; };
static bool g_loaded = false, g_ok = false, g_classic = false;
static std::map<std::string, Piece> g_p;
static json g_lay = json::object();
static float K = 0.62f;                                   // skin px -> screen px (set per frame)
static ULONGLONG g_probe_at = 0; static bool g_probe_ok = false;   // can the host draw skin pieces? (old host: no)
static float g_tab_scroll = 0.f;
constexpr uint32_t kCream = 0xF0E4C8, kCreamDim = 0xB8AC94, kRed = 0xC2262C, kRedHi = 0xE04048, kGoldT = 0xD9B66C,
                   kGreen = 0x6EE65A, kAmberT = 0xF2B544, kGreyT = 0x9A9488, kInkT = 0x120E0C;
static ImU32 rgb_(uint32_t c, float a = 1.f) { return IM_COL32((c >> 16) & 255, (c >> 8) & 255, c & 255, (int)(a * 255)); }
static float LN(const char* k, float d = 0) { return g_lay.contains(k) && g_lay[k].is_number() ? g_lay[k].get<float>() : d; }
static float L(const char* k, float d = 0) { return LN(k, d) * K; }
static bool load() {
    g_loaded = true; g_ok = false; g_p.clear();
    { json c = read_cfg_json(); g_classic = c.value("classic_look", false); }
    try {
        std::ifstream f(g_cfg.root + "\\skin\\skin.json");
        if (!f) return false;
        json j = json::parse(f, nullptr, false);
        if (!j.is_object() || !j.contains("pieces")) return false;
        for (auto& [n, v] : j["pieces"].items()) {
            Piece p; p.kind = v.value("kind", std::string("image")); p.w = v.value("w", 0.f); p.h = v.value("h", 0.f);
            p.l = v.value("l", 0.f); p.t = v.value("t", 0.f); p.r = v.value("r", 0.f); p.b = v.value("b", 0.f);
            g_p[n] = p;
        }
        if (j.contains("layout") && j["layout"].is_object()) g_lay = j["layout"];
        g_ok = g_p.count("frame") && g_p.count("row") && g_lay.contains("ref_w");
    } catch (...) { g_ok = false; }
    if (!g_ok) log("[skin] no usable skin (bin\\skin\\skin.json) - classic look");
    return g_ok;
}
static void set_classic(bool on) { g_classic = on; json c = read_cfg_json(); c["classic_look"] = on; std::ofstream(g_cfg.root + "\\config.json") << c.dump(2); g_loaded = false; }
static ImVec2 size(const char* n) { auto it = g_p.find(n); return it == g_p.end() ? ImVec2(0, 0) : ImVec2(it->second.w * K, it->second.h * K); }
static bool draw(ImDrawList* dl, const char* n, ImVec2 a, ImVec2 b, ImU32 tint = IM_COL32_WHITE) {
    auto it = g_p.find(n); const Piece* p = it == g_p.end() ? nullptr : &it->second;
    char spec[200];
    if (p && p->kind == "3slice") sprintf_s(spec, "skin:%s#3:%g,%g", n, p->l, p->r);
    else if (p && p->kind == "9slice") sprintf_s(spec, "skin:%s#9:%g,%g,%g,%g@%g", n, p->l, p->t, p->r, p->b, K);
    else sprintf_s(spec, "skin:%s", n);
    return trinity::ui::DrawItemIcon(dl, spec, a, b, tint);
}
// the host must know "skin:" pieces (skin.cpp, new since 2026-11-10): a zero-size draw loads the frame texture or fails
static bool host_can_draw() {
    const ULONGLONG now = GetTickCount64();
    if (g_probe_ok || now - g_probe_at < 3000) return g_probe_ok;
    g_probe_at = now;
    const ImVec2 z(0, 0);
    g_probe_ok = trinity::ui::DrawItemIcon(ImGui::GetForegroundDrawList(), "skin:frame", z, z, 0);
    if (!g_probe_ok) log("[skin] the overlay host cannot draw the skin yet (restart the game once) - classic look meanwhile");
    return g_probe_ok;
}
static bool on() { if (!g_loaded) load(); return g_ok && !g_classic && host_can_draw(); }
static std::string upper(const std::string& s) { return upper_utf8(s); }
// text in a font at a pixel size, aligned in [a,b] (ax 0 left .5 centre 1 right), vertically centred
static void text(ImDrawList* dl, ImFont* f, float px, ImVec2 a, ImVec2 b, ImU32 col, const char* s, float ax = .5f, bool shadow = true) {
    if (!f) f = ImGui::GetFont();
    const ImVec2 ts = f->CalcTextSizeA(px, FLT_MAX, 0.f, s);
    const ImVec2 p(std::floor(a.x + (b.x - a.x - ts.x) * ax), std::floor(a.y + (b.y - a.y - ts.y) * .5f));
    if (shadow) dl->AddText(f, px, ImVec2(p.x + 1.5f * K * 2, p.y + 1.5f * K * 2), IM_COL32(0, 0, 0, 210), s);
    dl->AddText(f, px, p, col, s);
}
static float text_w(ImFont* f, float px, const char* s) { if (!f) f = ImGui::GetFont(); return f->CalcTextSizeA(px, FLT_MAX, 0.f, s).x; }
// a plate button (button / badge pieces): returns true when clicked
static bool plate_button(const char* id, const char* piece, const char* label, ImVec2 sz, ImU32 txt) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool click = ImGui::InvisibleButton(id, sz);
    const bool hov = ImGui::IsItemHovered(), act = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    draw(dl, piece, p, ImVec2(p.x + sz.x, p.y + sz.y), act ? IM_COL32(190, 190, 190, 255) : hov ? IM_COL32(255, 255, 255, 255) : IM_COL32(225, 225, 225, 255));
    text(dl, g_font_skin, sz.y * .5f, p, ImVec2(p.x + sz.x, p.y + sz.y), hov ? rgb_(0xFFFFFF) : txt, label, .5f, true);
    return click;
}
static void section(const char* name) {
    ImGui::Dummy(ImVec2(0, 8 * K));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos(); const float w = ImGui::GetContentRegionAvail().x;
    const std::string up = upper(tr(name)); const float px = 30 * K, tw = text_w(g_font_skin, px, up.c_str());
    text(dl, g_font_skin, px, p, ImVec2(p.x + tw, p.y + px * 1.1f), rgb_(kGoldT), up.c_str(), 0.f);
    const float y = p.y + px * .6f;
    dl->AddLine(ImVec2(p.x + tw + 14 * K, y), ImVec2(p.x + w - 8 * K, y), rgb_(kRed, .55f), 2.f * K);
    ImGui::Dummy(ImVec2(w, px * 1.1f + 6 * K));
}
static void star(ImDrawList* dl, ImVec2 c, float r, bool fill, ImU32 col) {
    ImVec2 pts[10];
    for (int i = 0; i < 10; ++i) { const float rr = (i & 1) ? r * .45f : r, a = -1.5707963f + i * .6283185f; pts[i] = ImVec2(c.x + cosf(a) * rr, c.y + sinf(a) * rr); }
    if (fill) dl->AddConvexPolyFilled(pts, 10, col); else dl->AddPolyline(pts, 10, col, ImDrawFlags_Closed, 1.6f);
}
// transparent ImGui widgets placed over a painted plate: the art shows, the widget still works
struct ClearWidgets {
    ClearWidgets() {
        ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(255, 255, 255, 14));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(255, 255, 255, 22));
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, rgb_(kRed)); ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, rgb_(kRedHi));
        ImGui::PushStyleColor(ImGuiCol_Text, rgb_(kCream)); ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.f);
    }
    ~ClearWidgets() { ImGui::PopStyleVar(); ImGui::PopStyleColor(8); }
};
} // namespace sk

static void draw_item_skin(Item& it) {
    using namespace sk;
    const json& a = it.action;
    const std::string kind = a.value("kind", "local");
    const bool is_mem = kind == "mem", is_cvar = kind == "cvar" || (kind == "lua" && a.contains("get"));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (it.type == "text" && !is_mem && !is_cvar) {   // plain note rows: wrapped text, no plate
        ImGui::Dummy(ImVec2(0, 2 * K));
        ImGui::PushStyleColor(ImGuiCol_Text, rgb_(kCreamDim)); ImGui::PushTextWrapPos(0.f);
        ImGui::TextWrapped("%s", (it.desc.empty() ? tr(it.label) : tr(it.label) + " - " + tr(it.desc)).c_str());
        ImGui::PopTextWrapPos(); ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 4 * K));
        return;
    }
    const float rowh = size("row").y;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p1(p0.x + w, p0.y + rowh);
    const bool hov = ImGui::IsMouseHoveringRect(p0, p1) && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    draw(dl, "row", p0, p1, hov ? IM_COL32(255, 255, 255, 255) : IM_COL32(220, 220, 220, 255));
    const float pad = 16 * K, cy = p0.y + rowh * .5f;
    // favourite star in the art's icon slot (left)
    const float sr = 15 * K; const ImVec2 sc(p0.x + 40 * K, cy);
    const bool fav = is_fav(it.id);
    ImGui::SetCursorScreenPos(ImVec2(sc.x - 22 * K, p0.y));
    if (ImGui::InvisibleButton("##fav", ImVec2(44 * K, rowh))) set_fav(it.id, !fav);
    const bool shov = ImGui::IsItemHovered();
    if (shov) ImGui::SetTooltip("%s", fav ? tr("Remove from Favorites") : tr("Add to Favorites"));
    star(dl, sc, sr, fav, fav ? rgb_(kGoldT) : shov ? rgb_(kCream) : rgb_(kCreamDim, .7f));
    // hotkey badge (panel.json "hotkey": "F5")
    float right = p1.x - pad;
    if (!it.hotkey.empty()) {
        const ImVec2 bsz = size("badge"); const ImVec2 ba(right - bsz.x, cy - bsz.y * .5f), bb(right, cy + bsz.y * .5f);
        draw(dl, "badge", ba, bb);
        const std::string pre = tr(g_lay.value("badge_prefix", std::string("Hotkey:"))) + " " + it.hotkey;
        text(dl, g_font_skin, 24 * K, ImVec2(ba.x + 8 * K, ba.y), ImVec2(bb.x - 8 * K, bb.y), rgb_(kCream), pre.c_str());
        right = ba.x - 14 * K;
    }
    float ctrl_l = right; bool lit = false;
    const float fh = ImGui::GetFrameHeight();
    if (it.type == "toggle") {
        ImGui::SetCursorScreenPos(ImVec2(sc.x + 24 * K, p0.y));
        if (ImGui::InvisibleButton("##row", ImVec2(std::max(1.f, right - (sc.x + 24 * K) + 2), rowh))) { it.on = !it.on; apply(it, it.on ? "on" : "off"); save_state(); }
        const ImVec2 cs = size("check_on");
        const ImVec2 ca(right - cs.x, cy - cs.y * .5f);
        draw(dl, it.on ? "check_on" : "check_off", ca, ImVec2(ca.x + cs.x, ca.y + cs.y), hov ? IM_COL32(255, 255, 255, 255) : IM_COL32(235, 235, 235, 255));
        ctrl_l = ca.x; lit = it.on;
    } else if (it.type == "button") {
        const std::string cap = upper(tr(a.value("button", std::string("Run"))));
        const ImVec2 bs(std::max(size("button").x * .8f, text_w(g_font_skin, 26 * K, cap.c_str()) + 48 * K), size("button").y * .92f);
        ctrl_l = right - bs.x;
        ImGui::SetCursorScreenPos(ImVec2(ctrl_l, cy - bs.y * .5f));
        if (plate_button("##b", "button", cap.c_str(), bs, rgb_(kCream))) apply(it, "press");
    } else if (it.type == "int" || it.type == "float") {
        const bool has_lock = is_mem || is_cvar;
        const ImVec2 fs = size("field");
        const ImVec2 fa(right - fs.x, cy - fs.y * .5f), fb(right, cy + fs.y * .5f);
        draw(dl, "field", fa, fb);
        ctrl_l = fa.x;
        if (is_mem && !it.lock) { double live; std::string e; if (mem_read_value(a, live, e) && ImGui::GetActiveID() != ImGui::GetID("##v")) it.val = live; }
        if (is_cvar && !it.lock && it.live_ok && ImGui::GetActiveID() != ImGui::GetID("##v")) it.val = atof(it.live_str.c_str());
        bool changed = false;
        const double stp = it.step > 0 ? it.step : 1.0;
        {   // up / down arrows in the right cap
            const float capw = 39 * K, ax = fb.x - capw;
            ImGui::SetCursorScreenPos(ImVec2(ax, fa.y)); if (ImGui::InvisibleButton("##up", ImVec2(capw, fs.y * .5f))) { it.val = std::min(it.maxv, it.val + stp); changed = true; }
            if (ImGui::IsItemHovered()) dl->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), IM_COL32(255, 255, 255, 18));
            ImGui::SetCursorScreenPos(ImVec2(ax, fa.y + fs.y * .5f)); if (ImGui::InvisibleButton("##dn", ImVec2(capw, fs.y * .5f))) { it.val = std::max(it.minv, it.val - stp); changed = true; }
            if (ImGui::IsItemHovered()) dl->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), IM_COL32(255, 255, 255, 18));
        }
        {   ClearWidgets cw;
            ImGui::PushFont(g_font_skin);
            const float inset = 12 * K;
            ImGui::SetCursorScreenPos(ImVec2(fa.x + inset, cy - ImGui::GetFrameHeight() * .5f));
            ImGui::SetNextItemWidth(fs.x - inset - 42 * K);
            const float speed = (float)std::max(stp * .25, (it.maxv - it.minv) / 400.0);
            if (it.type == "int") {
                long long v = (long long)it.val, mn = (long long)it.minv, mx = (long long)it.maxv;
                if (ImGui::DragScalar("##v", ImGuiDataType_S64, &v, speed, &mn, &mx, "%lld", ImGuiSliderFlags_AlwaysClamp)) { it.val = (double)v; changed = true; }
            } else {
                double v = it.val, mn = it.minv, mx = it.maxv;
                if (ImGui::DragScalar("##v", ImGuiDataType_Double, &v, speed, &mn, &mx, stp < 0.1 ? "%.3f" : "%.2f", ImGuiSliderFlags_AlwaysClamp)) { it.val = v; changed = true; }
            }
            if (ImGui::IsItemHovered()) { char sb[32]; sprintf_s(sb, "%g", stp); ImGui::SetTooltip("%s%s", it.desc.empty() ? "" : (tr(it.desc) + "\n").c_str(), tr_msg(std::string("Drag or double-click to type. Arrows: step ") + sb).c_str()); }
            ImGui::PopFont();
        }
        if (changed) { it.val = std::clamp(it.val, it.minv, it.maxv); apply(it, "value"); save_state(); }
        if (has_lock) {   // lock: hold the value every tick
            const ImVec2 ls(58 * K, fs.y * .82f);
            ctrl_l = fa.x - 10 * K - ls.x;
            ImGui::SetCursorScreenPos(ImVec2(ctrl_l, cy - ls.y * .5f));
            if (plate_button("##lock", "badge", tr("LOCK"), ls, it.lock ? rgb_(kRedHi) : rgb_(kCreamDim))) { it.lock = !it.lock; save_state(); }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", it.lock ? tr("Locked: the value is held every tick") : tr("Lock this value"));
            lit = it.lock;
        }
    } else if (it.type == "input" || it.type == "select" || it.type == "text") {
        const float go = it.type == "input" ? 70 * K : 0.f;
        const ImVec2 fs(std::min(380 * K, w * .5f), size("badge").y);
        const ImVec2 fa(right - go - fs.x, cy - fs.y * .5f), fb(fa.x + fs.x, fa.y + fs.y);
        draw(dl, "badge", fa, fb);
        ctrl_l = fa.x;
        if (it.type == "text") {
            std::string v = "--";
            if (is_mem) { double live; std::string e; if (mem_read_value(a, live, e)) { char b[64]; sprintf_s(b, "%g", live); v = b; } }
            if (is_cvar && it.live_ok) v = it.live_str;
            dl->PushClipRect(fa, fb, true); text(dl, g_font_skin, 26 * K, ImVec2(fa.x + 12 * K, fa.y), ImVec2(fb.x - 12 * K, fb.y), rgb_(kGoldT), v.c_str()); dl->PopClipRect();
        } else {
            ClearWidgets cw;
            ImGui::PushFont(g_font_skin);
            ImGui::SetCursorScreenPos(ImVec2(fa.x + 12 * K, cy - ImGui::GetFrameHeight() * .5f));
            ImGui::SetNextItemWidth(fs.x - 24 * K);
            if (it.type == "select") {
                if (ImGui::BeginCombo("##sel", tr(it.text), ImGuiComboFlags_HeightLarge)) {
                    static char filter[64] = {};
                    if (ImGui::IsWindowAppearing()) { filter[0] = 0; ImGui::SetKeyboardFocusHere(); }
                    ImGui::SetNextItemWidth(-1);
                    ImGui::InputTextWithHint("##flt", tr("filter..."), filter, sizeof filter);
                    const std::string f = lower_utf8(filter);
                    for (auto& o : it.options) {
                        const std::string lo = lower_utf8(o + " " + tr(o));
                        if (!f.empty() && lo.find(f) == std::string::npos) continue;
                        if (ImGui::Selectable((std::string(tr(o)) + "##" + o).c_str(), o == it.text)) { strcpy_s(it.text, o.c_str()); save_state(); }
                    }
                    ImGui::EndCombo();
                }
            } else {
                const bool enter = ImGui::InputText("##t", it.text, sizeof it.text, ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::PopFont();
                ImGui::SetCursorScreenPos(ImVec2(fb.x + 8 * K, cy - size("button").y * .45f));
                if (plate_button("##go", "button", tr("GO"), ImVec2(go - 8 * K, size("button").y * .9f), rgb_(kCream)) || enter) {
                    json a2 = a; std::string cmd = a.value("cmd", "{text}"); size_t pp = cmd.find("{text}");
                    if (pp != std::string::npos) cmd.replace(pp, 6, it.text);
                    a2["cmd"] = cmd; std::string err; run_action(it, a2, "press", err); it.last_err = err; save_state();
                }
                ImGui::PushFont(g_font_skin);
            }
            ImGui::PopFont();
        }
    }
    // label (+ error line) on the left
    {   const ImVec2 la(sc.x + 26 * K, p0.y), lb(ctrl_l - 12 * K, p1.y);
        dl->PushClipRect(la, lb, true);
        (void)lit;   // 11-10 polish: labels stay cream like the mock-up; the check box / LOCK plate shows the state
        const ImU32 lc = rgb_(kCream);
        // long labels: shrink to 80 %, then cut with "..." (full text in the tooltip)
        const float avail = std::max(10.f, lb.x - la.x), base = it.last_err.empty() ? 31 * K : 29 * K;
        float px = base; std::string shown = tr(it.label.c_str()); bool cut = false;
        {   float tw = text_w(g_font_skin, px, shown.c_str());
            if (tw > avail) { px = std::max(base * .8f, px * avail / tw); tw = text_w(g_font_skin, px, shown.c_str()); }
            if (tw > avail) {
                cut = true;
                while (shown.size() > 1 && text_w(g_font_skin, px, (shown + "...").c_str()) > avail) shown.pop_back();
                while (!shown.empty() && shown.back() == ' ') shown.pop_back();
                shown += "...";
            } }
        if (it.last_err.empty()) text(dl, g_font_skin, px, la, lb, lc, shown.c_str(), 0.f);
        else {
            text(dl, g_font_skin, px, ImVec2(la.x, p0.y + 4 * K), ImVec2(lb.x, cy + 2 * K), lc, shown.c_str(), 0.f);
            text(dl, g_font_body, ImGui::GetFontSize() * .9f, ImVec2(la.x, cy), ImVec2(lb.x, p1.y - 6 * K), rgb_(0xFF6A5A), ("! " + tr_msg(it.last_err)).c_str(), 0.f);
        }
        dl->PopClipRect();
        if (ImGui::IsMouseHoveringRect(la, lb) && (cut || !it.desc.empty() || !it.last_err.empty()))
            ImGui::SetTooltip("%s%s%s%s%s", cut ? tr(it.label.c_str()) : "", cut && !it.desc.empty() ? "\n" : "", tr(it.desc.c_str()),
                              (cut || !it.desc.empty()) && !it.last_err.empty() ? "\n" : "", tr_msg(it.last_err).c_str()); }
    (void)fh;
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 2 * K));
    ImGui::Dummy(ImVec2(0, 0));
}

static void draw_item(Item& it) {
    ImGui::PushID(it.id.c_str());
    if (sk::on()) { draw_item_skin(it); ImGui::PopID(); return; }   // painted skin rows
    ImDrawList* row_dl = ImGui::GetWindowDrawList(); row_dl->ChannelsSplit(2); row_dl->ChannelsSetCurrent(1);
    const ImVec2 row_p0 = ImGui::GetCursorScreenPos(); ImGui::Dummy(ImVec2(0, S(1)));
    float avail = ImGui::GetContentRegionAvail().x;
    float ctrl_w = it.type == "toggle" ? ImGui::GetFrameHeight() * 0.78f * 1.85f
                 : it.type == "button" ? S(120.f) : it.type == "text" ? 0.f : std::min(S(260.f), avail * 0.52f);
    ImGui::AlignTextToFramePadding();
    if (it.type != "text") fav_star(it.id);
    ImGui::TextUnformatted(tr(it.label.c_str()));
    if (!it.desc.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr(it.desc.c_str()));
    if (!it.last_err.empty()) {
        ImGui::SameLine(); ImGui::TextColored(ImVec4(1.f, 0.48f, 0.44f, 1), "!");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr_msg(it.last_err).c_str());
    }
    const json& a = it.action;
    bool is_mem = a.value("kind", "local") == "mem";
    bool is_cvar = a.value("kind", "local") == "cvar" || (a.value("kind", "local") == "lua" && a.contains("get"));
    if (it.type == "toggle") {
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ctrl_w);
        bool v = it.on;
        if (toggle_switch("##sw", &v)) { it.on = v; apply(it, v ? "on" : "off"); save_state(); }
    } else if (it.type == "int" || it.type == "float") {
        bool has_lock = is_mem || is_cvar;
        float lock_w = has_lock ? ImGui::GetFrameHeight() + 6 : 0;
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ctrl_w - lock_w);
        ImGui::SetNextItemWidth(ctrl_w);
        if (is_mem && !it.lock) { double live; std::string e; if (mem_read_value(a, live, e) && ImGui::GetActiveID() != ImGui::GetID("##v")) it.val = live; }
        if (is_cvar && !it.lock && it.live_ok && ImGui::GetActiveID() != ImGui::GetID("##v")) it.val = atof(it.live_str.c_str());
        bool changed = false;
        bool wide_range = (it.maxv - it.minv) > 5000;
        if (it.type == "int") {
            long long v = (long long)it.val, mn = (long long)it.minv, mx = (long long)it.maxv;
            if (wide_range) { long long stp = (long long)std::max(1.0, it.step);
                if (ImGui::InputScalar("##v", ImGuiDataType_S64, &v, &stp, nullptr, "%lld", ImGuiInputTextFlags_EnterReturnsTrue)) changed = true; }
            else changed = ImGui::SliderScalar("##v", ImGuiDataType_S64, &v, &mn, &mx, "%lld");
            if (changed) it.val = (double)std::clamp(v, mn, mx);
        } else {
            double v = it.val, mn = it.minv, mx = it.maxv;
            changed = wide_range ? ImGui::InputDouble("##v", &v, it.step, it.step * 10, "%.3f", ImGuiInputTextFlags_EnterReturnsTrue)
                                 : ImGui::SliderScalar("##v", ImGuiDataType_Double, &v, &mn, &mx, "%.2f");
            if (changed) it.val = std::clamp(v, mn, mx);
        }
        if (changed) { apply(it, "value"); save_state(); }
        if (has_lock) {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, it.lock ? ImVec4(0.76f, 0.11f, 0.15f, 1) : ImGui::GetStyleColorVec4(ImGuiCol_Button));
            if (ImGui::Button(it.lock ? "L" : "-", ImVec2(ImGui::GetFrameHeight(), 0))) { it.lock = !it.lock; save_state(); }
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", it.lock ? tr("Locked: value is held every tick") : tr("Lock this value"));
        }
    } else if (it.type == "button") {
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ctrl_w);
        if (ImGui::Button(tr(a.value("button", "Run")).c_str(), ImVec2(ctrl_w, 0))) apply(it, "press");
    } else if (it.type == "input") {
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ctrl_w);
        ImGui::SetNextItemWidth(ctrl_w - S(60));
        bool enter = ImGui::InputText("##t", it.text, sizeof it.text, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (ImGui::Button(trl("Go##go").c_str(), ImVec2(S(52), 0)) || enter) {
            json a2 = a; std::string cmd = a.value("cmd", "{text}"); size_t p = cmd.find("{text}");
            if (p != std::string::npos) cmd.replace(p, 6, it.text);
            a2["cmd"] = cmd; std::string err; run_action(it, a2, "press", err); it.last_err = err; save_state();
        }
    } else if (it.type == "select") {
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ctrl_w);
        ImGui::SetNextItemWidth(ctrl_w);
        if (ImGui::BeginCombo("##sel", tr(it.text), ImGuiComboFlags_HeightLarge)) {
            static char filter[64] = {};
            if (ImGui::IsWindowAppearing()) { filter[0] = 0; ImGui::SetKeyboardFocusHere(); }
            ImGui::SetNextItemWidth(-1);
            ImGui::InputTextWithHint("##flt", tr("filter..."), filter, sizeof filter);
            const std::string f = lower_utf8(filter);
            for (auto& o : it.options) {
                const std::string lo = lower_utf8(o + " " + tr(o));
                if (!f.empty() && lo.find(f) == std::string::npos) continue;
                if (ImGui::Selectable((std::string(tr(o)) + "##" + o).c_str(), o == it.text)) { strcpy_s(it.text, o.c_str()); save_state(); }
            }
            ImGui::EndCombo();
        }
    } else if (it.type == "text") {
        if (is_mem) { double live; std::string e; ImGui::SameLine(); if (mem_read_value(a, live, e)) ImGui::TextDisabled("%g", live); else ImGui::TextDisabled("--"); }
        if (is_cvar) { ImGui::SameLine(); ImGui::TextDisabled("%s", it.live_ok ? it.live_str.c_str() : "--"); }
    }
    if (!it.desc.empty()) { ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kDim)); ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x - S(70)); ImGui::TextUnformatted(tr(it.desc.c_str())); ImGui::PopTextWrapPos(); ImGui::PopStyleColor(); }
    ImGui::Dummy(ImVec2(0, S(1)));
    {   const ImVec2 row_p1(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x + S(5), ImGui::GetCursorScreenPos().y - S(3));
        row_dl->ChannelsSetCurrent(0);
        const bool hov = ImGui::IsMouseHoveringRect(ImVec2(row_p0.x - S(7), row_p0.y - S(4)), row_p1);
        row_dl->AddRectFilledMultiColor(ImVec2(row_p0.x - S(7), row_p0.y - S(4)), row_p1, ui::rgb(hov ? 0x22231F : 0x16171A, .92f), ui::rgb(hov ? 0x1A1B1E : 0x101114, .80f), ui::rgb(hov ? 0x1A1B1E : 0x101114, .80f), ui::rgb(hov ? 0x22231F : 0x16171A, .92f));
        row_dl->AddRect(ImVec2(row_p0.x - S(7), row_p0.y - S(4)), row_p1, ui::rgb(hov ? ui::kGold : ui::kLine, hov ? .45f : .7f));
        if (it.type == "toggle" && it.on) row_dl->AddRectFilled(ImVec2(row_p0.x - S(7), row_p0.y - S(4)), ImVec2(row_p0.x - S(4), row_p1.y), ui::rgb(ui::kGold));
        row_dl->ChannelsMerge(); }
    ImGui::Dummy(ImVec2(0, S(2)));
    ImGui::PopID();
}

// Info page: language (lang\<code>.json) and the key that opens the panel. Both are saved in config.json.
extern std::atomic<int> g_blockVk, g_counterVk;   // engine.cpp
// name of any key or mouse button ("Right mouse button", "F", "Space"...)
static std::string vk_name(int vk) {
    switch (vk) {
    case VK_LBUTTON: return tr("Left mouse button");   case VK_RBUTTON: return tr("Right mouse button");
    case VK_MBUTTON: return tr("Middle mouse button"); case VK_XBUTTON1: return tr("Mouse button 4"); case VK_XBUTTON2: return tr("Mouse button 5");
    }
    UINT sc = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    switch (vk) { case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
                  case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: sc |= 0x100; break; }
    char b[64] = {};
    if (sc && GetKeyNameTextA((LONG)(sc << 16), b, sizeof b) > 0) return b;
    sprintf_s(b, "key %d", vk); return b;
}
// 1.0.12: a "press a key" button. Waits until every mouse button is up (the click that started it), then takes the next
// key or (mouse = true) mouse button. Esc cancels. Returns true when vk changed.
static bool key_capture(const char* id, int& vk, bool mouse) {
    static std::string waitingFor; static ULONGLONG since = 0; static bool armed = false;
    const bool waiting = waitingFor == id;
    const std::string cap = waiting ? std::string(tr("Press a key... (Esc cancels)")) : vk_name(vk);
    if (ImGui::Button((cap + "##" + id).c_str(), ImVec2(S(260), 0)) && !waiting) { waitingFor = id; since = GetTickCount64(); armed = false; return false; }
    if (!waiting) return false;
    const int mb[] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
    if (!armed) { bool any = false; for (int m : mb) any |= (GetAsyncKeyState(m) & 0x8000) != 0; if (!any && GetTickCount64() - since > 150) armed = true; return false; }
    if (GetTickCount64() - since > 10000) { waitingFor.clear(); return false; }
    for (int k = 1; k < 256; ++k) {
        const bool isMouse = k == VK_LBUTTON || k == VK_RBUTTON || k == VK_MBUTTON || k == VK_XBUTTON1 || k == VK_XBUTTON2;
        if (isMouse && !mouse) continue;
        if (k == VK_CANCEL || k == 0x07 || k == VK_SHIFT || k == VK_CONTROL || k == VK_MENU || (k >= VK_LSHIFT && k <= VK_RMENU) || k == VK_LWIN || k == VK_RWIN) continue;
        if (!(GetAsyncKeyState(k) & 0x8000)) continue;
        waitingFor.clear();
        if (k == VK_ESCAPE) return false;
        if (k == vk) return false;
        vk = k; return true;
    }
    return false;
}

void draw_language_settings() {
    section_header("Language");
    {   const std::string cur = lang_code(); std::string cur_name = cur;
        for (auto& l : lang_list()) if (l.code == cur) cur_name = l.name;
        ImGui::SetNextItemWidth(S(240));
        if (ImGui::BeginCombo("##lang", cur_name.c_str())) {
            for (auto& l : lang_list()) if (ImGui::Selectable((l.name + "##" + l.code).c_str(), l.code == cur)) { lang_request(l.code); break; }
            ImGui::EndCombo();
        }
        ImGui::SameLine(); if (ImGui::Button(trl("Reload languages##lr").c_str())) lang_request(cur);
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextDisabled("%s", tr("Translations are text files in the trainer's lang folder. Anyone can add or correct one: see lang\\README.txt."));
        ImGui::PopTextWrapPos(); }
    section_header("Panel key");
    {   static bool waiting = false; static ULONGLONG since = 0;
        ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(tr("Open / close the trainer")); ImGui::SameLine(S(240));
        const std::string cap = waiting ? std::string(tr("Press a key... (Esc cancels)")) : panel_key_name();
        if (ImGui::Button((cap + "##panelkey").c_str(), ImVec2(S(260), 0)) && !waiting) { waiting = true; since = GetTickCount64(); }
        if (waiting && GetTickCount64() - since > 250) {          // skip the click that started it
            for (int vk = 8; vk < 256; ++vk) {
                if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2) continue;
                if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_LWIN || vk == VK_RWIN) continue;
                if (!(GetAsyncKeyState(vk) & 0x8000)) continue;
                waiting = false;
                if (vk != VK_ESCAPE) { g_cfg.toggle_key = vk; save_config(); log("[panel] panel key set to %s (%d)", panel_key_name().c_str(), vk); }
                break;
            }
            if (GetTickCount64() - since > 10000) waiting = false;
        }
        ImGui::SameLine(); if (ImGui::Button(trl("Reset##panelkey_reset").c_str())) { g_cfg.toggle_key = VK_INSERT; save_config(); waiting = false; }
        // 1.0.12 (Nexus, kaph33n): the controller combo can be changed or switched off (block + lock-on hit LB + Down in fights)
        ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(tr("Controller")); ImGui::SameLine(S(240));
        const char* combos[] = { "LB + D-pad Down", "LB + RB + D-pad Down", "Back + D-pad Down", "Off" };
        ImGui::SetNextItemWidth(S(260));
        if (ImGui::BeginCombo("##padcombo", tr(combos[std::clamp(g_cfg.pad_combo, 0, 3)]))) {
            for (int i = 0; i < 4; ++i) if (ImGui::Selectable(tr(combos[i]), g_cfg.pad_combo == i)) { g_cfg.pad_combo = i; save_config(); log("[panel] controller combo set to %s", combos[i]); }
            ImGui::EndCombo();
        }
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextDisabled("%s", tr("The controller buttons that open and close the trainer. Pick another combo if you open it by accident in fights, or Off. Start also closes it."));
        ImGui::PopTextWrapPos(); }
    section_header("Combat keys");
    {   ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(tr("Block (auto parry)")); ImGui::SameLine(S(240));
        if (key_capture("blockvk", g_cfg.block_vk, true)) { g_blockVk = g_cfg.block_vk; save_config(); log("[panel] block key set to %s (%d)", vk_name(g_cfg.block_vk).c_str(), g_cfg.block_vk); }
        ImGui::SameLine(); if (ImGui::Button(trl("Reset##blockvk_reset").c_str())) { g_cfg.block_vk = VK_RBUTTON; g_blockVk = VK_RBUTTON; save_config(); }
        ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(tr("Attack (auto counter)")); ImGui::SameLine(S(240));
        if (key_capture("attackvk", g_cfg.attack_vk, true)) { g_counterVk = g_cfg.attack_vk; save_config(); log("[panel] attack key set to %s (%d)", vk_name(g_cfg.attack_vk).c_str(), g_cfg.attack_vk); }
        ImGui::SameLine(); if (ImGui::Button(trl("Reset##attackvk_reset").c_str())) { g_cfg.attack_vk = VK_LBUTTON; g_counterVk = VK_LBUTTON; save_config(); }
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextDisabled("%s", tr("Auto parry and Auto counter press these for you. Set them to the keys you use for block and attack in the game's controls (keyboard and mouse)."));
        ImGui::PopTextWrapPos(); }
}

void draw_public_info();   // src/public_info.cpp
static void draw_item(Item& it);
// Settings page: language, panel key, the panel.json "settings" tabs (Display...), look, then about / support
static void draw_bridge_tab() {
    draw_language_settings();
    for (auto& t : g_tabs) if (t.settings) for (auto& sec : t.sections) {
        bool any = false; for (auto& it : sec.items) { (void)it; any = true; break; }
        if (!any) continue;
        if (!sec.name.empty()) section_header(sec.name.c_str());
        for (auto& it : sec.items) draw_item(it);
    }
    section_header("Look");   // painted skin (bin\skin, tools\make_skin_crimson.py) or the classic panel
    {   bool cl = sk::g_classic;
        if (toggle_switch("##classic", &cl)) sk::set_classic(cl);
        ImGui::SameLine(); ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(tr("Classic look"));
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Off: the painted Crimson Desert panel. On: the plain panel."));
        if (!sk::g_classic && !sk::g_ok) ImGui::TextDisabled("%s", tr("No usable skin in the skin folder - the classic look is shown."));
        else if (!sk::g_classic && !sk::g_probe_ok) ImGui::TextDisabled("%s", tr("The painted panel needs one game restart - classic look until then.")); }
    if (PUB_LOOK) { section_header("About & support"); draw_public_info(); return; }
    section_header("Dev link");
    json st = overlay_status();
    ImGui::Text("Endpoint"); ImGui::SameLine(S(160)); ImGui::TextDisabled("http://127.0.0.1:%d/cmd", g_cfg.port);
    ImGui::Text("Game build"); ImGui::SameLine(S(160)); ImGui::TextDisabled("%s", game_build_id().c_str());
    ImGui::Text("Game base"); ImGui::SameLine(S(160)); ImGui::TextDisabled("%s", hexstr(game_base()).c_str());
    ImGui::Text("Main thread ticks"); ImGui::SameLine(S(160)); ImGui::TextDisabled("%llu", (unsigned long long)main_ticks());
    ImGui::Text("Console"); ImGui::SameLine(S(160));
    ImGui::TextDisabled("%s", false ? "mapped" : "not mapped yet");
    section_header("Update status");   // Crimson Bridge: self-heal after game updates (src/heal.cpp)
    heal_draw_status();
    section_header("Panel");
    if (ImGui::Button("Reload panel.json", ImVec2(S(180), 0))) panel_reload();
    ImGui::SameLine(); ImGui::TextDisabled("%s", g_load_msg.c_str());
    if (ImGui::Button("Capture frame", ImVec2(S(180), 0))) {
        std::string p = g_cfg.root + "\\captures\\frame.png";
        std::thread([p]() { request_capture(p, true, 5000); }).detach();
    }
    section_header("Log");
    ImGui::BeginChild("##log", ImVec2(0, 0), ImGuiChildFlags_Borders);
    for (auto& l : log_tail(120)) ImGui::TextUnformatted(l.c_str());
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4) ImGui::SetScrollHereY(1.f);
    ImGui::EndChild();
}

static void draw_console_tab() {
    section_header("Console");
    ImGui::TextDisabled(false ? "Runs CryEngine console commands and cvars."
                                                      : "Console not mapped yet.");
    ImGui::SetNextItemWidth(-S(70));
    bool enter = ImGui::InputText("##con", g_console_line, sizeof g_console_line, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if ((ImGui::Button("Run", ImVec2(S(60), 0)) || enter) && g_console_line[0]) {
        std::string cmd = g_console_line;
        g_console_hist.push_back(cmd);
        post_main([cmd]() { console_exec(cmd); });
        g_console_line[0] = 0;
        ImGui::SetKeyboardFocusHere(-1);
    }
    ImGui::BeginChild("##hist", ImVec2(0, 0), ImGuiChildFlags_Borders);
    for (auto it = g_console_hist.rbegin(); it != g_console_hist.rend(); ++it) {
        if (ImGui::Selectable(it->c_str())) strcpy_s(g_console_line, it->c_str());
    }
    ImGui::EndChild();
}

// ------------------------------------------------------------------ skinned window (frame, tabs, title, rows, status band)
// 11-10 resize (RipXic): drag the corner/edges. The window HEIGHT sets the scale K (text, plates, tabs all follow); the
// width is at least the art's width at that scale, and any extra width stretches the frame sideways (frame_top /
// frame_bot, each at a plain column measured by the cutter) - the rows get longer, the art never squashes.
struct SkinSizeRule { float rw, h0, kmin, kmax, wmax; };
static SkinSizeRule g_size_rule{};
static void skin_size_cb(ImGuiSizeCallbackData* d) {
    const SkinSizeRule& r = *(const SkinSizeRule*)d->UserData;
    const float k = std::clamp(d->DesiredSize.y / r.h0, r.kmin, r.kmax);
    d->DesiredSize.y = k * r.h0;
    d->DesiredSize.x = std::clamp(d->DesiredSize.x, r.rw * k, std::max(r.rw * k, r.wmax));
}
static bool panel_draw_skin(bool* visible) {
    using namespace sk;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float RW = LN("ref_w", 1122), H0 = LN("design_h", 1560);
    const float kmax = ds.y * 0.98f / H0, kmin = std::min(kmax, 0.40f);
    const float kdef = std::min(0.70f * g_ui_scale, ds.y * 0.95f / H0);             // default: ~70 % of the art (scaled by the UI)
    const float wdef = std::min(ds.x * .9f, RW * kdef * LN("default_wide", 1.25f));  // and a bit longer to the right than the art
    ImGui::SetNextWindowSize(ImVec2(wdef, H0 * kdef), ImGuiCond_Once);
    ImGui::SetNextWindowPos(ImVec2(S(60), std::max(0.f, (ds.y - H0 * kdef) * .5f)), ImGuiCond_FirstUseEver);
    g_size_rule = { RW, H0, kmin, kmax, ds.x };
    ImGui::SetNextWindowSizeConstraints(ImVec2(RW * kmin, H0 * kmin), ImVec2(ds.x, H0 * kmax), skin_size_cb, &g_size_rule);
    ui::theme_push();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleColor(ImGuiCol_ResizeGrip, IM_COL32(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_ResizeGripHovered, rgb_(kRed, .5f));
    ImGui::PushStyleColor(ImGuiCol_ResizeGripActive, rgb_(kRedHi, .7f));
    ImGui::PushFont(g_font_body);
    // new id "##crimson_skin3" (11-10 resize): the wider default size applies (ImGuiCond_Once sticks per id)
    const bool open = ImGui::Begin("##crimson_skin3", visible, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBackground |
                                                               ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(2);
    if (!open) { ImGui::End(); ImGui::PopFont(); ImGui::PopStyleColor(3); ui::theme_pop(); return true; }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    const float x1 = wp.x + ws.x, y1 = wp.y + ws.y;
    K = std::clamp(ws.y / H0, kmin, std::max(kmin, kmax));          // the window height sets the scale
    const float dx = std::max(0.f, ws.x - RW * K);                   // extra width beyond the art (stretched sideways)
    bool framed;
    if (g_p.count("frame_top") && g_p.count("frame_bot")) {
        const float sy = wp.y + L("split_y", 270);
        framed = draw(dl, "frame_top", wp, ImVec2(x1, sy));
        framed = draw(dl, "frame_bot", ImVec2(wp.x, sy), ImVec2(x1, y1)) && framed;
    } else framed = draw(dl, "frame", wp, ImVec2(x1, y1));          // older skin folder: height-only frame
    if (!framed) { ImGui::End(); ImGui::PopFont(); ImGui::PopStyleColor(3); ui::theme_pop(); g_probe_ok = false; return false; }

    // window buttons (both hide the panel, like Insert) - right of the top stretch column, so they move with the extra width
    if (g_lay.contains("winbtns") && g_lay["winbtns"].is_array() && g_lay["winbtns"].size() == 4) {
        const float bx0 = g_lay["winbtns"][0].get<float>() * K + dx, by0 = g_lay["winbtns"][1].get<float>() * K, bx1 = g_lay["winbtns"][2].get<float>() * K + dx, by1 = g_lay["winbtns"][3].get<float>() * K;
        const float half = (bx1 - bx0) * .5f;
        for (int i = 0; i < 2; ++i) {
            ImGui::SetCursorScreenPos(ImVec2(wp.x + bx0 + i * half, wp.y + by0));
            ImGui::PushID(i);
            if (ImGui::InvisibleButton("##wb", ImVec2(half, by1 - by0))) *visible = false;
            if (ImGui::IsItemHovered()) { dl->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), IM_COL32(255, 255, 255, 22), 3 * K); ImGui::SetTooltip("%s (%s)", tr("Hide"), panel_key_name().c_str()); }
            ImGui::PopID();
        }
    }

    // pages: panel.json tabs, then the built-in pages (same order / indices as the classic panel)
    const int ntab = vis_tabs(), total = ntab + 5;
    if (g_tab >= total) g_tab = 0;
    if (!ImGui::IsAnyItemActive()) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) g_tab = (g_tab + total - 1) % total;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) g_tab = (g_tab + 1) % total;
    }
    auto page_name = [&](int i) -> std::string { return i < ntab ? g_tabs[i].name : (i == total - 5 ? "Items" : i == total - 4 ? "Skills" : i == total - 3 ? "Camp" : i == total - 2 ? "Guard" : kLastPageName); };
    {   const float x = wp.x + L("tabs_x", 47), y0 = wp.y + L("tabs_y", 296), limit = y1 - L("tabs_bottom_from_bottom", 536) - 4 * K;
        const float room = std::max(10.f, limit - y0);
        const float minstep = 40 * K;   // 11-10 polish: 15 pages fit without scrolling at the default size (design_h 1460)
        const float step = std::max(minstep, std::min(L("tab_step", 73), room / std::max(1, total)));
        const float th = std::min(size("tab").y, step - 5 * K), f = th / std::max(1.f, size("tab").y);
        const float content_h = step * total, maxscroll = std::max(0.f, content_h - room);
        if (maxscroll > 0 && ImGui::IsMouseHoveringRect(ImVec2(x, y0), ImVec2(x + size("tab").x, limit)) && ImGui::GetIO().MouseWheel != 0.f)
            g_tab_scroll -= ImGui::GetIO().MouseWheel * step;
        g_tab_scroll = std::clamp(g_tab_scroll, 0.f, maxscroll);
        const json map = g_lay.value("tab_icon_map", json::object());
        dl->PushClipRect(ImVec2(x - 4 * K, y0 - 2 * K), ImVec2(x + size("tab_active").x + 4 * K, limit + 2 * K), true);
        for (int i = 0; i < total; ++i) {
            const bool sel = g_tab == i;
            const float ty = y0 + i * step - g_tab_scroll;
            if (ty + th < y0 - 1 || ty > limit + 1) continue;
            const std::string name = upper(page_name(i)), shown = upper(tr(page_name(i)));   // icon map: English
            const ImVec2 ts(sel ? size("tab_active").x : size("tab").x, th);
            const ImVec2 a(x, ty);
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(i);
            const bool clicked = ImGui::InvisibleButton("##tab", ts) && ImGui::IsMouseHoveringRect(ImVec2(x, y0), ImVec2(x + ts.x, limit));
            const bool hv = ImGui::IsItemHovered();
            ImGui::PopID();
            if (clicked) g_tab = i;
            draw(dl, sel ? "tab_active" : "tab", a, ImVec2(a.x + ts.x, a.y + ts.y), hv && !sel ? IM_COL32(255, 255, 255, 255) : IM_COL32(232, 232, 232, 255));
            float tx = 24 * K;
            const std::string ic = map.value(name, std::string());
            const float isz = std::min(th * .84f, 48 * K);   // 11-10 polish: bigger icons
            if (!ic.empty()) {
                const std::string piece = "ico_" + ic;
                draw(dl, piece.c_str(), ImVec2(a.x + L("tab_icon_x", 24), a.y + (th - isz) * .5f), ImVec2(a.x + L("tab_icon_x", 24) + isz, a.y + (th + isz) * .5f),
                     sel ? rgb_(0xFFF4E0) : hv ? rgb_(kCream) : rgb_(0xD8CBB0));
                tx = L("tab_icon_x", 24) + isz + 14 * K;
            }
            (void)f;
            text(dl, g_font_skin, std::min(30 * K, th * .56f), ImVec2(a.x + tx, a.y), ImVec2(a.x + ts.x - 12 * K, a.y + ts.y),
                 sel ? rgb_(0xFFF4E0) : hv ? rgb_(0xFFFFFF) : rgb_(kCream), shown.c_str(), 0.f);   // 11-10 polish: bigger tab text
        }
        dl->PopClipRect();
        if (maxscroll > 0) {   // more pages than room: little arrows hint that the column scrolls
            if (g_tab_scroll > 0) dl->AddTriangleFilled(ImVec2(x + size("tab").x * .5f - 8 * K, y0 + 2 * K), ImVec2(x + size("tab").x * .5f + 8 * K, y0 + 2 * K), ImVec2(x + size("tab").x * .5f, y0 - 8 * K), rgb_(kCream, .8f));
            if (g_tab_scroll < maxscroll) dl->AddTriangleFilled(ImVec2(x + size("tab").x * .5f - 8 * K, limit - 2 * K), ImVec2(x + size("tab").x * .5f + 8 * K, limit - 2 * K), ImVec2(x + size("tab").x * .5f, limit + 8 * K), rgb_(kCream, .8f));
        }
    }

    // page title on the plate
    if (g_lay.contains("title_box") && g_lay["title_box"].is_array() && g_lay["title_box"].size() == 4) {
        const ImVec2 a(wp.x + g_lay["title_box"][0].get<float>() * K, wp.y + g_lay["title_box"][1].get<float>() * K);
        const ImVec2 b(wp.x + g_lay["title_box"][2].get<float>() * K + dx, wp.y + g_lay["title_box"][3].get<float>() * K);   // plate grows with dx
        const std::string title = upper(tr(page_name(g_tab)));
        float px = 46 * K; const float tw = text_w(g_font_skin_big, px, title.c_str()); if (tw > b.x - a.x) px *= (b.x - a.x) / tw;
        text(dl, g_font_skin_big, px, a, b, rgb_(0xEEDCBC), title.c_str());
    }

    // content: search line + the page, in a transparent child clipped to the content box
    const float cx = wp.x + L("content_x", 322), cy = wp.y + L("content_y", 374), cx1 = x1 - L("content_right_from_right", 67), cy1 = y1 - L("content_bottom_from_bottom", 177);
    ImGui::SetCursorScreenPos(ImVec2(cx, cy));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(0, 0, 0, 60)); ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, rgb_(kRed, .55f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, rgb_(kRed, .8f)); ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, rgb_(kRedHi));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8 * K, 6 * K));
    ImGui::BeginChild("##skc", ImVec2(cx1 - cx, cy1 - cy), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
    ImGui::SetWindowFontScale(std::clamp(K / std::max(0.1f, 0.62f * g_ui_scale), 0.55f, 1.6f));   // 11-10 resize: ImGui text in the page follows the window size
    if (g_tab < ntab) {
        {   ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(18, 14, 12, 220)); ImGui::PushStyleColor(ImGuiCol_Border, rgb_(kRed, .45f));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.f);
            ImGui::SetNextItemWidth(-1);   // 11-10 polish: full width (was a small box on the right with empty space beside it)
            ImGui::InputTextWithHint("##search", tr("Search options..."), g_search, sizeof g_search);
            ImGui::PopStyleVar(); ImGui::PopStyleColor(2); }
        if (_stricmp(g_tabs[g_tab].name.c_str(), "Home") == 0 && !g_search[0]) draw_home_tab();
        if (_stricmp(g_tabs[g_tab].name.c_str(), "Favorites") == 0) draw_favorites_tab();
        for (auto& s : g_tabs[g_tab].sections) {
            bool any = false; for (auto& it : s.items) if (matches(it)) { any = true; break; }
            if (!any) continue;
            if (!s.name.empty()) section_header(s.name.c_str());
            for (auto& it : s.items) if (matches(it)) draw_item(it);
        }
        if (_stricmp(g_tabs[g_tab].name.c_str(), "Travel") == 0) draw_places_section();   // Crimson Bridge: places.cpp
        if (_stricmp(g_tabs[g_tab].name.c_str(), "Appearance") == 0) draw_appearance_page();   // transmog.cpp: looks + dye
        if (g_tabs.empty()) ImGui::TextDisabled("%s", g_load_msg.c_str());
    } else if (g_tab == total - 5) draw_item_creator();
    else if (g_tab == total - 4) draw_skills_tab();
    else if (g_tab == total - 3) draw_camp_tab();
    else if (g_tab == total - 2) draw_guard_tab();
    else draw_bridge_tab();
    ImGui::Dummy(ImVec2(0, 10 * K));
    ImGui::EndChild();
    ImGui::PopStyleVar(); ImGui::PopStyleColor(4);

    // status display + version plate, both baked into the bottom band
    {   const ImVec2 a(wp.x + L("status_x", 364), y1 - L("status_y0_from_bottom", 130)), b(wp.x + L("status_right", 748), y1 - L("status_y1_from_bottom", 72));
        const bool linked = game_base() != 0, saving = tx_active();
        const uint32_t col = !linked ? kGreyT : saving ? kAmberT : kGreen;
        const char* t = !linked ? tr("WAITING FOR GAME") : saving ? tr("GUARD: SAVING") : tr("TRAINER ACTIVE");
        const float r = (b.y - a.y) * .5f - 3 * K; const ImVec2 c(a.x + r + 4 * K, (a.y + b.y) * .5f);
        dl->AddCircle(c, r, rgb_(col), 0, 3.5f * K);
        if (linked && !saving) { dl->PathLineTo(ImVec2(c.x - r * .45f, c.y)); dl->PathLineTo(ImVec2(c.x - r * .1f, c.y + r * .4f)); dl->PathLineTo(ImVec2(c.x + r * .5f, c.y - r * .38f)); dl->PathStroke(rgb_(col), 0, 4.f * K); }
        else dl->AddCircleFilled(c, r * .3f, rgb_(col));
        float px = 36 * K; const float avail = b.x - (c.x + r + 16 * K), tw = text_w(g_font_skin_big, px, t); if (tw > avail) px *= avail / tw;
        text(dl, g_font_skin_big, px, ImVec2(c.x + r + 16 * K, a.y), b, rgb_(col), t, 0.f);
    }
    {   const ImVec2 a(wp.x + L("version_x0", 956) + dx, y1 - L("version_y0_from_bottom", 120)), b(wp.x + L("version_x1", 1046) + dx, y1 - L("version_y1_from_bottom", 76));
        const std::string v = std::string("v") + kVersion;
        float px = 30 * K; const float tw = text_w(g_font_skin, px, v.c_str()); if (tw > b.x - a.x) px *= (b.x - a.x) / tw;
        text(dl, g_font_skin, px, a, b, rgb_(0xE8DEC8), v.c_str()); }

    ImGui::End();
    ImGui::PopFont();
    ImGui::PopStyleColor(3);
    ui::theme_pop();
    return true;
}

bool transmog_page_draw(bool* visible);   // transmog.cpp: game-style Transmog page (draws instead of the trainer window)
void panel_draw(bool* visible) {
    if (transmog_page_draw(visible)) return;
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    if (sk::on() && panel_draw_skin(visible)) return;   /* SKIN_2026_11_10 painted skin; false = host can't draw it yet */
    { const ImVec2 ds = ImGui::GetIO().DisplaySize;   // bigger: ~62% x 86% of the screen, never below the old size
      ImGui::SetNextWindowSize(ImVec2(std::max(S(1060), std::min(ds.x * 0.62f, S(1900))), std::max(S(760), ds.y * 0.86f)), ImGuiCond_Once); }
    ImGui::SetNextWindowPos(ImVec2(S(60), S(70)), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(S(460), S(360)), ImVec2(S(2600), S(1600)));
    ui::theme_push();
    ImGui::PushFont(g_font_body);
    if (!ImGui::Begin("##wolcen_bridge", visible, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse)) { ImGui::End(); ImGui::PopFont(); ui::theme_pop(); return; }

    // ---- header
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    dl->AddRectFilledMultiColor(wp, ImVec2(wp.x + ws.x, wp.y + ws.y), ui::rgb(ui::kInk, .55f), ui::rgb(ui::kInk, .25f), ui::rgb(ui::kInk, .25f), ui::rgb(ui::kInk, .55f));
    dl->AddLine(ImVec2(wp.x, wp.y + 1), ImVec2(wp.x + ws.x, wp.y + 1), ui::rgb(ui::kGold, .8f), S(1.5f));
    ui::gold_frame(dl, ImVec2(wp.x + 1, wp.y + 1), ImVec2(wp.x + ws.x - 1, wp.y + ws.y - 1), 1.f, .5f);
    {   // two-tone title + status pills
        std::string t1 = g_title, t2; size_t sp = g_title.find(' '); if (sp != std::string::npos) { t1 = g_title.substr(0, sp); t2 = g_title.substr(sp + 1); }
        ui::brand(t1.c_str(), t2.c_str(), PUB_LOOK ? "BY RIPXIC  /  BETA" : "BY RIPXIC  /  BETA");
        const std::string bid = game_build_id(); const std::string ver = bid.substr(0, bid.find('|'));
        char vb[128]; sprintf_s(vb, tr("Game %s"), ver.c_str());
        ui::pill(game_base() ? tr("Game found") : tr("Game not found"), game_base() ? ui::kGreen : ui::kAmber); ImGui::SameLine(0, S(6));
        ui::pill(tx_active() ? tr("Guard: saving") : tr("Guard ready"), tx_active() ? ui::kAmber : ui::kGreen); ImGui::SameLine(0, S(6));
        ui::pill(vb, ui::kCyan);
    }
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - S(28));
    if (ImGui::Button("X", ImVec2(S(28), 0))) *visible = false;
    ImGui::Dummy(ImVec2(0, 2));

    // ---- body: tab rail + content
    float rail = S(176.f), footer = ImGui::GetFrameHeightWithSpacing() + 6;
    {   // Crimson Bridge: controller tab switching
        const int total_ = vis_tabs() + 5;
        if (!ImGui::IsAnyItemActive()) {
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) g_tab = (g_tab + total_ - 1) % total_;
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) g_tab = (g_tab + 1) % total_;
        }
    }
    ImGui::BeginChild("##rail", ImVec2(rail, -footer), ImGuiChildFlags_Borders);
    const int ntab = vis_tabs(), total = ntab + 5;
    for (int i = 0; i < total; ++i) {
        std::string name = i < ntab ? g_tabs[i].name : (i == total - 5 ? "Items" : i == total - 4 ? "Skills" : i == total - 3 ? "Camp" : i == total - 2 ? "Guard" : kLastPageName);
        bool sel = g_tab == i;
        if (i == ntab) { ImGui::Dummy(ImVec2(0, S(4))); ui::gold_rule(.3f); }
        ImGui::PushID(i);
        {   const ImVec2 p = ImGui::GetCursorScreenPos(); const float w = ImGui::GetContentRegionAvail().x, h = ImGui::GetFrameHeight() + S(8);
            if (ImGui::InvisibleButton("##nav", ImVec2(w, h))) g_tab = i;
            const bool hov = ImGui::IsItemHovered(); ImDrawList* nd = ImGui::GetWindowDrawList();
            if (sel) { nd->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + h), ui::rgb(ui::kGold, .22f), ui::rgb(ui::kGold, .02f), ui::rgb(ui::kGold, .02f), ui::rgb(ui::kGold, .22f));
                       nd->AddRectFilled(p, ImVec2(p.x + S(3), p.y + h), ui::rgb(ui::kGold));
                       ui::gold_frame(nd, p, ImVec2(p.x + w - 1, p.y + h - 1), 1.f, .55f); }
            else if (hov) nd->AddRectFilled(p, ImVec2(p.x + w, p.y + h), ui::rgb(0xFFFFFF, .04f));
            const std::string up = upper_utf8(tr(name));
            const ImVec2 ts = ImGui::CalcTextSize(up.c_str());
            nd->AddText(ImVec2(p.x + S(14), p.y + (h - ts.y) * .5f), sel ? ui::rgb(ui::kGoldHi) : hov ? ui::rgb(ui::kBone) : ui::rgb(ui::kDim), up.c_str()); }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##content", ImVec2(0, -footer), ImGuiChildFlags_Borders);
    if (g_tab < ntab) {
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##search", tr("Search..."), g_search, sizeof g_search);
        ui::page_title(tr(g_tabs[g_tab].name.c_str()));
        if (_stricmp(g_tabs[g_tab].name.c_str(), "Home") == 0 && !g_search[0]) draw_home_tab();
        if (_stricmp(g_tabs[g_tab].name.c_str(), "Favorites") == 0) draw_favorites_tab();
        for (auto& s : g_tabs[g_tab].sections) {
            bool any = false; for (auto& it : s.items) if (matches(it)) { any = true; break; }
            if (!any) continue;
            if (!s.name.empty()) section_header(s.name.c_str());
            for (auto& it : s.items) if (matches(it)) draw_item(it);
        }
        if (_stricmp(g_tabs[g_tab].name.c_str(), "Travel") == 0) draw_places_section();   // Crimson Bridge: places.cpp
        if (_stricmp(g_tabs[g_tab].name.c_str(), "Appearance") == 0) draw_appearance_page();   // transmog.cpp: looks + dye
    } else if (g_tab == total - 5) draw_item_creator();
    else if (g_tab == total - 4) draw_skills_tab();
    else if (g_tab == total - 3) draw_camp_tab();
    else if (g_tab == total - 2) draw_guard_tab();
    else draw_bridge_tab();
    ImGui::EndChild();

    // ---- footer
    auto dot = [](bool good) {
        ImVec2 p = ImGui::GetCursorScreenPos(); float h = ImGui::GetFrameHeight();
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 5, p.y + h * 0.5f), 4.f, good ? IM_COL32(0x5f, 0xd3, 0x8c, 255) : IM_COL32(0xf2, 0xb5, 0x44, 255));
        ImGui::Dummy(ImVec2(12, h)); ImGui::SameLine();
    };
    ImGui::AlignTextToFramePadding();
    if (!PUB_LOOK) { dot(true); ImGui::TextDisabled("DEV LINK :%d", g_cfg.port); ImGui::SameLine(0, 18); }   // dev build only
    dot(game_base() != 0); ImGui::TextDisabled("%s", tr("GAME")); ImGui::SameLine(0, 18);
    dot(!tx_active()); ImGui::TextDisabled("%s", tx_active() ? tr("GUARD: COMMIT") : tr("GUARD"));
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - S(140)); ImGui::TextDisabled("%s  %s", upper_utf8(panel_key_name()).c_str(), tr("hide"));
    ImGui::End();
    ImGui::PopFont();
    ui::theme_pop();
}

static Item* find_item(const std::string& id) {
    for (auto& t : g_tabs) for (auto& s : t.sections) for (auto& it : s.items) if (it.id == id) return &it;
    return nullptr;
}

// ------------------------------------------------------------------ AI access
json panel_show(bool visible, const std::string& tab) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    if (!tab.empty()) {
        const int ntab = vis_tabs(), total = ntab + 5; int found = -1;
        for (int i = 0; i < ntab; ++i) if (_stricmp(g_tabs[i].name.c_str(), tab.c_str()) == 0) found = i;
        if (_stricmp(tab.c_str(), "Item Creator") == 0 || _stricmp(tab.c_str(), "Items") == 0) found = total - 5;
        if (_stricmp(tab.c_str(), "Skills") == 0) found = total - 4;
        if (_stricmp(tab.c_str(), "Camp") == 0) found = total - 3;
        if (_stricmp(tab.c_str(), "Guard") == 0) found = total - 2;
        if (_stricmp(tab.c_str(), "Settings") == 0 || _stricmp(tab.c_str(), "Bridge") == 0 || _stricmp(tab.c_str(), "Info") == 0 ||
            _stricmp(tab.c_str(), "Overlay") == 0) found = total - 1;
        if (found < 0) return fail("NO_TAB", "No tab '" + tab + "'");
        g_tab = found;
    }
    overlay_set_visible(visible);
    return ok({ {"visible", visible}, {"tab", g_tab} });
}

json panel_public_look(bool on) { g_pubLook = on; json r = panel_reload(); return ok({ {"public_look", on}, {"reload", r} }); }

json panel_state() {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    json arr = json::array();
    for (auto& t : g_tabs) for (auto& s : t.sections) for (auto& it : s.items) {
        json r = { {"id", it.id}, {"tab", t.name}, {"section", s.name}, {"label", it.label}, {"type", it.type} };
        if (it.type == "toggle") r["on"] = it.on;
        if (it.type == "int" || it.type == "float") {
            double live; std::string e;
            if (it.action.value("kind", "") == "mem" && mem_read_value(it.action, live, e)) r["live"] = live;
            r["value"] = it.val; r["lock"] = it.lock;
        }
        if (!it.last_err.empty()) r["error"] = it.last_err;
        arr.push_back(r);
    }
    return ok({ {"title", g_title}, {"items", arr}, {"visible", overlay_visible()} });
}

json panel_set(const std::string& id, const json& value) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    for (auto& t : g_tabs) for (auto& s : t.sections) for (auto& it : s.items) {
        if (it.id != id) continue;
        if (it.type == "toggle") { it.on = value.is_boolean() ? value.get<bool>() : !it.on; apply(it, it.on ? "on" : "off"); }
        else if (it.type == "int" || it.type == "float") {
            if (value.is_object()) { if (value.contains("lock")) it.lock = value["lock"].get<bool>(); if (value.contains("value")) { it.val = value["value"].get<double>(); apply(it, "value"); } }
            else { it.val = value.get<double>(); apply(it, "value"); }
        }
        else if (it.type == "button") apply(it, "press");
        else if ((it.type == "input" || it.type == "select") && value.is_string()) { strcpy_s(it.text, value.get<std::string>().c_str()); }
        save_state();
        if (!it.last_err.empty()) return fail("ACTION_FAILED", it.last_err);
        return ok({ {"id", id} }, "applied");
    }
    return fail("NO_ITEM", "No panel item with id '" + id + "' (PANEL.STATE lists ids).");
}

} // namespace wb
