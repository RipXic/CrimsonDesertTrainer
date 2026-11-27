// Crimson Bridge - Camp tab (Greymane camp): camp resources (Funds, Food/provisions, Timber, Stone, Armaments)
// read from the game's "Money" storage (shown as "Camp" in Items), set / add amounts, quick fills, and the
// in-game clock skips that finish dispatch missions and expansions (they run on in-game time).
// Resource writes go through Inventory::SetQuantity (client + server holders, same as the Items tab).
// AI doorway: ENGINE.CALL camp.status | camp.set {key, qty} | camp.add {key, amount} | camp.fill {qty}
#include "common.h"
#include "imgui.h"
#include "ui_kit.h"
#include "trinity/game/inventory.h"
#include "trinity/game/world.h"
#include "trinity/gui/icons.h"
#include <map>

namespace wb {
using trinity::game::Inventory;
using trinity::game::World;

extern ImFont* g_font_bold;
extern float g_ui_scale;
static float S(float v) { return v * g_ui_scale; }
std::mutex& inventory_ui_mutex();
json dispatch_finish(int hours); int dispatch_skip_hours(); void dispatch_set_skip_hours(int h);   // dispatch.cpp
bool feature_on(const std::string& name); json feature_set(const std::string& name, const json& value);

struct CampRes { const char* key; const char* label; const char* what; uint32_t col; };
static const CampRes kRes[] = {
    { "Money_Camp_Money",  "Camp Funds",  "Packaging trade goods, camp purchases", ui::kAmber },
    { "Money_Camp_Food",   "Provisions (Food)", "Feeds dispatch missions - missions stop when it runs out", ui::kGreen },
    { "Money_Camp_Wood",   "Timber",      "Expansions and buildings", 0xB08050 },
    { "Money_Camp_Stone",  "Stone",       "Expansions and buildings", 0x9AA3B5 },
    { "Money_Camp_Weapon", "Armaments",   "Weapons/armor stock - the late expansion bottleneck", ui::kAccentHi },
};
static constexpr int kNRes = sizeof(kRes) / sizeof(kRes[0]);

struct Found { bool have = false; int st = -1, cat = -1, idx = -1; int64_t qty = 0, bag = 0; uint16_t type = 0; std::string icon; };
static bool is_camp_storage(int st) { const char* n = Inventory::StorageName(st); return n && _stricmp(n, "Camp") == 0; }

// caller holds inventory_ui_mutex
static Found find_res(const char* key) {
    Found f;
    f.type = Inventory::FindTypeIdByKey(key);
    for (int st = 0; st < Inventory::StorageCount(); ++st)
        for (int c = 0; c < Inventory::CategoryCount(st); ++c)
            for (int i = 0; i < Inventory::ItemCount(st, c); ++i) {
                Inventory::ItemInfo it{};
                if (!Inventory::GetItemInfo(st, c, i, &it) || !it.key || _stricmp(it.key, key) != 0) continue;
                f.type = it.typeId; if (f.icon.empty() && it.icon) f.icon = it.icon;
                if (!is_camp_storage(st)) { f.bag += it.qty; continue; }        // carried, not yet given to the camp
                if (!f.have || it.qty > f.qty) { f.have = true; f.st = st; f.cat = c; f.idx = i; f.qty = it.qty; }
            }
    if (f.icon.empty() && f.type) { char b[96] = ""; Inventory::IconForTypeId(f.type, b, sizeof b); f.icon = b; }
    return f;
}

// set an exact amount; adds a new stack when the camp has none of it yet
static bool set_res(const char* key, int64_t qty, std::string& err) {
    qty = std::max<int64_t>(0, std::min<int64_t>(qty, 999999999));
    if (tx_active()) { err = "the game is saving - try again in a second"; return false; }
    if (!Inventory::EditsPersist()) { err = "inventory not ready (load your save)"; return false; }
    Found f = find_res(key);
    bool okk = false;
    if (f.have) okk = Inventory::SetQuantity(f.st, f.cat, f.idx, qty);
    else if (qty > 0 && f.type) okk = Inventory::AddItem(f.type, qty);
    else { err = "resource not found"; return false; }
    Inventory::ForceRefresh();
    if (!okk) err = "the write did not go through";
    return okk;
}

json camp_call(const std::string& fn, const json& a) {
    std::lock_guard<std::mutex> lk(inventory_ui_mutex());
    if (!Inventory::Ready()) return fail("NOT_READY", "inventory not ready");
    Inventory::ForceRefresh();
    if (fn == "camp.status") {
        json out = json::array();
        for (auto& r : kRes) { Found f = find_res(r.key); out.push_back({ {"key", r.key}, {"label", r.label}, {"qty", f.qty}, {"present", f.have}, {"type", f.type},
                                                                          {"in_bag", f.bag} }); }
        return ok(out);
    }
    std::string err;
    if (fn == "camp.set" || fn == "camp.add") {
        const std::string key = a.value("key", std::string());
        bool known = false; for (auto& r : kRes) if (key == r.key) known = true;
        if (!known) return fail("BAD_KEY", "key must be one of Money_Camp_Money/Food/Wood/Stone/Weapon");
        int64_t v = a.contains("qty") ? a["qty"].get<int64_t>() : a.value("amount", (int64_t)0);
        if (fn == "camp.add") v += find_res(key.c_str()).qty;
        guard_note_feature("camp:set");
        if (!set_res(key.c_str(), v, err)) return fail("FAILED", err);
        return ok({ {"key", key}, {"qty", find_res(key.c_str()).qty} });
    }
    if (fn == "inventory.dump") {        // every stack: storage, type, key, name, qty (for repairs)
        json out = json::array();
        for (int st = 0; st < Inventory::StorageCount(); ++st)
            for (int c = 0; c < Inventory::CategoryCount(st); ++c)
                for (int i = 0; i < Inventory::ItemCount(st, c); ++i) {
                    Inventory::ItemInfo it{}; if (!Inventory::GetItemInfo(st, c, i, &it) || !it.typeId) continue;
                    out.push_back({ {"st", st}, {"storage", Inventory::StorageName(st)}, {"cat", c}, {"idx", i}, {"type", it.typeId},
                                    {"key", it.key ? it.key : ""}, {"name", it.name ? it.name : ""}, {"qty", it.qty} });
                }
        return ok(out);
    }
    if (fn == "inventory.set_total") {   // {type, qty, storage?}: first stack gets qty, other stacks of the type in that storage -> 1
        const uint16_t t = (uint16_t)a.value("type", 0); int64_t q = a.value("qty", (int64_t)1); const std::string sn = a.value("storage", std::string("Inventory"));
        if (tx_active() || !Inventory::EditsPersist()) return fail("BUSY", "game saving / not ready");
        int n = 0; bool first = true;
        for (int st = 0; st < Inventory::StorageCount(); ++st) {
            if (_stricmp(Inventory::StorageName(st), sn.c_str()) != 0) continue;
            for (int c = 0; c < Inventory::CategoryCount(st); ++c)
                for (int i = 0; i < Inventory::ItemCount(st, c); ++i) {
                    Inventory::ItemInfo it{}; if (!Inventory::GetItemInfo(st, c, i, &it) || it.typeId != t) continue;
                    if (Inventory::SetQuantity(st, c, i, first ? std::max<int64_t>(q, 1) : 1)) ++n;
                    first = false;
                }
        }
        Inventory::ForceRefresh();
        return ok({ {"stacks", n} });
    }
    if (fn == "camp.fill") {
        const int64_t q = a.value("qty", (int64_t)10000); int n = 0;
        guard_note_feature("camp:fill");
        for (auto& r : kRes) if (find_res(r.key).qty < q && set_res(r.key, q, err)) ++n;
        return ok({ {"filled", n}, {"error", err} });
    }
    return fail("NOT_FOUND", "no camp call '" + fn + "'");
}

// ------------------------------------------------------------------ UI
void draw_camp_tab() {
    std::lock_guard<std::mutex> lk(inventory_ui_mutex());
    static long long edit[kNRes] = {};
    static bool inited[kNRes] = {};
    static long long fill_to = 10000;
    static ULONGLONG last = 0;
    static Found cur[kNRes];

    if (!Inventory::Ready()) { ImGui::TextDisabled("%s", tr("Reading your inventory... load into the world.")); return; }
    const ULONGLONG now = GetTickCount64();
    if (now - last > 500) { Inventory::Refresh(); for (int i = 0; i < kNRes; ++i) cur[i] = find_res(kRes[i].key); last = now; }

    ui::pill(Inventory::EditsPersist() ? tr("Camp ready") : tr("Waiting for save"), Inventory::EditsPersist() ? ui::kGreen : ui::kAmber); ImGui::SameLine(0, S(6));
    ui::pill(tx_active() ? tr("Game saving") : tr("Edits safe"), tx_active() ? ui::kAmber : ui::kGreen);
    ImGui::Dummy(ImVec2(0, S(4)));
    if (g_font_bold) ImGui::PushFont(g_font_bold);
    ImGui::TextUnformatted(tr("GREYMANE CAMP - RESOURCES"));
    if (g_font_bold) ImGui::PopFont();
    ImGui::TextDisabled("%s", tr("What Carl's Supply Chest holds. Set any amount, or add on top. Missions and expansions spend from these."));
    ImGui::Dummy(ImVec2(0, S(4)));

    const bool busy = tx_active() || !Inventory::EditsPersist();
    const float avail = ImGui::GetContentRegionAvail().x;
    const int cols = avail > S(900) ? 3 : avail > S(560) ? 2 : 1;
    const float cw = (avail - S(10) * (cols - 1)) / cols, ch = S(214);
    for (int i = 0; i < kNRes; ++i) {
        const CampRes& r = kRes[i]; Found& f = cur[i];
        if (!inited[i]) { edit[i] = f.qty; inited[i] = true; }
        ImGui::PushID(i);
        ui::card_begin("##res", ImVec2(cw, ch));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos(); const float isz = S(52);
        dl->AddRectFilled(p, ImVec2(p.x + isz, p.y + isz), ui::rgb(ui::kBg), S(8));
        if (f.icon.empty() || !trinity::ui::DrawItemIcon(dl, f.icon.c_str(), ImVec2(p.x + S(4), p.y + S(4)), ImVec2(p.x + isz - S(4), p.y + isz - S(4))))
            dl->AddCircleFilled(ImVec2(p.x + isz / 2, p.y + isz / 2), S(12), ui::rgb(r.col));
        dl->AddRect(p, ImVec2(p.x + isz, p.y + isz), ui::rgb(r.col), S(8), 0, S(1.5f));
        ImGui::Dummy(ImVec2(isz, isz)); ImGui::SameLine(0, S(10));
        ImGui::BeginGroup();
        if (g_font_bold) ImGui::PushFont(g_font_bold);
        ImGui::TextUnformatted(tr(r.label));
        if (g_font_bold) ImGui::PopFont();
        ImGui::TextColored(ui::rgbv(r.col), "%lld", (long long)f.qty);
        if (!f.have) { ImGui::SameLine(); ImGui::TextDisabled("%s", tr("(none in camp yet)")); }
        if (f.bag > 0) ImGui::TextDisabled(tr("Carried in your bag: %lld"), (long long)f.bag);
        ImGui::EndGroup();
        ImGui::PushStyleColor(ImGuiCol_Text, ui::rgbv(ui::kDim)); ImGui::TextWrapped("%s", tr(r.what)); ImGui::PopStyleColor();
        ui::stepper("##q", &edit[i], 0, 999999999);
        ImGui::BeginDisabled(busy);
        auto add = [&](const char* l, long long d) {
            if (ui::ghost(l)) { std::string e; guard_note_feature("camp:set"); if (set_res(r.key, f.qty + d, e)) { toast(std::string(r.label) + " +" + std::to_string(d)); last = 0; } else toast(e); }
            ImGui::SameLine(0, S(4));
        };
        add("+100", 100); add("+1k", 1000); add("+10k", 10000);
        if (ui::primary(tr("SET"), -1)) {
            std::string e; guard_note_feature("camp:set");
            if (set_res(r.key, edit[i], e)) { toast(std::string(r.label) + " set to " + std::to_string(edit[i])); last = 0; } else toast(e);
        }
        ImGui::EndDisabled();
        ui::card_end();
        ImGui::PopID();
        if ((i + 1) % cols != 0 && i + 1 < kNRes) ImGui::SameLine(0, S(10));
    }

    ImGui::Dummy(ImVec2(0, S(8)));
    ui::card_begin("##fill", ImVec2(0, S(84)));
    ui::label(tr("Fill every resource"));
    ImGui::SetNextItemWidth(S(180)); ui::stepper("##fillq", &fill_to, 0, 999999999, S(180)); ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (ui::primary(tr("FILL ALL"), S(140))) {
        std::string e; int n = 0; guard_note_feature("camp:fill");
        for (auto& r : kRes) if (set_res(r.key, fill_to, e)) ++n;
        toast("Camp resources set to " + std::to_string(fill_to) + (n < kNRes ? " (" + std::to_string(n) + " of " + std::to_string(kNRes) + ")" : ""));
        last = 0; for (int i = 0; i < kNRes; ++i) inited[i] = false;
    }
    ImGui::SameLine();
    if (ui::ghost(tr("Max (Fourth Expansion: 1.5k arms, 2.5k stone/timber, 4k food)"))) {
        std::string e; guard_note_feature("camp:fill");
        set_res("Money_Camp_Weapon", std::max<int64_t>(cur[4].qty, 1500), e); set_res("Money_Camp_Stone", std::max<int64_t>(cur[3].qty, 2500), e);
        set_res("Money_Camp_Wood", std::max<int64_t>(cur[2].qty, 2500), e);  set_res("Money_Camp_Food", std::max<int64_t>(cur[1].qty, 4000), e);
        toast("Enough for the Fourth Expansion"); last = 0; for (int i = 0; i < kNRes; ++i) inited[i] = false;
    }
    ImGui::EndDisabled();
    ui::card_end();

    ImGui::Dummy(ImVec2(0, S(6)));
    ui::card_begin("##time", ImVec2(0, S(104)));
    ui::label(tr("Finish timers - dispatch missions and expansions run on in-game time"));
    int d = 0, h = 0, m = 0;
    if (World::GetCurrentTimeOfDay(&d, &h, &m)) ImGui::Text(tr("Now: day %d, %02d:%02d"), d, h, m); else ImGui::TextDisabled("%s", tr("Clock not found yet."));
    for (int hrs : { 1, 6, 12, 18, 24 }) {
        char l[32]; sprintf_s(l, "+%d h", hrs);
        if (ui::ghost(l)) { if (World::AdvanceTimeOfDayHours(hrs)) toast("Clock moved " + std::to_string(hrs) + " h"); else toast("Could not move the clock"); }
        ImGui::SameLine(0, S(6));
    }
    ImGui::NewLine();
    ImGui::TextDisabled("%s", tr("Expansions finish 18 h after you pay for them. Timed world events move with the clock too."));
    ui::card_end();

    ImGui::Dummy(ImVec2(0, S(6)));
    ui::card_begin("##dispatch", ImVec2(0, S(150)));
    ui::label(tr("Dispatch missions"));
    {
        static long long skip = -1; if (skip < 0) skip = dispatch_skip_hours();
        ImGui::TextDisabled("%s", tr("Skip hours")); ImGui::SameLine();
        if (ui::stepper("##skiph", &skip, 1, 72, S(150))) dispatch_set_skip_hours((int)skip);
        ImGui::SameLine(0, S(10));
        if (ui::primary(tr("FINISH MISSIONS NOW"), S(220))) { json r = dispatch_finish((int)skip); if (!r.value("ok", false)) toast(r.value("message", std::string("Could not move the clock"))); }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Moves the in-game clock FORWARD by the skip hours (never backward) so running dispatch missions finish.\nThe time left on each mission can't be read yet, so it skips a fixed amount (default 24 h - every mission\ntakes 1 in-game day on this game version). The WHOLE world clock moves: NPC schedules, timed events,\ncamp expansions, weather and day/night. Claim the rewards at the camp afterwards."));
        bool sh = feature_on("short_missions");
        if (ImGui::Checkbox(tr("Short missions (new missions take 1 in-game day)"), &sh)) { json r = feature_set("short_missions", sh); if (!r.value("ok", false)) toast(r.value("message", std::string("failed"))); }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Only missions you start while this is on. Off puts the original durations back.\nOn game 1.0.0.3479 every mission already takes 1 day, so it changes nothing there."));
        ImGui::TextDisabled("%s", tr("Missions run on in-game time. Skipping time backward resets them - this never does that."));
    }
    ui::card_end();

    ImGui::Dummy(ImVec2(0, S(6)));
    ImGui::TextDisabled("%s", tr("Tip: Inventory > \"Items don't decrease\" also keeps camp resources from dropping when missions spend them."));
}

}  // namespace wb
