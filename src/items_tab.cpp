// Crimson Bridge - Items tab: inventory editor + item spawner with the game's own icons, recover bin and dye editor.
// Look (ui-rework 2026-11-04): the game's look shared with the Transmog page (ui_kit.h) - ink cards, gold accent, status pills, underlined tabs, storage / category sidebars, icon grid with
// quantity badges, list rows with Add buttons, big-icon detail card (ui_kit.h).
// Uses the engine layer's inventory snapshot / catalog (src\trinity\game\inventory) and Trinity's pak icon loader
// (src\trinity\gui\icons). Render thread only (called from panel_draw inside Present).
#include "common.h"
#include "imgui.h"
#include "ui_kit.h"
#include "trinity/core/state.h"
#include "trinity/game/inventory.h"
#include "trinity/game/dye.h"
#include "trinity/game/equipment.h"
#include "trinity/gui/icons.h"
#include <algorithm>
#include <string>
#include <vector>
#include <cstring>
#include <set>
#include <map>
#include <deque>
#include <atomic>
#include <thread>
#include <fstream>

using namespace trinity;
using namespace trinity::game;

namespace wb {

extern ImFont* g_font_bold;
extern float g_ui_scale;
static float S(float v) { return v * g_ui_scale; }
void draw_dye_editor();

static ImU32 tier_col(int t) {
    static const ImU32 c[] = { IM_COL32(120,128,140,255), IM_COL32(95,190,110,255), IM_COL32(80,150,235,255),
                               IM_COL32(175,100,235,255), IM_COL32(240,170,60,255), IM_COL32(230,60,60,255) };
    return c[std::min(5, std::max(0, t))];
}

static bool lc_contains(const char* hay, const char* needle) {
    if (!needle || !*needle) return true;
    if (!hay) return false;
    std::string h = hay, n = needle;
    std::transform(h.begin(), h.end(), h.begin(), ::tolower);
    std::transform(n.begin(), n.end(), n.begin(), ::tolower);
    return h.find(n) != std::string::npos;
}

// Items whose loss or duplication breaks quests: added only on purpose (Shift+click), never by bulk actions.
static bool is_protected(const Inventory::ItemInfo& it, const char* cat) {
    const char* k = it.key ? it.key : "";
    return lc_contains(cat, "quest") || lc_contains(cat, "key item") || lc_contains(cat, "document") ||
           _strnicmp(k, "Quest", 5) == 0 || _strnicmp(k, "Key_", 4) == 0 || lc_contains(k, "_quest");
}

static void qty_text(int64_t qty, char* b, size_t n) {
    if (qty >= 1000000) sprintf_s(b, n, "%.1fM", qty / 1e6); else if (qty >= 10000) sprintf_s(b, n, "%.0fk", qty / 1e3); else sprintf_s(b, n, "%lld", (long long)qty);
}

// One icon cell: card tile, icon, rarity strip, quantity badge. Returns true when clicked.
static bool icon_cell(const char* id, const char* sprite, int tier, int64_t qty, bool selected, bool locked, float sz) {
    ImGui::PushID(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##cell", ImVec2(sz, sz));
    bool hov = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 q(p.x + sz, p.y + sz);
    ui::tile_bg(dl, p, q, hov);   // ui-rework 2026-11-04: same tile as the Transmog page
    dl->AddRectFilledMultiColor(ImVec2(p.x + S(1), p.y + sz * 0.62f), ImVec2(q.x - S(1), q.y - S(1)), IM_COL32(0,0,0,0), IM_COL32(0,0,0,0),
                                (tier_col(tier) & 0x00FFFFFF) | 0x22000000, (tier_col(tier) & 0x00FFFFFF) | 0x22000000);
    if (!trinity::ui::DrawItemIcon(dl, sprite, ImVec2(p.x + S(5), p.y + S(5)), ImVec2(q.x - S(5), q.y - S(5)), locked ? IM_COL32(255,255,255,120) : IM_COL32_WHITE))
        dl->AddText(ImVec2(p.x + sz * 0.42f, p.y + sz * 0.32f), ui::rgb(ui::kDim), "?");
    dl->AddRectFilled(ImVec2(p.x + S(8), q.y - S(3)), ImVec2(q.x - S(8), q.y - S(1)), tier_col(tier));
    if (selected) ui::gold_frame(dl, ImVec2(p.x + 1, p.y + 1), ImVec2(q.x - 1, q.y - 1), S(1.5f), 1.f);
    else if (hov) ui::gold_frame(dl, ImVec2(p.x + 1, p.y + 1), ImVec2(q.x - 1, q.y - 1), S(1.f), .7f);
    if (qty > 1) {
        char b[32]; qty_text(qty, b, sizeof b);
        ImVec2 ts = ImGui::CalcTextSize(b);
        dl->AddRectFilled(ImVec2(q.x - ts.x - S(9), q.y - ts.y - S(6)), ImVec2(q.x - S(3), q.y - S(4)), ui::rgb(ui::kInk, .85f));
        dl->AddText(ImVec2(q.x - ts.x - S(6), q.y - ts.y - S(5)), ui::rgb(ui::kText), b);
    }
    if (locked) { dl->AddCircleFilled(ImVec2(p.x + S(9), p.y + S(9)), S(5), ui::rgb(ui::kAmber)); }
    ImGui::PopID();
    return clicked;
}
static void grid_next(int& col, int cols) { if (++col < cols) ImGui::SameLine(0, S(7)); else col = 0; }

// Big-icon header used by both detail cards.
static void detail_header(const Inventory::ItemInfo& it, const char* sub) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float w = ImGui::GetContentRegionAvail().x, big = std::min(S(168), w);
    ImVec2 p = ImGui::GetCursorScreenPos(); p.x += (w - big) * 0.5f;
    ui::tile_bg(dl, p, ImVec2(p.x + big, p.y + big), false);
    dl->AddRectFilledMultiColor(ImVec2(p.x, p.y + big * 0.5f), ImVec2(p.x + big, p.y + big), 0, 0,
                                (tier_col(it.tier) & 0x00FFFFFF) | 0x40000000, (tier_col(it.tier) & 0x00FFFFFF) | 0x40000000);
    trinity::ui::DrawItemIcon(dl, it.icon, ImVec2(p.x + S(8), p.y + S(8)), ImVec2(p.x + big - S(8), p.y + big - S(8)));
    ui::gold_frame(dl, ImVec2(p.x + 1, p.y + 1), ImVec2(p.x + big - 1, p.y + big - 1), S(1.5f), 1.f);
    ImGui::Dummy(ImVec2(w, big + S(4)));
    if (g_font_bold) ImGui::PushFont(g_font_bold);
    ImGui::TextWrapped("%s", it.name ? it.name : "?");
    if (g_font_bold) ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kDim)); ImGui::TextWrapped("%s", it.key ? it.key : ""); ImGui::PopStyleColor();
    ui::gold_rule(.3f);
    if (sub && *sub) ImGui::TextDisabled("%s", sub);
}

// ------------------------------------------------------------------ favorites (saved collection), bin\item_favorites.json
static std::set<uint16_t> g_fav;
static std::vector<std::string> g_fav_pending;   // keys read from disk, resolved once the catalog is ready
static bool g_fav_loaded = false;
static std::string fav_path() { return g_cfg.root + "\\item_favorites.json"; }
// Favorites are saved by the item's engine KEY ("Poison_Arrow"), not its type id: game updates renumber
// type ids (TU 2.04 shifted all but 306 of 6816 items), keys stay stable. Plain numbers (old format) are dropped.
static void fav_resolve_pending() {
    if (g_fav_pending.empty() || !Inventory::CatalogReady()) return;
    for (auto& k : g_fav_pending) { const uint16_t t = Inventory::FindTypeIdByKey(k.c_str()); if (t) g_fav.insert(t); }
    g_fav_pending.clear();
}
static void fav_load() {
    if (g_fav_loaded) { fav_resolve_pending(); return; } g_fav_loaded = true;
    std::ifstream f(fav_path()); if (!f) return;
    try { json j = json::parse(f); for (auto& v : j) if (v.is_string()) g_fav_pending.push_back(v.get<std::string>()); } catch (...) {}
    fav_resolve_pending();
}
static std::string key_of(uint16_t id);   // below (catalog lookup)
static void fav_save() {
    json j = json::array();
    for (auto v : g_fav) { std::string k = key_of(v); if (!k.empty()) j.push_back(k); }
    for (auto& k : g_fav_pending) j.push_back(k);   // not resolved yet: keep them
    std::ofstream f(fav_path()); f << j.dump(1);
}
static void fav_toggle(uint16_t id) { if (!g_fav.erase(id)) g_fav.insert(id); fav_save(); }
// typeId -> catalog (cat, idx), built once
static std::map<uint16_t, std::pair<int, int>> g_cat_index;
static void cat_index_build() {
    if (!g_cat_index.empty() || !Inventory::CatalogReady()) return;
    for (int c = 0; c < Inventory::CatalogCategoryCount(); ++c)
        for (int i = 0; i < Inventory::CatalogItemCount(c); ++i) { Inventory::ItemInfo it{}; if (Inventory::GetCatalogItem(c, i, &it) && it.typeId) g_cat_index.emplace(it.typeId, std::make_pair(c, i)); }
}
static std::string key_of(uint16_t id) {
    cat_index_build();
    auto it = g_cat_index.find(id); if (it == g_cat_index.end()) return {};
    Inventory::ItemInfo ii{}; if (!Inventory::GetCatalogItem(it->second.first, it->second.second, &ii) || !ii.key) return {};
    return ii.key;
}
static void star_overlay(bool on) {   // small star badge in the last drawn cell
    if (!on) return;
    ImVec2 q = ImGui::GetItemRectMax(), p = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddText(ImVec2(q.x - S(14), p.y + S(2)), IM_COL32(245, 205, 80, 255), "*");
}

