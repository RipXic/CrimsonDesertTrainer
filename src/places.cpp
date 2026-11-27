// Crimson Bridge - Places: searchable teleport list of the game's faction nodes (camps, castles, settlements, gates,
// hunting grounds...) read LIVE from the static FactionNodeInfo table. Hand-written client module (hot-reloadable).
//
// Coordinate frame (solved read-only 2026-11-01, exe 3479):
//   - static tables hold WORLD coordinates: FactionNodeInfo +0x30 float3 node position (+0x3C a second point a few m away).
//   - the player position / teleport.to use a LOCAL frame: world = local + origin (x, z), where origin is the game's
//     floating world origin that Trinity already resolves for marker teleport (g_markerOriginAddress, game+0x71A2EB0 on
//     3479). It moves in 1000 m steps (logs: (-9000,0,-3000), (-10000,0,-2000), now (-10000,0,-4000)).
//   - proof: marker pin (-10507.56, 609.70, -4380.53) = teleport.position (-507.56, 609.75, -380.53) + origin
//     (-10000, 0, -4000); the 2.03 revive point fieldrevive_basecamp_revivepoint_her_00 (-10503, 611, -4374) is 8 m away;
//     live row 0 Node_Her_Temporary_Camp +0x30 = (-10658.5, 634.3, -3701.8) = the 2.03 extract.
//   So places.go = teleport.to(world - origin), exactly what the (RipXic-tested) marker teleport does.
// Revive points: the 2.03 'reviepointinfo' table has no manager of that name on 2.04 (only FieldReviveInfoManager, which is
// not in the static-manager pointer block) - not included yet.
// AI doorway: ENGINE.CALL places.search {q, max, sort:"near"|"name"} | places.go {id} | places.frame
#include "common.h"
#include "imgui.h"
#include "ui_kit.h"
#include "trinity/game/teleport.h"
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <cmath>
#include <algorithm>

namespace trinity::game { bool CbWorldOrigin(float* xyz); }   // teleport.cpp (port_sources patch_world_origin)
namespace trinity::game { bool CbMarkerWorld(float* xyz); }  // teleport.cpp (port_sources patch_marker_world): raw pin, WORLD coords

