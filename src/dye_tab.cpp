// Crimson Bridge - Dye Studio (Items tab > Dye). Uses the engine layer's dye module (src\trinity\game\dye),
// which applies through the game's own dyehouse handler, so colors show live and persist in the save.
// Targets: your character's equipped gear, your mount, or gear in your bag.
#include "common.h"
#include "imgui.h"
#include "trinity/game/dye.h"
#include "trinity/game/dye_data.h"
#include "trinity/game/player.h"
#include "trinity/gui/icons.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <string>
#include <vector>

using namespace trinity;
using namespace trinity::game;

namespace wb {

extern ImFont* g_font_bold;
extern float g_ui_scale;
static float S(float v) { return v * g_ui_scale; }

static int g_target = 0, g_char = 0, g_mount = 0, g_zone = 0, g_family = 0, g_mat = 0, g_wear = 0, g_scope = 0;
static int g_rgbi[3] = { 153, 26, 26 };
static Dye::SlotInfo g_sel{};
static bool g_have_sel = false;
static char g_profile_name[64] = "My look";
static char g_filter[64] = "";

// ------------------------------------------------------------------ presets (quick colors)
struct Preset { const char* name; uint8_t r, g, b; };
static const Preset kPresets[12] = {
    { "Crimson", 150, 18, 28 }, { "Blood", 92, 8, 12 }, { "Ember", 196, 74, 22 }, { "Gold", 196, 152, 52 },
    { "Bone", 222, 212, 188 }, { "Snow", 238, 238, 236 }, { "Silver", 160, 164, 170 }, { "Iron", 62, 64, 68 },
    { "Midnight", 22, 24, 44 }, { "Royal", 70, 32, 110 }, { "Forest", 30, 70, 38 }, { "Leather", 98, 64, 38 },
};

// ------------------------------------------------------------------ undo: snapshots replayed one request at a time
struct ZoneSnap { uint16_t tag; int zone; bool had; Dye::Channel c; };
struct UndoStep { int mode; std::vector<ZoneSnap> zones; std::string what; };
static std::deque<UndoStep> g_undo;            // newest at the back, max 10
static std::deque<ZoneSnap> g_replay;          // an undo in progress
static int g_replay_mode = -1;

static void snap_slot(std::vector<ZoneSnap>& out, uint16_t tag) {
    for (int z = 0; z < 12; ++z) {
        ZoneSnap s{ tag, z, false, {} };
        s.had = Dye::GetChannel(tag, z, &s.c, nullptr);
        out.push_back(s);
    }
}
static void push_undo(std::vector<uint16_t> tags, const std::string& what) {
    UndoStep u{ Dye::GetTargetMode(), {}, what };
    for (uint16_t t : tags) snap_slot(u.zones, t);
    g_undo.push_back(std::move(u));
    while (g_undo.size() > 10) g_undo.pop_front();
}
static void undo_pump() {
    if (g_replay.empty() || Dye::Busy() || tx_active()) return;
    if (Dye::GetTargetMode() != g_replay_mode) { g_replay.clear(); toast("Undo stopped - switch back to the same target to undo"); return; }
    ZoneSnap s = g_replay.front(); g_replay.pop_front();
    Dye::Channel now{};
    bool has_now = Dye::GetChannel(s.tag, s.zone, &now, nullptr);
    if (s.had) Dye::Apply(s.tag, s.zone, s.c, nullptr);
    else if (has_now) Dye::Clear(s.tag, s.zone, nullptr);
    if (g_replay.empty()) toast("Undone");
}

// ------------------------------------------------------------------ color helpers
static int nearest_family(int r, int g, int b) {
    int best = 0; long bd = 1L << 30;
    for (int f = 0; f < kDyeFamilyCount; ++f)
        for (int s = kDyeNeutrals; s < kDyeShadeCount; ++s) {
            const auto& c = kDyeFamilies[f].shades[s];
            long d = (long)(c.r - r) * (c.r - r) + (long)(c.g - g) * (c.g - g) + (long)(c.b - b) * (c.b - b);
            if (d < bd) { bd = d; best = f; }
        }
    return best;
}
static void set_rgb(int r, int g, int b) { g_rgbi[0] = r; g_rgbi[1] = g; g_rgbi[2] = b; }
static Dye::Channel make_channel() {
    Dye::Channel c{};
    for (int& v : g_rgbi) v = std::clamp(v, 0, 255);
    c.groupKey = kDyeFamilies[nearest_family(g_rgbi[0], g_rgbi[1], g_rgbi[2])].key;   // the record stores family + raw RGB
    c.r = (uint8_t)g_rgbi[0]; c.g = (uint8_t)g_rgbi[1]; c.b = (uint8_t)g_rgbi[2];
    c.materialId = g_mat == 0 ? 0xFFFF : (uint16_t)g_mat;
    c.repair = (uint8_t)((g_wear * 127) / 100);
    return c;
}

static void report_status() {
    if (!Dye::HasResult()) return;
    switch (Dye::Status()) {
        case Dye::OpState::Done: if (g_replay.empty()) toast("Dye applied"); break;
        case Dye::OpState::DoneDataOnly: toast("Dye saved - it shows after you re-equip the piece or reload"); break;
        case Dye::OpState::Failed: toast(WB_PUBLIC ? "The game refused that dye (see trainer.log)" : "The game refused that dye (see Bridge log)"); break;
        case Dye::OpState::NoDyedZones: toast("Nothing to change on that piece"); break;
        case Dye::OpState::ProfileSaved: toast("Look saved"); break;
        case Dye::OpState::ProfileSaveFailed: toast("Could not save the look: " + Dye::ProfileError()); break;
        default: break;
    }
}

static bool contains_ci(const char* hay, const char* needle) {
    if (!needle[0]) return true;
    std::string h(hay), n(needle);
    std::transform(h.begin(), h.end(), h.begin(), ::tolower); std::transform(n.begin(), n.end(), n.begin(), ::tolower);
    return h.find(n) != std::string::npos;
}

// the editor for the selected piece (g_sel): zones, color, material, apply, saved looks
static void draw_piece_body() {
    if (g_font_bold) ImGui::PushFont(g_font_bold);
    ImGui::Text("%s", g_sel.itemName);
    if (g_font_bold) ImGui::PopFont();
    if (g_target == 2) ImGui::TextDisabled("%s", tr("Bag item: the color is saved on the item - equip it to see it on your character."));

    // zone: All + 1..12, each button shows that zone's current color
    ImGui::TextUnformatted(tr("Zone")); ImGui::SameLine();
    if (ImGui::RadioButton(tr("All"), g_zone == 0)) g_zone = 0;
    for (int z = 1; z <= 12; ++z) {
        Dye::Channel c{};
        bool has = Dye::GetChannel(g_sel.tag, z - 1, &c, nullptr);
        ImGui::SameLine(0, S(4));
        ImGui::PushID(200 + z);
        ImVec4 col = has ? ImVec4(c.r / 255.f, c.g / 255.f, c.b / 255.f, 1) : ImVec4(0.16f, 0.13f, 0.14f, 1);
        if (g_zone == z) ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.f);
        char tip[160]; snprintf(tip, sizeof tip, has ? tr("Zone %d (dyed)") : tr("Zone %d (natural)"), z);
        if (ImGui::ColorButton(tip, col, ImGuiColorEditFlags_NoAlpha, ImVec2(S(20), S(20)))) {
            g_zone = z;
            if (has) { set_rgb(c.r, c.g, c.b); g_mat = (c.materialId == 0xFFFF || c.materialId > 10) ? 0 : c.materialId; g_wear = c.repair > 127 ? 0 : (c.repair * 100) / 127; }
        }
        if (g_zone == z) ImGui::PopStyleVar();
        ImGui::PopID();
    }