// ------------------------------------------------------------------ inventory
static int g_store = 0, g_cat = -1, g_sel_st = -1, g_sel_cat = -1, g_sel_idx = -1;
static char g_inv_filter[64] = {};
static long long g_edit_qty = 1;
static bool g_inv_multi = false;
static std::set<std::pair<int, int>> g_inv_marked;           // (cat, idx) in the current storage
static std::deque<std::pair<int, uint16_t>> g_remove_queue;   // (storage, typeId), drained one per frame
static void remove_pump() {
    if (g_remove_queue.empty() || tx_active() || !Inventory::EditsPersist()) return;
    auto [st, tid] = g_remove_queue.front(); g_remove_queue.pop_front();
    for (int c = 0; c < Inventory::CategoryCount(st); ++c)
        for (int i = 0; i < Inventory::ItemCount(st, c); ++i) {
            Inventory::ItemInfo it{};
            if (Inventory::GetItemInfo(st, c, i, &it) && it.typeId == tid) { Inventory::RemoveItem(st, c, i); Inventory::ForceRefresh(); goto done; }
        }
done:
    if (g_remove_queue.empty()) toast("Removed the marked items - they're in Recover if you want any back");
}

// Refine every weapon, armor piece and accessory in the bag (and the gear you wear) at once. Each item is capped at
// its own last refine level; items the game cannot refine (riding gear, abyss gear, tools, quest items) are skipped.
static int g_refine_lv = 10;
static std::atomic<bool> g_refine_busy{ false };
static void refine_all_controls(float w) {
    ui::label(tr("Refine all gear"));
    ImGui::SetNextItemWidth(w);
    ImGui::SliderInt("##refinelv", &g_refine_lv, 0, 10, "+%d");
    ImGui::BeginDisabled(!Inventory::EditsPersist() || tx_active() || g_refine_busy);
    if (ui::primary(g_refine_busy ? tr("REFINING...") : tr("REFINE ALL (hold Shift)"), w) && ImGui::GetIO().KeyShift) {
        guard_note_feature("items:refine_all");
        g_refine_busy = true;
        const int lv = g_refine_lv;
        std::thread([lv]() {
            json r = engine_call("inventory.refine_bag", { {"level", lv} });
            if (r.value("ok", false)) {
                const int n = r["data"].value("modified", 0);
                toast(n > 0 ? "Gear refined to +" + std::to_string(lv) + " (open the inventory again to see it)" : std::string("All gear was already at that level"));
            } else toast("Refine all: " + r.value("message", std::string("nothing to refine")));
            g_refine_busy = false;
        }).detach();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Weapons, armor and accessories in your bag and the gear you wear.\nEach piece goes up to its own highest level. Back up your save first."));
}

static void draw_inventory() {
    if (!Inventory::Ready()) { ImGui::TextDisabled("%s", tr("Reading your inventory... (load into the world; open the game's inventory once if this stays)")); return; }
    Inventory::Refresh();
    remove_pump();
    int ns = Inventory::StorageCount();
    if (ns <= 0) { ImGui::TextDisabled("%s", tr("No storages found yet.")); return; }
    g_store = std::min(g_store, ns - 1);

    const float avail = ImGui::GetContentRegionAvail().x;
    const bool wide = avail >= S(820);
    const float left = wide ? S(200) : 0.f, side = wide ? S(300) : S(240), sz = S(78);
    if (!wide) {   // narrow panel: storages in a dropdown
        char cur[160]; snprintf(cur, sizeof cur, "%s (%d)", tr(Inventory::StorageName(g_store)), Inventory::StorageItemCount(g_store));
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::BeginCombo("##store", cur)) {
            for (int s = 0; s < ns; ++s) { int c = Inventory::StorageItemCount(s); if (c == 0 && s != g_store) continue;
                char l[160]; snprintf(l, sizeof l, "%s (%d)", tr(Inventory::StorageName(s)), c);
                if (ImGui::Selectable(l, s == g_store)) { g_store = s; g_cat = -1; g_sel_idx = -1; g_inv_marked.clear(); } }
            ImGui::EndCombo();
        }
        ImGui::SameLine(); if (ui::ghost(tr("Refresh"))) Inventory::ForceRefresh();
        ImGui::SameLine(); if (ui::ghost(tr("Refine all gear"))) ImGui::OpenPopup("##refinepop");
        if (ImGui::BeginPopup("##refinepop")) { refine_all_controls(S(240)); ImGui::EndPopup(); }
    }

    // ---- storages
    if (wide) {
    ui::card_begin("##stores", ImVec2(left, 0));
    ui::label(tr("Storages")); ImGui::Dummy(ImVec2(0, S(2)));
    for (int s = 0; s < ns; ++s) {
        int c = Inventory::StorageItemCount(s); if (c == 0 && s != g_store) continue;
        char cnt[16]; sprintf_s(cnt, "%d", c);
        ImGui::PushID(s);
        if (ui::side_item(tr(Inventory::StorageName(s)), s == g_store, cnt)) { g_store = s; g_cat = -1; g_sel_idx = -1; g_inv_marked.clear(); }
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0, S(6)));
    if (ui::ghost(tr("Refresh"), -1)) Inventory::ForceRefresh();
    ImGui::Dummy(ImVec2(0, S(10)));
    refine_all_controls(-1);
    ui::card_end();
    ImGui::SameLine();
    }

    // ---- grid
    ImGui::BeginGroup();
    const float mid = avail - left - side - (wide ? S(16) : S(8));
    ImGui::SetNextItemWidth(mid - S(150)); ImGui::InputTextWithHint("##invf", tr("Search items..."), g_inv_filter, sizeof g_inv_filter);
    ImGui::SameLine(); if (ImGui::Checkbox(tr("Select several"), &g_inv_multi)) g_inv_marked.clear();
    int nc = Inventory::CategoryCount(g_store);
    ImGui::BeginChild("##chips", ImVec2(mid, (ImGui::GetFrameHeight() + S(5)) * 2 + S(4)), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    if (ui::chip(tr("All"), g_cat == -1)) g_cat = -1;
    for (int c = 0; c < nc; ++c) {
        char l[96]; sprintf_s(l, "%s  %d", Inventory::CategoryName(g_store, c), Inventory::ItemCount(g_store, c));
        ui::chip_wrap(l);
        ImGui::PushID(c); if (ui::chip(l, g_cat == c)) g_cat = c; ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::BeginChild("##invgrid", ImVec2(mid, 0), ImGuiChildFlags_None);
    int cols = std::max(1, (int)((ImGui::GetContentRegionAvail().x + S(7)) / (sz + S(7)))), col = 0, shown = 0;
    for (int c = 0; c < nc; ++c) {
        if (g_cat >= 0 && c != g_cat) continue;
        const char* cname = Inventory::CategoryName(g_store, c);
        for (int i = 0; i < Inventory::ItemCount(g_store, c); ++i) {
            Inventory::ItemInfo it{};
            if (!Inventory::GetItemInfo(g_store, c, i, &it) || it.typeId == 0 || it.typeId == 0xFFFF) continue;
            if (g_inv_filter[0] && !lc_contains(it.name, g_inv_filter) && !lc_contains(it.key, g_inv_filter)) continue;
            char id[48]; sprintf_s(id, "i%d_%d_%d", g_store, c, i);
            bool sel = g_sel_st == g_store && g_sel_cat == c && g_sel_idx == i;
            bool marked = g_inv_multi && g_inv_marked.count({ c, i });
            if (icon_cell(id, it.icon, it.tier, it.qty, sel || marked, is_protected(it, cname), sz)) {
                if (g_inv_multi) { if (!g_inv_marked.erase({ c, i })) g_inv_marked.insert({ c, i }); }
                else { g_sel_st = g_store; g_sel_cat = c; g_sel_idx = i; g_edit_qty = it.qty; }
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s\nx%lld  -  %s", it.name ? it.name : "?", it.key ? it.key : "", (long long)it.qty, cname);
            grid_next(col, cols); ++shown;
        }
    }
    if (!shown) ImGui::TextDisabled("%s", tr("This storage is empty."));
    ImGui::EndChild();
    ImGui::EndGroup();
    ImGui::SameLine();

    // ---- detail
    ui::card_begin("##invside", ImVec2(side, 0));
    Inventory::ItemInfo it{};
    if (g_inv_multi) {
        ui::label(tr("Selection"));
        ImGui::TextWrapped(tr("Click items to select them. %d selected."), (int)g_inv_marked.size());
        if (!g_remove_queue.empty()) ImGui::TextColored(ui::rgbv(ui::kAmber), tr("Removing... %d left"), (int)g_remove_queue.size());
        ImGui::BeginDisabled(g_inv_marked.empty() || !g_remove_queue.empty());
        if (ui::ghost(tr("Clear selection"), -1)) g_inv_marked.clear();
        if (ui::danger(tr("Delete selected (hold Shift)")) && ImGui::GetIO().KeyShift) {
            guard_note_feature("items:remove_bulk");
            int skipped = 0;
            for (auto& m : g_inv_marked) {
                Inventory::ItemInfo x{};
                if (!Inventory::GetItemInfo(g_store, m.first, m.second, &x) || !x.typeId) continue;
                if (is_protected(x, Inventory::CategoryName(g_store, m.first))) { ++skipped; continue; }
                g_remove_queue.push_back({ g_store, x.typeId });
            }
            g_inv_marked.clear();
            if (skipped) toast(std::to_string(skipped) + " quest / key item(s) were skipped");
        }
        ImGui::EndDisabled();
        ImGui::TextDisabled("%s", tr("Deleted items go to Recover."));
    } else if (g_sel_idx >= 0 && g_sel_st == g_store && Inventory::GetItemInfo(g_sel_st, g_sel_cat, g_sel_idx, &it) && it.typeId) {
        detail_header(it, Inventory::CategoryName(g_sel_st, g_sel_cat));
        ImGui::Separator();
        bool locked = !Inventory::EditsPersist();
        if (locked) ImGui::TextColored(ui::rgbv(ui::kAmber), "%s", tr("Editing waits for your save to finish loading."));
        if (tx_active()) ImGui::TextColored(ui::rgbv(ui::kAmber), "%s", tr("The game is saving - edits wait."));
        ui::label(tr("Current quantity"));
        ui::stepper("##eq", &g_edit_qty, 1, 999999);
        auto step = [&](const char* l, long long d) { if (ui::ghost(l)) g_edit_qty = std::max<long long>(1, std::min<long long>(999999, g_edit_qty + d)); ImGui::SameLine(0, S(4)); };
        step("-10", -10); step("+10", 10); step("+100", 100); ImGui::NewLine();
        ImGui::BeginDisabled(locked || tx_active());
        if (ui::primary(tr("APPLY CHANGES"))) {
            guard_note_feature("items:set_qty");
            if (Inventory::SetQuantity(g_sel_st, g_sel_cat, g_sel_idx, g_edit_qty)) toast(std::string("Set ") + (it.name ? it.name : "item") + " to " + std::to_string(g_edit_qty));
        }
        if (ui::ghost(tr("Add one more copy"), -1)) { guard_note_feature("items:add"); Inventory::AddItem(it.typeId, 1); }
        if (ui::danger(tr("DELETE ITEM (hold Shift)")) && ImGui::GetIO().KeyShift) {
            guard_note_feature("items:remove");
            if (Inventory::RemoveItem(g_sel_st, g_sel_cat, g_sel_idx)) { toast(std::string("Removed ") + (it.name ? it.name : "item") + " - it's in Recover"); Inventory::ForceRefresh(); g_sel_idx = -1; }
        }
        ImGui::EndDisabled();
    } else { ui::label(tr("Item")); ImGui::TextDisabled("%s", tr("Select an item to edit it.")); }
    ui::card_end();
}

// ------------------------------------------------------------------ spawner
static int g_ccat = -1, g_csel_cat = -1, g_csel = -1;
static char g_cat_filter[64] = {};
static long long g_add_qty = 1;
static bool g_add_wait = false;
static ULONGLONG g_add_since = 0;   // when the pending single add was queued
static bool g_add_multi = false, g_bulk_wait = false, g_add_list = false;
static std::set<uint16_t> g_add_marked;

static void add_now(const Inventory::ItemInfo& it, bool prot) {
    if (prot && !ImGui::GetIO().KeyShift) { toast("Quest / key item - hold Shift to add it anyway"); return; }
    guard_note_feature("items:add");
    if (Inventory::AddItem(it.typeId, g_add_qty)) { g_add_wait = true; g_add_since = GetTickCount64(); } else toast("Could not queue that item");
}

static void draw_spawner() {
    if (!Inventory::CatalogReady()) { ImGui::TextDisabled("%s", tr("Building the item catalog (first open takes a moment)...")); Inventory::CatalogCategoryCount(); return; }
    fav_load(); cat_index_build();
    const int nc = Inventory::CatalogCategoryCount();
    const float avail = ImGui::GetContentRegionAvail().x;
    const bool wide = avail >= S(820);
    const float left = wide ? S(200) : 0.f, side = wide ? S(300) : S(240);
    const bool busy = Inventory::AddStatus() == Inventory::AddState::Pending || tx_active();
    if (!wide) {
        char favl0[128]; snprintf(favl0, sizeof favl0, tr("Favorites (%d)"), (int)g_fav.size());
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::BeginCombo("##ccat", g_ccat == -2 ? favl0 : g_ccat < 0 ? tr("All") : Inventory::CatalogCategoryName(g_ccat), ImGuiComboFlags_HeightLarge)) {
            if (ImGui::Selectable(favl0, g_ccat == -2)) g_ccat = -2;
            if (ImGui::Selectable(tr("All"), g_ccat == -1)) g_ccat = -1;
            for (int c = 0; c < nc; ++c) { char l[96]; sprintf_s(l, "%s (%d)", Inventory::CatalogCategoryName(c), Inventory::CatalogItemCount(c)); if (ImGui::Selectable(l, g_ccat == c)) g_ccat = c; }
            ImGui::EndCombo();
        }
    }

    // ---- categories
    if (wide) {
    ui::card_begin("##ccats", ImVec2(left, 0));
    ui::label(tr("Categories")); ImGui::Dummy(ImVec2(0, S(2)));
    char favl[128]; snprintf(favl, sizeof favl, "%s", tr("Favorites"));
    char fc[16]; sprintf_s(fc, "%d", (int)g_fav.size());
    if (ui::side_item(favl, g_ccat == -2, fc)) g_ccat = -2;
    if (ui::side_item(tr("All"), g_ccat == -1)) g_ccat = -1;
    for (int c = 0; c < nc; ++c) {
        char n[16]; sprintf_s(n, "%d", Inventory::CatalogItemCount(c));
        ImGui::PushID(c); if (ui::side_item(Inventory::CatalogCategoryName(c), g_ccat == c, n)) g_ccat = c; ImGui::PopID();
    }
    ui::card_end();
    ImGui::SameLine();
    }

    // ---- list / grid
    ImGui::BeginGroup();
    const float mid = avail - left - side - (wide ? S(16) : S(8));
    ImGui::SetNextItemWidth(std::max(S(120), mid - S(250))); ImGui::InputTextWithHint("##cf", tr("Search items..."), g_cat_filter, sizeof g_cat_filter);
    ImGui::SameLine(); ImGui::TextDisabled("%s", tr("Qty")); ImGui::SameLine();
    ui::stepper("##aq0", &g_add_qty, 1, 9999, S(120));
    ImGui::SameLine(); if (ui::ghost(g_add_list ? tr("Grid") : tr("List"))) g_add_list = !g_add_list;
    if (ImGui::Checkbox(tr("Pick several"), &g_add_multi)) g_add_marked.clear();
    // whole category / search result in one press (Dragonking2390, Nexus 2026-12-20: "add all crafting materials")
    bool pick_all = false;
    if (g_add_multi) {
        ImGui::SameLine(); if (ui::ghost(tr("Pick all shown"))) pick_all = true;
        ImGui::SameLine(); if (ui::ghost(tr("Clear picks"))) g_add_marked.clear();
    }
    ImGui::BeginChild("##catgrid", ImVec2(mid, 0));
    const float sz = S(78);
    int cols = std::max(1, (int)((ImGui::GetContentRegionAvail().x + S(7)) / (sz + S(7)))), col = 0, shown = 0;
    const int kMax = g_add_list ? 400 : 600;
    auto entry = [&](int c, int i, const Inventory::ItemInfo& it, const char* cname) {
        const bool prot = is_protected(it, cname);
        if (pick_all && !prot) g_add_marked.insert(it.typeId);   // quest / key items stay one at a time
        const bool marked = g_add_multi && g_add_marked.count(it.typeId);
        const bool sel = (g_csel_cat == c && g_csel == i) || marked;
        char id[48]; sprintf_s(id, "c%d_%d", c, i);
        if (g_add_list) {
            ImGui::PushID(id);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float h = S(40), w = ImGui::GetContentRegionAvail().x;
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const bool row_click = ImGui::InvisibleButton("##row", ImVec2(w, h));
            const bool hov = ImGui::IsItemHovered();
            if (sel) { dl->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + h), ui::rgb(ui::kGold, .2f), ui::rgb(ui::kGold, .03f), ui::rgb(ui::kGold, .03f), ui::rgb(ui::kGold, .2f)); dl->AddRectFilled(p, ImVec2(p.x + S(3), p.y + h), ui::rgb(ui::kGold)); }
            else if (hov) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), ui::rgb(0xFFFFFF, .04f));
            dl->AddRectFilled(ImVec2(p.x + S(4), p.y + S(3)), ImVec2(p.x + S(4) + h - S(6), p.y + h - S(3)), ui::rgb(ui::kBg), S(5));
            trinity::ui::DrawItemIcon(dl, it.icon, ImVec2(p.x + S(6), p.y + S(5)), ImVec2(p.x + h - S(4), p.y + h - S(5)));
            dl->AddRectFilled(ImVec2(p.x + S(7), p.y + h - S(5)), ImVec2(p.x + h - S(5), p.y + h - S(4)), tier_col(it.tier));
            const float tx = p.x + h + S(56), ty = p.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
            dl->AddText(ImVec2(tx, ty), ui::rgb(ui::kText), it.name ? it.name : "?");
            const float nw = ImGui::CalcTextSize(it.name ? it.name : "?").x;
            dl->PushClipRect(p, ImVec2(p.x + w - S(8), p.y + h), true);
            dl->AddText(ImVec2(tx + nw + S(14), ty), ui::rgb(ui::kDim, 0.9f), it.key ? it.key : "");
            dl->PopClipRect();
            if (g_fav.count(it.typeId)) dl->AddText(ImVec2(p.x + w - S(16), ty), IM_COL32(245, 205, 80, 255), "*");
            if (prot) dl->AddCircleFilled(ImVec2(p.x + S(9), p.y + S(8)), S(4), ui::rgb(ui::kAmber));
            // Add button drawn over the row
            const ImVec2 bp(p.x + h + S(4), p.y + S(7));
            ImGui::SetCursorScreenPos(bp);
            ImGui::BeginDisabled(busy);
            if (ui::button_fill(tr("Add"), ui::kGoldDeep, 0x5A4720, S(48), h - S(14))) { g_csel_cat = c; g_csel = i; add_now(it, prot); }
            ImGui::EndDisabled();
            ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h + S(2)));
            if (row_click) { if (g_add_multi) { if (!g_add_marked.erase(it.typeId)) g_add_marked.insert(it.typeId); } g_csel_cat = c; g_csel = i; }
            if (hov && ImGui::IsMouseDoubleClicked(0)) { g_csel_cat = c; g_csel = i; add_now(it, prot); }
            ImGui::PopID();
            ++shown;
        } else {
            if (icon_cell(id, it.icon, it.tier, 0, sel, prot, sz)) {
                if (g_add_multi) { if (!g_add_marked.erase(it.typeId)) g_add_marked.insert(it.typeId); }
                g_csel_cat = c; g_csel = i;
            }
            star_overlay(g_fav.count(it.typeId) > 0);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s\n%s%s", it.name ? it.name : "?", it.key ? it.key : "", cname, Inventory::IsTypeIdOwned(it.typeId) ? (std::string("\n") + tr("You have this")).c_str() : "");
            grid_next(col, cols); ++shown;
        }
    };
    if (g_ccat == -2) {
        for (auto tid : g_fav) {
            auto f = g_cat_index.find(tid); if (f == g_cat_index.end()) continue;
            Inventory::ItemInfo it{}; if (!Inventory::GetCatalogItem(f->second.first, f->second.second, &it)) continue;
            const char* cname = Inventory::CatalogCategoryName(f->second.first);
            if (g_cat_filter[0] && !lc_contains(it.name, g_cat_filter) && !lc_contains(it.key, g_cat_filter)) continue;
            entry(f->second.first, f->second.second, it, cname);
        }
        if (!shown) ImGui::TextDisabled("%s", tr("No favorites yet - select an item and press the star."));
    }
    for (int c = 0; c < nc && shown < kMax && g_ccat != -2; ++c) {
        if (g_ccat >= 0 && c != g_ccat) continue;
        if (g_ccat < 0 && !g_cat_filter[0]) { if (shown == 0) ImGui::TextDisabled("%s", tr("Type a name or pick a category.")); break; }
        const char* cname = Inventory::CatalogCategoryName(c);
        for (int i = 0; i < Inventory::CatalogItemCount(c) && shown < kMax; ++i) {
            Inventory::ItemInfo it{};
            if (!Inventory::GetCatalogItem(c, i, &it) || !it.typeId) continue;
            if (g_cat_filter[0] && !lc_contains(it.name, g_cat_filter) && !lc_contains(it.key, g_cat_filter)) continue;
            entry(c, i, it, cname);
        }
    }
    if (shown >= kMax) { ImGui::NewLine(); ImGui::TextDisabled(tr("Showing the first %d - narrow the search."), kMax); }
    ImGui::EndChild();
    ImGui::EndGroup();
    ImGui::SameLine();

    // ---- preview / add card
    ui::card_begin("##catside", ImVec2(side, 0));
    Inventory::ItemInfo it{};
    if (g_csel >= 0 && Inventory::GetCatalogItem(g_csel_cat, g_csel, &it) && it.typeId) {
        const char* cname = Inventory::CatalogCategoryName(g_csel_cat);
        const bool prot = is_protected(it, cname);
        char sub[192]; snprintf(sub, sizeof sub, tr("%s  -  tier %u"), cname, it.tier);
        detail_header(it, sub);
        if (Inventory::IsTypeIdOwned(it.typeId)) ImGui::TextColored(ui::rgbv(ui::kGreen), "%s", tr("You already have this"));
        if (prot) ImGui::TextColored(ui::rgbv(ui::kAmber), "%s", tr("Quest / key item: adding it can confuse quest progress. Hold Shift to add anyway."));
        ImGui::Separator();
        ui::label(tr("Quantity"));
        ui::stepper("##aq", &g_add_qty, 1, 9999);
        auto pick = [&](const char* l, long long v) { if (ui::chip(l, g_add_qty == v)) g_add_qty = v; ImGui::SameLine(0, S(5)); };
        pick("1", 1); pick("10", 10); pick("100", 100); pick("999", 999); ImGui::NewLine();
        ImGui::BeginDisabled(busy);
        if (ui::primary(busy ? tr("ADDING...") : tr("ADD TO INVENTORY"), -1, S(38))) add_now(it, prot);
        ImGui::EndDisabled();
        // The add runs on the game's own update, which pauses while the game's inventory, map or a menu is open.
        if (g_add_wait && g_add_since && GetTickCount64() - g_add_since > 8000)   // 1.0.6: adds go in within ~6 s even in menus
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kAmber));
            ImGui::TextWrapped("%s", tr("Waiting for the game - close the game menu or map and the item is added"));
            ImGui::PopStyleColor();
        }
        const bool fav = g_fav.count(it.typeId) > 0;
        if (ui::ghost(fav ? tr("* Saved to favorites") : tr("Save to favorites"), -1)) fav_toggle(it.typeId);
    } else { ui::label(tr("Item")); ImGui::TextDisabled("%s", tr("Select an item to preview it. The red Add button adds it straight away.")); }
    // several at once: marked items, or every favorite
    if (g_add_multi || g_ccat == -2) {
        ImGui::Separator();
        std::vector<uint16_t> batch(g_add_multi ? g_add_marked.begin() : g_fav.begin(), g_add_multi ? g_add_marked.end() : g_fav.end());
        auto bs = Inventory::BulkAddStatus();
        if (bs.active) ImGui::Text(tr("Adding %d / %d..."), bs.added + bs.failed, bs.total);
        ImGui::BeginDisabled(batch.empty() || bs.active || tx_active());
        char bl[192]; snprintf(bl, sizeof bl, g_add_multi ? tr("ADD %d PICKED x%lld") : tr("ADD ALL %d FAVORITES x%lld"), (int)batch.size(), g_add_qty);
        if (ui::primary(bl)) {
            guard_note_feature("items:add_bulk");
            std::vector<uint16_t> ok_ids;   // quest / key items never go in by bulk
            for (auto tid : batch) {
                auto f = g_cat_index.find(tid); if (f == g_cat_index.end()) continue;
                Inventory::ItemInfo x{}; if (!Inventory::GetCatalogItem(f->second.first, f->second.second, &x)) continue;
                if (!is_protected(x, Inventory::CatalogCategoryName(f->second.first))) ok_ids.push_back(tid);
            }
            if (Inventory::AddItemsBulk(ok_ids.data(), (int)ok_ids.size(), g_add_qty)) g_bulk_wait = true; else toast("Could not queue those items");
            if (ok_ids.size() < batch.size()) toast(std::to_string(batch.size() - ok_ids.size()) + " quest / key item(s) skipped - add those one at a time");
        }
        ImGui::EndDisabled();
        if (g_bulk_wait && !bs.active) { g_bulk_wait = false; toast("Added " + std::to_string(bs.added) + " item(s)" + (bs.failed ? ", " + std::to_string(bs.failed) + " failed" : "")); Inventory::ForceRefresh(); }
    }
    if (g_add_wait) {
        auto st = Inventory::AddStatus();
        if (st == Inventory::AddState::Added) { toast("Item added - reopen your inventory to see it"); g_add_wait = false; Inventory::ForceRefresh(); }
        else if (st == Inventory::AddState::Failed) { toast(WB_PUBLIC ? "Item was not added (see trainer.log)" : "Item was not added (see Bridge log)"); g_add_wait = false; }
    }
    ui::card_end();
}

