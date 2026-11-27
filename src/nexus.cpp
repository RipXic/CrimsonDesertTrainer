// Crimson Bridge - Nexus travel ("[nexus]"), hand-written client module (hot-reloadable). RipXic 11/02: use the game's own
// Abyss Nexus fast travel (loading screen + clean landing) for the trainer's teleports, to ANY coordinates.
//
// How it works (read-only RE, exe 1.0.0.3479, analysis\nexus\REPORT.md):
//   - game+0x721250 TravelToNode(rcx unused, scene, node, flag 0) reads the node's transform ONCE (game+0x18070B0:
//     node +0x58 world transform composed with the +0x80 offset transform), then game+0xBA4AD0 posts the loading/fade UI
//     event and sends TrocTrReloadStageStartReq (packet 0xC02) carrying that transform. The packet has NO nexus id: the
//     destination is just world coordinates. The server (0x2CE7DA0 -> 0x2AEE370 -> 0x2E32A40) reloads the stage there.
//   - So: borrow one nexus row (scene 6 AbyssRuins_Field = Land nexus, node 0; its offset adds +0.496 m up) for that single
//     call on the game thread: save 28 bytes (quat +0x64, pos +0x74), write the target, call, restore in __finally
//     (teleport.cpp CbNexusTravel, port_sources patch_nexus). Flag is always 0.
//   - The request is queued here and fired from hkMoveUpdate (nexus_tick, game thread). tp_land's pin/guard is NOT armed for
//     this path (the game places him after the loading screen); the landing is only measured and logged.
// Refusals: no travel function, another teleport pending, a Nexus travel queued or still loading, cooldown (field
// nexusCooldownMs, default 5000), player not updating (loading screen / menu / cutscenes that freeze the player), game saving.
// Unlocked state: NOT read - the discovered-nexus save list (DiscoveredLevelGimmickSceneObjectSaveData) has no known live
//   address yet; the list shows unlocked = null and nothing is gated on it.
// Doorways: ENGINE.CALL teleport.nexus {scene, node} | teleport.nexus_to {x,y,z world | local:true, yaw} |
//           teleport.nexus_list {scene, max, q} | teleport.nexus_status | teleport.method {nexus, cooldown_ms}
#include "common.h"
#include "trinity/game/teleport.h"
#include <mutex>
#include <deque>
#include <atomic>
#include <cmath>
#include <algorithm>
#include <string>

namespace trinity::game {
bool CbWorldOrigin(float* xyz);                                                             // patch_world_origin
bool CbNexusReady(uintptr_t* registryGlobal);                                               // patch_nexus
int  CbNexusTravel(int scene, int node, const float* worldPos, const float* quat, float* info20);   // patch_nexus
}

namespace wb {
using trinity::game::Teleport;

// the Nexus method is only used when the game's fast travel is resolved on this game version; otherwise teleports stay instant
bool nexus_usable() { uintptr_t r = 0; return trinity::game::CbNexusReady(&r) && r; }
std::atomic<bool> g_tpNexus{false};          // field tpNexus: places.go / teleport.marker / teleport.to use Nexus travel
std::atomic<int>  g_nexusCooldownMs{5000};   // field nexusCooldownMs
static constexpr int kBorrowNode = 0;   // AbyssRuins_Field (Land nexus) node 0, offset (0, +0.496, 0)
// the borrowed scene, found by its name (scene 6 up to 3576; the index can change with a game update)
static int borrow_scene() {
    static int s_scene = -1; if (s_scene >= 0) return s_scene;
    uintptr_t regG = 0; if (!trinity::game::CbNexusReady(&regG) || !regG) return 6;
    uintptr_t reg = 0, tab = 0; uint32_t cnt = 0;
    if (!read_as(regG, reg) || !reg || !read_as(reg + 0x08, cnt) || !read_as(reg + 0x58, tab) || !tab || cnt > 5000) return 6;   // [reg+8] count, [reg+0x58] rows
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t d = 0, so = 0, cs = 0; char buf[64]{};
        if (!read_as(tab + 8ull * i, d) || !d || !read_as(tbl_key_field(d), so) || !so || !read_as(so, cs) || !cs || !safe_read(cs, buf, sizeof buf - 1)) continue;
        if (strcmp(buf, "AbyssRuins_Field") == 0) { s_scene = (int)i; log("[nexus] borrowed nexus AbyssRuins_Field = scene %u", i); return s_scene; }
    }
    return 6;
}
#define kBorrowScene (borrow_scene())