    // color: picker + exact RGB + presets + game palette
    float rgbf[3] = { g_rgbi[0] / 255.f, g_rgbi[1] / 255.f, g_rgbi[2] / 255.f };
    ImGui::SetNextItemWidth(S(220));
    if (ImGui::ColorPicker3("##pick", rgbf, ImGuiColorEditFlags_PickerHueWheel | ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoInputs))
        set_rgb((int)std::lround(rgbf[0] * 255), (int)std::lround(rgbf[1] * 255), (int)std::lround(rgbf[2] * 255));
    ImGui::SameLine();
    ImGui::BeginGroup();
    const char* lab[3] = { "Red", "Green", "Blue" };
    for (int k = 0; k < 3; ++k) { ImGui::SetNextItemWidth(S(120)); if (ImGui::InputInt(tr(lab[k]), &g_rgbi[k], 1, 10)) g_rgbi[k] = std::clamp(g_rgbi[k], 0, 255); }
    ImGui::ColorButton("##now", ImVec4(g_rgbi[0] / 255.f, g_rgbi[1] / 255.f, g_rgbi[2] / 255.f, 1), ImGuiColorEditFlags_NoTooltip, ImVec2(S(120), S(26)));
    ImGui::Spacing(); ImGui::TextDisabled("%s", tr("Quick colors"));
    for (int k = 0; k < 12; ++k) {
        if (k % 6) ImGui::SameLine(0, S(4));
        ImGui::PushID(300 + k);
        if (ImGui::ColorButton(tr(kPresets[k].name), ImVec4(kPresets[k].r / 255.f, kPresets[k].g / 255.f, kPresets[k].b / 255.f, 1), 0, ImVec2(S(22), S(22))))
            set_rgb(kPresets[k].r, kPresets[k].g, kPresets[k].b);
        ImGui::PopID();
    }
    ImGui::EndGroup();