// ------------------------------------------------------------------ recover: everything you lost (deleted, sold, discarded)
static void draw_recover() {
    int n = Inventory::GetLostItemsCount();
    ImGui::TextDisabled("%s", tr("Items you deleted, sold or discarded - put any of them back. Refinement, dyes and sockets are not kept."));
    ImGui::BeginDisabled(n == 0 || tx_active());
    if (ui::primary(tr("RESTORE EVERYTHING"), S(200))) { int r = Inventory::RestoreAllLostItems(); toast("Restored " + std::to_string(r) + " item(s)"); Inventory::ForceRefresh(); }
    ImGui::SameLine();
    if (ui::ghost(tr("Clear the list (hold Shift)")) && ImGui::GetIO().KeyShift) Inventory::ClearLostItems();
    ImGui::EndDisabled();
    ImGui::BeginChild("##lost");
    if (!n) ImGui::TextDisabled("%s", tr("Nothing here yet."));
    for (int i = n - 1; i >= 0; --i) {   // newest first
        Inventory::LostItemRecord r{};
        if (!Inventory::GetLostItem(i, &r)) continue;
        ImGui::PushID(i);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float h = S(48), w = ImGui::GetContentRegionAvail().x;
        ImVec2 p = ImGui::GetCursorScreenPos();
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), ui::rgb(ui::kCard), S(8));
        dl->AddRectFilled(ImVec2(p.x + S(5), p.y + S(4)), ImVec2(p.x + h - S(1), p.y + h - S(4)), ui::rgb(ui::kBg), S(6));
        trinity::ui::DrawItemIcon(dl, r.icon, ImVec2(p.x + S(7), p.y + S(6)), ImVec2(p.x + h - S(3), p.y + h - S(6)));
        char t[160]; sprintf_s(t, "%s  x%lld", r.name, (long long)r.qty);
        dl->AddText(ImVec2(p.x + h + S(10), p.y + S(6)), ui::rgb(ui::kText), t);
        char s2[256]; snprintf(s2, sizeof s2, "%s  -  %s", tr(r.source), r.timeStr);
        dl->AddText(ImVec2(p.x + h + S(10), p.y + S(26)), ui::rgb(ui::kDim), s2);
        ImGui::SetCursorScreenPos(ImVec2(p.x + w - S(96), p.y + (h - ImGui::GetFrameHeight() - S(6)) * 0.5f));
        ImGui::BeginDisabled(tx_active());
        if (ui::primary(tr("Restore"), S(86))) { if (Inventory::RestoreLostItem(i)) { toast(std::string("Restored ") + r.name); Inventory::ForceRefresh(); } }
        ImGui::EndDisabled();
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h + S(5)));
        ImGui::PopID();
    }
    ImGui::EndChild();
}


