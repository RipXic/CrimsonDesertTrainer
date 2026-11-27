// Crimson Bridge - trust extras (exe 1.0.0.3462). Research: analysis\trust_all\REPORT.md.
// NPC AND pet trust both live in the player's friendly map at comp+0x18, two copies with identical values:
//   server pa::ServerFriendlyActorComponent      = [[owner+0x68]+0x140]   (saved)
//   client pa::ClientSelfFriendlyActorComponent  = [[selfActor+0x68]+0x140] (UI) - registry actor with tag 1
// Map: count u32 +0x1C, entries ptr +0x30 -> entry* []; entry +4 hash, +8 record vec, +0x10 count; record stride 0x78,
// trust i64 +0x08 (0..100), key u32 +0x60, group u16 +0x64. Daily counters +0x10..+0x5F are saved - never touched.
//  1) cb_friendly_old_trust: the multiplier hook asks for the EXISTING trust of a relationship (first gift after a
//     load was unscaled before because the cache had nothing to compare with).
//  2) Max trust (everyone you've met): game-thread request that writes 100 into every record with 0 <= v < 100 on
//     both copies. Never-met NPCs have no record and are not created (see REPORT.md (b) for why).
// AI doorway: ENGINE.CALL trust.list / trust.max_all
#include "common.h"
#include <vector>
#include "trinity/game/player.h"
#include "trinity/game/actor_registry.h"

thread_local uintptr_t cb_friendly_comp_tls = 0;   // set by the SetPet/SetNpc hooks (friendly.cpp, port_sources patch)

// per build (3527 by RTTI type name offline, analysis\port3527\port3527.json "E"); 0 = unknown build -> nothing matches
static uintptr_t tvt(int i) { const int b = wb::game_build(); static const uintptr_t k79[2] = { 0x5ED7A80, 0x5928B28 }, k27[2] = { 0x5EDDCB0, 0x592EB48 };
    if (wb::heal_table_build(b)) return b == 3527 ? k27[i] : (b >= 3462 && b <= 3479) ? k79[i] : 0;
    return wb::heal_rva(i == 0 ? "vt.srv_friendly" : "vt.cli_friendly"); }   // other builds: RTTI by name (self-heal)
#define kVT_ServerFriendly tvt(0)
#define kVT_ClientSelfFriendly tvt(1)

static bool is_friendly_comp(uintptr_t c) {
    uintptr_t vt = 0; const uintptr_t g = wb::game_base();
    return kVT_ServerFriendly && c > 0x10000 && wb::read_as(c, vt) && (vt == g + kVT_ServerFriendly || vt == g + kVT_ClientSelfFriendly);
}

template <class F> static void for_each_record(uintptr_t comp, F f) {
    uint32_t n = 0; uintptr_t ents = 0;
    if (!wb::read_as(comp + 0x1C, n) || n > 20000 || !wb::read_as(comp + 0x30, ents) || !ents) return;
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t e = 0, vec = 0; uint32_t cnt = 0;
        if (!wb::read_as(ents + 8ull * i, e) || !e || !wb::read_as(e + 8, vec) || !vec || !wb::read_as(e + 0x10, cnt) || cnt > 4096) continue;
        for (uint32_t k = 0; k < cnt; ++k) f(vec + 0x78ull * k);
    }
}

// existing trust for the relationship described by `record` (key/group), in the comp the game is writing to
bool cb_friendly_old_trust(uintptr_t record, int64_t* old) {
    const uintptr_t comp = cb_friendly_comp_tls;
    if (!old || !is_friendly_comp(comp)) return false;
    uint32_t key = 0; uint16_t group = 0;
    if (!wb::read_as(record + 0x60, key) || !wb::read_as(record + 0x64, group)) return false;
    bool found = false;
    for_each_record(comp, [&](uintptr_t r) {
        if (found || r == record) return;
        uint32_t k = 0; uint16_t g = 0; int64_t v = 0;
        if (wb::read_as(r + 0x60, k) && wb::read_as(r + 0x64, g) && k == key && g == group && wb::read_as(r + 0x08, v) && v >= 0 && v <= 100) { *old = v; found = true; }
    });
    if (!found) { *old = 0; return true; }   // no record yet: a brand-new relationship starts from 0
    return true;
}