namespace wb {
using trinity::game::Teleport;
uintptr_t faction_node_mgr(uint32_t* cnt, uintptr_t* rows, std::string* why);   // dispatch.cpp
std::string faction_node_name(uintptr_t row);
float tpland_prepare(float groundWorldY, float tolM, const char* label);   // tp_land.cpp: arm the landing guard, returns the lift
float tpland_lift(); void tpland_disarm(); float tpland_tol(bool marker);
bool nexus_usable(); extern std::atomic<bool> g_tpNexus;   // nexus.cpp: teleport method = the game's Nexus travel (field tpNexus, default off)
json nexus_go_world(float wx, float wy, float wz, bool hasYaw, float yawDeg, const std::string& label);   // nexus.cpp
struct GroundSample { float y = 0, ymax = 0; int tx = 0, tz = 0; float off = 0, range = 0; };
bool ground_terrain_y(float wx, float wz, GroundSample* out, std::string* why);   // ground.cpp: the game's terrain heightmap (WORLD x/z)

static constexpr uintptr_t kFNI_Pos = 0x30, kFNI_Pos2 = 0x3C;
struct Place { int id = 0; std::string key, name, region, low; float x = 0, y = 0, z = 0; };
static std::mutex g_pm;
static std::vector<Place> g_places;
static std::string g_build_err;
static std::atomic<bool> g_building{false};

static const char* region_name(const std::string& c) {
    if (c == "Her") return "Hernand"; if (c == "Pai") return "Pailune"; if (c == "Dem") return "Demeniss"; if (c == "Del") return "Delesyia";
    if (c == "Cro") return "Crimson Desert"; if (c == "Abyss") return "Abyss";
    return nullptr;
}
static std::string pretty(const std::string& key, std::string& region) {
    std::vector<std::string> tok; std::string cur;
    for (char c : key) { if (c == '_') { if (!cur.empty()) tok.push_back(cur); cur.clear(); } else cur += c; }
    if (!cur.empty()) tok.push_back(cur);
    size_t i = 0; if (i < tok.size() && tok[i] == "Node") ++i;
    if (i < tok.size() && tok[i].size() <= 5 && i + 1 < tok.size()) { const char* r = region_name(tok[i]); region = r ? r : tok[i]; ++i; }
    std::string out;
    for (; i < tok.size(); ++i) {
        const std::string& t = tok[i];
        for (size_t k = 0; k < t.size(); ++k) {
            const char c = t[k];
            if (k > 0 && isupper((unsigned char)c) && (islower((unsigned char)t[k - 1]) || (k + 1 < t.size() && islower((unsigned char)t[k + 1]) && isupper((unsigned char)t[k - 1])))) out += ' ';
            else if (k > 0 && isdigit((unsigned char)c) && !isdigit((unsigned char)t[k - 1])) out += ' ';
            out += c;
        }
        out += ' ';
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? key : out;
}
static bool plausible(float x, float y, float z) {
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && fabsf(x) < 60000 && fabsf(z) < 60000 && y > -1000 && y < 6000 &&
           (fabsf(x) > 100 || fabsf(z) > 100);   // a few rows hold small non-position numbers (e.g. (51, 52, 59))
}
static bool build(std::string& err) {
    uint32_t cnt = 0; uintptr_t rows = 0;
    if (!faction_node_mgr(&cnt, &rows, &err)) return false;
    std::vector<Place> out; out.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t r = 0; if (!read_as(rows + 8ull * i, r) || r < 0x10000000) continue;
        float p[3]{}, q[3]{};
        if (!safe_read(r + kFNI_Pos, p, 12) || !plausible(p[0], p[1], p[2])) continue;
        Place pl; pl.id = (int)i; pl.key = faction_node_name(r); if (pl.key.empty()) continue;
        pl.x = p[0]; pl.y = p[1]; pl.z = p[2];
        // the second point (+0x3C) sits next to the node pivot, often closer to the ground - use it when it is near
        if (safe_read(r + kFNI_Pos2, q, 12) && plausible(q[0], q[1], q[2]) && fabsf(q[0] - p[0]) < 150 && fabsf(q[2] - p[2]) < 150 && fabsf(q[1] - p[1]) < 60) { pl.x = q[0]; pl.y = q[1]; pl.z = q[2]; }
        pl.name = pretty(pl.key, pl.region);
        pl.low = pl.name + " " + pl.key + " " + pl.region; for (auto& c : pl.low) c = (char)tolower((unsigned char)c);
        out.push_back(std::move(pl));
    }
    if (out.size() < 50) { err = "only " + std::to_string(out.size()) + " places with a position - table layout looks wrong on this build"; return false; }
    std::sort(out.begin(), out.end(), [](const Place& a, const Place& b) { return a.name < b.name; });
    std::lock_guard<std::mutex> lk(g_pm); g_places = std::move(out); g_build_err.clear();
    log("[places] %zu faction-node places read from FactionNodeInfo (%u rows)", g_places.size(), cnt);
    return true;
}
static bool ensure(std::string& err) {
    { std::lock_guard<std::mutex> lk(g_pm); if (!g_places.empty()) return true; }
    if (g_building.exchange(true)) { err = "building the list..."; return false; }
    const bool r = build(err);
    if (!r) { std::lock_guard<std::mutex> lk(g_pm); g_build_err = err; }
    g_building = false;
    return r;
}
static bool origin(float o[3]) {
    if (!trinity::game::CbWorldOrigin(o)) return false;
    return std::isfinite(o[0]) && std::isfinite(o[2]) && fabsf(o[0]) < 100000 && fabsf(o[2]) < 100000;
}
static bool player_world(float w[3]) {
    float o[3]; if (!origin(o) || !Teleport::GetLastPosition(&w[0], &w[1], &w[2])) return false;
    w[0] += o[0]; w[1] += o[1]; w[2] += o[2]; return true;
}
static std::vector<std::string> words(std::string q) {
    for (auto& c : q) c = (char)tolower((unsigned char)c);
    std::vector<std::string> w; std::string cur;
    for (char c : q) { if (c == ' ') { if (!cur.empty()) w.push_back(cur); cur.clear(); } else cur += c; }
    if (!cur.empty()) w.push_back(cur);
    return w;
}
static json search(const std::string& q, size_t maxn, bool nearFirst) {
    std::string err; if (!ensure(err)) return fail("NOT_READY", err);
    float pw[3]; const bool havePos = player_world(pw);
    const auto ws = words(q);
    struct Hit { const Place* p; float d; };
    std::vector<Hit> hits;
    std::lock_guard<std::mutex> lk(g_pm);
    for (auto& p : g_places) {
        bool m = true; for (auto& w : ws) if (p.low.find(w) == std::string::npos) { m = false; break; }
        if (!m) continue;
        const float d = havePos ? sqrtf((p.x - pw[0]) * (p.x - pw[0]) + (p.z - pw[2]) * (p.z - pw[2])) : -1.f;
        hits.push_back({ &p, d });
    }
    if (nearFirst && havePos) std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.d < b.d; });
    json arr = json::array();
    for (auto& h : hits) {
        if (arr.size() >= maxn) break;
        json j = { {"id", h.p->id}, {"name", h.p->name}, {"region", h.p->region}, {"key", h.p->key}, {"x", h.p->x}, {"y", h.p->y}, {"z", h.p->z} };
        if (h.d >= 0) j["distance_m"] = (int)h.d;
        arr.push_back(j);
    }
    return ok({ {"count", hits.size()}, {"total", g_places.size()}, {"places", arr}, {"frame", "world (table) coordinates; places.go converts to the local teleport frame"} });
}
static json go(int id, int mode /* -1 field tpNexus, 0 instant, 1 Nexus travel */) {
    std::string err; if (!ensure(err)) return fail("NOT_READY", err);
    Place p; bool found = false;
    { std::lock_guard<std::mutex> lk(g_pm); for (auto& x : g_places) if (x.id == id) { p = x; found = true; break; } }
    if (!found) return fail("BAD_ARG", "no place with id " + std::to_string(id) + " (places.search)");
    if (tx_active()) return fail("BUSY", "the game is saving - try again in a second");
    if (mode < 0 ? (g_tpNexus.load() && nexus_usable()) : mode == 1) {
        // nexus.cpp: the game's own Nexus travel (loading screen) to the node's WORLD position; the borrowed nexus adds +0.5 m.
        // tp_land is NOT armed for this path (the game places him after loading; nexus.cpp logs the landing).
        log("[places] go %d '%s' world (%.1f, %.1f, %.1f) via Nexus travel", id, p.key.c_str(), p.x, p.y, p.z);
        return nexus_go_world(p.x, p.y, p.z, false, 0.f, p.name);
    }
    float o[3]; if (!origin(o)) return fail("NO_FRAME", "the world origin is not resolved (marker teleport origin) - teleport by place is off until it is");
    // tp_land.cpp: hold mode = node height + 0.5 m and the fall-through guard (node heights can sit a few m above the real
    // ground -> tolerance place_tol, default 4 m); direct mode (field tpLandDirect) = the old +3 m
    const float lift = tpland_prepare(p.y, tpland_tol(false), ("place " + p.key).c_str());
    const float lx = p.x - o[0], ly = p.y - o[1] + lift, lz = p.z - o[2];
    if (!Teleport::TeleportToCoordinates(lx, ly, lz)) { tpland_disarm(); return fail("FAILED", "teleport refused (no player yet, or a teleport is still pending)"); }
    log("[places] go %d '%s' world (%.1f, %.1f, %.1f) -> local (%.1f, %.1f, %.1f) origin (%.0f, %.0f, %.0f) lift %.1f", id, p.key.c_str(), p.x, p.y, p.z, lx, ly, lz, o[0], o[1], o[2], lift);
    toast("Teleporting to " + p.name);
    return ok({ {"id", id}, {"name", p.name}, {"key", p.key}, {"world", { p.x, p.y, p.z }}, {"local", { lx, ly, lz }}, {"origin", { o[0], o[1], o[2] }} });
}
// ---------------------------------------------------------------- map-marker teleport, Places style (RipXic 11/02)
// Same path as places.go: marker pin (world) - floating origin, y + 3 m, teleport.to, then the game settles the player
// (RipXic: Places lands a moment under the map and the game puts him on the right spot). The classic Trinity method
// (TeleportToMarker: fixed sky height markerFallbackHeight + fall protection) stays in engine.cpp as an option
// (field markerTpClassic, or {classic:true}); it is also the fallback when the pin has no height (|y| < 1) AND no known ground
// is within 1500 m, or the origin is unknown.
// fn "places.marker" {dry} - dry:true = read-only (pin, origin, computed destination; no teleport).
std::atomic<bool> g_markerTpClassic{false};
static json marker_go(const json& a) {
    const bool dry = a.value("dry", false);
    float m[3]{}, o[3]{};
    const bool hm = trinity::game::CbMarkerWorld(m), ho = origin(o);
    json j = { {"mode", "places"}, {"classic_default", g_markerTpClassic.load()}, {"marker_ok", hm}, {"origin_ok", ho} };
    if (hm) j["marker_world"] = { m[0], m[1], m[2] };
    if (ho) j["origin"] = { o[0], o[1], o[2] };
    float l[3]{};
    if (Teleport::GetLastPosition(&l[0], &l[1], &l[2])) j["player_local"] = { l[0], l[1], l[2] };
    if (!hm) return dry ? ok(j, "no map marker placed") : fail("NO_MARKER", "place a marker on the world map first (right mouse on the map)");
    // 2026-11-02 ground.cpp: true terrain height at the pin from the game's own heightmap files (works for far / unloaded pins).
    GroundSample gs; std::string gwhy;
    const bool hg = ground_terrain_y(m[0], m[2], &gs, &gwhy);
    if (hg) { j["terrain_y"] = gs.y; j["terrain_ymax"] = gs.ymax; j["terrain_tile"] = { gs.tx, gs.tz }; }
    else j["terrain_note"] = gwhy;
    if (!ho) return dry ? ok(j, "world origin not resolved - would use classic") : fail("USE_CLASSIC", "world origin not resolved");
    // Pin height: the pin usually carries the ground height (log: 609.70 / 621.72 / 650.30), but pins on far, unloaded
    // terrain read y = 0 (logs 11-01: 4 of 8). Then use the HIGHEST known ground within 1500 m (place nodes from
    // FactionNodeInfo + the player's own position): we land on/above the ground there (the 120 s fall protection the
    // teleport always arms covers a drop) instead of the classic 1200 m sky drop. Nothing within 1500 m -> classic.
    float wy = m[1]; std::string hsrc = "marker";
    bool reliable = true;   // pin height or terrain heightmap = real ground; false = estimate (+20 m / timed hold)
    float pwA[3]; const bool inAbyss = player_world(pwA) && pwA[1] > 1500.0f;   // Abyss islands are not in the heightmap
    if (inAbyss) j["abyss"] = true;
    if ((!std::isfinite(wy) || fabsf(wy) < 1.0f) && hg && !inAbyss) {
        // pin has no height: the terrain heightmap (ymax = highest of the 4 surrounding 2 m samples -> never under the ground).
        wy = gs.ymax; hsrc = "terrain (game heightmap, tile " + std::to_string(gs.tx) + "," + std::to_string(gs.tz) + ")";
        // roof / courtyard rule: the heightmap is terrain only. A place node within 20 m that sits 2-40 m above it marks a
        // structure built on top (castle yard, platform) -> use the node height (nodes sit ~0.5 m above their floor).
        std::string err;
        if (ensure(err)) {
            std::lock_guard<std::mutex> lk(g_pm);
            float bestD = 1e9f, bestY = 0; std::string bestKey;
            for (auto& p : g_places) {
                if (!std::isfinite(p.y) || p.key.find("Abyss") != std::string::npos) continue;
                const float d = sqrtf((p.x - m[0]) * (p.x - m[0]) + (p.z - m[2]) * (p.z - m[2]));
                if (d <= 20.0f && p.y > gs.ymax + 2.0f && p.y <= gs.ymax + 40.0f && d < bestD) { bestD = d; bestY = p.y; bestKey = p.key; }
            }
            if (!bestKey.empty()) { j["structure_node"] = { {"key", bestKey}, {"y", bestY}, {"distance_m", bestD} }; wy = bestY; hsrc += " + structure node " + bestKey + " (" + std::to_string((int)bestD) + " m away)"; }
        }
    }
    if (!std::isfinite(wy) || fabsf(wy) < 1.0f) {
        reliable = false;
        constexpr float kR = 1500.f; float best = -1e9f; std::string bestKey; float bestD = 0;
        std::string err;
        if (ensure(err)) {
            std::lock_guard<std::mutex> lk(g_pm);
            // 2026-11-02: skip Abyss / sky places (an Abyss island 1.1 km away put RipXic at y 2222). Prefer the highest ground
            // within 600 m; if none, the NEAREST ground place within 1500 m (not the highest, mountains far off overshoot).
            auto ground_ok = [](const Place& p) { return std::isfinite(p.y) && fabsf(p.y) >= 1.0f && p.y < 1500.0f && p.key.find("Abyss") == std::string::npos; };
            float nearD = 1e9f, nearY = 0; std::string nearKey;
            for (auto& p : g_places) {
                if (!ground_ok(p)) continue;
                const float d = sqrtf((p.x - m[0]) * (p.x - m[0]) + (p.z - m[2]) * (p.z - m[2]));
                if (d <= 600.0f && p.y > best) { best = p.y; bestKey = p.key; bestD = d; }
                if (d <= kR && d < nearD) { nearD = d; nearY = p.y; nearKey = p.key; }
            }
            if (best < -1e8f && nearD <= kR) { best = nearY; bestKey = nearKey; bestD = nearD; }
        }
        float pw[3];
        if (player_world(pw)) {
            const float d = sqrtf((pw[0] - m[0]) * (pw[0] - m[0]) + (pw[2] - m[2]) * (pw[2] - m[2]));
            if (d <= 600.0f && pw[1] < 1500.0f && pw[1] > best) { best = pw[1]; bestKey = "player position"; bestD = d; }
        }
        if (best < -1e8f) { j["note"] = "marker has no height and no known ground within 1500 m - classic method is used";
            return dry ? ok(j, "marker has no height - would use classic") : fail("USE_CLASSIC", "marker has no height and no known ground nearby"); }
        wy = best; hsrc = "ground estimate (highest within 600 m, else nearest within 1500 m): " + bestKey + " (" + std::to_string((int)bestD) + " m away)";
    }
    j["height_source"] = hsrc;
    j["height_reliable"] = reliable;
    if (!dry) { char tb_[96]; if (hg) sprintf_s(tb_, "%.2f (ymax %.2f, tile %d,%d)", gs.y, gs.ymax, gs.tx, gs.tz); else sprintf_s(tb_, "n/a (%.60s)", gwhy.c_str());
                log("[marker] pin y %.2f, terrain %s -> ground %.2f, height: %s%s", m[1], tb_, wy, hsrc.c_str(), inAbyss ? " [player in the Abyss: heightmap skipped]" : ""); }
    const bool nexus = (a.contains("nexus") && a["nexus"].is_boolean()) ? a["nexus"].get<bool>() : (g_tpNexus.load() && nexus_usable());
    if (nexus) {
        // nexus.cpp: the game's Nexus travel to the pin (WORLD coords, no origin needed). Pin height = terrain -> + the nexus' own
        // 0.5 m. Estimated height (pin y = 0) -> highest known ground nearby + 20 m and the 120 s fall protection (collision is
        // loaded after the loading screen, so a short drop lands).
        const bool pinH = reliable;   // pin height or terrain heightmap (ground.cpp) -> exact; estimate -> +20 m + protection
        const float ny = pinH ? wy : wy + 20.0f;
        j["method"] = "nexus"; j["nexus_world"] = { m[0], ny, m[2] };
        j["landing"] = pinH ? (hsrc == "marker" ? "Nexus travel: pin height + 0.5 m" : "Nexus travel: terrain height + 0.5 m") : "Nexus travel: estimated height + 20 m, fall protection";
        if (dry) return ok(j, "dry run - nothing moved");
        if (tx_active()) return fail("BUSY", "the game is saving - try again in a second");
        json r = nexus_go_world(m[0], ny, m[2], false, 0.f, hsrc == "marker" ? "map marker" : pinH ? "map marker (terrain height)" : "map marker (height estimated)");
        if (r.value("ok", false) && !pinH) Teleport::ActivateProtection(120000);
        log("[marker] go (Nexus travel) pin world (%.1f, %.1f, %.1f) -> (%.1f, %.1f, %.1f) height: %s -> %s", m[0], m[1], m[2], m[0], ny, m[2], hsrc.c_str(),
            r.value("ok", false) ? "sent" : r.value("message", std::string("refused")).c_str());
        return r;
    }
    j["method"] = "instant";
    // tp_land.cpp: the pin carries the terrain height (accurate, tolerance marker_tol 0.5 m -> fall-through guard); an estimated height
    // (highest ground nearby) gets a timed hold instead (tolerance 0). Direct mode (field tpLandDirect) = old +3 m.
    const bool pinHeight = reliable;   // pin height or terrain heightmap -> hold + fall-through guard
    const float liftNow = tpland_lift();
    j["lift"] = liftNow; j["landing"] = liftNow >= 3.0f ? "direct (+3 m, game settles)" : pinHeight ? "hold + fall-through guard" : "timed hold (height estimated)";
    const float lxd = m[0] - o[0], lyd = wy - o[1] + liftNow, lzd = m[2] - o[2];
    j["local"] = { lxd, lyd, lzd };
    if (dry) return ok(j, "dry run - nothing moved");
    if (tx_active()) return fail("BUSY", "the game is saving - try again in a second");
    const bool terrainH = pinHeight && hsrc != "marker";
    const float lift = tpland_prepare(wy, !pinHeight ? 0.0f : terrainH ? std::max(1.0f, tpland_tol(true)) : tpland_tol(true),
                                      !pinHeight ? "marker (height estimated)" : terrainH ? "marker (terrain)" : "marker");
    const float lx = lxd, ly = wy - o[1] + lift, lz = lzd;
    if (!Teleport::TeleportToCoordinates(lx, ly, lz)) { tpland_disarm(); return fail("FAILED", "teleport refused (no player yet, or a teleport is still pending)"); }
    log("[marker] go (places method) pin world (%.1f, %.1f, %.1f) -> local (%.1f, %.1f, %.1f) origin (%.0f, %.0f, %.0f) height: %s", m[0], m[1], m[2], lx, ly, lz, o[0], o[1], o[2], hsrc.c_str());
    toast("Teleporting to map marker");
    return ok(j);
}
static int geti(const json& a, const char* k, int d) {
    if (!a.contains(k)) return d; const json& v = a[k];
    return v.is_string() ? atoi(v.get<std::string>().c_str()) : v.is_number() ? v.get<int>() : d;
}
json places_call(const std::string& fn, const json& a) {
    if (fn == "places.search") return search(a.value("q", std::string()), (size_t)std::clamp(geti(a, "max", 50), 1, 2000), a.value("sort", std::string("name")) == "near");
    if (fn == "places.go") return go(geti(a, "id", -1), (a.contains("nexus") && a["nexus"].is_boolean()) ? (a["nexus"].get<bool>() ? 1 : 0) : -1);
    if (fn == "places.marker") return marker_go(a);
    if (fn == "places.frame") {
        float o[3]{}, l[3]{}; const bool ho = origin(o), hl = Teleport::GetLastPosition(&l[0], &l[1], &l[2]);
        json j = { {"origin_ok", ho}, {"position_ok", hl} };
        if (ho) j["origin"] = { o[0], o[1], o[2] };
        if (hl) j["local"] = { l[0], l[1], l[2] };
        if (ho && hl) j["world"] = { l[0] + o[0], l[1] + o[1], l[2] + o[2] };
        if (a.value("rebuild", false)) { std::lock_guard<std::mutex> lk(g_pm); g_places.clear(); }
        return ok(j);
    }
    return fail("NOT_FOUND", "no places call '" + fn + "'");
}