// registry layout (3479, analysis\teleport3462 + nexus): [reg+8] count, [reg+0x58] scene table (pointers);
// scene desc +0x00 string key obj ([[desc]] = char*), +0x0C blocked, +0x10 useTeleport, +0x58 nodes, +0x60 count;
// node stride 0xD0: +0x58 world xf (scale3, quat4 +0x64, pos3 +0x74), +0x80 offset xf (pos at +0x9C)
static constexpr uintptr_t kRegCount = 0x08, kRegTable = 0x58;
// scene / node fields are written for 3479 and translated by name on newer games (heal.cpp heal_fo; 3840: desc -4/-8, node xf -0x10)
#define kDescBlocked (heal_fo("LevelGimmickSceneObjectInfo", 0x0C))
#define kDescUse (heal_fo("LevelGimmickSceneObjectInfo", 0x10))
#define kDescNodes (heal_fo("LevelGimmickSceneObjectInfo", 0x58))
#define kDescCount (heal_fo("LevelGimmickSceneObjectInfo", 0x60))
#define kNodePos (heal_fo("LevelGimmickSceneObjectData", 0x74))
#define kNodeOffPos (heal_fo("LevelGimmickSceneObjectData", 0x9C))

struct Req { int kind = 0; int scene = 0, node = 0; float w[3]{}; bool hasYaw = false; float yaw = 0; std::string label; ULONGLONG at = 0; };
struct Watch {
    bool on = false, arrived = false; std::string label; float dest[3]{}, start[3]{}; ULONGLONG t0 = 0, prevTick = 0, gapMax = 0, arriveAt = 0, doneAt = 0;
    float minY = 1e9f, lastY = 0, arriveY = 0, lastO[3]{}; int originShifts = 0;
};
static std::mutex g_mx;
static Req g_req;
static std::atomic<bool> g_pending{false};
static std::atomic<ULONGLONG> g_lastTick{0};
static std::atomic<ULONGLONG> g_lastFire{0};
static std::atomic<int> g_lastRc{-100};
static std::atomic<unsigned> g_fireSeq{0};
static Watch g_w;
static std::deque<json> g_results;   // last 8 landings (newest first)
static json g_lastFireInfo = json::object();

