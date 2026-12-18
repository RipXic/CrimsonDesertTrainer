// Crimson Bridge - signature registry.
// signatures.json (next to the DLL) holds named byte patterns. Each one resolves to an address on the
// running build; results are cached per build in sig_cache.json so later launches skip the scan.
// Entry: {"name","pattern","alts":[...],"resolve":"match|rip|call","offset":0,"rip_disp":3,"instr_len":7,
//         "add":0,"note":"..."}
//   match - address of the match (+offset)
//   rip   - instruction at match+offset; disp32 at +rip_disp, next instruction at +instr_len -> target (+add)
//   call  - E8 call at match+offset -> its target
// Usable everywhere as "sig:<name>" in address expressions (panel.json, MEM.*, FN.CALL).
#include "common.h"
#include <fstream>
#include <map>
#include <thread>
#include <algorithm>
#include <cstring>
#include <set>
#include <string_view>

namespace wb {

struct Sig {
    std::string name, pattern, resolve = "match", note;
    std::vector<std::string> alts;
    int offset = 0, rip_disp = 3, instr_len = 7;
    int64_t add = 0;
    // results
    uintptr_t addr = 0; int matches = 0; std::string used; bool from_cache = false;
};

static std::mutex g_sig_mtx;
static std::map<std::string, Sig> g_sigs;
static std::atomic<bool> g_sigs_ready{false};

std::string game_build_id() {
    static std::string id;
    if (!id.empty()) return id;
    uintptr_t b = game_base();
    uint32_t ts = 0, img = 0; int32_t lfanew = 0;
    if (b && read_as(b + 0x3C, lfanew)) { read_as(b + lfanew + 8, ts); read_as(b + lfanew + 0x50, img); }
    char path[MAX_PATH]{}; GetModuleFileNameA(nullptr, path, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa{}; GetFileAttributesExA(path, GetFileExInfoStandard, &fa);
    uint64_t fsize = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    std::string ver = "?";
    DWORD h = 0, n = GetFileVersionInfoSizeA(path, &h);
    if (n) {
        std::vector<char> buf(n);
        VS_FIXEDFILEINFO* fi = nullptr; UINT len = 0;
        if (GetFileVersionInfoA(path, 0, n, buf.data()) && VerQueryValueA(buf.data(), "\\", (void**)&fi, &len) && fi) {
            char v[64]; sprintf_s(v, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
            ver = v;
        }
    }
    char b2[160]; sprintf_s(b2, "%s|%llu|%08X|%08X", ver.c_str(), (unsigned long long)fsize, ts, img);
    id = b2;
    return id;
}

const std::string& game_version() {
    static std::string v; if (v.empty()) { const std::string id = game_build_id(); v = id.substr(0, id.find('|')); }
    return v;
}
// The exe's file version (1.0.0.xxxx) is not the version the game shows ("GameVersion : 2.06.00" on the title
// screen); players read "1.0.0.3840" as "1.0". Known builds get the game's own number next to the build.
const std::string& game_version_label() {
    static std::string l;
    if (l.empty()) {
        static const std::pair<int, const char*> kKnown[] = { {2474, "1.18.02"}, {2625, "2.00.00"}, {2658, "2.00.01"}, {2692, "2.00.02"},
                                                             {2760, "2.01.00"}, {2944, "2.03.00"}, {3840, "2.06.00"}, {3850, "2.06.01"}, {3999, "2.07.00"}, {4014, "2.07.01"}, {4090, "2.07.03"} };
        const int b = game_build();
        for (auto& k : kKnown) if (k.first == b) { l = std::string(k.second) + " (build " + game_version() + ")"; break; }
        if (l.empty()) l = "build " + game_version();
    }
    return l;
}
int game_build() {
    static int b = -1; if (b < 0) { const std::string& v = game_version(); const size_t d = v.rfind('.'); b = d == std::string::npos ? 0 : atoi(v.c_str() + d + 1); }
    return b;
}
// ItemInfo layout per build (analysis\port3527\fmap.json, deserializer field map 3479 vs 3527): exe 3527 added
// _soundNameOnMaxCharged (+0xE8) / _soundSocketNameOnMaxCharged (+0xF0), so every field from _occupiedEquipSlotDataList on
// moved +8 (icons 0x108->0x110, enchant 0x188->0x190, docking 0x1A0->0x1A8, cooldown 0x1D8->0x1E0, groups 0x1F0->0x1F8,
// prefab 0x230->0x238, storage u16 0x240->0x248). Row size stays 0x280. 2.04 builds before 3527 = 0; newer = 8.
// Builds the trainer was not ported to by hand: the shift comes from the auto-heal (src/heal.cpp), which reads the field
// offsets from the game's own ItemInfo deserializer; writers of ItemInfo also need itemdef_verified() (data probe).
uintptr_t itemdef_shift() {
    static int s = -1;
    if (s >= 0) return (uintptr_t)s;
    const int b = game_build();
    if (!heal_pretend_unknown() && b >= 3446 && b < 3527) s = 0;
    else if (!heal_pretend_unknown() && b == 3527) s = 8;
    else {
        const int h = heal_itemdef_shift();
        if (h < 0) return 8;            // not verified (yet): every ItemInfo writer checks itemdef_verified() and refuses
        s = h;
    }
    log("[layout] game %s: ItemInfo field shift +%d%s", game_version().c_str(), s, heal_table_build(b) ? "" : " (auto-heal, from the deserializer)");
    return (uintptr_t)s;
}

// ---- scanning: first fixed byte via memchr, then full compare. Walks committed pages (packed exe).
static void scan_pattern(const std::vector<int>& pat, int max_hits, std::vector<uintptr_t>& hits, bool exec_only) {
    size_t gsz = 0; uintptr_t gb = game_base(&gsz);
    int anchor = -1; for (size_t i = 0; i < pat.size(); ++i) if (pat[i] >= 0) { anchor = (int)i; break; }
    if (anchor < 0 || !gb) return;
    for (auto& r : readable_regions(gb, gsz)) {
        if (exec_only && !r.exec) continue;
        const uint8_t* p = (const uint8_t*)r.start;
        if (r.size < pat.size()) continue;
        size_t limit = r.size - pat.size();
        size_t i = 0;
        while (i <= limit) {
            const void* f = memchr(p + i + anchor, pat[anchor], limit - i + 1);
            if (!f) break;
            size_t pos = (const uint8_t*)f - p - anchor;
            size_t k = 0;
            for (; k < pat.size(); ++k) if (pat[k] >= 0 && p[pos + k] != (uint8_t)pat[k]) break;
            if (k == pat.size()) { hits.push_back(r.start + pos); if ((int)hits.size() >= max_hits) return; }
            i = pos + 1;
        }
    }
}


// ---- update safe mode ----------------------------------------------------------------------------------------------
// bin\build_gate.json: {"verified_builds":["1.0.0.2976"], "force_allow_all":false,
//                       "builds":{"1.0.0.3446":{"allow_names":[...],"allow_patterns":[...],"note":"..."}}}
// Verified build (or no gate file) -> everything resolves as before. Any other game version -> only what is listed
// for it, so a game update can never make the trainer write through offsets that moved. Edit + restart to change.
static std::once_flag g_gate_once;
static bool g_gate_all = true;
static std::set<std::string> g_gate_pats, g_gate_names, g_gate_logged;
static std::set<std::string> g_gate_auto;            // patterns the auto-heal verified on this build (exact variants only)
static std::string g_gate_ver, g_gate_reason;
static std::mutex g_gate_log_mtx;

static std::string gate_norm(std::string_view p) {
    std::string out, tok;
    auto flush = [&]() {
        if (tok.empty()) return;
        if (tok[0] == '?') tok = "??"; else for (auto& c : tok) c = (char)toupper((unsigned char)c);
        if (!out.empty()) out += ' ';
        out += tok; tok.clear();
    };
    for (char c : p) { if (c == ' ' || c == '\t' || c == '\n' || c == '\r') flush(); else tok += c; }
    flush();
    return out;
}

static void gate_load() {
    std::string id = game_build_id();
    g_gate_ver = id.substr(0, id.find('|'));
    json j; bool present = false;
    { std::ifstream f(g_cfg.root + "\\build_gate.json"); if (f) { present = true; try { j = json::parse(f); } catch (...) { j = json(); } } }
    if (!j.is_object() && present) { g_gate_all = false; g_gate_reason = "build_gate.json is not valid JSON - game features off (fail safe)"; }
    else if (!j.is_object()) { g_gate_all = true; g_gate_reason = "no build_gate.json - all features allowed"; }
    else {
        bool verified = false;
        for (auto& v : j.value("verified_builds", json::array())) if (v.is_string() && v.get<std::string>() == g_gate_ver) verified = true;
        if (verified) { g_gate_all = true; g_gate_reason = "verified game version"; }
        else if (j.value("force_allow_all", false)) { g_gate_all = true; g_gate_reason = "force_allow_all set in build_gate.json (unverified version!)"; }
        else {
            g_gate_all = false;
            json b = j.value("builds", json::object()).value(g_gate_ver, json::object());
            const bool manual = !heal_pretend_unknown() && (b.contains("allow_names") || b.contains("allow_patterns"));
            if (manual) {   // hand-made entry (verified by hand)
                for (auto& n : b.value("allow_names", json::array())) if (n.is_string()) g_gate_names.insert(n.get<std::string>());
                for (auto& n : b.value("allow_patterns", json::array())) if (n.is_string()) g_gate_pats.insert(gate_norm(n.get<std::string>()));
                // 2026-11-26: on a build the per-file tables don't know (3840+), the hand entry only ADDS the patterns
                // re-found by hand to what the self-heal verifies on its own (before, a hand entry switched the heal off).
                if (heal_needed() && heal_auto_enabled())
                    for (auto& p : heal_gate_patterns()) if (p.is_string()) g_gate_auto.insert(gate_norm(p.get<std::string>()));
                g_gate_reason = g_gate_auto.empty() ? "game updated - only features verified for this version are on"
                                                    : "game updated - " + std::to_string(g_gate_pats.size()) + " hand-verified + " + std::to_string(g_gate_auto.size()) + " auto-healed patterns";
            } else if (heal_auto_enabled()) {   // self-heal: verify on our own what still matches (src/heal.cpp)
                for (auto& p : heal_gate_patterns()) if (p.is_string()) g_gate_auto.insert(gate_norm(p.get<std::string>()));
                g_gate_reason = g_gate_auto.empty() ? "unknown game version - auto-heal could not verify anything, game features off"
                                                    : "game updated - auto-heal verified " + std::to_string(g_gate_auto.size()) + " patterns on its own (Bridge tab > Update status)";
            } else g_gate_reason = "unknown game version - all game features off until verified (auto-heal is off in config.json)";
        }
    }
    log("[gate] game %s: %s (%zu names, %zu patterns allowed, %zu auto-healed)", g_gate_ver.c_str(), g_gate_reason.c_str(), g_gate_names.size(), g_gate_pats.size(), g_gate_auto.size());
}

bool sig_gate_safe_mode() { std::call_once(g_gate_once, gate_load); return !g_gate_all; }

bool sig_gate_allows(std::string_view pattern, const char* name) {
    std::call_once(g_gate_once, gate_load);
    if (g_gate_all) return true;
    if (name && *name && g_gate_names.count(name)) return true;
    const std::string np = gate_norm(pattern);
    if (g_gate_pats.count(np) || g_gate_auto.count(np)) return true;
    std::lock_guard<std::mutex> lk(g_gate_log_mtx);
    const std::string key = name && *name ? std::string(name) : np.substr(0, 47);
    if (g_gate_logged.insert(key).second) log("[gate] off in update safe mode: %s", key.c_str());
    return false;
}

// quiet check (no log line): the hand entry for this game version lists this signature name
bool sig_gate_hand_name(const std::string& name) { std::call_once(g_gate_once, gate_load); return g_gate_all || g_gate_names.count(name) > 0; }

json sig_gate_status() {
    std::call_once(g_gate_once, gate_load);
    json blocked = json::array();
    { std::lock_guard<std::mutex> lk(g_gate_log_mtx); for (auto& k : g_gate_logged) blocked.push_back(k); }
    return { {"game_version", g_gate_ver}, {"safe_mode", !g_gate_all}, {"reason", g_gate_reason},
             {"allowed_names", json(g_gate_names)}, {"allowed_patterns", g_gate_pats.size()}, {"auto_healed_patterns", g_gate_auto.size()}, {"blocked", blocked} };
}

// whole entry allowed (verified build, hand-made name / primary pattern) -> every variant as before; auto-healed -> only the
// exact variants the auto-heal verified (an alt that was never verified must not resolve just because its name is listed)
static bool gate_whole(const Sig& s) {
    std::call_once(g_gate_once, gate_load);
    return g_gate_all || g_gate_names.count(s.name) || g_gate_pats.count(gate_norm(s.pattern));
}
static bool resolve_one(Sig& s, std::string& why) {
    const bool whole = gate_whole(s);
    if (!whole && !sig_gate_allows(s.pattern, s.name.c_str())) {
        bool anyAuto = false; for (auto& a : s.alts) if (g_gate_auto.count(gate_norm(a))) anyAuto = true;
        if (!anyAuto) { why = "off in update safe mode (not verified on this game version)"; return false; }
    }
    std::vector<std::string> pats = { s.pattern };
    for (auto& a : s.alts) pats.push_back(a);
    for (auto& ps : pats) {
        if (ps.empty()) continue;
        if (!whole && !g_gate_auto.count(gate_norm(ps))) continue;
        std::vector<int> pat;
        if (!parse_pattern(ps, pat)) { why = "bad pattern text"; continue; }
        std::vector<uintptr_t> hits;
        scan_pattern(pat, 2, hits, true);
        if (hits.empty()) scan_pattern(pat, 2, hits, false);  // packed sections can be mapped RW/RWX oddly
        if (hits.empty()) continue;
        uintptr_t at = hits[0] + s.offset, target = at;
        if (s.resolve == "rip") {
            int32_t d; if (!read_as(at + s.rip_disp, d)) { why = "cannot read rip displacement"; continue; }
            target = at + s.instr_len + (intptr_t)d;
        } else if (s.resolve == "call") {
            uint8_t op = 0; int32_t d = 0;
            if (!read_as(at, op) || op != 0xE8 || !read_as(at + 1, d)) { why = "no E8 call at match+offset"; continue; }
            target = at + 5 + (intptr_t)d;
        }
        s.addr = target + s.add; s.matches = (int)hits.size(); s.used = ps;
        return true;
    }
    if (why.empty()) why = "no match on this build";
    return false;
}

static std::string sig_file() { return g_cfg.root + "\\signatures.json"; }
static std::string cache_file() { return g_cfg.root + "\\sig_cache.json"; }

static Sig sig_from_json(const json& j) {
    Sig s;
    s.name = j.value("name", ""); s.pattern = j.value("pattern", ""); s.resolve = j.value("resolve", "match");
    s.note = j.value("note", ""); s.offset = j.value("offset", 0); s.rip_disp = j.value("rip_disp", 3);
    s.instr_len = j.value("instr_len", 7); s.add = j.value("add", (int64_t)0);
    for (auto& a : j.value("alts", json::array())) s.alts.push_back(a.get<std::string>());
    return s;
}
static json sig_to_json(const Sig& s) {
    json j = { {"name", s.name}, {"pattern", s.pattern}, {"resolve", s.resolve} };
    if (!s.alts.empty()) j["alts"] = s.alts;
    if (s.offset) j["offset"] = s.offset;
    if (s.resolve == "rip") { j["rip_disp"] = s.rip_disp; j["instr_len"] = s.instr_len; }
    if (s.add) j["add"] = s.add;
    if (!s.note.empty()) j["note"] = s.note;
    return j;
}

static void save_registry() {
    json arr = json::array();
    { std::lock_guard<std::mutex> lk(g_sig_mtx); for (auto& kv : g_sigs) arr.push_back(sig_to_json(kv.second)); }
    std::ofstream f(sig_file()); f << json({ {"sigs", arr} }).dump(2);
}

static void save_cache() {
    json c = { {"build", game_build_id()}, {"rva", json::object()} };
    uintptr_t gb = game_base();
    { std::lock_guard<std::mutex> lk(g_sig_mtx);
      for (auto& kv : g_sigs) if (kv.second.addr) c["rva"][kv.first] = { {"rva", kv.second.addr - gb}, {"pattern", kv.second.used}, {"matches", kv.second.matches} }; }
    std::ofstream f(cache_file()); f << c.dump(1);
}

static void resolve_all(bool use_cache) {
    json cache;
    if (use_cache) { std::ifstream f(cache_file()); if (f) { try { cache = json::parse(f); } catch (...) {} } }
    bool cache_ok = cache.is_object() && cache.value("build", "") == game_build_id();
    uintptr_t gb = game_base();
    ULONGLONG t0 = GetTickCount64();
    int okc = 0, bad = 0, cached = 0;
    std::vector<std::string> names;
    { std::lock_guard<std::mutex> lk(g_sig_mtx); for (auto& kv : g_sigs) names.push_back(kv.first); }
    for (auto& n : names) {
        Sig s; { std::lock_guard<std::mutex> lk(g_sig_mtx); s = g_sigs[n]; }
        s.addr = 0; s.matches = 0; s.from_cache = false;
        std::string why;
        if (cache_ok && cache["rva"].contains(n) && cache["rva"][n].value("pattern", "") != "") {
            const json& e = cache["rva"][n];
            // verify cached pattern still sits at the cached place (same build, same code)
            std::string pstr = e["pattern"].get<std::string>();
            bool known = pstr == s.pattern || std::find(s.alts.begin(), s.alts.end(), pstr) != s.alts.end();
            if (known) { s.addr = gb + e["rva"].get<uint64_t>(); s.matches = e.value("matches", 1); s.used = pstr; s.from_cache = true; ++cached; }
        }
        bool got = s.addr != 0 || resolve_one(s, why);
        if (got) ++okc; else { ++bad; log("[sig] %s unresolved: %s", n.c_str(), why.c_str()); }
        if (got && s.matches > 1) log("[sig] %s matched more than once - first match used (pattern not unique)", n.c_str());
        std::lock_guard<std::mutex> lk(g_sig_mtx); g_sigs[n] = s;
    }
    log("[sig] %d resolved (%d from cache), %d unresolved in %llu ms - build %s", okc, cached, bad, GetTickCount64() - t0, game_build_id().c_str());
    save_cache();
    g_sigs_ready = true;
}

static std::vector<std::function<void()>> g_listeners;
void sigs_on_change(std::function<void()> fn) { g_listeners.push_back(std::move(fn)); }

// Denuvo decrypts and the engine maps code while the splash screen runs: keep retrying what did not
// resolve (every 20 s for 15 minutes), and tell the guard/features whenever something new appears.
static void retry_loop() {
    for (int round = 0; round < 45; ++round) {
        Sleep(20000);
        if (g_retired || g_features_off) return;
        std::vector<std::string> missing;
        { std::lock_guard<std::mutex> lk(g_sig_mtx); for (auto& kv : g_sigs) if (!kv.second.addr) missing.push_back(kv.first); }
        if (missing.empty()) return;
        int got = 0;
        for (auto& n : missing) {
            Sig s; { std::lock_guard<std::mutex> lk(g_sig_mtx); s = g_sigs[n]; }
            std::string why;
            if (resolve_one(s, why)) { ++got; std::lock_guard<std::mutex> lk(g_sig_mtx); g_sigs[n] = s; log("[sig] %s resolved on retry -> %s", n.c_str(), hexstr(s.addr).c_str()); }
        }
        if (got) { save_cache(); for (auto& l : g_listeners) l(); }
    }
}

// (re)reads signatures.json; resolved addresses are kept for entries whose patterns did not change
static int load_registry() {
    std::ifstream f(sig_file());
    if (!f) { log("[sig] signatures.json missing - registry empty"); return 0; }
    int n = 0;
    try {
        json j = json::parse(f);
        std::lock_guard<std::mutex> lk(g_sig_mtx);
        for (auto& e : j.value("sigs", json::array())) {
            Sig s = sig_from_json(e); if (s.name.empty()) continue;
            auto it = g_sigs.find(s.name);
            if (it != g_sigs.end() && it->second.pattern == s.pattern && it->second.alts == s.alts) { it->second.note = s.note; ++n; continue; }
            g_sigs[s.name] = s; ++n;
        }
    } catch (std::exception& e) { log("[sig] signatures.json is not valid JSON: %s", e.what()); }
    return n;
}

void sigs_init() {
    if (!load_registry()) { g_sigs_ready = true; return; }
    // wait for the exe to be unpacked enough to scan: code pages must be readable
    for (int i = 0; i < 300 && !game_base(); ++i) Sleep(100);
    resolve_all(true);
    std::thread(retry_loop).detach();
}

uintptr_t sig_addr(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_sig_mtx);
    auto it = g_sigs.find(name);
    return it == g_sigs.end() ? 0 : it->second.addr;
}

static json sig_info(const Sig& s) {
    json j = sig_to_json(s);
    uintptr_t gb = game_base();
    j["resolved"] = s.addr != 0;
    if (s.addr) { j["addr"] = hexstr(s.addr); j["rva"] = hexstr(s.addr - gb); j["matches"] = s.matches; j["cached"] = s.from_cache; }
    return j;
}

json sigs_cmd_list(const json& a) {
    std::string f = a.value("filter", ""); bool only_bad = a.value("unresolved", false);
    json arr = json::array(); int good = 0, total = 0;
    std::lock_guard<std::mutex> lk(g_sig_mtx);
    for (auto& kv : g_sigs) {
        ++total; if (kv.second.addr) ++good;
        if (!f.empty() && kv.first.find(f) == std::string::npos) continue;
        if (only_bad && kv.second.addr) continue;
        arr.push_back(sig_info(kv.second));
    }
    return ok({ {"build", game_build_id()}, {"ready", g_sigs_ready.load()}, {"resolved", good}, {"total", total}, {"gate", sig_gate_status()}, {"sigs", arr} });
}

json sigs_cmd_test(const json& a) {
    Sig s = sig_from_json(a);
    if (s.pattern.empty()) return fail("MISSING_ARG", "pattern is required");
    std::vector<int> pat; if (!parse_pattern(s.pattern, pat)) return fail("BAD_ARG", "pattern like '48 8B 05 ?? ?? ?? ??'");
    std::vector<uintptr_t> hits; scan_pattern(pat, a.value("max", 8), hits, a.value("code_only", true));
    json h = json::array(); uintptr_t gb = game_base();
    for (auto x : hits) h.push_back({ {"addr", hexstr(x)}, {"rva", hexstr(x - gb)} });
    json d = { {"matches", h}, {"count", hits.size()}, {"unique", hits.size() == 1} };
    if (!hits.empty()) { std::string why; s.alts.clear(); if (resolve_one(s, why)) d["resolves_to"] = hexstr(s.addr); else d["resolve_error"] = why; }
    return ok(d);
}

json sigs_cmd_add(const json& a) {
    Sig s = sig_from_json(a);
    if (s.name.empty() || s.pattern.empty()) return fail("MISSING_ARG", "name and pattern are required");
    std::string why;
    bool got = resolve_one(s, why);
    if (!got && !a.value("save_unresolved", false)) return fail("NO_MATCH", "Pattern did not resolve on this build (" + why + ") - not saved. Pass save_unresolved:true to keep it anyway.");
    { std::lock_guard<std::mutex> lk(g_sig_mtx); g_sigs[s.name] = s; }
    save_registry(); save_cache();
    log("[sig] %s %s -> %s", got ? "added" : "added (unresolved)", s.name.c_str(), hexstr(s.addr).c_str());
    return ok(sig_info(s), got ? "saved and resolved" : "saved (unresolved)");
}

json sigs_cmd_resolve(const json& a) {
    if (a.contains("name")) {
        std::string n = a["name"].get<std::string>();
        Sig s; { std::lock_guard<std::mutex> lk(g_sig_mtx); auto it = g_sigs.find(n); if (it == g_sigs.end()) return fail("NOT_FOUND", "no signature '" + n + "'"); s = it->second; }
        s.addr = 0; std::string why; bool got = resolve_one(s, why);
        { std::lock_guard<std::mutex> lk(g_sig_mtx); g_sigs[n] = s; }
        save_cache();
        return got ? ok(sig_info(s)) : fail("NO_MATCH", why);
    }
    int n = load_registry();
    g_sigs_ready = false;
    std::thread([]() { resolve_all(false); for (auto& l : g_listeners) l(); }).detach();
    return ok({ {"entries", n} }, "signatures.json reloaded, full rescan started - SIG.LIST shows progress (ready flag)");
}


// resolved signatures (name, absolute address) - used by names.cpp for code analysis names
std::vector<std::pair<std::string, uintptr_t>> sigs_resolved() {
    std::vector<std::pair<std::string, uintptr_t>> out;
    std::lock_guard<std::mutex> lk(g_sig_mtx);
    for (auto& kv : g_sigs) if (kv.second.addr) out.push_back({ kv.first, kv.second.addr });
    return out;
}

} // namespace wb
