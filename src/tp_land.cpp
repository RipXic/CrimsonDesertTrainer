// Crimson Bridge - teleport landing ("[tp]"), hand-written client module (hot-reloadable). RipXic 11/02: Places / marker
// teleport lands him a moment UNDER the map, then the game puts him on the spot - too slow.
//
// Why (read-only RE on exe 1.0.0.3479, analysis\tpland\REPORT.md):
//   - The teleport only writes the character proxy (move owner +0x90 position, +0x1A0 animation target, zero +0xC0/+0xD0)
//     after the game's move update. Gravity keeps running. At the destination the physics collision (terrain / meshes)
//     is not streamed in yet, so the proxy falls straight through the world for as long as streaming takes.
//   - When the ground arrives the movement controller's ground query (controller +0x570, state 2 at game+0x397CD8F)
//     re-places him on top (game+0x3973280) = "the game adjusts him". Fall protection does NOT do that (marker_protection
//     is dead / gated off since 2.02; IsProtected only caps the fall speed at -45).
//   - The +3 m lift adds a ~0.8 s free fall + landing on top of that.
// Fix (mode "hold", default): land with a small lift (0.5 m) and, while the destination collision is missing, never let the
// proxy fall below the known ground: every move update, if he drops more than fall_m below the ground height, put him back
// at ground + lift with zero velocity (no visible plunge; he stands on the spot as soon as collision exists). Heights that
// are only estimated (marker pin with y = 0 -> highest ground nearby) get a timed hold instead (pinned hold_ms, then free).
// Mode "direct" (field tpLandDirect) = the previous Places method (+3 m, game settles), kept as the fallback.
// Every teleport (places, marker, teleport.to, saved, classic marker) is measured: "[tp] settled in N ms ...".
// Doorways: ENGINE.CALL teleport.land_status | teleport.land_config {direct, lift, fall_m, guard_ms, hold_ms, pin_ms, sync, log, marker_tol, place_tol}
//           | teleport.land_log {n, samples} | teleport.land_probe (read-only).
#include "common.h"
#include "trinity/game/teleport.h"
#include <mutex>
#include <deque>
#include <vector>
#include <cmath>
#include <algorithm>

namespace trinity::game { bool CbWorldOrigin(float* xyz); }