static bool origin(float o[3]) { return trinity::game::CbWorldOrigin(o) && std::isfinite(o[0]) && std::isfinite(o[2]); }
static bool player_world(float w[3]) {
    float o[3]; if (!origin(o) || !Teleport::GetLastPosition(&w[0], &w[1], &w[2])) return false;
    w[0] += o[0]; w[1] += o[1]; w[2] += o[2]; return true;
}
static const char* rc_text(int rc) {
    switch (rc) {
    case 1: return "sent - the game's Nexus travel started (loading screen)";
    case 0: return "the game's travel function refused (returned 0)";
    case -1: return "fast-travel function / scene resolver not resolved";
    case -2: return "another teleport is still pending";
    case -3: return "scene or node not valid";
    case -4: return "nexus row layout check failed - nothing written";
    case -5: return "exception inside the game call (row restored)";
    case -10: return "the game thread did not pick the request up in 3 s (loading / menu?)";
    case -11: return "the game is saving - try again in a second";
    default: return "unknown";
    }
}
// v rotated by quaternion q (x, y, z, w)
static void qrot(const float q[4], const float v[3], float out[3]) {
    const float tx = 2 * (q[1] * v[2] - q[2] * v[1]), ty = 2 * (q[2] * v[0] - q[0] * v[2]), tz = 2 * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

// ---------------------------------------------------------------- game thread (hkMoveUpdate, teleport.cpp patch_nexus)
static void watch_tick(ULONGLONG now, ULONGLONG prev) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_w.on) return;
    if (prev && now - prev > g_w.gapMax && now - prev < 600000) g_w.gapMax = now - prev;   // longest frame gap = loading screen
    float o[3]{}, l[3]{};
    if (!origin(o) || !Teleport::GetLastPosition(&l[0], &l[1], &l[2])) return;
    if (o[0] != g_w.lastO[0] || o[2] != g_w.lastO[2]) { g_w.originShifts++; g_w.lastO[0] = o[0]; g_w.lastO[1] = o[1]; g_w.lastO[2] = o[2]; }
    const float wx = l[0] + o[0], wy = l[1] + o[1], wz = l[2] + o[2];
    const float dxz = sqrtf((wx - g_w.dest[0]) * (wx - g_w.dest[0]) + (wz - g_w.dest[2]) * (wz - g_w.dest[2]));
    auto finish = [&](bool ok, const char* note) {
        json r = { {"label", g_w.label}, {"arrived", ok}, {"dest", { g_w.dest[0], g_w.dest[1], g_w.dest[2] }}, {"final", { wx, wy, wz }},
                   {"m_from_dest_xz", dxz}, {"loading_gap_ms", (int)g_w.gapMax}, {"origin_shifts", g_w.originShifts}, {"note", note} };
        if (ok) { r["arrive_ms"] = (int)(g_w.arriveAt - g_w.t0); r["arrive_y_vs_dest"] = g_w.arriveY - g_w.dest[1];
                  r["lowest_y_vs_dest"] = g_w.minY - g_w.dest[1]; r["final_y_vs_dest"] = wy - g_w.dest[1]; }
        g_results.push_front(r); while (g_results.size() > 8) g_results.pop_back();
        if (ok) log("[nexus] landed '%s' in %d ms (loading gap %d ms): arrive y %+.2f, lowest %+.2f, final %+.2f vs dest, %.1f m from dest xz, origin shifts %d",
                    g_w.label.c_str(), (int)(g_w.arriveAt - g_w.t0), (int)g_w.gapMax, g_w.arriveY - g_w.dest[1], g_w.minY - g_w.dest[1], wy - g_w.dest[1], dxz, g_w.originShifts);
        else log("[nexus] NOT arrived '%s' after %d ms (%s): now (%.1f, %.1f, %.1f), %.0f m from dest xz", g_w.label.c_str(), (int)(now - g_w.t0), note, wx, wy, wz, dxz);
        g_w.on = false;
    };
    if (!g_w.arrived) {
        if (dxz < 30.0f && now - g_w.t0 > 200) { g_w.arrived = true; g_w.arriveAt = now; g_w.arriveY = wy; g_w.minY = wy; g_w.doneAt = now + 3000; }
        else if (now - g_w.t0 > 60000) finish(false, "timeout 60 s");
        return;
    }
    g_w.minY = std::min(g_w.minY, wy); g_w.lastY = wy;
    if (dxz > 60.0f) { finish(true, "moved away during the 3 s watch"); return; }
    if (now >= g_w.doneAt) finish(true, "3 s after arrival");
}