    ImGui::SetNextItemWidth(S(150));
    if (ImGui::BeginCombo(trl("Game palette###gpal").c_str(), kDyeFamilies[g_family].name)) {
        for (int f = 0; f < kDyeFamilyCount; ++f) if (ImGui::Selectable(kDyeFamilies[f].name, f == g_family)) g_family = f;
        ImGui::EndCombo();
    }
    float sw = S(16);
    for (int s = 0; s < kDyeShadeCount; ++s) {
        const auto& c = kDyeFamilies[g_family].shades[s];
        bool newRow = s == 0 || s == kDyeNeutrals || (s > kDyeNeutrals && (s - kDyeNeutrals) % kDyeGridCols == 0);
        if (!newRow) ImGui::SameLine(0, S(2));
        ImGui::PushID(1000 + s);
        if (ImGui::ColorButton("##sh", ImVec4(c.r / 255.f, c.g / 255.f, c.b / 255.f, 1), ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoBorder, ImVec2(sw, sw)))
            set_rgb(c.r, c.g, c.b);
        ImGui::PopID();
    }

    // material + wear
    ImGui::SetNextItemWidth(S(160));
    const char* mats[] = { "Natural", "Material 1", "Material 2", "Material 3", "Material 4", "Material 5", "Material 6", "Material 7", "Material 8", "Material 9", "Material 10" };
    const char* mats_tr[11]; for (int k = 0; k < 11; ++k) mats_tr[k] = tr(mats[k]);
    ImGui::Combo(trl("Material###dmat").c_str(), &g_mat, mats_tr, 11);
    ImGui::SameLine(); ImGui::SetNextItemWidth(S(140)); ImGui::SliderInt(trl("Wear###dwear").c_str(), &g_wear, 0, 100, "%d%%");

    // scope + actions
    ImGui::Spacing();
    ImGui::TextUnformatted(tr("Apply to")); ImGui::SameLine();
    ImGui::RadioButton(g_zone == 0 ? tr("Whole piece") : tr("This zone"), &g_scope, 0);
    if (g_target == 0) { ImGui::SameLine(); ImGui::RadioButton(tr("Everything I'm wearing"), &g_scope, 1); }
    if (g_target != 0 && g_scope == 1) g_scope = 0;