namespace wb {

// ---------------------------------------------------------------- config (engine fields, see engine.cpp)
std::atomic<bool>  g_tpLandDirect{false};   // true = old Places method (+3 m, no guard)
std::atomic<float> g_tpLandLift{0.5f};      // m above the ground (hold mode)
std::atomic<float> g_tpLandFallM{0.6f};     // re-place when he is this far below the known ground
std::atomic<int>   g_tpLandGuardMs{8000};   // how long the fall-through guard watches (reliable ground)
std::atomic<int>   g_tpLandHoldMs{1500};    // timed hold for ESTIMATED heights
std::atomic<int>   g_tpLandPinMs{250};      // every hold-mode teleport: pinned exactly this long first
std::atomic<bool>  g_tpLandSync{false};     // EXPERIMENTAL: also call the game's own proxy->physics sync (game+0x3C68130)
std::atomic<bool>  g_tpLandLog{true};
std::atomic<float> g_tpLandTolMarker{0.5f};   // real ground may be this far under a marker pin height (pin = terrain height)
std::atomic<float> g_tpLandTolPlace{4.0f};    // ... under a place node height (nodes sit a little above the ground)
float tpland_tol(bool marker) { return std::clamp((marker ? g_tpLandTolMarker : g_tpLandTolPlace).load(), 0.1f, 50.0f); }

// (re-placing is capped at 8 per teleport and needs him to be still FALLING, so a wrong ground estimate cannot loop)
// Proxy (move owner) layout, exe 1.0.0.3479 - same offsets Trinity uses (offsets.h) + the game's sync function.
static constexpr uintptr_t kPos = 0x90, kTarget = 0x1A0, kDesVel = 0xC0, kVel = 0xD0, kBody = 0x38, kXf = 0x60;
// write +0x90 then call this: what the game does at 0x397D135..0x397D145 (3479). 3527: 0x3C6DB90 (same code, port3527.json "C")
#define kSyncRva build_rva("tp_land.sync", { {3479, 0x3C68130}, {3527, 0x3C6DB90} })   // other builds: self-healed anchor, 0 = off
static const uint8_t kSyncBytes[] = { 0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x30,0x48,0x8B,0xF9,0x48,0x83,0x79,
                                      0x38,0xFF,0x0F,0x84,0xC1,0x00,0x00,0x00,0x48,0x8D,0x05 };

// ---------------------------------------------------------------- state
struct Arm { bool set = false; float groundY = 0, tol = 0; bool reliable = false; std::string label; ULONGLONG at = 0; };
struct Sample { int t; float rel; float dxz; };
struct Rec {
    std::string label, kind, mode; bool reliable = false; float groundY = 0, destY = 0, lift = 0, tol = 0;
    int settleMs = -1; float minRel = 1e9f, finalRel = 0; int repins = 0, originShifts = 0, belowMs = 0; bool aborted = false;
    std::string note; std::vector<Sample> s; ULONGLONG wall = 0;
};
static std::mutex g_mx;
static Arm g_arm;
static std::deque<Rec> g_recs;          // last 8 finished
static Rec g_cur; static std::atomic<bool> g_active{false}; static int g_farTicks = 0;
static uintptr_t g_owner = 0;
static ULONGLONG g_t0 = 0, g_winStart = 0, g_lastT = 0, g_releaseAt = 0, g_pinUntil = 0, g_originChangedAt = 0;
static float g_destW[3]{}, g_winY = 0, g_lastO[3]{}, g_prevWy = 0;
static bool g_guard = false;
static uintptr_t g_syncFn = 0; static int g_syncState = 0;   // 0 unknown, 1 ok, -1 bytes differ

static bool origin(float o[3]) { return trinity::game::CbWorldOrigin(o) && std::isfinite(o[0]) && std::isfinite(o[2]); }
static uintptr_t sync_fn() {
    if (g_syncState == 0) {
        const uintptr_t b = game_base(); uint8_t buf[sizeof kSyncBytes]{};
        g_syncState = (b && kSyncRva && safe_read(b + kSyncRva, buf, sizeof buf) && memcmp(buf, kSyncBytes, sizeof buf) == 0) ? 1 : -1;
        g_syncFn = g_syncState == 1 ? b + kSyncRva : 0;
        log("[tp] proxy physics sync game+0x%llX %s", (unsigned long long)kSyncRva, g_syncState == 1 ? "verified" : "bytes differ - sync off");
    }
    return g_syncFn;
}
// rotation rows of the proxy transform (+0x60/+0x70/+0x80) must be unit vectors and the body id set, else no sync
static bool proxy_looks_right(uintptr_t o, std::string* why = nullptr) {
    float r[12]; int64_t body = -1;
    if (!safe_read(o + kXf, r, sizeof r) || !read_as(o + kBody, body)) { if (why) *why = "unreadable"; return false; }
    for (int i = 0; i < 3; ++i) { const float l = r[i * 4] * r[i * 4] + r[i * 4 + 1] * r[i * 4 + 1] + r[i * 4 + 2] * r[i * 4 + 2];
        if (!(fabsf(l - 1.f) < 0.05f)) { if (why) *why = "transform rows are not unit vectors"; return false; } }
    if (body == -1) { if (why) *why = "no physics body (+0x38 = -1)"; return false; }
    return true;
}
static void call_sync(uintptr_t o) {
    const uintptr_t f = sync_fn(); if (!f || !proxy_looks_right(o)) return;
    __try { reinterpret_cast<void(__fastcall*)(uintptr_t)>(f)(o); } __except (EXCEPTION_EXECUTE_HANDLER) { g_tpLandSync = false; }
}
static void place(uintptr_t o, const float local[3]) {
    const float z[3]{};
    safe_write(o + kPos, local, 12); safe_write(o + kTarget, local, 12);
    safe_write(o + kDesVel, z, 12); safe_write(o + kVel, z, 12);
    if (g_tpLandSync.load()) call_sync(o);
}

// ---------------------------------------------------------------- API for places.cpp (before TeleportToCoordinates)
// groundWorldY = expected ground (world y); tolM = how far the real ground may be BELOW it (marker pin 1.5 m, place node 6 m);
// tolM <= 0 = height only estimated -> timed hold instead of the guard. Returns the height to add: lift (0.5 m) or the old +3 m.
float tpland_prepare(float groundWorldY, float tolM, const char* label) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_arm.set = true; g_arm.groundY = groundWorldY; g_arm.tol = tolM; g_arm.reliable = tolM > 0; g_arm.label = label ? label : ""; g_arm.at = GetTickCount64();
    return g_tpLandDirect.load() ? 3.0f : std::clamp(g_tpLandLift.load(), 0.0f, 5.0f);
}
float tpland_lift() { return g_tpLandDirect.load() ? 3.0f : std::clamp(g_tpLandLift.load(), 0.0f, 5.0f); }
void tpland_disarm() { std::lock_guard<std::mutex> lk(g_mx); g_arm.set = false; }

