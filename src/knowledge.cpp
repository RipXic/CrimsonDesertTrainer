// Crimson Bridge - Skill lending: let the player USE a skill without learning its knowledge.
//
// How the game decides: IsLearned(comp, u16* knowledgeIndex, int minLevel) (sig knowledge_is_learned) reads
// comp+0x18[index*24].level >= minLevel. Every character has TWO knowledge components with identical level
// lists: ServerKnowledgeActorComponent (quests, learning) and ClientKnowledgeActorComponent (what gameplay
// polls). We hook IsLearned and, only for the controlled character's components and only for call sites that
// are not on the exclude list (quest / gimmick conditions, skill-tree UI), answer "known" for lent skills at
// the lent level. The real level list is never written: the save, the skill tree and quest progression stay
// vanilla, and turning lending off is instant. Verified live 2026-10-31 on 1.0.0.3460 (Lightning Surge,
// Frost Mantle, Flame Strike, Smoke Veil usable while still locked in the skill tree).
//
// Data (2.04.03): KnowledgeInfoManager (sig knowledge_info_mgr_ref) +0x08 count, +0x58 row ptr per index.
// KnowledgeInfo row: +0x00 name wrapper, +0x08 u32 key, +0x11 _isDefault, +0x88 _knowledgeGroupList {u16*, n},
// +0x98 _knowledgeLevelDataList {KnowledgeLevelData*, n} (stride 0xE8, +0xA8 _knowledgeName loc field).
// KnowledgeGroupInfoManager (sig knowledge_group_mgr_ref): group row +0x00 name wrapper, +0x20 title loc.
//
// Settings: bin\skills_lend.json {"on":bool, "lend":{"<knowledge key>":level}} - keyed by key, not index.
#include "common.h"
#include "MinHook.h"
#include <intrin.h>
#include <algorithm>
#include <set>
#include <map>
#include <thread>
#include <fstream>
#include "trinity/game/player.h"
#include "knowledge.h"

