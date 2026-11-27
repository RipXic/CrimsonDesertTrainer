// Crimson Bridge - open a game page (panel) by its id, the game's own way - TEST (2026-11-06, game 1.0.0.3576).
// Research: analysis\own_transmog\BARBER_OPEN_3576.md. All panels exist from boot; the game opens one through
// OpenPanelViaMainMenu 0xF19180(uiMgr, const char* id, const char* extra) (29 call sites: inventory, world map, a store
// panel...). uiMgr = [[0x70DDD80]+0x78][0]; FindPanel 0x38AF320(uiMgr, id) must return non-null first.
// Runs ONLY on the game thread (nexus_tick), SEH-guarded, first code bytes checked, guard save backup before each open.
// No close function is known: Esc closes the page (game's own PrevMenu path).
// 2026-11-06 11:40 live: 0xF19180 = OPEN MAIN MENU (UIPhaseData_MainMenu) and switch to the tab named id; a non-tab id
// (DyeView) falls back to the Inventory tab. Direct mode (default): the UI script command "openView {viewId}"
// (handler 0x4225360) does view = [[FindPanel(mgr,id)+0xA0]+0x28] -> ShowView 0x4038DB0(view). We do exactly that.
// AI doorway: ENGINE.CALL ui.open_panel {name, mode:"direct"|"menu", any:false} | ui.panel_status
#include "common.h"
#include <atomic>
#include <mutex>
#include <string>
#include <cstring>