static void finish(const char* why) {
    const std::string w = why ? why : ""; g_cur.note = w;
    if (g_tpLandLog.load()) {
        if (g_cur.settleMs >= 0)
            log("[tp] settled in %d ms (%s, %s%s): start %+.1f m, lowest %+.1f m vs ground, %d ms below ground, %d re-place(s), %d origin shift(s), final %+.2f m%s%s",
                g_cur.settleMs, g_cur.mode.c_str(), g_cur.label.c_str(), g_cur.reliable ? "" : ", height estimated", g_cur.lift, g_cur.minRel, g_cur.belowMs,
                g_cur.repins, g_cur.originShifts, g_cur.finalRel, g_cur.aborted ? ", guard stopped: " : "", g_cur.aborted ? w.c_str() : "");
        else log("[tp] NOT settled (%s, %s): %s; lowest %+.1f m vs ground, %d re-place(s), %d origin shift(s)", g_cur.mode.c_str(), g_cur.label.c_str(), w.c_str(),
                 g_cur.minRel, g_cur.repins, g_cur.originShifts);
    }
    g_recs.push_front(std::move(g_cur)); while (g_recs.size() > 8) g_recs.pop_back();
    g_cur = Rec(); g_active = false; g_guard = false;
}

// ---------------------------------------------------------------- game thread (teleport.cpp hkMoveUpdate, port_sources patch_tp_land)
void tpland_begin(uintptr_t owner, float lx, float ly, float lz) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_active) finish("replaced by a new teleport");
    const ULONGLONG now = GetTickCount64();
    float o[3]{}; const bool ho = origin(o);
    Rec r; r.wall = now; r.destY = ly + (ho ? o[1] : 0);
    const bool armed = g_arm.set && now - g_arm.at < 3000; g_arm.set = false;
    if (armed) { r.label = g_arm.label; r.groundY = g_arm.groundY; r.reliable = g_arm.reliable; r.tol = g_arm.tol; r.kind = "armed"; }
    else { r.label = "teleport.to / classic"; r.groundY = r.destY; r.reliable = false; r.kind = "plain"; }
    r.lift = r.destY - r.groundY;
    const bool hold = armed && !g_tpLandDirect.load() && ho;
    r.mode = !armed ? "measure only" : hold ? (r.reliable ? "hold+guard" : "timed hold") : "direct";
    g_cur = std::move(r); g_active = true; g_owner = owner; g_t0 = now; g_winStart = now; g_winY = g_cur.destY; g_lastT = now;
    g_destW[0] = lx + o[0]; g_destW[1] = g_cur.destY; g_destW[2] = lz + o[2];
    memcpy(g_lastO, o, sizeof o); g_originChangedAt = 0; g_farTicks = 0; g_prevWy = g_cur.destY;
    g_guard = hold && g_cur.reliable;
    g_pinUntil = hold ? now + std::clamp(g_tpLandPinMs.load(), 0, 2000) : 0;
    g_releaseAt = hold && !g_cur.reliable ? now + std::clamp(g_tpLandHoldMs.load(), 0, 6000) : 0;
    if (hold && g_tpLandSync.load()) call_sync(owner);
    if (g_tpLandLog.load()) log("[tp] begin %s (%s): dest y %.1f, ground %.1f%s, lift %+.1f", g_cur.label.c_str(), g_cur.mode.c_str(), g_cur.destY, g_cur.groundY,
                                g_cur.reliable ? "" : " (estimated)", g_cur.lift);
}

