// Crimson Bridge - "Info" page of the public trainer (WB_PUBLIC=1 builds replace the dev "Bridge" page with it).
// Trainer + game version, and which features work on the running game version (from the self-heal, src/heal.cpp).
// No dev link, no research tools.
#include "common.h"
#include "imgui.h"
#include "ui_kit.h"
#include <filesystem>
#include <fstream>
#include <share.h>
#pragma comment(lib, "advapi32.lib")   // GetUserNameA

namespace wb {
json engine_state_cmd(const json& a);   // engine.cpp
std::string speed_report_line();        // speed.cpp

// ------------------------------------------------------------------ trainer report (Support)
// One text file a player can send: versions, which features work on this game version, the loaded mods list and this
// session's log. The user name and the folders on this PC are removed. Saved in logs\reports\ and copied to the clipboard.
static std::string read_text(const std::string& path, size_t maxBytes) {
    // _fsopen + _SH_DENYNO: the live log is open for writing; fopen_s (share read only) failed on it -> "(not found)"
    FILE* f = _fsopen(path.c_str(), "rb", _SH_DENYNO); if (!f) return "(not found)\n";
    std::string s; char b[4096]; size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
    fclose(f);
    if (s.size() > maxBytes) s = "(... first part cut ...)\n" + s.substr(s.size() - maxBytes);
    return s;
}
static void scrub(std::string& s, std::string what, const char* with) {
    if (what.size() < 3) return;
    for (size_t p = 0; (p = s.find(what, p)) != std::string::npos; p += strlen(with)) s.replace(p, what.size(), with);
    for (auto& c : what) c = (char)tolower((unsigned char)c);   // paths come in both cases
    std::string low = s; for (auto& c : low) c = (char)tolower((unsigned char)c);
    for (size_t p = 0; (p = low.find(what, p)) != std::string::npos; ) { s.replace(p, what.size(), with); low.replace(p, what.size(), with); p += strlen(with); }
}
// 1.0.7: name the mod when another mod has already patched a game function the trainer hooks. The trainer then turns
// that feature off on its own (the code no longer matches), and players only saw "Not on this version yet" (Nexus
// report with ~40 ASI mods). Start bytes + RVAs from game 1.0.0.3840 (sig_cache, verified here).
static std::string module_of(uintptr_t a) {
    HMODULE m = nullptr;
    if (!a || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) || !m) return "";
    char path[MAX_PATH] = {}; GetModuleFileNameA(m, path, MAX_PATH);
    std::string s = path; const size_t sl = s.find_last_of("\\/"); return sl == std::string::npos ? s : s.substr(sl + 1);
}
static uintptr_t jump_target(uintptr_t p) {   // E9 rel32 / FF 25 [rip] / mov rax,imm64 + jmp rax
    uint8_t b[16] = {}; if (!safe_read(p, b, sizeof b)) return 0;
    if (b[0] == 0xE9) { int32_t r; memcpy(&r, b + 1, 4); return p + 5 + r; }
    if (b[0] == 0xFF && b[1] == 0x25) { int32_t r; memcpy(&r, b + 2, 4); uintptr_t t = 0; read_as(p + 6 + r, t); return t; }
    if (b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0) { uintptr_t t; memcpy(&t, b + 2, 8); return t; }
    return 0;
}
static bool foreign_jump_known(const char* name);   // below
static std::string foreign_patches() {
    const int gb = game_build();
    if ((gb != 3840 && gb != 3850 && gb != 3999 && gb != 4014 && gb != 4090) || !game_base()) return "";
    // rva on 3840 / on 3850 (2.06.01: same start bytes, from the 3850 sig_cache) / on 3999 (2.07: heal report, same start bytes) / on 4014 (2.07.01: heal report) / on 4090 (2.07.03: sig_cache, same start bytes)
    struct Fn { const char* name; const char* feature; uintptr_t rva3840, rva3850, rva3999, rva4014, rva4090; uint8_t start[5]; };
    static const Fn kFns[] = {
        { "stat_commit",  "God mode / infinite stamina",            189899680, 194963536, 0xB4897A0, 0xB220570, 0xB36FA70, { 0x66, 0x44, 0x89, 0x4C, 0x24 } },
        { "damage_apply", "God mode / no fall damage / damage",      27136752,  27136480, 0x1A0D1E0, 0x1A0D2B0, 0x1A0F930, { 0x48, 0x89, 0x5C, 0x24, 0x08 } },
        { "move_update",  "Flight / super run / super jump / Add item", 74933344, 74933104, 0x47B1C90, 0x47B1D60, 0x47B4630, { 0x48, 0x8B, 0xC4, 0x4C, 0x89 } },
        { "loco_stepper", "Super run / mount speed",                 62228976,  62228720, 0x3B82470, 0x3B82540, 0x3B84DF0, { 0x48, 0x8B, 0xC4, 0x48, 0x89 } },
    };
    const std::string self = module_of((uintptr_t)&foreign_patches);
    std::string out;
    for (const Fn& f : kFns) {
        const uintptr_t p = game_base() + (gb == 4090 ? f.rva4090 : gb == 4014 ? f.rva4014 : gb == 3999 ? f.rva3999 : gb == 3850 ? f.rva3850 : f.rva3840); uint8_t b[5] = {};
        if (!safe_read(p, b, sizeof b) || memcmp(b, f.start, sizeof b) == 0) continue;   // untouched
        uintptr_t t = jump_target(p); std::string who;
        for (int hop = 0; hop < 4 && t; ++hop) {   // relays (MinHook-style) sit in memory that belongs to no module
            who = module_of(t); if (!who.empty()) break;
            t = jump_target(t);
        }
        if (who == self) continue;   // the trainer's own hook
        char bytes[24]; snprintf(bytes, sizeof bytes, "%02X %02X %02X %02X %02X", b[0], b[1], b[2], b[3], b[4]);
        out += std::string("  ") + f.feature + " (" + f.name + "): changed by " + (who.empty() ? std::string("another mod (unknown file)") : who)
             + "  [start bytes " + bytes + "]" + (foreign_jump_known(f.name) ? " - trainer runs on top of it, both work" : "") + "\r\n";
    }
    return out;
}