void transmog_game_tick();   // transmog.cpp: live slot rebuild (game thread)
void ui_panel_tick();   // uipanel.cpp: open a game page by id (game thread)
void pets_game_tick();   // pets.cpp: direct pet hire fires here (game thread, inside hkMoveUpdate)
static std::atomic<DWORD> g_tickTid{0};   // thread that runs nexus_tick (the game thread)
void nexus_tick() {
    g_tickTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    pets_game_tick();
    transmog_game_tick();
    ui_panel_tick();
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG prev = g_lastTick.exchange(now);
    watch_tick(now, prev);
    if (!g_pending.load(std::memory_order_acquire)) return;
    Req r; { std::lock_guard<std::mutex> lk(g_mx); r = g_req; }
    g_pending.store(false, std::memory_order_release);
    int rc;
    float info[20]{};
    float dest[3]{}, q[4]{};
    if (now - r.at > 3000) rc = -10;
    else if (tx_active()) rc = -11;
    else if (r.kind == 1) rc = trinity::game::CbNexusTravel(r.scene, r.node, nullptr, nullptr, info);
    else {
        dest[0] = r.w[0]; dest[1] = r.w[1]; dest[2] = r.w[2];
        if (r.hasYaw) { const float h = r.yaw * 3.14159265f / 360.0f; q[0] = 0; q[1] = sinf(h); q[2] = 0; q[3] = cosf(h); }
        rc = trinity::game::CbNexusTravel(kBorrowScene, kBorrowNode, dest, r.hasYaw ? q : nullptr, info);
    }
    if (rc == 1) {
        // expected landing = destination + offset transform position rotated by the destination rotation (Land nexus: +0.496 m up)
        const float* nodeQ = r.hasYaw ? q : &info[3];
        float base[3] = { r.kind == 1 ? info[7] : dest[0], r.kind == 1 ? info[8] : dest[1], r.kind == 1 ? info[9] : dest[2] };
        float off[3]; qrot(nodeQ, &info[17], off);
        float land[3] = { base[0] + off[0], base[1] + off[1], base[2] + off[2] };
        g_lastFire.store(now);
        std::lock_guard<std::mutex> lk(g_mx);
        g_w = Watch{}; g_w.on = true; g_w.label = r.label; g_w.t0 = now; g_w.prevTick = now;
        g_w.dest[0] = land[0]; g_w.dest[1] = land[1]; g_w.dest[2] = land[2];
        player_world(g_w.start);
        float o[3]; if (origin(o)) { g_w.lastO[0] = o[0]; g_w.lastO[1] = o[1]; g_w.lastO[2] = o[2]; }
        g_lastFireInfo = { {"label", r.label}, {"kind", r.kind == 1 ? "node" : "coords"}, {"scene", r.kind == 1 ? r.scene : kBorrowScene},
                           {"node", r.kind == 1 ? r.node : kBorrowNode}, {"expected_landing", { land[0], land[1], land[2] }},
                           {"node_offset", { info[17], info[18], info[19] }}, {"start", { g_w.start[0], g_w.start[1], g_w.start[2] }} };
        log("[nexus] go '%s' (%s): request sent, expected landing world (%.1f, %.1f, %.1f) [node offset (%.2f, %.2f, %.2f)], from (%.1f, %.1f, %.1f)",
            r.label.c_str(), r.kind == 1 ? "real node" : "borrowed scene 6 node 0", land[0], land[1], land[2], info[17], info[18], info[19],
            g_w.start[0], g_w.start[1], g_w.start[2]);
    } else {
        log("[nexus] go '%s' refused rc %d: %s", r.label.c_str(), rc, rc_text(rc));
    }
    g_lastRc.store(rc);
    g_fireSeq.fetch_add(1, std::memory_order_release);
}

// ---------------------------------------------------------------- any thread
static json can_go() {
    const ULONGLONG now = GetTickCount64();
    uintptr_t reg = 0;
    if (!trinity::game::CbNexusReady(&reg)) return fail("NOT_READY", "the game's fast-travel function is not resolved (bridge.log 'teleport: scene resolver ... travel ...')");
    if (g_pending.load()) return fail("BUSY", "a Nexus travel is already queued");
    { std::lock_guard<std::mutex> lk(g_mx); if (g_w.on && !g_w.arrived) return fail("BUSY", "already travelling (loading screen) - wait until you have landed"); }
    const ULONGLONG lf = g_lastFire.load(); const int cd = std::clamp(g_nexusCooldownMs.load(), 0, 120000);
    if (lf && now - lf < (ULONGLONG)cd) { char b[96]; sprintf_s(b, "Nexus travel cooldown - %.1f s left", (cd - (double)(now - lf)) / 1000.0); return fail("COOLDOWN", b); }
    const ULONGLONG lt = g_lastTick.load();
    if (!lt || now - lt > 1000) return fail("NOT_READY", "the player is not updating (loading screen, menu, or a cutscene) - try again in game");
    if (tx_active()) return fail("BUSY", "the game is saving - try again in a second");
    return ok();
}
static json submit(Req r) {
    json c = can_go(); if (!c.value("ok", false)) return c;
    r.at = GetTickCount64();
    const unsigned seq = g_fireSeq.load(std::memory_order_acquire);
    { std::lock_guard<std::mutex> lk(g_mx); g_req = r; }
    g_pending.store(true, std::memory_order_release);
    // Called ON the game thread (panel / ENGINE.CALL run there): waiting here would block the very tick that fires the
    // request (2026-11-02: every panel Nexus teleport timed out). Return 'queued'; nexus_tick logs the outcome.
    if (GetCurrentThreadId() == g_tickTid.load(std::memory_order_relaxed)) {
        log("[nexus] '%s' queued from the game thread - fires on the next tick", r.label.c_str());
        return ok(json{ {"label", r.label}, {"queued", true} }, "queued - the Nexus travel starts on the next game tick");
    }
    for (int i = 0; i < 70 && g_fireSeq.load(std::memory_order_acquire) == seq; ++i) Sleep(50);
    if (g_fireSeq.load(std::memory_order_acquire) == seq) {
        bool exp = true;
        if (g_pending.compare_exchange_strong(exp, false)) return fail("NOT_READY", "the game thread did not pick the request up (loading / menu?) - cancelled");
        for (int i = 0; i < 20 && g_fireSeq.load(std::memory_order_acquire) == seq; ++i) Sleep(50);
    }
    const int rc = g_lastRc.load();
    if (rc != 1) return fail(rc == -11 || rc == -2 ? "BUSY" : "FAILED", rc_text(rc));
    json j; { std::lock_guard<std::mutex> lk(g_mx); j = g_lastFireInfo; }
    return ok(j, rc_text(rc));
}