void tpland_tick(uintptr_t owner) {
    if (!g_active) return;   // cheap early-out every frame (game thread only writes g_active)
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_active) return;
    const ULONGLONG now = GetTickCount64(); const int t = (int)(now - g_t0);
    if (owner != g_owner) { finish("player proxy changed (character swap / mount)"); return; }
    float p[3]; if (!safe_read(owner + kPos, p, 12)) { finish("position unreadable"); return; }
    float o[3]{}; if (!origin(o)) { finish("origin lost"); return; }
    if (o[0] != g_lastO[0] || o[2] != g_lastO[2]) { g_cur.originShifts++; g_originChangedAt = now; memcpy(g_lastO, o, sizeof o); }
    const float wy = p[1] + o[1], dx = p[0] + o[0] - g_destW[0], dz = p[2] + o[2] - g_destW[2], dxz = sqrtf(dx * dx + dz * dz);
    const float rel = wy - g_cur.groundY; const bool falling = wy < g_prevWy - 0.01f; g_prevWy = wy;
    if (rel < g_cur.minRel) g_cur.minRel = rel;
    if (rel < -0.3f) g_cur.belowMs += (int)(now - g_lastT);
    if (g_cur.s.size() < 900) g_cur.s.push_back({ t, rel, dxz });
    g_lastT = now;
    const bool recentShift = g_originChangedAt && now - g_originChangedAt < 120;   // never write while the game re-centers
    const bool isNear = dxz < 8.0f;
    // ---- hold / guard (hold mode only)
    bool wrote = false;
    if (g_pinUntil || g_releaseAt || g_guard) {
        if (!recentShift && t > 50) g_farTicks = isNear ? 0 : g_farTicks + 1;
        if (g_farTicks >= 3) { g_pinUntil = g_releaseAt = 0; g_guard = false; g_cur.aborted = true; g_cur.note = "player moved away"; }
        else if (!recentShift) {
            const float local[3] = { g_destW[0] - o[0], g_destW[1] - o[1], g_destW[2] - o[2] };
            if ((g_pinUntil && now < g_pinUntil) || (g_releaseAt && now < g_releaseAt)) { place(owner, local); wrote = true; }
            // fell through: below the ground (+ how far the real ground may lie under the estimate) AND still going down
            else if (g_guard && t < std::clamp(g_tpLandGuardMs.load(), 500, 30000) && falling &&
                     rel < -(g_cur.tol + fabsf(g_tpLandFallM.load())) && g_cur.repins < 8) {
                place(owner, local); wrote = true; g_cur.repins++;
                if (g_cur.repins <= 3 && g_tpLandLog.load()) log("[tp] fell %.1f m under the ground at %d ms - put back on the spot", -rel, t);
            }
            if (g_pinUntil && now >= g_pinUntil) g_pinUntil = 0;
            if (g_releaseAt && now >= g_releaseAt) g_releaseAt = 0;
            if (g_guard && t >= std::clamp(g_tpLandGuardMs.load(), 500, 30000)) g_guard = false;
        }
    }
    // ---- settle: y stays within 0.15 m for 300 ms, not below the ground (reliable), not while we hold him
    if (wrote || fabsf(wy - g_winY) > 0.15f) { g_winStart = now; g_winY = wy; }
    const bool okHeight = !g_cur.reliable || rel > -(g_cur.tol + 0.5f);
    if (!g_pinUntil && !g_releaseAt && okHeight && now - g_winStart >= 300) {
        g_cur.settleMs = (int)(g_winStart - g_t0); g_cur.finalRel = rel; finish(g_cur.aborted ? g_cur.note.c_str() : "ok"); return;
    }
    if (t > 15000) { g_cur.finalRel = rel; finish("15 s without standing still"); return; }
}