// ------------------------------------------------------------------ forge: per item type rarity + stat bonuses (forge.cpp)
json forge_call(const std::string& fn, const json& a);
json forge_item_json(uint16_t t, int level);
json forge_recipe(const std::string& key);
bool forge_on();
int forge_levels(uint16_t t);
bool forge_call_async(const std::string& fn, const json& a, std::function<void(const json&)> done);   // forge.cpp worker
bool forge_busy();
static std::atomic<int> g_f_reselect{0};   // type id whose write just finished on the forge worker (draw_forge re-reads it)


// ---- forge hover help: what each stat / perk does
static const char* stat_help(int list, int key) {
    switch (list * 1000 + key) {
    case 0:     return "Max Health: adds to your maximum HP while this item is equipped (1 point = 1 HP).";
    case 22:    return "Max Stamina: more stamina for sprinting, dodging, climbing and gliding.";
    case 23:    return "Max Spirit: more spirit for skills.";
    case 2004:  return "Attack: added to your weapon damage (the 'Attack' number on the item).";
    case 2005:  return "Defense: reduces damage you take from hits.";
    case 2010:  return "Accuracy: makes your hits harder to dodge or block.";
    case 2011:  return "Evasion: makes enemy hits on you more likely to miss.";
    case 3007:  return "Attack Speed (level): swings and attacks come out faster. Each level is a step up, like the bars on the character screen.";
    case 3008:  return "Movement Speed (level): you walk, run and sprint faster.";
    case 3009:  return "Critical Rate (level): higher chance for critical hits that deal extra damage.";
    case 3057:  return "Fire Resistance (level): less damage and fewer burn effects from fire.";
    case 3058:  return "Ice Resistance (level): less damage and less freezing from ice and cold.";
    case 3059:  return "Lightning Resistance (level): less damage and fewer shocks from lightning.";
    }
    return nullptr;
}
static std::string perk_help(const std::string& name, const std::string& example) {
    struct K { const char* k; const char* d; };
    static const K kw[] = {
        {"HPRegen", "Health regeneration: slowly restores health over time."}, {"MpRegen", "Spirit regeneration: slowly restores spirit over time."},
        {"StaminaRegen", "Stamina regeneration: stamina comes back faster."}, {"StaminaUseDecrease", "Actions cost less stamina."},
        {"StaminaUseIncrease", "Stamina-related bonus from abyss gear (stamina regen effect)."}, {"MpUseDecrease", "Skills cost less spirit."},
        {"Boss AddDamage", "Extra damage against bosses / mighty foes."}, {"CommonHumanoid AddDamage", "Extra damage against humans."},
        {"CommonAnimal AddDamage", "Extra damage against beasts and animals."}, {"Machine AddDamage", "Extra damage against machines."},
        {"CommonGolem AddDamage", "Extra damage against golems / walkers."}, {"CommonHexe AddDamage", "Extra damage against earthen beings (Hexe)."},
        {"Creature AddDamage", "Extra damage against abyssal creatures."}, {"Attack HPRecover", "Hitting enemies restores some health."},
        {"Attack MPRecover", "Hitting enemies restores some spirit."}, {"Attack SPRecover", "Hitting enemies restores some stamina."},
        {"AttackDamageReduction", "Reduces damage you take from attacks."}, {"GuardPVRate", "Blocking holds up better (guard strength)."},
        {"ClimbSpeed", "Climb faster."}, {"SwimSpeed", "Swim faster."}, {"BlockAmmoConsume", "Chance to not use up arrows / ammo when shooting."},
        {"AddMoneyDropRate", "Enemies and containers drop more silver."}, {"EquipDropRate", "Chance to knock weapons out of enemies' hands (disarm)."},
        {"AdditionalThief", "Better stealing results."}, {"AdditionalFriendly", "Trust with NPCs rises faster."}, {"AdditionalPetFriendly", "Pet trust rises faster."},
        {"AdditionalVehicleExp", "Your horse / mount gains experience faster."}, {"ContributionExp", "More faction contribution experience."},
        {"SkillPointExp", "More skill experience."}, {"ReduceCraftMaterial", "Crafting uses fewer materials."}, {"FoodSkillLevelUp", "Food effects are one level stronger."},
        {"CollectDrop Ore", "More ore when mining."}, {"CollectDrop Plant", "More plants when gathering."}, {"CollectDrop Animal", "More materials from animals."},
        {"CollectDrop Log", "More logs when chopping."}, {"Drop Log", "Tool bonus: more logs."}, {"Drop Mining", "Tool bonus: more ore."},
        {"AddKillSkillLevel", "Defeating enemies boosts your skill level briefly."}, {"AddCriticalRateByMaterialKey PlateArmor", "Higher crit chance against plate-armored enemies."},
        {"AddCriticalRateByMaterialKey LeatherArmor", "Higher crit chance against leather-armored enemies."}, {"AddCriticalRateByMaterialKey FabricArmor", "Higher crit chance against cloth-armored enemies."},
        {"IceResistance", "Resistance to ice and cold."}, {"FireResistance", "Resistance to fire and heat."}, {"ElectricityResistance", "Resistance to lightning."},
        {"BreathMax", "Hold your breath longer underwater."}, {"FishingSpeed", "Fish bite / reel faster."}, {"Autoreel", "Fishing reels in automatically."},
        {"PoisonImmune", "Immune to poison."}, {"Immune Bismuth", "Immune to bismuth."}, {"AbyssGrass Immune", "Immune to abyss grass toxin."},
        {"Lava", "Protection from lava / extreme heat zones."}, {"Passive Combo", "Extra combo attack from abyss gear."},
    };
    std::string out;
    for (auto& k : kw) if (name.find(k.k) != std::string::npos) { out = tr(k.d); break; }
    if (name.rfind("Passive ", 0) == 0 && out.empty())
        out = tr("Special abyss-gear skill: gives the item the active/passive ability of that boss or legendary weapon (the same effect as socketing its abyss gear).");
    // the game's own abyss gear that carries this perk: show its name and Trinity's effect note
    if (!example.empty()) {
        const uint16_t t = Inventory::FindTypeIdByKey(example.c_str());
        char nm[96] = "";
        if (t && Inventory::NameForTypeId(t, nm, sizeof nm) && nm[0]) {
            const char* fx = trinity::game::Equipment::GetGearBuffDescription(nm);
            out += std::string(out.empty() ? "" : "\n") + tr("Same effect as:") + " " + nm;
            if (fx && *fx && strcmp(fx, "Abyss Power") != 0) out += std::string(" (") + fx + ")";
        } else out += std::string(out.empty() ? "" : "\n") + tr("Found on:") + " " + example;
    }
    if (out.empty()) out = tr("A game equipment effect. Level above the max seen may do nothing.");
    return out;
}