// 2026-12-12: MasterLooter.asi / Regimented Kliff.asi (and DMM code caves) put a jump at the start of the game's movement
// update, so kSig_MoveUpdate no longer matches and flight / super run / jump / mount speed stayed off. On a game version
// whose address we know, accept that address when (1) its first bytes are a jump into another mod, and (2) the rest of the
// function is byte-identical to the exe file on disk. MinHook then hooks on top of the other mod's jump (it copies the jump
// into our trampoline), so both mods run: trainer -> other mod -> game. Returns 0 when anything does not check out.
static bool exe_file_bytes(uintptr_t rva, uint8_t* out, size_t n) {
    const uintptr_t base = game_base(); if (!base) return false;
    IMAGE_DOS_HEADER dos{}; if (!read_as(base, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
    IMAGE_NT_HEADERS64 nt{}; if (!read_as(base + dos.e_lfanew, nt) || nt.Signature != IMAGE_NT_SIGNATURE) return false;
    const uintptr_t sec0 = base + dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    for (int i = 0; i < nt.FileHeader.NumberOfSections && i < 96; ++i) {
        IMAGE_SECTION_HEADER s{}; if (!read_as(sec0 + i * sizeof s, s)) return false;
        if (rva < s.VirtualAddress || rva + n > s.VirtualAddress + s.SizeOfRawData) continue;
        wchar_t path[MAX_PATH] = {}; if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
        std::ifstream f(path, std::ios::binary); if (!f) return false;
        f.seekg((std::streamoff)(s.PointerToRawData + (rva - s.VirtualAddress)));
        return (bool)f.read(reinterpret_cast<char*>(out), (std::streamsize)n);
    }
    return false;
}
// 2026-12-15 (WingedKliffMenu.asi): the same for every function in kForeign - god mode's damage_apply too. Rules:
// (1) the build id is one whose address we know, (2) the exe FILE at that address starts with the known bytes (so the
// address is the verified function), (3) in memory the start is a jump into another module (not the trainer). The rest of
// the function is no longer required to be unchanged: a player's report had move_update "body differs" next to 36 other
// mods, and our hook only replaces the entry (MinHook copies the other mod's jump into our trampoline).
struct ForeignFn { const char* name; uintptr_t rva3840, rva3850, rva3999, rva4014, rva4090; uint8_t start[5]; };
static const ForeignFn kForeign[] = {
    { "stat_commit",  189899680, 194963536, 0xB4897A0, 0xB220570, 0xB36FA70, { 0x66, 0x44, 0x89, 0x4C, 0x24 } },
    { "damage_apply",  27136752,  27136480, 0x1A0D1E0, 0x1A0D2B0, 0x1A0F930, { 0x48, 0x89, 0x5C, 0x24, 0x08 } },
    { "move_update",   74933344,  74933104, 0x47B1C90, 0x47B1D60, 0x47B4630, { 0x48, 0x8B, 0xC4, 0x4C, 0x89 } },
    { "loco_stepper",  62228976,  62228720, 0x3B82470, 0x3B82540, 0x3B84DF0, { 0x48, 0x8B, 0xC4, 0x48, 0x89 } },
};
static uintptr_t foreign_rva(const ForeignFn& f) {
    const int gb = game_build();
    return gb == 4090 ? f.rva4090 : gb == 4014 ? f.rva4014 : gb == 3999 ? f.rva3999 : gb == 3850 ? f.rva3850 : gb == 3840 ? f.rva3840 : 0;
}
// address of a known function whose start another mod replaced with a jump, 0 when not (or when anything does not check out)
static uintptr_t under_foreign_jump(const ForeignFn& f, std::string* whoOut, bool quiet) {
    const uintptr_t rva = foreign_rva(f), base = game_base();
    if (!rva || !base) return 0;
    const uintptr_t p = base + rva;
    uint8_t mem[16] = {}, disk[16] = {};
    if (!safe_read(p, mem, sizeof mem) || !exe_file_bytes(rva, disk, sizeof disk)) return 0;
    if (memcmp(disk, f.start, 5) != 0) return 0;                // the file itself is not the function we know
    if (memcmp(mem, f.start, 5) == 0) return 0;                 // untouched: the normal signature path handles it
    uintptr_t t = jump_target(p); std::string who;
    if (!t) { if (!quiet) log("[foreign] start of %s is changed but is not a jump - left off", f.name); return 0; }
    for (int hop = 0; hop < 4 && t; ++hop) { who = module_of(t); if (!who.empty()) break; t = jump_target(t); }
    if (!who.empty() && who == module_of((uintptr_t)&under_foreign_jump)) return 0;   // our own hook (hot reload)
    if (whoOut) *whoOut = who;
    return p;
}
uintptr_t fn_under_foreign_jump(const char* name) {
    for (const ForeignFn& f : kForeign) if (!strcmp(f.name, name)) {
        std::string who; const uintptr_t p = under_foreign_jump(f, &who, false);
        if (p) log("[foreign] %s starts with a jump to %s - hooking on top of it (both mods run)", name, who.empty() ? "another mod" : who.c_str());
        return p;
    }
    return 0;
}
uintptr_t move_update_under_foreign_jump() { return fn_under_foreign_jump("move_update"); }
static bool foreign_jump_known(const char* name) {
    for (const ForeignFn& f : kForeign) if (!strcmp(f.name, name)) return under_foreign_jump(f, nullptr, true) != 0;
    return false;
}
// heal.cpp: the exe file's bytes for each known function another mod jumped away from, so the start-up check verifies the
// game's own code underneath (it would otherwise count 0 hits and turn god mode / flight off)
std::vector<std::pair<uintptr_t, std::vector<uint8_t>>> foreign_jump_file_bytes(size_t n) {
    std::vector<std::pair<uintptr_t, std::vector<uint8_t>>> out;
    for (const ForeignFn& f : kForeign) {
        std::string who; if (!under_foreign_jump(f, &who, true)) continue;
        std::vector<uint8_t> b(n);
        if (!exe_file_bytes(foreign_rva(f), b.data(), n)) continue;
        log("[heal] %s starts with a jump to %s - checking the game's own code under it", f.name, who.empty() ? "another mod" : who.c_str());
        out.emplace_back(foreign_rva(f), std::move(b));
    }
    return out;
}

static std::string g_reportMsg;
static void make_report() {
    std::string r = "Crimson Desert Trainer report\r\n=============================\r\n";
    r += std::string("Trainer ") + kVersion + "\r\nGame " + game_version_label() + "  [" + game_build_id() + "]\r\n";
    r += "Guard: " + guard_summary() + "\r\n";
    json st = heal_call("heal.status", json::object()).value("data", json::object());
    r += "\r\nFeatures on this game version:\r\n";
    if (!st.value("needed", false)) r += "  every feature available (game version verified)\r\n";
    std::string research;   // unfinished features that are not in the panel: one short line, so nobody reads them as broken
    for (auto& f : st.value("features", json::array())) {
        if (f.value("quiet", false) && f.value("state", std::string()).rfind("Healed", 0) != 0 && f.value("state", std::string()).rfind("Fixed", 0) != 0) {
            research += (research.empty() ? "" : "; ") + f.value("feature", std::string());
            continue;
        }
        r += "  " + f.value("state", std::string()) + " - " + f.value("feature", std::string()) + "\r\n";
        if (f.value("state", std::string()) == "Not on this version yet" && f.contains("reasons") && f["reasons"].is_array())
            for (auto& why : f["reasons"]) if (why.is_string()) r += "      why: " + why.get<std::string>() + "\r\n";
    }
    if (!research.empty()) r += "  (research, not in the trainer yet - nothing is missing for players: " + research + ")\r\n";
    try {   // 1.0.30: which options are on, and what the run speed boost did - a report could not answer "is it on?" before
        json es = engine_state_cmd(json::object()).value("data", json::object());
        std::string on; int n = 0;
        for (auto it = es.begin(); it != es.end(); ++it) {
            const double v = it.value().is_number() ? it.value().get<double>() : 0.0;
            if (v == 0.0) continue;
            char b[96]; sprintf_s(b, "%s%s=%g", (n++ % 6) ? ", " : "\r\n  ", it.key().c_str(), v); on += b;
        }
        r += "\r\nOptions and values that are not zero:" + (on.empty() ? std::string(" none") : on) + "\r\n";
        r += "Run speed: " + speed_report_line() + "\r\n";
    } catch (...) {}
    {   // 1.0.7: another mod already changed code the trainer needs
        const std::string fp = foreign_patches();
        r += "\r\nGame code changed by other mods:\r\n" + (fp.empty() ? std::string("  none found\r\n") : fp);
    }
    r += "\r\nloaded_mods.log:\r\n" + read_text(g_cfg.root + "\\loaded_mods.log", 8000);
    r += "\r\ntrainer.log:\r\n" + read_text(g_cfg.root + (WB_PUBLIC ? "\\trainer.log" : "\\bridge.log"), 200000);
    // remove who and where: user name, profile folder, the game / trainer folders
    char buf[MAX_PATH]; DWORD n = MAX_PATH;
    if (GetEnvironmentVariableA("USERPROFILE", buf, MAX_PATH)) scrub(r, buf, "%USERPROFILE%");
    if (GetUserNameA(buf, &n)) scrub(r, buf, "<user>");
    if (GetModuleFileNameA(nullptr, buf, MAX_PATH)) { std::string g = buf; g = g.substr(0, g.find_last_of("\\/")); scrub(r, g, "<game bin64>"); }
    scrub(r, g_cfg.root, "<trainer folder>");
    namespace fs = std::filesystem; std::error_code ec;
    const fs::path dir = fs::path(g_cfg.root) / "logs" / "reports"; fs::create_directories(dir, ec);
    SYSTEMTIME t; GetLocalTime(&t); char nm[64];
    sprintf_s(nm, "report_%04d%02d%02d_%02d%02d%02d.txt", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    { std::ofstream f(dir / nm, std::ios::binary); f << r; }
    bool clip = false;
    if (OpenClipboard(nullptr)) {
        EmptyClipboard();
        if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, r.size() + 1)) {
            memcpy(GlobalLock(h), r.c_str(), r.size() + 1); GlobalUnlock(h);
            clip = SetClipboardData(CF_TEXT, h) != nullptr; if (!clip) GlobalFree(h);
        }
        CloseClipboard();
    }
    g_reportMsg = std::string("Saved as CrimsonTrainer\\logs\\reports\\") + nm + (clip ? " and copied to the clipboard." : ".");
    log("[report] %s", nm);
}
std::string support_report_make() { make_report(); return g_reportMsg; }   // dev tests: the same report as the button

std::string panel_key_name();       // panel.cpp
void draw_public_info() {
    ImGui::TextUnformatted(tr("Crimson Desert Trainer (beta)"));
    ImGui::TextDisabled(tr("Trainer %s  -  game %s"), kVersion, game_version_label().c_str());
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::TextWrapped("%s", tr_msg(panel_key_name() + " opens and closes this window. Your saves are backed up automatically (Guard page).").c_str());
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::TextUnformatted(tr("Support"));
    ImGui::TextWrapped("%s", tr("Something not working? Create a trainer report and send it with your message. "
                       "Your user name and folders are removed from it."));
    if (ImGui::Button(tr("Create trainer report"))) make_report();
    if (!g_reportMsg.empty()) ImGui::TextDisabled("%s", tr_msg(g_reportMsg).c_str());
    ImGui::Dummy(ImVec2(0, 10));
    json st = heal_call("heal.status", json::object());
    const json d = st.value("data", json::object());
    if (!d.value("needed", false)) { ImGui::TextColored(ui::rgbv(ui::kGreen), "%s", tr("Every feature is available on this game version.")); return; }
    ImGui::TextWrapped("%s", tr("The game was updated. The trainer checked this version at start; features marked 'Not on this version yet' "
                       "come back in a trainer update, everything else works."));
    ImGui::Dummy(ImVec2(0, 6));
    for (auto& f : d.value("features", json::array())) {
        const std::string state = f.value("state", std::string());
        const bool on = state != "Not on this version yet";
        ImGui::TextColored(ui::rgbv(on ? ui::kGreen : ui::kAmber), "%s", on ? tr("Available") : tr("Not on this version yet"));
        ImGui::SameLine(ui::S(200)); ImGui::TextUnformatted(tr(f.value("feature", std::string())).c_str());
    }
}

} // namespace wb