// ---------------------------------------------------------------- doorways
static json rec_json(const Rec& r, bool samples) {
    json j = { {"label", r.label}, {"mode", r.mode}, {"kind", r.kind}, {"reliable_ground", r.reliable}, {"ground_y", r.groundY}, {"dest_y", r.destY},
               {"lift", r.lift}, {"ground_tolerance", r.tol}, {"settle_ms", r.settleMs}, {"lowest_vs_ground", r.minRel}, {"ms_below_ground", r.belowMs}, {"replaced", r.repins},
               {"origin_shifts", r.originShifts}, {"final_vs_ground", r.finalRel}, {"note", r.note}, {"age_s", (GetTickCount64() - r.wall) / 1000} };
    if (samples) {   // ~every 100 ms: [t ms, y vs ground, horizontal distance to dest]
        json a = json::array(); int next = 0;
        for (auto& s : r.s) if (s.t >= next) { a.push_back({ s.t, std::round(s.rel * 100) / 100, std::round(s.dxz * 10) / 10 }); next = s.t + 100; }
        j["curve"] = a;
    }
    return j;
}
static json cfg_json() {
    return { {"direct", g_tpLandDirect.load()}, {"lift", g_tpLandLift.load()}, {"fall_m", g_tpLandFallM.load()}, {"guard_ms", g_tpLandGuardMs.load()},
             {"hold_ms", g_tpLandHoldMs.load()}, {"pin_ms", g_tpLandPinMs.load()}, {"sync", g_tpLandSync.load()}, {"log", g_tpLandLog.load()},
             {"marker_tol", g_tpLandTolMarker.load()}, {"place_tol", g_tpLandTolPlace.load()} };
}
json tpland_call(const std::string& fn, const json& a) {
    if (fn == "teleport.land_config") {
        if (a.contains("direct")) g_tpLandDirect = a.value("direct", false);
        if (a.contains("lift")) g_tpLandLift = std::clamp(a.value("lift", 0.5f), 0.0f, 5.0f);
        if (a.contains("fall_m")) g_tpLandFallM = std::clamp(a.value("fall_m", 0.6f), 0.2f, 20.0f);
        if (a.contains("guard_ms")) g_tpLandGuardMs = std::clamp(a.value("guard_ms", 8000), 500, 30000);
        if (a.contains("hold_ms")) g_tpLandHoldMs = std::clamp(a.value("hold_ms", 1500), 0, 6000);
        if (a.contains("pin_ms")) g_tpLandPinMs = std::clamp(a.value("pin_ms", 250), 0, 2000);
        if (a.contains("sync")) g_tpLandSync = a.value("sync", false);
        if (a.contains("log")) g_tpLandLog = a.value("log", true);
        if (a.contains("marker_tol")) g_tpLandTolMarker = std::clamp(a.value("marker_tol", 0.5f), 0.1f, 50.0f);
        if (a.contains("place_tol")) g_tpLandTolPlace = std::clamp(a.value("place_tol", 4.0f), 0.1f, 50.0f);
        return ok(cfg_json());
    }
    if (fn == "teleport.land_status" || fn == "teleport.land_log") {
        const int n = std::clamp(a.value("n", fn == "teleport.land_log" ? 8 : 3), 1, 8); const bool smp = a.value("samples", fn == "teleport.land_log");
        std::lock_guard<std::mutex> lk(g_mx);
        json arr = json::array(); for (size_t i = 0; i < g_recs.size() && (int)i < n; ++i) arr.push_back(rec_json(g_recs[i], smp));
        json j = { {"config", cfg_json()}, {"active", g_active.load()}, {"last", arr}, {"sync_fn", g_syncState == 1 ? "verified" : g_syncState == -1 ? "bytes differ" : "not checked yet"} };
        if (g_active) j["current"] = rec_json(g_cur, smp);
        return ok(j);
    }
    if (fn == "teleport.land_probe") {   // READ-ONLY: proxy layout check for the sync / pin writes
        const uintptr_t o = trinity::game::Teleport::GetMoveOwner(); if (!o) return fail("NOT_READY", "no player proxy yet");
        float p[4]{}, tg[4]{}, xf[12]{}, dv[4]{}, v[4]{}; int64_t body = 0; std::string why;
        safe_read(o + kPos, p, 16); safe_read(o + kTarget, tg, 16); safe_read(o + kXf, xf, 48); safe_read(o + kDesVel, dv, 16); safe_read(o + kVel, v, 16); read_as(o + kBody, body);
        const bool look = proxy_looks_right(o, &why); sync_fn();
        return ok({ {"owner", hexstr(o)}, {"pos_0x90", { p[0], p[1], p[2], p[3] }}, {"target_0x1A0", { tg[0], tg[1], tg[2] }}, {"desired_vel_0xC0", { dv[0], dv[1], dv[2] }},
                    {"vel_0xD0", { v[0], v[1], v[2] }}, {"body_0x38", (long long)body}, {"xf_rows", { { xf[0], xf[1], xf[2] }, { xf[4], xf[5], xf[6] }, { xf[8], xf[9], xf[10] } }},
                    {"layout_ok", look}, {"layout_note", why}, {"sync_fn", g_syncState == 1 ? "verified" : "bytes differ"} });
    }
    return fail("NOT_FOUND", "no teleport landing call '" + fn + "'");
}
void tpland_all_off() { std::lock_guard<std::mutex> lk(g_mx); g_arm.set = false; g_pinUntil = g_releaseAt = 0; g_guard = false; }

}  // namespace wb