// World-coordinate Nexus travel (places.cpp / engine.cpp). wy = ground/feet height; the borrowed node adds +0.5 m.
json nexus_go_world(float wx, float wy, float wz, bool hasYaw, float yawDeg, const std::string& label) {
    if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(wz) || fabsf(wx) > 200000 || fabsf(wz) > 200000 || fabsf(wy) > 20000)
        return fail("BAD_ARG", "destination is not a valid world position");
    Req r; r.kind = 2; r.w[0] = wx; r.w[1] = wy; r.w[2] = wz; r.hasYaw = hasYaw; r.yaw = yawDeg; r.label = label;
    json res = submit(r);
    if (res.value("ok", false)) toast("Nexus travel: " + label);
    return res;
}

static json list(const json& a) {
    uintptr_t regG = 0; if (!trinity::game::CbNexusReady(&regG) || !regG) return fail("NOT_READY", "scene registry not resolved");
    uintptr_t reg = 0; uint32_t cnt = 0; uintptr_t tab = 0;
    if (!read_as(regG, reg) || !reg || !read_as(reg + kRegCount, cnt) || !read_as(reg + kRegTable, tab) || !tab || cnt > 5000) return fail("NOT_READY", "scene registry not readable");
    const int onlyScene = a.value("scene", -1); const size_t maxn = (size_t)std::clamp(a.value("max", 30), 1, 2000);
    std::string q = a.value("q", std::string()); for (auto& c : q) c = (char)tolower((unsigned char)c);
    float pw[3]; const bool havePos = player_world(pw);
    struct N { int scene, node; std::string key; float p[3], off[3]; float d; };
    std::vector<N> all; json scenes = json::array();
    for (uint32_t s = 0; s < cnt; ++s) {
        if (onlyScene >= 0 && (int)s != onlyScene) continue;
        uintptr_t d = 0; if (!read_as(tab + 8ull * s, d) || !d) continue;
        uint8_t use = 0, blocked = 0; uint32_t nc = 0; uintptr_t na = 0;
        if (!read_as(d + kDescUse, use) || !read_as(d + kDescBlocked, blocked) || !read_as(d + kDescCount, nc) || !read_as(d + kDescNodes, na)) continue;
        if (!use || blocked || !nc || !na || nc > 100000) continue;
        std::string key; uintptr_t so = 0, cs = 0; char buf[96]{};
        if (read_as(tbl_key_field(d), so) && so && read_as(so, cs) && cs && safe_read(cs, buf, sizeof buf - 1)) key = buf;
        scenes.push_back({ {"scene", s}, {"key", key}, {"nodes", nc} });
        std::string kl = key; for (auto& c : kl) c = (char)tolower((unsigned char)c);
        if (!q.empty() && kl.find(q) == std::string::npos) continue;
        for (uint32_t i = 0; i < nc; ++i) {
            N n{ (int)s, (int)i, key, {}, {}, -1.f };
            if (!safe_read(na + scene_node_stride(na) * i + kNodePos, n.p, 12) || !std::isfinite(n.p[0])) continue;
            safe_read(na + scene_node_stride(na) * i + kNodeOffPos, n.off, 12);
            if (havePos) n.d = sqrtf((n.p[0] - pw[0]) * (n.p[0] - pw[0]) + (n.p[2] - pw[2]) * (n.p[2] - pw[2]));
            all.push_back(n);
        }
    }
    if (havePos) std::stable_sort(all.begin(), all.end(), [](const N& x, const N& y) { return x.d < y.d; });
    json arr = json::array();
    for (auto& n : all) {
        if (arr.size() >= maxn) break;
        json j = { {"scene", n.scene}, {"node", n.node}, {"scene_key", n.key}, {"world", { n.p[0], n.p[1], n.p[2] }}, {"offset", { n.off[0], n.off[1], n.off[2] }}, {"unlocked", nullptr} };
        if (n.d >= 0) j["distance_m"] = (int)n.d;
        arr.push_back(j);
    }
    return ok({ {"count", all.size()}, {"nodes", arr}, {"scenes", scenes},
                {"unlocked_note", "unlocked state not read yet (discovered-nexus save list not located) - nothing is gated on it"},
                {"sort", havePos ? "nearest first" : "table order (no player position)"} });
}

