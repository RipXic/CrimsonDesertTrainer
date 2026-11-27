// Crimson Bridge - Skills tab: lend any skill (use it without learning it). The in-game skill tree, quests and
// the save keep the real state - see knowledge.cpp. Render thread only (called from panel_draw inside Present).
#include "common.h"
#include "imgui.h"
#include "knowledge.h"
#include "ui_kit.h"
#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace wb {

extern ImFont* g_font_bold;
extern float g_ui_scale;
static float S(float v) { return v * g_ui_scale; }

static int  g_chr = 0;            // 0 Kliff, 1 Damiane, 2 Oongka, 3 common/other, 4 all
static char g_q[64] = "";
static bool g_only_locked = false;
static bool g_show_hidden = false;
static std::vector<SkillRow> g_rows;
static ULONGLONG g_rows_t = 0;
static std::string g_msg;
static ULONGLONG g_msg_t = 0;

void draw_abyss_section();   // abyss.cpp
static bool icontains(const std::string& h, const char* n) {
    if (!n || !*n) return true;
    std::string a = h, b = n;
    std::transform(a.begin(), a.end(), a.begin(), ::tolower); std::transform(b.begin(), b.end(), b.begin(), ::tolower);
    return a.find(b) != std::string::npos;
}
static void note(const std::string& m) { g_msg = m; g_msg_t = GetTickCount64(); }

static bool visible(const SkillRow& s) {
    if (g_chr != 4 && s.chr != g_chr) return false;
    if (s.hidden && !g_show_hidden) return false;
    if (!icontains(s.name + " " + s.id + " " + s.group, g_q)) return false;
    if (g_only_locked) { int r = knowledge_real_level(s.idx); if (r >= s.levels) return false; }
    return true;
}