struct ForgeStatDef { int list; int key; const char* label; };
static const ForgeStatDef kForgeStats[] = {
    {0, 0, "Health"}, {0, 22, "Stamina"}, {0, 23, "Spirit"},
    {2, 4, "Attack"}, {2, 5, "Defense"}, {2, 10, "Accuracy"}, {2, 11, "Evasion"},
    {3, 7, "Attack Speed (Lv)"}, {3, 8, "Movement Speed (Lv)"}, {3, 9, "Critical Rate (Lv)"},
    {3, 57, "Fire Resistance (Lv)"}, {3, 58, "Ice Resistance (Lv)"}, {3, 59, "Lightning Resistance (Lv)"},
};
static std::string forge_label(int list, int key, const std::string& fallback) {
    for (auto& d : kForgeStats) if (d.list == list && d.key == key) return d.label;
    return fallback;
}
static const char* kTierNames[] = { "Basic", "Common", "Uncommon", "Rare", "Epic", "Legendary" };

static uint16_t g_f_type = 0;
static std::string g_f_key;
static int g_f_level = 0, g_f_tier = -1;
static bool g_f_all = false;
static char g_f_filter[64] = {};
static json g_f_item, g_f_saved;
static std::map<std::pair<int, int>, long long> g_f_bonus;   // (list,key) -> bonus in shown units (points or Lv)
static ULONGLONG g_f_read = 0;