// ---------------------------------------------------------------- UI (Travel tab, under Teleport)
extern float g_ui_scale;
static float S(float v) { return v * g_ui_scale; }
void draw_places_section() {
    static char q[96] = ""; static bool nearFirst = true; static std::atomic<bool> going{false};
    ImGui::Dummy(ImVec2(0, S(6)));
    ui::label(tr("Places - camps, castles, settlements (game data, live)"));
    std::string berr; size_t total = 0;
    { std::lock_guard<std::mutex> lk(g_pm); total = g_places.size(); berr = g_build_err; }
    if (!total) {
        if (!g_building.load() && berr.empty()) { std::thread([] { std::string e; ensure(e); }).detach(); }   // no retry loop after a failure
        ImGui::TextDisabled("%s", berr.empty() ? tr("Reading the place list...") : tr_msg(berr).c_str());
        if (!berr.empty() && ui::ghost(tr("Try again"))) { std::lock_guard<std::mutex> lk(g_pm); g_build_err.clear(); }
        return;
    }
    float o[3]; const bool frame = origin(o);
    ImGui::SetNextItemWidth(S(320)); ImGui::InputTextWithHint("##placeq", tr("Search places (e.g. camp, castle, hernand)"), q, sizeof q);
    ImGui::SameLine(); ImGui::Checkbox(tr("Nearest first"), &nearFirst);
    if (!frame) ImGui::TextColored(ui::rgbv(ui::kAmber), "%s", tr("World origin not found yet - clicking is off (the list is still shown)."));
    float pw[3]; const bool havePos = player_world(pw);
    const auto ws = words(q);
    struct Row { const Place* p; float d; };
    std::vector<Row> rows;
    std::lock_guard<std::mutex> lk(g_pm);
    for (auto& p : g_places) {
        bool m = true; for (auto& w : ws) if (p.low.find(w) == std::string::npos) { m = false; break; }
        if (m) rows.push_back({ &p, havePos ? sqrtf((p.x - pw[0]) * (p.x - pw[0]) + (p.z - pw[2]) * (p.z - pw[2])) : -1.f });
    }
    if (nearFirst && havePos) std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.d < b.d; });
    ImGui::TextDisabled(tr("%zu of %zu places. Click one to teleport there."), rows.size(), total);
    ImGui::BeginChild("##places", ImVec2(0, S(300)), ImGuiChildFlags_Borders);
    ImGui::BeginDisabled(!frame || going.load());
    int shown = 0;
    for (auto& r : rows) {
        if (++shown > 400) { ImGui::TextDisabled("%s", tr("... type to narrow the list")); break; }
        char l[256];
        if (r.d >= 0) sprintf_s(l, "%s##%d", r.p->name.c_str(), r.p->id); else sprintf_s(l, "%s##%d", r.p->name.c_str(), r.p->id);
        if (ImGui::Selectable(l, false, 0, ImVec2(S(360), 0))) {
            const int id = r.p->id; going = true;
            std::thread([id] { json res = engine_call("places.go", { {"id", id} }); if (!res.value("ok", false)) toast("Teleport: " + res.value("message", std::string("failed"))); going = false; }).detach();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(tr("%s\nworld %.0f, %.0f, %.0f"), r.p->key.c_str(), r.p->x, r.p->y, r.p->z);
        ImGui::SameLine(S(380)); ImGui::TextDisabled("%s", r.p->region.c_str());
        if (r.d >= 0) { ImGui::SameLine(S(520)); if (r.d >= 1000) ImGui::TextDisabled("%.1f km", r.d / 1000.f); else ImGui::TextDisabled("%.0f m", r.d); }
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
}
}  // namespace wb