    bool busy = Dye::Busy() || tx_active() || !g_replay.empty();
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(tr("Apply dye"), ImVec2(S(150), S(30)))) {
        guard_note_feature("dye:apply");
        if (g_scope == 1) {
            std::vector<uint16_t> tags; int m = Dye::SlotCount();
            for (int i = 0; i < m; ++i) { Dye::SlotInfo s{}; if (Dye::GetSlot(i, &s)) tags.push_back(s.tag); }
            push_undo(tags, "dye everything");
            Dye::ApplyAllEquipped(make_channel());
        } else {
            push_undo({ g_sel.tag }, "dye " + std::string(g_sel.itemName));
            if (!Dye::Apply(g_sel.tag, g_zone - 1, make_channel(), &g_sel)) { g_undo.pop_back(); toast("That piece changed - select it again"); }
        }
    }
    ImGui::SameLine();
    if (ImGui::Button(g_zone == 0 ? tr("Remove dye") : tr("Remove dye in zone"), ImVec2(S(150), S(30)))) {
        guard_note_feature("dye:clear");
        push_undo({ g_sel.tag }, "remove dye");
        if (!Dye::Clear(g_sel.tag, g_zone - 1, &g_sel)) { g_undo.pop_back(); toast("That piece changed - select it again"); }
    }
    ImGui::SameLine();
    if (ImGui::Button(tr("Material / wear only"), ImVec2(S(160), S(30)))) {
        push_undo({ g_sel.tag }, "material");
        Dye::Retouch(g_sel.tag, g_zone - 1, true, g_mat == 0 ? 0xFFFF : (uint16_t)g_mat, true, (uint8_t)((g_wear * 127) / 100), &g_sel);
    }
    ImGui::EndDisabled();

    // saved looks
    ImGui::Spacing(); ImGui::Separator(); ImGui::TextUnformatted(tr("Saved looks for this piece"));
    ImGui::SetNextItemWidth(S(180)); ImGui::InputText("##pn", g_profile_name, sizeof g_profile_name); ImGui::SameLine();
    if (ImGui::Button(tr("Save current look"))) Dye::SaveProfile(g_sel.tag, g_profile_name, 0, &g_sel);
    for (auto& p : Dye::Profiles()) {
        if (p.typeId != g_sel.typeId) continue;
        ImGui::PushID((int)p.id);
        ImGui::Text("%s", p.name); ImGui::SameLine();
        if (ImGui::SmallButton(tr("Apply"))) { push_undo({ g_sel.tag }, "saved look"); Dye::ApplyProfile(g_sel.tag, p.id, &g_sel); }
        ImGui::SameLine(); if (ImGui::SmallButton(tr("Delete"))) Dye::DeleteProfile(p.id);
        ImGui::PopID();
    }
}

static int active_char_seh() { int a = 0; __try { a = trinity::game::Player::GetActiveCharacterIdx(); } __except (EXCEPTION_EXECUTE_HANDLER) { a = 0; } return a < 0 || a > 2 ? 0 : a; }

// Appearance page (appearance.cpp): the color editor for the worn piece in slot `tag` of the character you play.
bool draw_dye_for_tag(uint16_t tag) {
    report_status();
    undo_pump();
    if (g_target != 0) { g_target = 0; Dye::SetTargetMode(0); g_have_sel = false; g_scope = 0; }
    const int ch = active_char_seh();
    if (g_char != ch) { g_char = ch; Dye::SetActiveCharacter(ch); g_have_sel = false; }
    if (!Dye::Ready()) { ImGui::TextDisabled("%s", tr("Dye needs your equipment loaded - be in the world (change any gear piece once if this stays).")); return false; }
    const int n = Dye::SlotCount(); bool found = false;
    for (int i = 0; i < n; ++i) {
        Dye::SlotInfo s{}; if (!Dye::GetSlot(i, &s) || s.tag != tag) continue;
        if (!g_have_sel || g_sel.tag != tag) g_zone = 0;
        g_sel = s; g_have_sel = true; found = true; break;
    }
    if (!found) { ImGui::TextDisabled("%s", tr("This piece cannot be dyed here.")); return false; }
    ImGui::BeginDisabled(g_undo.empty() || !g_replay.empty() || Dye::Busy());
    if (ImGui::Button(g_undo.empty() ? tr("Undo") : (std::string(tr("Undo:")) + " " + tr_msg(g_undo.back().what)).c_str())) {
        UndoStep u = g_undo.back(); g_undo.pop_back();
        g_replay_mode = u.mode; g_replay.assign(u.zones.begin(), u.zones.end());
    }
    ImGui::EndDisabled();
    if (Dye::Busy() || !g_replay.empty()) { ImGui::SameLine(); ImGui::TextColored(ImVec4(0.95f, 0.7f, 0.27f, 1), "%s", tr("working...")); }
    if (!g_sel.dyeable) ImGui::TextColored(ImVec4(0.88f, 0.66f, 0.29f, 1), "%s", tr("The game does not list this piece as dyeable - colors may not show."));
    draw_piece_body();
    return true;
}