static void forge_select(uint16_t t, const char* key) {
    g_f_type = t; g_f_key = key ? key : ""; g_f_level = 0; g_f_read = 0; g_f_bonus.clear(); g_f_tier = -1;
    g_f_saved = forge_recipe(g_f_key);
    if (!g_f_saved.is_null()) {
        g_f_tier = g_f_saved.value("tier", -1);
        for (auto& b : g_f_saved["bonus"]) { int l = b[0], k = b[1]; long long v = b[2].get<long long>(); g_f_bonus[{l, k}] = l >= 3 ? v : v / 1000; }
    }
}
static long long saved_raw(int l, int k) {
    if (g_f_saved.is_null()) return 0;
    for (auto& b : g_f_saved["bonus"]) if (b[0] == l && b[1] == k) return b[2].get<long long>();
    return 0;
}

static void draw_forge() {
    { const int rt = g_f_reselect.exchange(0); if (rt && rt == (int)g_f_type) forge_select(g_f_type, g_f_key.c_str()); }
    if (!Inventory::Ready()) { ImGui::TextDisabled("%s", tr("Reading your inventory...")); return; }
    Inventory::Refresh();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float side = std::max(S(360), avail * 0.46f), sz = S(78);

    // ---- left: equipment you own (or every game item)
    ImGui::BeginGroup();
    const float mid = avail - side - S(8);
    ImGui::SetNextItemWidth(mid - S(170)); ImGui::InputTextWithHint("##ff", tr("Search equipment..."), g_f_filter, sizeof g_f_filter);
    ImGui::SameLine(); ImGui::Checkbox(tr("All game items"), &g_f_all);
    ImGui::BeginChild("##fgrid", ImVec2(mid, 0));
    int cols = std::max(1, (int)((ImGui::GetContentRegionAvail().x + S(7)) / (sz + S(7)))), col = 0, shown = 0;
    std::set<uint16_t> seen;
    auto cell = [&](const Inventory::ItemInfo& it) {
        if (!it.typeId || it.typeId == 0xFFFF || !seen.insert(it.typeId).second) return;
        if (g_f_filter[0] && !lc_contains(it.name, g_f_filter) && !lc_contains(it.key, g_f_filter)) return;
        if (forge_levels(it.typeId) <= 0) return;
        char id[32]; sprintf_s(id, "f%u", it.typeId);
        if (icon_cell(id, it.icon, it.tier, 1, it.typeId == g_f_type, false, sz)) forge_select(it.typeId, it.key);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s", it.name ? it.name : "?", it.key ? it.key : "");
        if (!forge_recipe(it.key ? it.key : "").is_null()) {   // forged badge
            ImVec2 q = ImGui::GetItemRectMax(), p = ImGui::GetItemRectMin();
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(q.x - S(9), p.y + S(9)), S(5), ui::rgb(ui::kAccent));
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s", it.name ? it.name : "?", it.key ? it.key : "");
        grid_next(col, cols); ++shown;
    };
    if (g_f_all) {
        if (!Inventory::CatalogReady()) ImGui::TextDisabled("%s", tr("Item list loading..."));
        else if (!g_f_filter[0]) ImGui::TextDisabled("%s", tr("Type a name to search every item in the game."));
        else for (int c = 0; c < Inventory::CatalogCategoryCount() && shown < 300; ++c)
            for (int i = 0; i < Inventory::CatalogItemCount(c) && shown < 300; ++i) { Inventory::ItemInfo it{}; if (Inventory::GetCatalogItem(c, i, &it)) cell(it); }
    } else {
        for (int st = 0; st < Inventory::StorageCount(); ++st) {
            const char* sn = Inventory::StorageName(st);
            if (sn && _stricmp(sn, "Invisible") == 0) continue;
            for (int c = 0; c < Inventory::CategoryCount(st); ++c)
                for (int i = 0; i < Inventory::ItemCount(st, c); ++i) { Inventory::ItemInfo it{}; if (Inventory::GetItemInfo(st, c, i, &it)) cell(it); }
        }
    }
    if (!shown && !(g_f_all && !g_f_filter[0])) ImGui::TextDisabled("%s", tr("No equipment found."));
    ImGui::EndChild();
    ImGui::EndGroup();
    ImGui::SameLine();

    // ---- right: the forge card
    ui::card_begin("##forge", ImVec2(side, 0));
    if (!g_f_type) {
        ui::label(tr("Forge"));
        ImGui::TextWrapped("%s", tr("Pick a weapon, armor or accessory. You can change its rarity and add or raise stats."));
        ImGui::Dummy(ImVec2(0, S(6)));
        ImGui::TextDisabled("%s", tr("Changes apply to every copy of that item and come back each time the trainer starts. They are not written to your save - Reset puts the item back to normal."));
        ui::card_end(); return;
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_f_read > 1000 || g_f_item.is_null()) { g_f_item = forge_item_json(g_f_type, g_f_level); g_f_read = now; }
    if (g_f_item.is_null()) { ImGui::TextDisabled("%s", tr("Item not readable.")); ui::card_end(); return; }

    Inventory::ItemInfo hdr{}; char icon[96] = "";
    Inventory::IconForTypeId(g_f_type, icon, sizeof icon);
    const std::string nm = g_f_item.value("name", g_f_key);
    hdr.name = nm.c_str(); hdr.key = g_f_key.c_str(); hdr.icon = icon; hdr.tier = (uint8_t)g_f_item.value("tier", 0);
    detail_header(hdr, g_f_saved.is_null() ? tr("Vanilla") : tr("Forged"));
    ImGui::Separator();

    // rarity
    ui::label(tr("Rarity"));
    if (ui::chip(tr("Keep"), g_f_tier < 0)) g_f_tier = -1;
    for (int t = 0; t < 6; ++t) {
        ui::chip_wrap(tr(kTierNames[t]));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(tier_col(t)));
        ImGui::PushID(t); if (ui::chip(tr(kTierNames[t]), g_f_tier == t)) g_f_tier = t; ImGui::PopID();
        ImGui::PopStyleColor();
    }
    ImGui::TextDisabled("%s", tr("Shows in the tooltip and sell price; the grid colour may update after the game reloads."));

    // refine preview
    const int levels = g_f_item.value("levels", 1);
    if (levels > 1) {
        ui::label(tr("Preview at refinement"));
        ImGui::SetNextItemWidth(-1);
        if (ImGui::SliderInt("##flv", &g_f_level, 0, levels - 1)) g_f_read = 0;
    }

    // stats table
    struct Row { int list, key; std::string label; long long base; };
    std::vector<Row> rows;
    if (g_f_item.contains("stats")) for (auto& s : g_f_item["stats"]) {
        const int l = s["list"], k = s["key"]; const long long raw = s["value"].get<long long>() - saved_raw(l, k);
        rows.push_back({ l, k, forge_label(l, k, s.value("label", std::string()).empty() ? s.value("stat", std::string()) : s.value("label", std::string())),
                         l >= 3 ? raw : raw / 1000 });
    }
    for (auto& kv : g_f_bonus) {
        bool have = false; for (auto& r : rows) if (r.list == kv.first.first && r.key == kv.first.second) have = true;
        if (!have) rows.push_back({ kv.first.first, kv.first.second, forge_label(kv.first.first, kv.first.second, "Stat " + std::to_string(kv.first.second)), 0 });
    }
    rows.erase(std::remove_if(rows.begin(), rows.end(), [](const Row& r) { return r.base == 0 && !g_f_bonus.count({ r.list, r.key }) && r.list < 3; }), rows.end());

    ui::label(tr("Stats  (base  +  your bonus)"));
    if (ImGui::BeginTable("##fst", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn(tr("Stat"), 0, 2.2f); ImGui::TableSetupColumn(tr("Base"), 0, 0.8f); ImGui::TableSetupColumn(tr("Bonus"), 0, 2.2f); ImGui::TableSetupColumn(tr("Total"), 0, 0.9f);
        for (auto& r : rows) {
            ImGui::PushID(r.list * 1000 + r.key);
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(tr(r.label).c_str());
            if (ImGui::IsItemHovered()) {
                if (r.list == 4) { std::string ex; static json pk; if (pk.is_null()) { json rr = forge_call("forge.perks", json::object()); pk = rr.value("ok", false) ? rr["data"] : json::array(); }
                                   for (auto& p : pk) if (p["key"] == r.key) ex = p.value("example", std::string());
                                   ImGui::SetTooltip("%s", perk_help(r.label, ex).c_str()); }
                else if (const char* hs = stat_help(r.list, r.key)) ImGui::SetTooltip("%s", tr(hs));
            }
            ImGui::TableNextColumn(); ImGui::AlignTextToFramePadding(); ImGui::TextDisabled(r.list >= 3 ? tr("Lv %lld") : "%lld", r.base);
            ImGui::TableNextColumn();
            long long b = g_f_bonus.count({ r.list, r.key }) ? g_f_bonus[{ r.list, r.key }] : 0;
            const long long lim = r.list >= 3 ? 20 : 100000;
            if (ui::stepper("##b", &b, -r.base, lim)) { if (b) g_f_bonus[{ r.list, r.key }] = b; else g_f_bonus.erase({ r.list, r.key }); }
            ImGui::TableNextColumn(); ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ui::rgbv(b > 0 ? ui::kGreen : b < 0 ? ui::kAmber : ui::kText), r.list >= 3 ? tr("Lv %lld") : "%lld", r.base + b);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    // add a stat
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##fadd", tr("+ Add a stat"))) {
        for (auto& d : kForgeStats) {
            bool have = g_f_bonus.count({ d.list, d.key }) != 0;
            for (auto& r : rows) if (r.list == d.list && r.key == d.key) have = true;
            if (have) continue;
            if (ImGui::Selectable(tr(d.label))) g_f_bonus[{ d.list, d.key }] = d.list == 3 ? 1 : (d.key == 0 ? 100 : 10);
            if (ImGui::IsItemHovered()) if (const char* hs = stat_help(d.list, d.key)) ImGui::SetTooltip("%s", tr(hs));
        }
        ImGui::EndCombo();
    }
    // add a perk (equip buff) - catalog of every perk that some item in the game carries
    {
        static json perks; static char pf[48] = {};
        if (perks.is_null()) { json r = forge_call("forge.perks", json::object()); perks = r.value("ok", false) ? r["data"] : json::array(); }
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##fperk", tr("+ Add a perk (from any item in the game)"), ImGuiComboFlags_HeightLarge)) {
            ImGui::SetNextItemWidth(-1); ImGui::InputTextWithHint("##pf", tr("Filter perks..."), pf, sizeof pf);
            for (auto& p : perks) {
                const int k = p["key"]; const std::string pn = p["name"];
                if (pf[0] && !lc_contains(pn.c_str(), pf)) continue;
                bool have = g_f_bonus.count({ 4, k }) != 0;
                for (auto& r : rows) if (r.list == 4 && r.key == k) have = true;
                if (have) continue;
                char ex[160]; snprintf(ex, sizeof ex, tr("(max Lv %d, on %d items)"), p.value("max_level", 1), p.value("items", 0));
                char l[384]; snprintf(l, sizeof l, "%s   %s##p%d", pn.c_str(), ex, k);
                if (ImGui::Selectable(l)) g_f_bonus[{ 4, k }] = std::max(1, p.value("max_level", 1));
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", perk_help(pn, p.value("example", std::string())).c_str());
            }
            ImGui::EndCombo();
        }
    }
    ImGui::TextDisabled("%s", tr("Perks are the game's own equipment effects (regen, damage vs bosses, immunities...). Lv above the max seen may do nothing."));
    ImGui::TextDisabled("%s", tr("Health/Stamina/Spirit/Attack/Defense are points; (Lv) stats are levels like the game shows. Bonuses apply at every refinement level."));
    ImGui::Dummy(ImVec2(0, S(4)));

    const bool fbusy = forge_busy();
    ImGui::BeginDisabled(tx_active() || fbusy);
    if (ui::primary(fbusy ? trl("FORGING...##fapply").c_str() : trl("FORGE  (apply)##fapply").c_str())) {
        json bon = json::array();
        for (auto& kv : g_f_bonus) bon.push_back({ kv.first.first, kv.first.second, kv.first.first >= 3 ? kv.second : kv.second * 1000 });
        guard_note_feature("forge:set");
        const int ft = g_f_type; const std::string fnm = nm;
        if (!forge_call_async("forge.set", { {"type", g_f_type}, {"tier", g_f_tier}, {"clear_bonus", true}, {"bonus", bon}, {"level", g_f_level} },
                [ft, fnm](const json& r) {
                    if (r.value("ok", false)) toast("Forged " + fnm + " - re-equip it if you're wearing it"); else toast("Forge failed: " + r.value("message", std::string()));
                    g_f_reselect = ft;
                }))
            toast("Forge failed: the forge worker is not running (trainer starting or reloading)");
    }
    ImGui::EndDisabled();
    if (ui::ghost(tr("Undo unsaved changes"), -1)) forge_select(g_f_type, g_f_key.c_str());
    ImGui::BeginDisabled(g_f_saved.is_null() || fbusy);
    if (ui::danger(tr("RESET TO VANILLA"))) {
        const int ft = g_f_type; const std::string fnm = nm;
        if (!forge_call_async("forge.restore", { {"type", g_f_type} }, [ft, fnm](const json& r) {
                toast(r.value("ok", false) ? "Reset " + fnm : "Reset failed: " + r.value("message", std::string())); g_f_reselect = ft; }))
            toast("Reset failed: the forge worker is not running");
    }
    ImGui::EndDisabled();
    ui::card_end();
}