void draw_skills_tab() {
    const ULONGLONG now = GetTickCount64();
    if (g_rows.empty() || now - g_rows_t > 5000) { g_rows = knowledge_catalog(); g_rows_t = now; }

    std::string why;
    const bool avail = knowledge_available(&why);
    if (g_font_bold) ImGui::PushFont(g_font_bold);
    ImGui::TextUnformatted(tr("Skill lending"));
    if (g_font_bold) ImGui::PopFont();
    ImGui::TextWrapped("%s", tr("Use any skill without learning it. The skill tree, quests and your save still see the real state, "
                       "so story steps that teach a skill keep working."));
    draw_abyss_section();
    ImGui::Separator();
    if (!avail) { ImGui::TextColored(ImVec4(0.95f, 0.7f, 0.27f, 1), tr("Unavailable: %s"), tr(why).c_str()); return; }

    bool on = knowledge_lend_on();
    if (ImGui::Checkbox(tr("Lending on"), &on)) { std::string e; if (!knowledge_set_on(on, &e)) note("Could not turn on: " + e); }
    ImGui::SameLine(0, S(18));
    const int paired = knowledge_paired();
    if (!on) ImGui::TextDisabled("%s", tr("off - lent skills are kept for next time"));
    else if (paired >= 2) ImGui::TextColored(ImVec4(0.37f, 0.83f, 0.55f, 1), "%s", tr("active on your character"));
    else ImGui::TextColored(ImVec4(0.95f, 0.7f, 0.27f, 1), "%s", tr("waiting for your character (leave menus and move a little)"));

    if (g_rows.empty()) { ImGui::TextDisabled("%s", tr("Reading the skill list... (load into the world)")); return; }

    // filters
    static const char* chrs[] = { "Kliff", "Damiane", "Oongka", "Common / other", "All characters" };
    ImGui::SetNextItemWidth(S(150));
    auto chn = [&](int i) { return i >= 3 ? tr(chrs[i]) : chrs[i]; };   // character names stay as the game has them
    if (ImGui::BeginCombo("##chr", chn(g_chr))) {
        for (int i = 0; i < 5; ++i) if (ImGui::Selectable(chn(i), g_chr == i)) g_chr = i;
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##q", tr("Search skills..."), g_q, sizeof g_q);
    ImGui::Checkbox(tr("Only not learned"), &g_only_locked);
    ImGui::SameLine(); ImGui::Checkbox(tr("Show hidden"), &g_show_hidden);

    // bulk actions on what is shown
    std::vector<const SkillRow*> shown; for (auto& s : g_rows) if (visible(s)) shown.push_back(&s);
    if (ImGui::Button(tr("Lend all shown (max level)"))) {
        std::vector<std::pair<uint16_t, int>> v; int skipped = 0;
        for (auto* s : shown) { if (s->risky) { ++skipped; continue; } v.push_back({ s->idx, s->levels }); }
        knowledge_lend_set_many(v);
        note(std::to_string(v.size()) + " skills lent at max level" + (skipped ? " (Call Dragon skipped - toggle it by hand)" : ""));
    }
    ImGui::SameLine();
    if (ImGui::Button(tr("Clear shown"))) {
        std::vector<std::pair<uint16_t, int>> v; for (auto* s : shown) v.push_back({ s->idx, 0 });
        knowledge_lend_set_many(v); note("Cleared " + std::to_string(v.size()) + " skills");
    }
    ImGui::SameLine();
    int lent_total = 0; for (auto& s : g_rows) if (knowledge_lend_get(s.idx) > 0) ++lent_total;
    ImGui::TextDisabled(tr("%zu shown, %d lent"), shown.size(), lent_total);
    if (!g_msg.empty() && now - g_msg_t < 4000) ImGui::TextColored(ImVec4(0.37f, 0.83f, 0.55f, 1), "%s", tr_msg(g_msg).c_str());

    // list grouped by skill-tree branch
    ImGui::BeginChild("##skills", ImVec2(0, 0), ImGuiChildFlags_Borders);
    std::string cur_group; bool open = true;
    const ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV;
    bool in_table = false;
    auto end_table = [&] { if (in_table) { ImGui::EndTable(); in_table = false; } };
    for (auto* s : shown) {
        const std::string grp = (g_chr == 4 ? std::string(chrs[s->chr]) + " - " : std::string()) + s->group;
        if (grp != cur_group) {
            end_table();
            cur_group = grp;
            ImGui::PushID(grp.c_str());
            const std::string disp = (g_chr == 4 ? std::string(chn(s->chr)) + " - " : std::string()) + s->group;
            open = ImGui::CollapsingHeader((disp + "###grp").c_str(), ImGuiTreeNodeFlags_DefaultOpen);
            ImGui::PopID();
            if (open) {
                in_table = ImGui::BeginTable(("##t" + grp).c_str(), 4, tf);
                if (in_table) {
                    ImGui::TableSetupColumn(tr("Lend"), ImGuiTableColumnFlags_WidthFixed, S(24));
                    ImGui::TableSetupColumn(tr("Skill"), ImGuiTableColumnFlags_WidthStretch, 3.f);
                    ImGui::TableSetupColumn(tr("You have"), ImGuiTableColumnFlags_WidthFixed, S(78));
                    ImGui::TableSetupColumn(tr("Lent level"), ImGuiTableColumnFlags_WidthFixed, S(92));
                }
            }
        }
        if (!open || !in_table) continue;
        ImGui::PushID((int)s->idx);
        ImGui::TableNextRow();
        const int real = knowledge_real_level(s->idx);
        int lent = knowledge_lend_get(s->idx);
        const bool learned_max = real >= s->levels;

        ImGui::TableSetColumnIndex(0);
        bool chk = lent > 0;
        ImGui::BeginDisabled(learned_max);
        if (ImGui::Checkbox("##on", &chk)) knowledge_lend_set(s->idx, chk ? s->levels : 0);
        ImGui::EndDisabled();

        ImGui::TableSetColumnIndex(1);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(s->name.c_str());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(tr("%s\nkey %u"), s->id.c_str(), s->key);
        if (s->story) { ImGui::SameLine(); ImGui::TextColored(ImVec4(0.55f, 0.7f, 1.f, 1), "%s", tr("[story]"));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("The main story teaches this one. Lending it is fine - the quest still sees it as not learned.")); }
        if (s->risky) { ImGui::SameLine(); ImGui::TextColored(ImVec4(0.95f, 0.7f, 0.27f, 1), "%s", tr("[story-gated]"));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Unlocks something the story normally gives you later. Story scenes may act oddly.")); }

        ImGui::TableSetColumnIndex(2);
        ImGui::AlignTextToFramePadding();
        if (real < 0) ImGui::TextDisabled("?");
        else if (real == 0) ImGui::TextDisabled("%s", tr("not learned"));
        else if (s->levels > 1) ImGui::Text(tr("lv %d/%d"), real, s->levels);
        else ImGui::TextUnformatted(tr("learned"));

        ImGui::TableSetColumnIndex(3);
        if (learned_max) ImGui::TextDisabled("-");
        else if (s->levels > 1 && lent > 0) {
            int v = lent;
            ImGui::SetNextItemWidth(-1);
            if (ImGui::SliderInt("##lv", &v, std::max(1, real + 1), s->levels, tr("lv %d"))) knowledge_lend_set(s->idx, v);
        }
        else if (s->levels > 1) ImGui::TextDisabled(tr("max %d"), s->levels); else ImGui::TextDisabled("%s", lent > 0 ? tr("lent") : "");
        ImGui::PopID();
    }
    end_table();
    ImGui::EndChild();
}

}  // namespace wb
