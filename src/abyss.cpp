// Crimson Bridge - Abyss Links (the game's skill points, shown top-right of the Skills page) per character.
// Found 2026-11-06 on 1.0.0.3576 (analysis\abysslink, HANDOFF "Abyss Links"): the knowledge actor component
// ([[owner+0x68]+0x150]) holds the SkillPointSaveData list at +0xC8 {ptr, u32 n, u32 cap}: 3 entries of 6 bytes
// {u16 available, u16 total earned, u8 owner type (0 Kliff, 1 Oongka, 2 Damiane), u8 pad}.
// Live anchors: Kliff 4, Oongka 112, Damiane 167 (total 167). The server copy is on the party owner's actor; the
// client actors hold mirror copies (the Skills page reads those). We write the "available" u16 on the server copy
// and every matching client copy, through gated_write, after a save backup. No hooks.
// AI doorway: ENGINE.CALL abyss.status | abyss.set {char, amount} | abyss.add {char, amount (negative = remove)}
#include "common.h"
#include "imgui.h"
#include "ui_kit.h"
#include <mutex>
#include <vector>
#include <string>
#include <algorithm>
#include "trinity/game/dye.h"
#include "trinity/game/actor_registry.h"
#include "trinity/game/player.h"

namespace wb {
extern ImFont* g_font_bold;
extern float g_ui_scale;
json guard_cmd_backup(const json& a);   // guard.cpp

namespace {
constexpr uintptr_t kMinP = 0x10000000;
constexpr uintptr_t kOffComp = 0x150, kOffList = 0xC8;
constexpr int kStride = 6;
const char* kNames[3] = { "Kliff", "Oongka", "Damiane" };

struct Entry { uint16_t avail = 0, total = 0; };
struct Copy { uintptr_t list = 0; bool server = false; };
std::mutex g_m;
std::string g_why;

// Validates a list pointer at comp+0xC8: n == cap == 3, owner types 0,1,2 in order, sane values.
bool read_list(uintptr_t comp, uintptr_t* listOut, Entry e[3]) {
    uintptr_t p = 0; uint32_t n = 0, cap = 0;
    if (comp < kMinP || !read_as(comp + kOffList, p) || p < kMinP || !read_as(comp + kOffList + 8, n) || !read_as(comp + kOffList + 12, cap)) return false;
    if (n != 3 || cap < 3 || cap > 16) return false;
    uint8_t raw[18]{};
    if (!safe_read(p, raw, sizeof raw)) return false;
    for (int i = 0; i < 3; ++i) {
        const uint8_t* r = raw + i * kStride;
        if (r[4] != i) return false;
        e[i].avail = *(const uint16_t*)r; e[i].total = *(const uint16_t*)(r + 2);
        if (e[i].avail > 60000 || e[i].total > 60000) return false;
    }
    if (listOut) *listOut = p;
    return true;
}
uintptr_t comp_of(uintptr_t owner) {
    uintptr_t act = 0, c = 0;
    if (owner < kMinP || !read_as(owner + 0x68, act) || act < kMinP || !read_as(act + kOffComp, c) || c < kMinP) return 0;
    return c;
}
// Server copy (party owner) + client mirrors with the same content.
bool find_copies(std::vector<Copy>& out, Entry e[3]) {
    using namespace trinity::game;
    out.clear();
    uintptr_t sl = 0;
    for (int i = 0; i < 3 && !sl; ++i) { const uintptr_t c = comp_of(Player::GetOwner(i)); if (c && read_list(c, &sl, e)) out.push_back({ sl, true }); }
    if (!sl) { const uintptr_t c = comp_of(Player::GetControlledOwner()); if (c && read_list(c, &sl, e)) out.push_back({ sl, true }); }
    if (!sl) { g_why = "skill point list not found (load into the world)"; return false; }
    const ActorRegistryView v = ReadActorRegistry(Dye::ClientRegistryGlobal());
    if (v.bucketCount) {
        for (uint32_t b = 0; b < v.bucketCount; ++b) {
            uint32_t cnt = 0; if (!read_as(v.buckets + uintptr_t{ b } * 0x100, cnt) || cnt > 31) continue;
            for (uint32_t r = 0; r < cnt; ++r) {
                const RegistryActor a = ReadRegistryActor(v, b, r); if (!a.owner) continue;
                uintptr_t cl = 0; Entry ce[3];
                if (!read_list(comp_of(a.owner), &cl, ce) || cl == sl) continue;
                bool same = true; for (int i = 0; i < 3; ++i) if (ce[i].avail != e[i].avail || ce[i].total != e[i].total) same = false;
                if (same && std::none_of(out.begin(), out.end(), [&](const Copy& x) { return x.list == cl; })) out.push_back({ cl, false });
            }
        }
    }
    g_why.clear();
    return true;
}
int char_of(const json& a) {
    if (!a.contains("char")) return -1;
    if (a["char"].is_number_integer()) { const int i = a["char"].get<int>(); return i >= 0 && i < 3 ? i : -1; }
    if (a["char"].is_string()) {
        std::string s = a["char"].get<std::string>(); std::transform(s.begin(), s.end(), s.begin(), ::tolower);
        if (s == "kliff") return 0; if (s == "oongka") return 1; if (s == "damiane" || s == "damian") return 2;
    }
    return -1;
}
json status_json(const std::vector<Copy>& cp, const Entry e[3]) {
    json chars = json::array();
    for (int i = 0; i < 3; ++i) chars.push_back({ {"char", kNames[i]}, {"index", i}, {"available", e[i].avail}, {"total_earned", e[i].total} });
    int cl = 0; for (auto& c : cp) if (!c.server) ++cl;
    return { {"characters", chars}, {"server_list", cp.empty() ? "0x0" : hexstr(cp[0].list)}, {"client_copies", cl} };
}
json do_set(int ci, long long amount) {
    std::lock_guard<std::mutex> lk(g_m);
    std::vector<Copy> cp; Entry e[3];
    if (!find_copies(cp, e)) return fail("NOT_READY", g_why);
    const uint16_t v = (uint16_t)std::clamp<long long>(amount, 0, 9999);
    const json bk = guard_cmd_backup(json{ {"reason", "abyss"} });
    if (!bk.value("ok", false)) return fail("BACKUP_FAILED", "save backup failed - nothing changed");
    int w = 0;
    for (auto& c : cp) if (gated_write(c.list + uintptr_t(ci) * kStride, &v, sizeof v, "abyss:set")) ++w;
    log("[abyss] %s: Abyss Links %u -> %u (%d copies written, backup %s)", kNames[ci], e[ci].avail, v, w,
        bk.contains("data") ? bk["data"].value("path", "?").c_str() : "?");
    e[ci].avail = v;
    json d = status_json(cp, e); d["written"] = w; d["backup"] = bk.contains("data") ? bk["data"].value("path", "") : "";
    return ok(d, std::string(kNames[ci]) + ": Abyss Links set to " + std::to_string(v) + " (open the Skills page again to refresh)");
}
long long g_edit[3] = { 0, 0, 0 };
std::string g_msg; ULONGLONG g_msg_t = 0;
} // namespace

json abyss_call(const std::string& fn, const json& a) {
    if (fn == "abyss.status") {
        std::lock_guard<std::mutex> lk(g_m);
        std::vector<Copy> cp; Entry e[3];
        if (!find_copies(cp, e)) return fail("NOT_READY", g_why);
        return ok(status_json(cp, e));
    }
    const int ci = char_of(a);
    if (ci < 0) return fail("BAD_ARGS", "char must be kliff|oongka|damiane or 0-2");
    if (fn == "abyss.set") {
        if (!a.contains("amount") || !a["amount"].is_number()) return fail("BAD_ARGS", "amount required");
        return do_set(ci, a["amount"].get<long long>());
    }
    if (fn == "abyss.add") {
        if (!a.contains("amount") || !a["amount"].is_number()) return fail("BAD_ARGS", "amount required (negative = remove)");
        Entry e[3]; std::vector<Copy> cp;
        { std::lock_guard<std::mutex> lk(g_m); if (!find_copies(cp, e)) return fail("NOT_READY", g_why); }
        return do_set(ci, (long long)e[ci].avail + a["amount"].get<long long>());
    }
    return fail("NOT_FOUND", "unknown abyss call");
}

// Panel section (Skills tab): one row per character with the live value, quick +/- buttons and a set field.
void draw_abyss_section() {
    using namespace ui;
    label(tr("Abyss Links (skill points)"), kGold);
    std::vector<Copy> cp; Entry e[3]; bool okk;
    { std::lock_guard<std::mutex> lk(g_m); okk = find_copies(cp, e); }
    if (!okk) { ImGui::TextDisabled("%s", tr(g_why).c_str()); return; }
    ImGui::TextDisabled("%s", tr("Per character, as on the Skills page. A save backup is made before each change."));
    for (int i = 0; i < 3; ++i) {
        ImGui::PushID(i);
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%-8s %5u", kNames[i], e[i].avail);
        ImGui::SameLine(ui::S(150.f));
        const int steps[] = { -10, -1, 1, 10, 100 };
        for (int s : steps) {
            char b[16]; sprintf_s(b, "%+d", s);
            if (ghost(b, ui::S(44.f), 0)) { json r = abyss_call("abyss.add", { {"char", i}, {"amount", s} }); g_msg = r.value("message", ""); g_msg_t = GetTickCount64(); }
            ImGui::SameLine(0, ui::S(4.f));
        }
        if (g_edit[i] == 0) g_edit[i] = e[i].avail;
        ImGui::SetNextItemWidth(ui::S(90.f)); ImGui::InputScalar("##set", ImGuiDataType_S64, &g_edit[i]);
        ImGui::SameLine(0, ui::S(4.f));
        if (primary(tr("Set"), ui::S(60.f))) { json r = abyss_call("abyss.set", { {"char", i}, {"amount", g_edit[i]} }); g_msg = r.value("message", ""); g_msg_t = GetTickCount64(); }
        ImGui::PopID();
    }
    if (!g_msg.empty() && GetTickCount64() - g_msg_t < 6000) ImGui::TextColored(ImVec4(0.37f, 0.83f, 0.55f, 1), "%s", tr_msg(g_msg).c_str());
}
} // namespace wb