void draw_dye_editor() {
    report_status();
    undo_pump();

    // ---- target
    const char* chars[] = { "Kliff", "Damiane", "Oongka" };
    ImGui::SetNextItemWidth(S(170));
    const char* targets[] = { tr("What I'm wearing"), tr("My mount / horse"), tr("Gear in my bag") };
    if (ImGui::Combo("##dtarget", &g_target, targets, 3)) {
        Dye::SetTargetMode(g_target); g_have_sel = false; g_scope = 0;
    }
    ImGui::SameLine(); ImGui::SetNextItemWidth(S(130));
    if (g_target == 1) { if (ImGui::InputInt(tr("Mount #"), &g_mount)) { g_mount = std::max(0, g_mount); Dye::SetActiveMount(g_mount); g_have_sel = false; } }
    else { if (ImGui::Combo("##dchar", &g_char, chars, 3)) { Dye::SetActiveCharacter(g_char); g_have_sel = false; } }
    ImGui::SameLine();
    if (ImGui::Button(tr("View in game"))) { overlay_set_visible(false); toast("Looking at your character - press " + panel_key_name() + " to come back"); }
    ImGui::SameLine();
    ImGui::BeginDisabled(g_undo.empty() || !g_replay.empty() || Dye::Busy());
    if (ImGui::Button(g_undo.empty() ? tr("Undo") : (std::string(tr("Undo:")) + " " + tr_msg(g_undo.back().what)).c_str())) {
        UndoStep u = g_undo.back(); g_undo.pop_back();
        g_replay_mode = u.mode; g_replay.assign(u.zones.begin(), u.zones.end());
    }
    ImGui::EndDisabled();
    if (!Dye::Ready()) { ImGui::TextDisabled("%s", tr("Dye needs your equipment loaded - be in the world (change any gear piece once if this stays).")); return; }
    if (Dye::Busy() || !g_replay.empty()) { ImGui::SameLine(); ImGui::TextColored(ImVec4(0.95f, 0.7f, 0.27f, 1), "%s", tr("working...")); }
    ImGui::Separator();

    // ---- left: pieces
    ImGui::BeginChild("##dslots", ImVec2(S(270), 0), ImGuiChildFlags_Borders);
    if (g_target == 2) { ImGui::SetNextItemWidth(-1); ImGui::InputTextWithHint("##dfilter", tr("Search bag..."), g_filter, sizeof g_filter); }
    int n = Dye::SlotCount(), shown = 0;
    for (int i = 0; i < n; ++i) {
        Dye::SlotInfo s{};
        if (!Dye::GetSlot(i, &s)) continue;
        if (g_target == 2 && !contains_ci(s.itemName, g_filter)) continue;
        ++shown;
        ImGui::PushID(i);
        ImVec2 p = ImGui::GetCursorScreenPos(); float h = S(40);
        bool sel = g_have_sel && s.SameTarget(g_sel);
        if (ImGui::Selectable("##s", sel, 0, ImVec2(0, h))) { g_sel = s; g_have_sel = true; g_zone = 0; }
        if (sel) g_sel = s;   // keep the identity fresh as the snapshot refreshes
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ui::DrawItemIcon(dl, s.icon, ImVec2(p.x + S(2), p.y + S(2)), ImVec2(p.x + h - S(2), p.y + h - S(2)));
        dl->AddText(ImVec2(p.x + h + S(6), p.y + S(2)), IM_COL32(235, 229, 229, 255), s.itemName);
        char sub[256]; snprintf(sub, sizeof sub, s.dyeCount == 1 ? tr("%s - %u dyed zone") : tr("%s - %u dyed zones"), tr(s.slotName), s.dyeCount);
        dl->AddText(ImVec2(p.x + h + S(6), p.y + h * 0.5f), IM_COL32(150, 140, 142, 255), sub);
        ImGui::PopID();
    }
    if (!shown) ImGui::TextDisabled("%s", g_target == 2 ? tr("No dyeable gear in your bag.") : tr("Nothing equipped."));
    ImGui::EndChild();
    ImGui::SameLine();

    // ---- right: editor
    ImGui::BeginChild("##dedit", ImVec2(0, 0), ImGuiChildFlags_Borders);
    if (!g_have_sel) { ImGui::TextDisabled("%s", tr("Pick a piece on the left.")); ImGui::EndChild(); return; }
    draw_piece_body();
    ImGui::EndChild();
}

} // namespace wb
