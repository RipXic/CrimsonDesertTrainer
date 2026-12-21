// Crimson Desert Trainer
// Shared declarations for the in-game hook DLL (Crimson Desert, DX12).
// Built on the Wolcen Bridge core (namespace wb kept so tools/wb.ps1 and the panel engine carry over).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include <mutex>
#include <atomic>
#include "json.hpp"
#include "version.h"

using json = nlohmann::json;

// Public release = the trainer only (build_public.bat sets WB_PUBLIC=1): no dev link (server / token), no research tools
// (hardware breakpoints, data-mod redirect, companions, hot reload), "Info" page instead of the dev "Bridge" page.
#ifndef WB_PUBLIC
#define WB_PUBLIC 1
#endif

namespace wb {

constexpr const char* kVersion = CT_VERSION_STR " " CT_VERSION_LABEL;   // src/version.h
constexpr const char* kGameExe = "CrimsonDesert.exe";

struct Config {
    std::string root;              // folder holding the DLL, config, panel, captures
    int port = 47831;              // dev link (127.0.0.1 only). Wolcen uses 47830.
    int toggle_key = VK_INSERT;    // panel hotkey
    int pad_combo = 0;             // controller combo: 0 LB + D-pad Down, 1 LB + RB + D-pad Down, 2 Back + D-pad Down, 3 off
    int block_vk = VK_RBUTTON;     // auto parry presses this (the game's block key)
    int attack_vk = VK_LBUTTON;    // auto counter presses this (the game's attack key)
    bool allow_raw = false;        // FN.CALL / MEM.WRITE / BP / PATCH - the user's switch in config.json
    bool lock_input = true;        // game gets no mouse/keyboard while the panel is open
    int  backup_minutes = 20;      // periodic save backups (0 = only on attach)
    int  tx_cooldown_ms = 400;     // quiet time after any game commit before bridge writes resume
    std::string token;             // per-session access key, written to token.txt
    std::string language = "en";   // panel language: lang\<code>.json next to the DLL (lang.cpp)
};
extern Config g_cfg;
void load_config();
void save_config();

// ---- logging ----
void log(const char* fmt, ...);
std::vector<std::string> log_tail(size_t n);

// ---- modules / memory ----
struct ModuleInfo { std::string name; uintptr_t base = 0; size_t size = 0; };
std::vector<ModuleInfo> list_modules(bool refresh = false);
std::string module_name_of(uintptr_t addr);     // "" when not inside a module
uintptr_t module_base(const std::string& name, size_t* size = nullptr);
uintptr_t game_base(size_t* size = nullptr);    // CrimsonDesert.exe
bool safe_read(uintptr_t addr, void* out, size_t n);
bool safe_write(uintptr_t addr, const void* in, size_t n);
template <class T> bool read_as(uintptr_t a, T& v) { return safe_read(a, &v, sizeof(T)); }
std::string hexstr(uint64_t v);
std::string to_hex(const uint8_t* p, size_t n);
bool parse_pattern(const std::string& s, std::vector<int>& pat);

// Address expressions: "game+0x1234", "[sig:inv_core_global]+0x10", "sig:damage_apply", "0x7FF6..."
// [x] dereferences a pointer. Symbols: game, module names, sig:<name>, player/actor (once mapped).
bool eval_addr(const std::string& expr, uintptr_t& out, std::string* err = nullptr);

struct Region { uintptr_t start; size_t size; bool exec; };
std::vector<Region> readable_regions(uintptr_t base, size_t size);

// ---- main game thread ----
bool install_main_thread_hook();
DWORD main_thread_id();
uint64_t main_ticks();
json run_on_main(std::function<json()> fn, DWORD timeout_ms = 3000);
void add_main_tick(std::function<void()> fn);   // runs every main-thread tick (~15 ms)
void post_main(std::function<void()> fn);       // fire-and-forget on the main thread
json guarded_call(uintptr_t fn, const std::vector<uint64_t>& args, const std::string& ret);
HWND find_game_window();
void install_crash_diagnostics();
HMODULE self_module();
void log_close();
void release_active_marker();
extern std::atomic<bool> g_retired;
extern std::atomic<bool> g_features_off;   // hot reload: this copy handed its features to a newer copy
extern std::atomic<bool> g_reload_failed;
json cmd_reload(const json& a);            // BRIDGE.RELOAD - load the newest build without restarting the game
void engine_all_off();                     // every engine toggle off (lets modules restore their code patches)
void engine_retire();                      // non-MinHook hooks/threads of the engine layer

// ---- dev link ----
void start_server();
void server_stop();
json dispatch(const json& req);
json ok(json data = json::object(), const std::string& msg = "ok");
json fail(const std::string& code, const std::string& msg);

// ---- signatures (sigs.cpp) - named byte patterns, resolved per game build, editable at runtime
void sigs_init();                                   // loads signatures.json, resolves everything
uintptr_t sig_addr(const std::string& name);        // 0 = unresolved
json sigs_cmd_list(const json& a);
json sigs_cmd_add(const json& a);                   // add/replace + resolve now + save
json sigs_cmd_test(const json& a);                  // try a pattern without saving
json sigs_cmd_resolve(const json& a);               // re-resolve all
std::string game_build_id();
const std::string& game_version();   // "1.0.0.3527" (game_build_id up to '|'), cached
const std::string& game_version_label();   // "2.06.00 (build 1.0.0.3840)" for builds we know, else the build
int game_build();                    // last part of the version (3527), 0 if unknown
uintptr_t itemdef_shift();           // ItemInfo fields from _occupiedEquipSlotDataList (+0xF0 on 3446..3479) on: +8 on exe 3527+
// ---- self-heal (heal.cpp): on a game build that was not ported by hand, verify read-only at start what still matches
bool heal_auto_enabled();                        // config.json "auto_heal" (default true)
bool heal_pretend_unknown();                     // test: config.json "heal_test_pretend_unknown" == this version
bool heal_table_build(int build);                // per-file address tables know this build (fast path)
json heal_gate_patterns();                       // patterns the auto-heal verified (runs it or loads its cache)
bool heal_needed();                              // this build is not in the per-file tables (the self-heal has to work)
void heal_init();                                // core init: runs/loads the auto-heal when this build needs it
uintptr_t heal_rva(const char* id);              // healed anchor RVA, 0 = not verified -> feature stays off
uintptr_t heal_global(const char* id);           // + data sanity check (pointer / table rows) - 0 until it passes
uintptr_t tls_realm_flag();                      // TLS byte: 0 client / 1 server thread realm (510 up to 3576, 526 on 3840) - measured (heal.cpp)
uintptr_t tls_server_flag();                     // TLS byte: 1 on server worker threads (491 / 0x1EB up to 3576, 507 on 3840)
uintptr_t build_rva(const char* id, std::initializer_list<std::pair<int, uintptr_t>> known);   // known table first, else heal
bool heal_fo_try(const char* st, uintptr_t ref3479, uintptr_t& out);   // table row field: 3479 offset -> live (false = unmapped)
uintptr_t heal_fo(const char* st, uintptr_t ref3479);                  // same, logs + returns the input when unmapped
void tbl_prewarm();                              // start loading the feature tables (background)
bool tbl_lazy();                                 // game loads StaticInfo rows on demand (3840+) - src/tables.cpp
uintptr_t tbl_compat_global(const char* name);   // FindTableGlobal stand-in for a lazy table (rows loaded + pinned)
uintptr_t tbl_key_field(uintptr_t row);          // where the row's name holder is (slot+8 on lazy tables, row+0 before)
bool tbl_row_w(uintptr_t row, uintptr_t& w);     // the name holder object ([w] = char*)
uintptr_t scene_node_stride(uintptr_t nodeArray);   // LevelGimmickSceneObjectData size (0xD0 / 0xC0 on 3840), measured
uintptr_t tbl_global_addr(const char* name);     // the game's global holding a lazy table (0 = not lazy)
uintptr_t tbl_real_object(const char* name);     // the game's own object of a lazy table (0 = not lazy)
bool tbl_ready(const char* name);                // every row of a lazy table is loaded
bool heal_layout_ok(const char* structName);     // StaticInfo struct layout verified from the deserializer
int heal_itemdef_shift();                        // -1 = not verified
bool itemdef_verified();                         // ItemInfo layout verified (fast-path build, or heal + live data probe)
json heal_call(const std::string& fn, const json& a);   // ENGINE.CALL heal.status | heal.report | heal.probe | heal.dry_run
void heal_draw_status();                         // panel Bridge tab -> Update status
// ---- update safe mode (sigs.cpp + bin\build_gate.json): on a game version that is not verified, only patterns /
// signature names listed for that version may resolve, so unverified features stay off instead of writing to moved data.
bool sig_gate_allows(std::string_view pattern, const char* name);   // false = blocked on this game version
bool sig_gate_safe_mode();                                          // true = running a not-yet-verified game version
json sig_gate_status();
bool sig_gate_hand_name(const std::string& name);                    // hand entry lists this signature name (no log)
void sigs_on_change(std::function<void()> fn);       // called (from a worker thread) when new signatures resolve                        // exe size + timestamp + file version

// ---- RTTI (rtti.cpp) - the game ships with MSVC RTTI ("pa::" classes)
std::string rtti_class_of(uintptr_t obj);           // "" when not a polymorphic object
json rtti_cmd_class(const json& a);                 // {addr} -> class name + base classes
json rtti_cmd_find(const json& a);                  // {name} -> vtable(s) for a class
json rtti_cmd_instances(const json& a);             // {name|vtable, max} -> live heap objects
json rtti_cmd_dump(const json& a);                  // {addr, len} -> qwords annotated with classes
json rtti_cmd_list(const json& a);                  // {filter, max} -> class names in the exe

// ---- code analysis (code.cpp + names.cpp, for the dev tools) - read-only
json code_cmd_disasm(const json& a);   // CODE.DISASM {addr, count | to, stop_at_ret}
json code_cmd_func(const json& a);     // CODE.FUNC {addr, unique, direct_only} - all chunks
json code_cmd_xrefs(const json& a);    // CODE.XREFS {target, max, kinds} - callers / readers / writers
json code_cmd_names(const json& a);    // CODE.NAMES {reload, filter, max}
std::string name_at(uintptr_t a);      // name of an address from sigs / heal / build_gate / the dev tools

// ---- overlay file redirect for our data mods (modfs.cpp, for the dev tools) - off by default
void modfs_init();
json mods_cmd_status(const json& a);   // MODS.STATUS
json mods_cmd_set(const json& a);      // MODS.SET {redirect, trace, save}
json mods_cmd_trace(const json& a);    // MODS.TRACE {filter, max, clear}
json mods_cmd_rescan(const json& a);   // MODS.RESCAN

// ---- hardware breakpoints (bp.cpp) - "what writes/reads/executes here", no code changes
json bp_cmd_set(const json& a);                     // {addr, kind: exec|write|rw, len, max_hits}
json bp_cmd_hits(const json& a);
json trace_cmd_add(const json& a); json trace_cmd_hits(const json& a); json trace_cmd_list(const json& a); json trace_cmd_set(const json& a); json trace_cmd_remove(const json& a);   // trace.cpp (dev build)
json bp_cmd_clear(const json& a);
void bp_install();

// ---- guard (guard.cpp) - error 298648703 prevention, write gate, journal, save backups
void guard_init();
std::string guard_summary();                        // commit counters for the trainer report
bool tx_in_flight();                                // a game commit is running right now (tx_active minus the quiet time)
bool tx_active();                                   // a game commit is in flight (or just finished)
bool gated_write(uintptr_t addr, const void* data, size_t n, const std::string& who); // write now, or queue until safe
void guard_tick();
json guard_cmd_status(const json& a);
json guard_cmd_journal(const json& a);
json guard_cmd_watch(const json& a);                // re-scan for the validator / error raise sites
json guard_cmd_backup(const json& a);               // save backup now
json guard_cmd_errors(const json& a);
void draw_guard_tab();                              // panel tab: transactions, journal, errors, backups
json guard_cmd_sites(const json& a);                 // every place the error code is raised in game code               // recorded error events with context
void guard_note_feature(const std::string& name);   // last feature that wrote (for auto-disable)

// ---- engine layer (engine.cpp): Trinity game modules, State fields, named calls
void engine_init();
bool engine_state_get(const std::string& field, double& v);
bool engine_state_set(const std::string& field, double v);
json engine_state_cmd(const json& a);
json engine_call(const std::string& fn, const json& args);
json engine_calls_cmd(const json& a);
void guard_set_external_tx(bool (*fn)());
void guard_tx_enter();                              // engine-layer detours mark a game commit in flight
void guard_tx_leave();

// ---- native features (features.cpp)
json feature_set(const std::string& name, const json& value);
json feature_list();
bool feature_on(const std::string& name);
void feature_tick();
void queued_add_main_tick();
void features_init();

// ---- overlay / panel
bool install_overlay();
json overlay_status();
bool overlay_visible();
void overlay_set_visible(bool v);
// 11-06: transmog page open -> x (client px) of its right edge, 0 = closed. Mouse drags that START right of it go to the game
// camera (movement only; clicks never reach the game). Shared across hot-reload copies (the input hooks live in the host copy).
void overlay_set_page_edge(int px);
void overlay_shutdown();
void overlay_retire();
json request_capture(const std::string& path, bool include_panel, DWORD timeout_ms);
void panel_init();
void panel_draw(bool* visible);
json panel_reload();
json panel_state();
json panel_set(const std::string& id, const json& value);
json panel_show(bool visible, const std::string& tab); json panel_public_look(bool on);
void panel_main_tick();
void toast(const std::string& text);
std::string panel_key_name();   // the key that opens the panel, as the keyboard names it (panel.cpp)

// ---- languages (lang.cpp, render thread): English text in, translated text out (English when there is none).
// The English text is the key; files are lang\<code>.json next to the DLL. Logs, ids and commands stay English.
struct LangInfo { std::string code, name; };
const char* tr(const char* s);                 // exact text
std::string tr(const std::string& s);
std::string tr_msg(const std::string& s);      // messages: exact, {1}-patterns, or "label - message" parts
std::string trl(const char* label);            // "Label##id" -> translated label, id kept
std::string upper_utf8(const std::string& s);  // case change that keeps non-English letters intact
std::string lower_utf8(const std::string& s);
void lang_init(); const std::vector<LangInfo>& lang_list(); const std::string& lang_code();
void lang_request(const std::string& code); bool lang_apply_pending();
std::string lang_font_file(); std::string lang_glyph_text(); uint32_t lang_serial();   // serial: bumps on every change

// ---- Wolcen panel compatibility (CryEngine-only actions report "not available here")
json console_exec(const std::string& cmd);
json lua_exec(const std::string& code, bool capture = true);
bool lua_live_value(const std::string& id, std::string& out);
bool cvar_value(const std::string& name, std::string& out);
void draw_item_creator();
void draw_skills_tab();                             // panel tab: skill lending (skills_tab.cpp)
void draw_camp_tab();                               // panel tab: Greymane camp (camp_tab.cpp)
void draw_places_section();                         // Travel tab: places list (places.cpp)
void draw_appearance_page();                        // Appearance tab: looks + dye (transmog.cpp)
void item_catalog_load();

json cmd_unload(const json& a);
json companions_list(const json& a);                 // plugins loaded from bin\companions

} // namespace wb