namespace wb {
json guard_cmd_backup(const json& a);   // guard.cpp

namespace {
#define kRvaOpen  build_rva("ui.open_panel_fn", { {3576, 0xF19180} })
#define kRvaFind  build_rva("ui.find_panel_fn", { {3576, 0x38AF320} })
#define kRvaMgr   build_rva("ui.ui_mgr_global", { {3576, 0x70DDD80} })
#define kRvaShow  build_rva("ui.show_view_fn", { {3576, 0x4038DB0} })
const uint8_t kShowBytes[16] = { 0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,0x57 };
const uint8_t kOpenBytes[16] = { 0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x54,0x24,0x10,0x55,0x56,0x57,0x41,0x54,0x41 };
const uint8_t kFindBytes[16] = { 0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x4C,0x8B,0x99,0xB8,0x0E,0x03 };
const char* kAllowed[] = { "DyeView", "BarberShopView" };

std::mutex g_m;
std::atomic<bool> g_pending{false};
std::string g_name, g_last, g_lastName;
bool g_direct = true;   // mode of the queued request
// 11:50: ShowView needs an active UI root: [panel+0x58]=uiMgr, ShowView reads [[uiMgr+0x312C8]] (only set by 0x38A00D0 while a
// menu root exists; null in the open world -> fault 11:34:54 in 0x41D86B0 with rcx=0). Direct mode now: if the root is null,
// open the main menu first (0xF19180 with "" = default tab) and ShowView once the root appears (<= 3 s), else refuse.
std::atomic<int> g_stage{0};   // 0 idle, 2 = waiting for the UI root after opening the main menu
ULONGLONG g_stageAt = 0;
ULONGLONG g_reqAt = 0, g_doneAt = 0;
int g_opened = 0, g_failed = 0;
bool g_any = false;   // dev flag: allow any panel id

typedef uintptr_t(__fastcall* FindFn)(uintptr_t mgr, const char* id);
typedef uintptr_t(__fastcall* OpenFn)(uintptr_t mgr, const char* id, const char* extra);
typedef void(__fastcall* ShowFn)(uintptr_t view);

bool bytes_ok(uintptr_t a, const uint8_t* want) {
    uint8_t b[16]{};
    return a && safe_read(a, b, 16) && memcmp(b, want, 16) == 0;
}
uintptr_t ui_mgr() {
    const uintptr_t g = kRvaMgr; if (!g) return 0;
    uintptr_t p = 0, arr = 0, mgr = 0;
    if (!read_as(game_base() + g, p) || p < 0x10000000) return 0;
    if (!read_as(p + 0x78, arr) || arr < 0x10000000) return 0;
    if (!read_as(arr, mgr) || mgr < 0x10000000) return 0;
    return mgr;
}
// SEH-only helpers (no C++ objects in these frames)
int seh_find(FindFn f, uintptr_t mgr, const char* id, uintptr_t* out) {
    __try { *out = f(mgr, id); return 1; } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
int seh_open(OpenFn f, uintptr_t mgr, const char* id) {
    static const char kEmpty[1] = { 0 };
    __try { f(mgr, id, kEmpty); return 1; } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
int seh_show(ShowFn f, uintptr_t view) {
    __try { f(view); return 1; } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
bool allowed(const std::string& n) {
    for (const char* a : kAllowed) if (n == a) return true;
    return g_any;
}
void finish(const std::string& name, bool good, const std::string& why) {
    std::lock_guard<std::mutex> lk(g_m);
    g_last = why; g_lastName = name; g_doneAt = GetTickCount64();
    if (good) ++g_opened; else ++g_failed;
    log("[uipanel] open '%s': %s", name.c_str(), why.c_str());
}
} // namespace

// game thread (called from nexus_tick)
uintptr_t ui_root(uintptr_t mgr) { uintptr_t r = 0; return (mgr && read_as(mgr + 0x312C8, r)) ? r : 0; }
bool show_direct(const std::string& name, uintptr_t base, uintptr_t mgr, uintptr_t panel);
void ui_panel_tick() {
    if (g_stage.load() == 2) {   // waiting for the main-menu root, then show the page
        std::string name; { std::lock_guard<std::mutex> lk(g_m); name = g_name; }
        const uintptr_t base = game_base(), mgr = ui_mgr();
        if (GetTickCount64() - g_stageAt > 3000) { g_stage = 0; finish(name, false, "UI root never appeared after opening the main menu - not shown"); return; }
        if (!mgr || !ui_root(mgr)) return;
        uintptr_t panel = 0;
        if (seh_find((FindFn)(base + kRvaFind), mgr, name.c_str(), &panel) < 0 || !panel) { g_stage = 0; finish(name, false, "panel lost"); return; }
        g_stage = 0; show_direct(name, base, mgr, panel); return;
    }
    if (!g_pending.load(std::memory_order_acquire)) return;
    std::string name; bool direct; { std::lock_guard<std::mutex> lk(g_m); name = g_name; direct = g_direct; }
    g_pending.store(false, std::memory_order_release);
    const uintptr_t base = game_base();
    const uintptr_t ro = kRvaOpen, rf = kRvaFind, rs = kRvaShow;
    if (!rf || !base || (direct ? !rs : !ro)) { finish(name, false, "not available on this game version"); return; }
    if (!bytes_ok(base + rf, kFindBytes) || (direct ? !bytes_ok(base + rs, kShowBytes) : !bytes_ok(base + ro, kOpenBytes))) { finish(name, false, "game code differs - refused"); return; }
    const uintptr_t mgr = ui_mgr();
    if (!mgr) { finish(name, false, "UI manager not found"); return; }
    uintptr_t panel = 0;
    if (seh_find((FindFn)(base + rf), mgr, name.c_str(), &panel) < 0) { finish(name, false, "fault in FindPanel"); return; }
    if (!panel) { finish(name, false, "no panel with that id"); return; }
    if (direct) {
        uintptr_t pm = 0;
        if (!read_as(panel + 0x58, pm) || pm != mgr) { finish(name, false, "panel+0x58 is not the UI manager - refused"); return; }
        if (!ui_root(mgr)) {   // no active UI root (open world): open the main menu first, show the page when the root exists
            if (!ro || !bytes_ok(base + ro, kOpenBytes)) { finish(name, false, "no UI root and main-menu open not available - refused"); return; }
            if (seh_open((OpenFn)(base + ro), mgr, "") < 0) { finish(name, false, "fault opening the main menu"); return; }
            g_stageAt = GetTickCount64(); g_stage = 2;
            log("[uipanel] '%s': no UI root - opened the main menu first, waiting for its root", name.c_str());
            return;
        }
        show_direct(name, base, mgr, panel); return;
    }
    if (seh_open((OpenFn)(base + ro), mgr, name.c_str()) < 0) { finish(name, false, "fault in OpenPanel"); return; }
    char buf[96]; sprintf_s(buf, "open requested (panel 0x%llX)", (unsigned long long)panel);
    finish(name, true, buf);
}

bool show_direct(const std::string& name, uintptr_t base, uintptr_t mgr, uintptr_t panel) {
    // same deref as the game's openView handler 0x4225360: view = [[panel+0xA0]+0x28]; ShowView(view)
    const uintptr_t rs = kRvaShow;
    if (!rs || !bytes_ok(base + rs, kShowBytes)) { finish(name, false, "ShowView code differs - refused"); return false; }
    if (!ui_root(mgr)) { finish(name, false, "no active UI root - refused"); return false; }
    uintptr_t vc = 0, view = 0, back = 0;
    if (!read_as(panel + 0xA0, vc) || vc < 0x10000000) { finish(name, false, "panel has no view container (+0xA0)"); return false; }
    if (!read_as(vc + 0x28, view) || view < 0x10000000) { finish(name, false, "panel has no view (+0xA0 -> +0x28)"); return false; }
    if (!read_as(view + 0x120, back) || back != panel) { finish(name, false, "view does not point back to the panel (+0x120) - refused"); return false; }
    if (seh_show((ShowFn)(base + rs), view) < 0) { finish(name, false, "fault in ShowView"); return false; }
    char b2[160]; sprintf_s(b2, "direct ShowView (panel 0x%llX, view 0x%llX, root 0x%llX)", (unsigned long long)panel, (unsigned long long)view, (unsigned long long)ui_root(mgr));
    finish(name, true, b2); return true;
}

json ui_panel_call(const std::string& fn, const json& a) {
    if (fn == "ui.panel_status") {
        std::lock_guard<std::mutex> lk(g_m);
        return ok({ {"pending", g_pending.load()}, {"last_name", g_lastName}, {"last", g_last}, {"opened", g_opened}, {"failed", g_failed},
                    {"any", g_any}, {"mode_last", g_direct ? "direct" : "menu"}, {"stage", g_stage.load()}, {"ui_root", (uint64_t)ui_root(ui_mgr())}, {"rva_show", (uint64_t)kRvaShow}, {"rva_open", (uint64_t)kRvaOpen}, {"rva_find", (uint64_t)kRvaFind}, {"mgr", (uint64_t)ui_mgr()} });
    }
    if (fn == "ui.open_panel") {
        if (a.contains("any")) g_any = a.value("any", false);
        std::string name = a.value("name", a.value("id", std::string()));
        if (name.empty() || name.size() > 64) return fail("BAD_ARGS", "name = panel id, e.g. DyeView or BarberShopView");
        if (!allowed(name)) return fail("NOT_ALLOWED", "only DyeView / BarberShopView for now (any:true to allow others)");
        if (g_pending.load() || g_stage.load()) return fail("BUSY", "an open is already queued");
        const std::string mode = a.value("mode", std::string("direct"));
        if (mode != "direct" && mode != "menu") return fail("BAD_ARGS", "mode = direct (show that page) | menu (main menu tab)");
        const bool direct = mode == "direct";
        if (!kRvaFind || (direct ? !kRvaShow : !kRvaOpen)) return fail("UNAVAILABLE", "not verified on this game version");
        json b = guard_cmd_backup({ {"reason", "ui_open"} });
        if (!b.value("ok", false)) return fail("BACKUP_FAILED", "save backup failed - nothing opened");
        { std::lock_guard<std::mutex> lk(g_m); g_name = name; g_direct = direct; g_reqAt = GetTickCount64(); }
        g_pending.store(true, std::memory_order_release);
        log("[uipanel] queued open '%s' mode %s (backup %s)", name.c_str(), mode.c_str(), b.value("data", json::object()).value("path", std::string()).c_str());
        return ok({ {"queued", name}, {"backup", b.value("data", json::object()).value("path", std::string())} }, "queued - opens on the next game frame; Esc closes it. Don't press the game's Save/Apply on that page.");
    }
    return fail("UNKNOWN", fn);
}
} // namespace wb