namespace wb {

// ------------------------------------------------------------------ hook state
using IsLearnedFn = bool(__fastcall*)(void* comp, uint16_t* idx, int minLevel);
static IsLearnedFn g_orig = nullptr;
static uintptr_t g_target = 0;
static std::atomic<bool> g_hooked{false};

static constexpr int kMaxIdx = 16384;
static std::atomic<int8_t> g_lend[kMaxIdx];
static std::atomic<bool> g_lend_on{false};
static std::atomic<uintptr_t> g_player_comp{0};
static std::atomic<uint64_t> g_lent_answers{0};
static std::atomic<uint32_t> g_asked[kMaxIdx];
static std::atomic<uint32_t> g_asked_lent[kMaxIdx];

static constexpr int kComps = 16;
static std::atomic<uintptr_t> g_seen[kComps];
static std::atomic<uintptr_t> g_lend_comp[4];
static std::atomic<int> g_paired{0};

static std::mutex g_ex_mtx;
static std::set<uintptr_t> g_exclude;          // return-address RVAs that always get the real answer
static std::atomic<const std::set<uintptr_t>*> g_ex_snapshot{nullptr};
static std::atomic<bool> g_excludes_known{false};

struct TraceSlot { std::atomic<uintptr_t> ra{0}; std::atomic<uint64_t> n{0}; std::atomic<uint32_t> last_idx{0}; std::atomic<int32_t> last_lv{0};
                   std::atomic<uint64_t> n_player{0}; std::atomic<uint64_t> n_true{0}; std::atomic<uintptr_t> last_comp{0}; };
static constexpr int kSlots = 512;
static TraceSlot g_tr[kSlots];
static std::atomic<bool> g_trace_on{false};
static std::atomic<bool> g_stop{false};

static void note_comp(uintptr_t c) {
    for (auto& s : g_seen) { uintptr_t v = s.load(std::memory_order_relaxed); if (v == c) return; if (!v) { uintptr_t z = 0; if (s.compare_exchange_strong(z, c) || z == c) return; } }
}
static bool is_player_comp(uintptr_t c) { for (auto& s : g_lend_comp) if (s.load(std::memory_order_relaxed) == c) return true; return false; }
static bool is_excluded(uintptr_t ra) {
    const auto* ex = g_ex_snapshot.load(std::memory_order_acquire);
    return ex && ex->count(ra - game_base()) != 0;
}
static void trace(uintptr_t ra, uint16_t idx, int lv, bool player, bool res, uintptr_t comp) {
    size_t h = (size_t)(((ra >> 2) * 0x9E3779B97F4A7C15ull) >> 55);
    for (int k = 0; k < kSlots; ++k) {
        TraceSlot& s = g_tr[(h + k) & (kSlots - 1)];
        uintptr_t cur = s.ra.load(std::memory_order_relaxed);
        if (cur == 0) { uintptr_t z = 0; if (!s.ra.compare_exchange_strong(z, ra) && z != ra) continue; }
        else if (cur != ra) continue;
        s.n++; s.last_idx = idx; s.last_lv = lv; if (player) s.n_player++; if (res) s.n_true++; s.last_comp = comp;
        return;
    }
}

static bool __fastcall hk_IsLearned(void* comp, uint16_t* idx, int minLevel) {
    const uintptr_t ra = (uintptr_t)_ReturnAddress();
    bool r = g_orig(comp, idx, minLevel);
    note_comp((uintptr_t)comp);
    const bool player = is_player_comp((uintptr_t)comp);
    if (!r && player && idx && g_lend_on.load(std::memory_order_relaxed)) {
        const uint16_t i = *idx;
        if (i < kMaxIdx) {
            const int lv = g_lend[i].load(std::memory_order_relaxed);
            if (lv > 0 && minLevel <= lv && !is_excluded(ra)) { r = true; g_lent_answers++; g_asked_lent[i]++; }
        }
    }
    if (g_trace_on.load(std::memory_order_relaxed)) {
        if (player && idx && *idx < kMaxIdx && !is_excluded(ra)) g_asked[*idx]++;
        trace(ra, idx ? *idx : 0xFFFF, minLevel, player, r, (uintptr_t)comp);
    }
    return r;
}

// ------------------------------------------------------------------ game data helpers
static uintptr_t rip_global(const char* sig, int instr_off) {
    const uintptr_t a = sig_addr(sig); if (!a) return 0;
    int32_t rel = 0; if (!read_as(a + instr_off + 3, rel)) return 0;
    return a + instr_off + 7 + rel;
}
static uintptr_t knowledge_mgr() { static uintptr_t g = 0; if (!g) g = tbl_lazy() ? tbl_compat_global("knowledgeinfo") : rip_global("knowledge_info_mgr_ref", 8); uintptr_t m = 0; if (g) read_as(g, m); return m; }   // 3840+: lazy table (tables.cpp)
static uintptr_t group_mgr()     { static uintptr_t g = 0; if (!g) g = tbl_lazy() ? tbl_compat_global("knowledgegroupinfo") : rip_global("knowledge_group_mgr_ref", 13); uintptr_t m = 0; if (g) read_as(g, m); return m; }

static bool read_cstr(uintptr_t a, std::string& out, size_t max = 120) {
    out.clear(); char buf[128] = {}; if (!a || !safe_read(a, buf, std::min<size_t>(max, sizeof buf - 1))) return false;
    buf[sizeof buf - 1] = 0; out = buf; return !out.empty();
}
static bool wrapper_name(uintptr_t row, std::string& out) {   // row+0 -> wrapper -> char*
    uintptr_t w = 0, s = 0; if (!tbl_row_w(row, w) || w < 0x10000000 || !read_as(w, s) || s < 0x10000000) return false;
    return read_cstr(s, out);
}
static bool loc_text(uintptr_t field, std::string& out) {    // 32-byte localised field: +0 provider, provider+0x18 pool offset
    static uintptr_t lg = 0;
    if (!lg) { uintptr_t a = sig_addr("loc_string_get"); uint8_t b[3] = {}; if (a && safe_read(a + 3, b, 3) && b[0] == 0x48 && b[1] == 0x8B && b[2] == 0x0D) lg = rip_global("loc_string_get", 3); }
    if (!lg) return false;
    uintptr_t prov = 0, mgr = 0, pool = 0; uint32_t off = 0, size = 0;
    if (!read_as(field, prov) || prov < 0x10000000 || !read_as(prov + 0x18, off)) return false;
    if (!read_as(lg, mgr) || mgr < 0x10000000 || !read_as(mgr + 0x58, pool) || !read_as(mgr + 0x60, size)) return false;
    if (!pool || off >= size) return false;
    return read_cstr(pool + off, out);
}

static const uint32_t kStoryTaught[] = {   // skills the main story teaches (a "learn X" quest step) - from Nexus 3292's quest-safe list
    40001,40012,40014,40018,40024,40028,40034,40063,40064,40065,40071,40082,40086,1000001,1000014,1000137,1000908,1001051,1001116,
    1001452,1001521,1001562,1001744,1001756,1002351,1002459,1002710,1002741,1003108,1003208,1003212,1003245,1003274,1003474,1003477,
    1003492,1003494,1003524,1003526 };

// ------------------------------------------------------------------ catalog
static std::mutex g_cat_mtx;
static std::vector<SkillRow> g_cat;
static std::map<uint32_t, uint16_t> g_key2idx;
static std::vector<std::string> g_group_titles;

static std::string g_build_err;
static bool build_catalog() {
    const uintptr_t km = knowledge_mgr(), gm = group_mgr();
    if (!km || !gm) { g_build_err = "managers not found"; return false; }
    uint32_t kc = 0, gc = 0; uintptr_t krows = 0, grows = 0;
    if (!read_as(km + 8, kc) || !read_as(km + 0x58, krows) || !read_as(gm + 8, gc) || !read_as(gm + 0x58, grows)) return false;
    if (kc == 0 || kc > kMaxIdx || gc == 0 || gc > 4096) { g_build_err = "bad counts " + std::to_string(kc) + "/" + std::to_string(gc); return false; }
    // groups: which are skill groups, their character and title
    struct G { bool skill = false; int chr = 3; bool hidden = false; std::string title; };
    std::vector<G> groups(gc);
    std::vector<uintptr_t> gptr(gc);
    if (!safe_read(grows, gptr.data(), gc * 8)) { g_build_err = "group rows unreadable"; return false; }
    for (uint32_t i = 0; i < gc; ++i) {
        std::string n; if (!gptr[i] || !wrapper_name(gptr[i], n)) continue;
        if (n.rfind("KnowledgeGroup_Skill", 0) != 0 || n == "KnowledgeGroup_Skill_LearnSpot") continue;
        G& g = groups[i]; g.skill = true;
        g.chr = n.find("_Kliff") != std::string::npos ? 0 : n.find("_Damian") != std::string::npos ? 1 : n.find("_Oongka") != std::string::npos ? 2 : 3;
        g.hidden = n == "KnowledgeGroup_Skill_ShowUIFalse";
        if (!loc_text(gptr[i] + 0x20, g.title)) g.title = n.substr(15);
        if (g.hidden) g.title = "Hidden skills (no skill-tree entry)";
    }
    std::set<uint32_t> story(std::begin(kStoryTaught), std::end(kStoryTaught));
    std::vector<uintptr_t> kptr(kc);
    if (!safe_read(krows, kptr.data(), kc * 8)) { g_build_err = "knowledge rows unreadable"; return false; }
    std::vector<SkillRow> cat; std::map<uint32_t, uint16_t> k2i;
    for (uint32_t i = 0; i < kc; ++i) {
        const uintptr_t row = kptr[i]; if (!row) continue;
        uint32_t key = 0; read_as(row + heal_fo("KnowledgeInfo", 0x08), key); k2i[key] = (uint16_t)i;   // row key: +8, +0 on 3840
        uintptr_t gl = 0; uint32_t gn = 0; read_as(row + 0x88, gl); read_as(row + 0x88 + 8, gn);
        if (!gl || gn == 0 || gn > 16) continue;
        uint16_t gi[16] = {}; if (!safe_read(gl, gi, gn * 2)) continue;
        int pick = -1; for (uint32_t k = 0; k < gn; ++k) if (gi[k] < gc && groups[gi[k]].skill) { pick = gi[k]; break; }
        if (pick < 0) continue;
        SkillRow s; s.idx = (uint16_t)i; s.key = key; s.group = groups[pick].title; s.chr = groups[pick].chr; s.hidden = groups[pick].hidden;
        wrapper_name(row, s.id);
        if (s.chr == 3) { if (s.id.find("Damian") != std::string::npos) s.chr = 1; else if (s.id.find("Oongka") != std::string::npos) s.chr = 2; else if (s.id.find("Kliff") != std::string::npos) s.chr = 0; }
        uint8_t def = 0; read_as(row + heal_fo("KnowledgeInfo", 0x11), def);   // _isDefault: 0x11, 0x0D on 3840 s.is_default = def != 0;
        uintptr_t ld = 0; uint32_t ln = 0; read_as(row + 0x98, ld); read_as(row + 0x98 + 8, ln);
        s.levels = (ln >= 1 && ln <= 50) ? (int)ln : 1;
        if (ld) loc_text(ld + 0xA8, s.name);
        if (s.name.empty()) s.name = s.id.rfind("Knowledge_", 0) == 0 ? s.id.substr(10) : s.id;
        s.story = story.count(key) != 0;
        s.risky = s.id == "Knowledge_CallDragon";
        cat.push_back(std::move(s));
    }
    std::sort(cat.begin(), cat.end(), [](const SkillRow& a, const SkillRow& b) {
        if (a.chr != b.chr) return a.chr < b.chr; if (a.group != b.group) return a.group < b.group; return a.name < b.name; });
    std::lock_guard<std::mutex> lk(g_cat_mtx);
    g_cat = std::move(cat); g_key2idx = std::move(k2i);
    log("[skills] catalog: %zu skills from %u knowledge rows", g_cat.size(), kc);
    g_build_err = g_cat.empty() ? "no skill rows matched" : "";
    return true;
}

// ------------------------------------------------------------------ settings
static std::map<uint32_t, int> g_saved;   // key -> level, loaded before the catalog exists
static std::atomic<bool> g_saved_applied{false};
static std::string settings_path() { return g_cfg.root + "\\skills_lend.json"; }

static void save_settings() {
    json j; j["on"] = g_lend_on.load(); json l = json::object();
    { std::lock_guard<std::mutex> lk(g_cat_mtx);
      for (auto& kv : g_key2idx) { int v = g_lend[kv.second].load(); if (v > 0) l[std::to_string(kv.first)] = v; }
      if (g_key2idx.empty()) for (auto& kv : g_saved) l[std::to_string(kv.first)] = kv.second; }
    j["lend"] = l;
    std::ofstream f(settings_path(), std::ios::trunc); f << j.dump(1);
}
static void load_settings() {
    std::ifstream f(settings_path()); if (!f) return;
    try {
        json j = json::parse(f);
        const json lend = j.contains("lend") && j["lend"].is_object() ? j["lend"] : json::object();   // keep the object alive while iterating
        for (auto& kv : lend.items()) if (kv.value().is_number()) g_saved[(uint32_t)std::stoul(kv.key())] = kv.value().get<int>();
        g_lend_on = j.value("on", false);
    } catch (const std::exception& e) { log("[skills] skills_lend.json unreadable - ignored (%s)", e.what()); }
}
static void apply_saved() {
    if (g_saved_applied) return;
    std::lock_guard<std::mutex> lk(g_cat_mtx);
    if (g_key2idx.empty()) return;
    for (auto& kv : g_saved) { auto it = g_key2idx.find(kv.first); if (it != g_key2idx.end()) g_lend[it->second] = (int8_t)std::clamp(kv.second, 0, 127); }
    g_saved_applied = true;
}

// ------------------------------------------------------------------ pairing + worker
static uintptr_t player_server_comp() {
    using namespace trinity::game;
    const uintptr_t owner = Player::GetControlledOwner();
    if (owner < 0x10000000) return 0;
    uintptr_t actor = 0, comp = 0;
    if (!read_as(owner + 0x68, actor) || actor < 0x10000000) return 0;
    if (!read_as(actor + 0x150, comp) || comp < 0x10000000) return 0;
    return comp;
}
static int pair_comps() {
    const uintptr_t sc = player_server_comp();
    if (!sc) return g_paired.load();      // menus / loading: keep the last pairing
    g_player_comp = sc;
    uintptr_t sarr = 0; uint32_t scnt = 0; read_as(sc + 0x18, sarr); read_as(sc + 0x20, scnt);
    if (!sarr || !scnt || scnt > 20000) return g_paired.load();
    std::vector<uint8_t> a((size_t)scnt * 24), b((size_t)scnt * 24);
    if (!safe_read(sarr, a.data(), a.size())) return g_paired.load();
    uintptr_t found[4] = { sc, 0, 0, 0 }; int n = 1;
    for (auto& s : g_seen) {
        const uintptr_t c = s.load(); if (!c || c == sc || n >= 4) continue;
        uintptr_t carr = 0; uint32_t ccnt = 0; read_as(c + 0x18, carr); read_as(c + 0x20, ccnt);
        if (ccnt != scnt || !carr || !safe_read(carr, b.data(), b.size())) continue;
        bool same = true; for (uint32_t i = 0; i < scnt && same; ++i) if (*(int32_t*)&a[i * 24] != *(int32_t*)&b[i * 24]) same = false;
        if (same) found[n++] = c;
    }
    for (int i = 0; i < 4; ++i) g_lend_comp[i] = found[i];
    g_paired = n;
    return n;
}

static void publish_excludes() {
    std::lock_guard<std::mutex> lk(g_ex_mtx);
    g_ex_snapshot.store(new std::set<uintptr_t>(g_exclude), std::memory_order_release);   // old snapshot leaked on purpose
}
static void load_default_excludes() {
    // Call sites (return-address RVAs) that must see the REAL answer. Verified per game build.
    static const std::map<std::string, std::vector<uintptr_t>> kByBuild = {
        { "1.0.0.3460", { 0x24259EB, 0x2425A51,            // ConditionData_CheckKnowledge (quest / branch conditions)
                          0x246AE20,                       // ConditionData_CheckGimmickknowledgeLearned
                          0xE6FE40, 0x10CC3EE, 0x10CC4CE } },
        // 2.04.03 hotfix 2: IsLearned moved 0x23053F0 -> 0x23056A0; condition sites +0x310, skill tree UI unchanged (85 callers, as 3460)
        { "1.0.0.3462", { 0x2425CFB, 0x2425D61, 0x246B130, 0xE6FE40, 0x10CC3EE, 0x10CC4CE } },
        // hotfix 3 (11/01 14:30): IsLearned 0x2305650, every caller shifted -0x50 (85 callers)
        { "1.0.0.3479", { 0x2425CAB, 0x2425D11, 0x246B0E0, 0xE6FDF0, 0x10CC39E, 0x10CC47E } },
        // exe 3527 (11/04): IsLearned 0x2308270; each site re-found offline (port3527.json "C": same code, call before = IsLearned)
        { "1.0.0.3527", { 0x24295EB, 0x2429651, 0x246EB60, 0xE70DE0, 0x10CD54E, 0x10CD62E } },
        // game 1.0.0.3840 (11/26): IsLearned 0x2451650 (same code); each site = same function (3479 -> 3840 located), same IsLearned call index
        { "1.0.0.3840", { 0x257AF41, 0x257AFA7, 0x25C16A5, 0xF0B65E, 0x1179FAD, 0x117A0CE } },   // skill tree UI (SkillTreePanel / PostKnowledgeIcon)
        // game 2.06.01 (1.0.0.3850, 11/30): IsLearned 0x2451540; the same six sites found by their bytes (tools\port_rva.py)
        { "1.0.0.3850", { 0x257AE31, 0x257AE97, 0x25C1595, 0xF0B65E, 0x1179FAD, 0x117A0CE } },
        // game 2.07 (1.0.0.3999, 12/10): IsLearned 0x246E370; four sites by their bytes (port_rva.py), the two in the skill tree
        // function 0x1199610 (port_fuzzy.py) by the same IsLearned call order; every site checked: return address of a call to IsLearned
        { "1.0.0.3999", { 0x2596A71, 0x2596AD7, 0x25DDF65, 0xF2BCCE, 0x119A298, 0x119A3BE } },
        // exe 1.0.0.4014 (12/11): same code +0xD0; IsLearned 0x246E440 is the call right before each of the six sites
        { "1.0.0.4014", { 0x2596B41, 0x2596BA7, 0x25DE035, 0xF2BD9E, 0x119A368, 0x119A48E } },
        // game 2.07.03 (1.0.0.4090, 12/17): IsLearned 0x2470BF0; each site is the return address of a call to it (three from the heal,
        // three by the neighbour shift, the skill-tree pair still 0x126 apart)
        { "1.0.0.4090", { 0x25992F1, 0x2599357, 0x25E07E5, 0xF2C59E, 0x119C688, 0x119C7AE } } };
    const std::string id = game_build_id(); const std::string ver = id.substr(0, id.find('|'));
    auto it = heal_pretend_unknown() ? kByBuild.end() : kByBuild.find(ver);
    std::vector<uintptr_t> healed;   // other builds: all six quest-safe call sites self-healed (pattern + same code + call -> IsLearned)
    if (it == kByBuild.end()) for (int i = 0; i < 6; ++i) { const std::string id = "knowledge.site" + std::to_string(i); if (uintptr_t r = heal_rva(id.c_str())) healed.push_back(r); }
    { std::lock_guard<std::mutex> lk(g_ex_mtx); if (it != kByBuild.end()) for (auto r : it->second) g_exclude.insert(r); else if (healed.size() == 6) for (auto r : healed) g_exclude.insert(r); }
    g_excludes_known = it != kByBuild.end() || healed.size() == 6;
    if (it == kByBuild.end()) log("[skills] game %s: quest-safe call sites %s", ver.c_str(), healed.size() == 6 ? "self-healed (6/6)" : ("not verified (" + std::to_string(healed.size()) + "/6) - lending off").c_str());
    publish_excludes();
}

static bool ensure_hook(std::string& err) {
    if (g_hooked) return true;
    if (!g_excludes_known) { err = "not verified on this game version yet (quest-safe call sites unknown)"; return false; }
    g_target = sig_addr("knowledge_is_learned");
    if (!g_target) { err = "knowledge_is_learned not resolved on this build"; return false; }
    if (MH_CreateHook((void*)g_target, (void*)&hk_IsLearned, (void**)&g_orig) != MH_OK || MH_EnableHook((void*)g_target) != MH_OK) {
        err = "could not hook IsLearned"; return false;
    }
    g_hooked = true;
    log("[skills] IsLearned hooked at %s", hexstr(g_target).c_str());
    return true;
}

static void worker() {
    while (!g_stop) {
        Sleep(1000);
        if (g_stop) break;
        __try {
            [] {
                bool have = false; { std::lock_guard<std::mutex> lk(g_cat_mtx); have = !g_cat.empty(); }
                if (!have) build_catalog();
                apply_saved();
                if (g_lend_on) { std::string e; if (ensure_hook(e)) pair_comps(); }
            }();
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

void knowledge_init() {
    for (auto& x : g_lend) x = 0;
    load_default_excludes();
    load_settings();
    g_stop = false;
    std::thread(worker).detach();
    log("[skills] skill lending module ready (%s, lending %s)", g_excludes_known ? "verified build" : "UNVERIFIED build - off", g_lend_on ? "on" : "off");
}
void knowledge_all_off() { g_lend_on = false; g_trace_on = false; g_stop = true; }

// ------------------------------------------------------------------ API for the Skills tab
std::vector<SkillRow> knowledge_catalog() { std::lock_guard<std::mutex> lk(g_cat_mtx); return g_cat; }
bool knowledge_available(std::string* why) {
    if (!g_excludes_known) { if (why) *why = "Not verified on this game version yet."; return false; }
    if (!sig_addr("knowledge_is_learned")) { if (why) *why = "The skill check was not found on this game version."; return false; }
    return true;
}
int knowledge_real_level(uint16_t idx) {
    const uintptr_t c = g_player_comp.load() ? g_player_comp.load() : player_server_comp(); if (!c) return -1;
    uintptr_t arr = 0; uint32_t cnt = 0; read_as(c + 0x18, arr); read_as(c + 0x20, cnt);
    int32_t lv = 0; if (!arr || idx >= cnt || !read_as(arr + (uintptr_t)idx * 24, lv)) return -1;
    return lv;
}
int  knowledge_lend_get(uint16_t idx) { return idx < kMaxIdx ? g_lend[idx].load() : 0; }
void knowledge_lend_set(uint16_t idx, int level) { if (idx < kMaxIdx) { g_lend[idx] = (int8_t)std::clamp(level, 0, 127); save_settings(); } }
void knowledge_lend_set_many(const std::vector<std::pair<uint16_t, int>>& v) { for (auto& p : v) if (p.first < kMaxIdx) g_lend[p.first] = (int8_t)std::clamp(p.second, 0, 127); save_settings(); }
bool knowledge_lend_on() { return g_lend_on; }
bool knowledge_set_on(bool on, std::string* err) {
    if (on) { std::string e; if (!ensure_hook(e)) { if (err) *err = e; return false; } g_lend_on = true; pair_comps(); }
    else g_lend_on = false;
    save_settings(); return true;
}
int knowledge_paired() { return g_paired; }
uint64_t knowledge_answers() { return g_lent_answers; }

// ------------------------------------------------------------------ dev link (ENGINE.CALL knowledge.*)
static int64_t knum(const json& a, const char* k, int64_t d) {
    if (!a.contains(k)) return d;
    if (a[k].is_string()) return _strtoi64(a[k].get<std::string>().c_str(), nullptr, 0);
    return a[k].get<int64_t>();
}
json knowledge_call(const std::string& fn, const json& a) {
    std::string err;
    if (fn == "knowledge.status") {
        int lent = 0; for (int i = 0; i < kMaxIdx; ++i) if (g_lend[i].load()) ++lent;
        size_t cat = 0; { std::lock_guard<std::mutex> lk(g_cat_mtx); cat = g_cat.size(); }
        if (!cat) { build_catalog(); std::lock_guard<std::mutex> lk(g_cat_mtx); cat = g_cat.size(); }
        return ok({ {"hooked", g_hooked.load()}, {"target", hexstr(g_target)}, {"verified_build", g_excludes_known.load()},
                    {"lend_on", g_lend_on.load()}, {"lent", lent}, {"lent_answers", g_lent_answers.load()}, {"catalog", cat},
                    {"trace_on", g_trace_on.load()}, {"excluded", (int)g_exclude.size()}, {"paired", g_paired.load()}, {"build_err", g_build_err},
                    {"lend_comps", { hexstr(g_lend_comp[0].load()), hexstr(g_lend_comp[1].load()), hexstr(g_lend_comp[2].load()), hexstr(g_lend_comp[3].load()) }} });
    }
    if (fn == "knowledge.catalog") {        // {q:"text", max:N}
        const std::string q = a.value("q", ""); const int64_t mx = knum(a, "max", 50);
        json arr = json::array();
        for (auto& s : knowledge_catalog()) {
            if (!q.empty()) { std::string h = s.name + " " + s.id; std::string n = q;
                std::transform(h.begin(), h.end(), h.begin(), ::tolower); std::transform(n.begin(), n.end(), n.begin(), ::tolower);
                if (h.find(n) == std::string::npos) continue; }
            arr.push_back({ {"idx", s.idx}, {"key", s.key}, {"id", s.id}, {"name", s.name}, {"group", s.group}, {"chr", s.chr}, {"levels", s.levels},
                            {"story", s.story}, {"hidden", s.hidden}, {"default", s.is_default}, {"real", knowledge_real_level(s.idx)}, {"lent", knowledge_lend_get(s.idx)} });
            if ((int64_t)arr.size() >= mx) break;
        }
        return ok(arr);
    }
    if (fn == "knowledge.level") {
        const int64_t i = knum(a, "index", -1); if (i < 0 || i >= kMaxIdx) return fail("BAD_INDEX", "index");
        return ok({ {"index", i}, {"level", knowledge_real_level((uint16_t)i)}, {"lent", knowledge_lend_get((uint16_t)i)} });
    }
    if (fn == "knowledge.lend") {           // {indices:[..] | index, level:N (0 = remove), clear:true, on:bool}
        const int lv = (int)knum(a, "level", 1); int n = 0;
        if (a.value("clear", false)) for (auto& x : g_lend) x = 0;
        if (a.contains("indices")) for (auto& v : a["indices"]) { int64_t i = v.get<int64_t>(); if (i >= 0 && i < kMaxIdx) { g_lend[i] = (int8_t)std::clamp(lv, 0, 127); ++n; } }
        if (a.contains("index")) { int64_t i = knum(a, "index", -1); if (i >= 0 && i < kMaxIdx) { g_lend[i] = (int8_t)std::clamp(lv, 0, 127); ++n; } }
        if (a.contains("on")) { if (!knowledge_set_on(a["on"].get<bool>(), &err)) return fail("UNAVAILABLE", err); }
        else save_settings();
        return ok({ {"changed", n}, {"lend_on", g_lend_on.load()}, {"paired", pair_comps()} });
    }
    if (!ensure_hook(err)) return fail("UNAVAILABLE", err);
    pair_comps();
    if (fn == "knowledge.trace") {          // {on:true/false, reset:true}
        if (a.value("reset", false)) { for (auto& s : g_tr) { s.n = 0; s.n_player = 0; s.n_true = 0; s.ra = 0; } for (auto& x : g_asked) x = 0; for (auto& x : g_asked_lent) x = 0; }
        if (a.contains("on")) g_trace_on = a["on"].get<bool>();
        return ok({ {"trace_on", g_trace_on.load()} });
    }
    if (fn == "knowledge.trace_get") {
        const int64_t mn = knum(a, "min", 1); json arr = json::array();
        for (auto& s : g_tr) {
            const uintptr_t ra = s.ra.load(); if (!ra || (int64_t)s.n.load() < mn) continue;
            arr.push_back({ {"site", hexstr(ra - game_base())}, {"n", s.n.load()}, {"player", s.n_player.load()}, {"true", s.n_true.load()},
                            {"idx", s.last_idx.load()}, {"lv", s.last_lv.load()}, {"comp", hexstr(s.last_comp.load())}, {"excluded", is_excluded(ra)} });
        }
        std::sort(arr.begin(), arr.end(), [](const json& x, const json& y) { return x["n"].get<uint64_t>() > y["n"].get<uint64_t>(); });
        return ok(arr);
    }
    if (fn == "knowledge.asked") {
        json arr = json::array();
        for (int i = 0; i < kMaxIdx; ++i) if (g_asked[i].load()) arr.push_back({ i, g_asked[i].load(), g_asked_lent[i].load() });
        return ok(arr);
    }
    if (fn == "knowledge.exclude") {        // {add:["0x..rva"], remove:[..], clear:true}
        { std::lock_guard<std::mutex> lk(g_ex_mtx);
          if (a.value("clear", false)) g_exclude.clear();
          if (a.contains("add")) for (auto& v : a["add"]) g_exclude.insert((uintptr_t)_strtoui64(v.get<std::string>().c_str(), nullptr, 16));
          if (a.contains("remove")) for (auto& v : a["remove"]) g_exclude.erase((uintptr_t)_strtoui64(v.get<std::string>().c_str(), nullptr, 16)); }
        publish_excludes();
        json l = json::array(); for (auto r : g_exclude) l.push_back(hexstr(r));
        return ok(l);
    }
    return fail("NOT_FOUND", "no knowledge call '" + fn + "'");
}

}  // namespace wb