static json status() {
    uintptr_t reg = 0; const bool ready = trinity::game::CbNexusReady(&reg);
    const ULONGLONG now = GetTickCount64(), lt = g_lastTick.load(), lf = g_lastFire.load();
    json j = { {"ready", ready}, {"method_nexus", g_tpNexus.load()}, {"cooldown_ms", g_nexusCooldownMs.load()}, {"queued", g_pending.load()},
               {"player_updating", lt && now - lt <= 1000}, {"ms_since_last_tick", lt ? (long long)(now - lt) : -1},
               {"ms_since_last_fire", lf ? (long long)(now - lf) : -1}, {"last_rc", g_lastRc.load()}, {"last_rc_text", rc_text(g_lastRc.load())},
               {"borrow", { {"scene", kBorrowScene}, {"node", kBorrowNode} }} };
    std::lock_guard<std::mutex> lk(g_mx);
    j["last_fire"] = g_lastFireInfo;
    j["travelling"] = g_w.on;
    if (g_w.on) j["watch"] = { {"label", g_w.label}, {"arrived", g_w.arrived}, {"ms", (long long)(now - g_w.t0)}, {"loading_gap_ms", (int)g_w.gapMax} };
    json r = json::array(); for (auto& x : g_results) r.push_back(x); j["results"] = r;
    return ok(j);
}

json nexus_call(const std::string& fn, const json& a) {
    if (fn == "teleport.nexus") {
        if (!a.contains("scene") || !a.contains("node")) return fail("BAD_ARG", "{scene, node} - see teleport.nexus_list");
        Req r; r.kind = 1; r.scene = a.value("scene", -1); r.node = a.value("node", -1);
        r.label = "nexus scene " + std::to_string(r.scene) + " node " + std::to_string(r.node);
        if (r.scene < 0 || r.node < 0) return fail("BAD_ARG", "scene and node must be >= 0");
        return submit(r);
    }
    if (fn == "teleport.nexus_to") {
        float x = a.value("x", 0.f), y = a.value("y", 0.f), z = a.value("z", 0.f);
        if (a.value("local", false)) { float o[3]; if (!origin(o)) return fail("NO_FRAME", "world origin not resolved"); x += o[0]; y += o[1]; z += o[2]; }
        const bool hy = a.contains("yaw") && a["yaw"].is_number();
        return nexus_go_world(x, y, z, hy, hy ? a["yaw"].get<float>() : 0.f, a.value("label", std::string("coords")));
    }
    if (fn == "teleport.nexus_list") return list(a);
    if (fn == "teleport.nexus_status") return status();
    if (fn == "teleport.method") {
        if (a.contains("nexus") && a["nexus"].is_boolean()) { g_tpNexus = a["nexus"].get<bool>(); log("[nexus] teleport method: %s", g_tpNexus.load() ? "Nexus travel" : "instant"); }
        if (a.contains("cooldown_ms") && a["cooldown_ms"].is_number()) g_nexusCooldownMs = std::clamp(a["cooldown_ms"].get<int>(), 0, 120000);
        return ok({ {"nexus", g_tpNexus.load()}, {"cooldown_ms", g_nexusCooldownMs.load()},
                    {"applies_to", "places.go, teleport.marker, teleport.to (per call: {nexus:true|false})"} });
    }
    return fail("NOT_FOUND", "no nexus call '" + fn + "'");
}

void nexus_all_off() {
    g_pending.store(false);
    std::lock_guard<std::mutex> lk(g_mx); g_w.on = false;
}
}  // namespace wb