namespace wb {

static uintptr_t server_comp() {
    const uintptr_t owner = trinity::game::Player::GetControlledOwner();
    uintptr_t a = 0, c = 0;
    if (owner < 0x10000 || !read_as(owner + 0x68, a) || !a || !read_as(a + 0x140, c)) return 0;
    return is_friendly_comp(c) ? c : 0;
}
static uintptr_t client_comp() {
    const uintptr_t regRva = !heal_table_build(game_build()) ? heal_global("actor_registry")
                           : game_build() == 3527 ? 0x71BDEE8 : game_build() == 3479 || game_build() == 3462 ? 0x71B6C48 : 0;   // 3527: 703 refs = 3479
    if (!regRva) return 0;
    const auto reg = trinity::game::ReadActorRegistry(game_base() + regRva);
    for (uint32_t b = 0; b < reg.bucketCount; ++b)
        for (uint32_t row = 0; row < 31; ++row) {
            const auto a = trinity::game::ReadRegistryActor(reg, b, row); if (!a.owner) continue;
            uintptr_t td = 0, comps = 0, c = 0; uint8_t tag = 0;
            if (!read_as(a.owner + 0x88, td) || !td || !read_as(td + 1, tag) || tag != 1) continue;
            if (read_as(a.owner + 0x68, comps) && comps && read_as(comps + 0x140, c) && is_friendly_comp(c) && c != server_comp()) return c;
        }
    return 0;
}

uintptr_t friendly_server_comp() { return server_comp(); }   // mounts.cpp (mount_bond)
uintptr_t friendly_client_comp() { return client_comp(); }
void mount_bond_tick();                                        // mounts.cpp, game thread

static std::atomic<bool> g_max_req{false};
static std::atomic<int> g_max_done{-1};

static int max_comp(uintptr_t comp) {
    int n = 0;
    for_each_record(comp, [&](uintptr_t r) {
        int64_t v = 0;
        if (read_as(r + 0x08, v) && v >= 0 && v < 100) { const int64_t m = 100; if (safe_write(r + 0x08, &m, 8)) ++n; }
    });
    return n;
}

void trust_tick() {   // game thread (Trinity pump), after Friendly has its hooks
    mount_bond_tick();   // Mounts: full trust for owned mounts (throttled to 3 s inside)
    if (!g_max_req.exchange(false)) return;
    if (tx_active()) { g_max_req = true; return; }
    const uintptr_t s = server_comp(), c = client_comp();
    int n = 0; if (s) n += max_comp(s); if (c) n += max_comp(c);
    g_max_done = n;
    log("[trust] max all: %d record(s) raised to 100 (server %s, client %s)", n, hexstr(s).c_str(), hexstr(c).c_str());
    toast(n ? "Trust maxed for everyone you've met" : "Everyone you've met is already at max trust");
}

json trust_call(const std::string& fn, const json&) {
    if (fn == "trust.max_all") { g_max_req = true; g_max_done = -1; guard_note_feature("trust:max_all"); return ok({ {"queued", true} }, "runs on the next game frame"); }
    if (fn == "trust.list") {
        json out = json::array(); const uintptr_t s = server_comp();
        for_each_record(s, [&](uintptr_t r) { int64_t v = 0; uint32_t k = 0; uint16_t g = 0; read_as(r + 8, v); read_as(r + 0x60, k); read_as(r + 0x64, g);
            out.push_back({ {"key", hexstr(k)}, {"row", g}, {"trust", v} }); });
        return ok({ {"server", hexstr(s)}, {"client", hexstr(client_comp())}, {"records", out}, {"last_max_all", g_max_done.load()} });
    }
    return fail("NOT_FOUND", "no trust call '" + fn + "'");
}

}  // namespace wb