// ------------------------------------------------------------------ custom item (custom_item.cpp): dev row + own name/desc + donor look
json custom_call_locked(const std::string& fn, const json& a);   // caller holds inventory_ui_mutex (draw_item_creator does)
static int g_c_base = -1;
static char g_c_name[128] = {}, g_c_desc[512] = {}, g_c_donor_q[64] = {};
static std::string g_c_donor, g_c_donor_name;
static json g_c_cands, g_c_donors, g_c_item;
static ULONGLONG g_c_read = 0;
static void custom_select(int t) {
    g_c_base = t; g_c_name[0] = g_c_desc[0] = 0; g_c_donor.clear(); g_c_donor_name.clear(); g_c_donors = nullptr; g_c_read = 0;
    json r = custom_call_locked("custom.getname", { {"type", t} });
    json s = custom_call_locked("custom.status", json::object());
    if (s.value("ok", false)) for (auto& [k, v] : s["data"]["items"].items())
        if (v.is_object() && v.value("type", -1) == t && v.contains("saved")) {
            strncpy_s(g_c_name, v["saved"].value("name", std::string()).c_str(), _TRUNCATE);
            strncpy_s(g_c_desc, v["saved"].value("desc", std::string()).c_str(), _TRUNCATE);
            g_c_donor = v["saved"].value("look_donor", std::string()); g_c_donor_name = g_c_donor;
        }
}
static void draw_custom() {
    const ULONGLONG now = GetTickCount64();
    if (g_c_cands.is_null() || now - g_c_read > 2000) {
        json r = custom_call_locked("custom.candidates", json::object()); g_c_cands = r.value("ok", false) ? r["data"] : json::array();
        if (g_c_base >= 0) { json s = custom_call_locked("custom.getname", { {"type", g_c_base} }); g_c_item = s.value("ok", false) ? s["data"] : json(); }
        g_c_read = now;
    }
    const float avail = ImGui::GetContentRegionAvail().x;
    const float side = std::max(S(380), avail * 0.55f), left = avail - side - S(8);
    // ---- left: free dev rows
    ImGui::BeginChild("##cbases", ImVec2(left, 0), ImGuiChildFlags_Borders);
    ui::label(tr("Base item (unused dev rows)"));
    for (auto& c : g_c_cands) {
        const int t = c.value("type", 0);
        const bool usable = c.value("usable", false);
        const std::string tag1 = c.value("custom", false) ? std::string("  ") + tr("[custom]") : std::string();
        const std::string tag2 = c.value("reserved", false) ? std::string("  ") + tr("[reserved]") : c.value("owned", false) ? std::string("  ") + tr("[owned]") : std::string();
        char l[320]; snprintf(l, sizeof l, "%d  %s  (%s)%s%s##cb%d", t, c.value("key", std::string()).c_str(), c.value("equip", std::string()).c_str(),
                              tag1.c_str(), tag2.c_str(), t);
        ImGui::BeginDisabled(!usable);
        if (ImGui::Selectable(l, g_c_base == t)) custom_select(t);
        ImGui::EndDisabled();
    }
    if (g_c_cands.empty()) ImGui::TextDisabled("%s", tr("Item table not ready."));
    ImGui::EndChild();
    ImGui::SameLine();
    // ---- right: the custom card
    ui::card_begin("##custom", ImVec2(side, 0));
    if (g_c_base < 0) {
        ui::label(tr("Custom item"));
        ImGui::TextWrapped("%s", tr("Pick an unused dev item on the left, give it your own name and description, and borrow the look of any item of the same kind."));
        ImGui::TextDisabled("%s", tr("Nothing is written to your save. Restore puts the row back; the trainer re-applies your items each start."));
        ui::card_end(); return;
    }
    ui::label(tr("Base"));
    ImGui::Text("%d  %s", g_c_base, g_c_item.is_object() ? g_c_item.value("key", std::string()).c_str() : "");
    if (g_c_item.is_object()) ImGui::TextDisabled(tr("Shown now: %s"), g_c_item.value("inventory_name", std::string()).c_str());
    ui::label(tr("Name"));
    ImGui::SetNextItemWidth(-1); ImGui::InputText("##cname", g_c_name, sizeof g_c_name);
    ui::label(tr("Description"));
    ImGui::InputTextMultiline("##cdesc", g_c_desc, sizeof g_c_desc, ImVec2(-1, S(80)));
    ui::label(tr("Look from (same kind of item)"));
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##cdq", tr("Search donor items..."), g_c_donor_q, sizeof g_c_donor_q) || g_c_donors.is_null()) {
        json r = custom_call_locked("custom.donors", { {"base", g_c_base}, {"q", std::string(g_c_donor_q)}, {"max", 200} });
        g_c_donors = r.value("ok", false) ? r["data"] : json::array();
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##cdonor", g_c_donor.empty() ? tr("(keep the base look)") : g_c_donor_name.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::Selectable(tr("(keep the base look)"), g_c_donor.empty())) { g_c_donor.clear(); g_c_donor_name.clear(); }
        for (auto& d : g_c_donors) {
            const std::string k = d.value("key", std::string()), n = d.value("name", std::string());
            char l[220]; sprintf_s(l, "%s   (%s)##cd%d", n.c_str(), k.c_str(), d.value("type", 0));
            if (ImGui::Selectable(l, k == g_c_donor)) { g_c_donor = k; g_c_donor_name = n; }
        }
        ImGui::EndCombo();
    }
    ImGui::TextDisabled("%s", tr("Equip it again (or reopen the inventory) to see a new look or name."));
    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::BeginDisabled(tx_active());
    if (ui::primary(tr("APPLY"))) {
        guard_note_feature("custom:set");
        json r = custom_call_locked("custom.set", { {"base", g_c_base}, {"name", std::string(g_c_name)}, {"desc", std::string(g_c_desc)}, {"donor", g_c_donor} });
        toast(r.value("ok", false) ? std::string("Custom item applied") : "Custom item failed: " + r.value("message", std::string()));
        g_c_read = 0;
    }
    ImGui::EndDisabled();
    if (ui::danger(tr("RESTORE (vanilla row)"))) {
        json r = custom_call_locked("custom.restore", { {"base", g_c_base} });
        toast(r.value("ok", false) ? std::string("Restored") : "Restore failed: " + r.value("message", std::string()));
        custom_select(g_c_base);
    }
    ui::card_end();
}

// ------------------------------------------------------------------ tab entry (the panel's built-in "Items" tab)
std::mutex& inventory_ui_mutex();
void draw_blessings();   // blessings.cpp: Items > BLESSINGS
void draw_pets();        // pets.cpp: Items > PETS (Add pet)
void draw_transmog();    // transmog.cpp: Items > TRANSMOG
void draw_item_creator() {
    std::lock_guard<std::mutex> inv_lk(inventory_ui_mutex());   // keep_items (game thread) never runs inside this
    static int sub = 0;
    // status pills
    char a[160];
    const bool cat_ready = Inventory::CatalogReady();
    if (cat_ready) { int n = 0; for (int c = 0; c < Inventory::CatalogCategoryCount(); ++c) n += Inventory::CatalogItemCount(c); snprintf(a, sizeof a, tr("Items: %d"), n); }
    else snprintf(a, sizeof a, "%s", tr("Items: loading"));
    ui::pill(a, cat_ready ? ui::kBlue : ui::kAmber); ImGui::SameLine(0, S(6));
    ui::pill(Inventory::Ready() ? (Inventory::EditsPersist() ? tr("Inventory ready") : tr("Waiting for save")) : tr("Reading inventory"),
             Inventory::Ready() && Inventory::EditsPersist() ? ui::kGreen : ui::kAmber); ImGui::SameLine(0, S(6));
    ui::pill(tx_active() ? tr("Game saving") : tr("Edits safe"), tx_active() ? ui::kAmber : ui::kGreen);
    const char* names[] = { "PLAYER INVENTORY", "ADD ITEM", "FORGE", "BLESSINGS", "CUSTOM", "PETS", "RECOVER", "DYE", "TRANSMOG" };
    const int nsub = WB_PUBLIC ? 7 : 9;   // public: DYE / TRANSMOG wait for the real transmog + dye system
    if (sub >= nsub) sub = 0;
    const char* tn[9]; for (int i = 0; i < nsub; ++i) tn[i] = tr(names[i]);
    ui::tabs(tn, nsub, &sub);
    if (sub == 0) draw_inventory();
    else if (sub == 1) draw_spawner();
    else if (sub == 2) draw_forge();
    else if (sub == 3) draw_blessings();
    else if (sub == 4) draw_custom();
    else if (sub == 5) draw_pets();
    else if (sub == 6) draw_recover();
    else if (sub == 8) draw_transmog();
    else draw_dye_editor();
}

void item_catalog_load() {}

} // namespace wb
