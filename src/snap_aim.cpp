// Crimson Bridge - Bow snap aim (exe 1.0.0.3462). While the bow aim camera is active (PlayerCameraAimMode), the
// aim is eased onto the best target near the crosshair: we write ONLY the camera mode's yaw (+0x1E4) / pitch (+0x1E8),
// which the game re-reads every frame (the quaternion and the crosshair ray are rebuilt from them).
// Research: analysis\bow3462\snap\REPORT.md (math verified < 0.05 deg on 28 snapshots).
// Runs on the game thread (Trinity's per-frame pump calls snap_aim_tick next to keep_items_tick).
// Targets: actor registry (game+0x71B6C48), tag [owner+0x88]+1 (3 NPC/enemy, 6 animal, 7 objects e.g. archery boards),
// live root position Pos16 at [[owner+0x68]+0x1A0]+0xB4, height [[[owner+0x68]+0x40]+0x140]+0x298, HP chain for alive.
// AI doorway: ENGINE.CALL aim.config {on, cone, strength, range, head, npcs, animals, objects} / aim.status.
#include "common.h"
#include <cmath>
#include <vector>
#include <fstream>
#include <algorithm>
#include "trinity/game/actor_registry.h"

namespace wb {

// per build: 3462/3479 values; 3527 re-found offline (globals +0x72A0 with the same rip-reference counts, AimMode vtable by RTTI name)
static uintptr_t snap_rva(int i) { static const uintptr_t k79[3] = { 0x71B6C40, 0x71B6C48, 0x5A9C290 }, k27[3] = { 0x71BDEE0, 0x71BDEE8, 0x5AA1E50 };
    const int b = game_build(); if (heal_table_build(b)) return b == 3527 ? k27[i] : (b == 3462 || b == 3479) ? k79[i] : 0;
    static const char* kHeal[3] = { "snap.cam_global", "actor_registry", "vt.aim_mode" };   // other builds: self-healed (heal.cpp)
    return i == 2 ? heal_rva(kHeal[i]) : heal_global(kHeal[i]); }
#define kRva_CamGlobal snap_rva(0)
#define kRva_Registry snap_rva(1)
#define kRva_VT_AimMode snap_rva(2)
static constexpr uintptr_t M_Preset = 0x008, M_RayOrg = 0x020, M_Pivot = 0x174, M_Yaw = 0x1E4, M_Pitch = 0x1E8;
static constexpr double kPi = 3.14159265358979323846;

struct Pos16 { float x, y, z; int16_t sx, sz; };
struct V3 { double x, y, z; };
static V3 diff(const Pos16& a, const Pos16& b) { return { (a.x - b.x) + 1000.0 * (a.sx - b.sx), double(a.y) - b.y, (a.z - b.z) + 1000.0 * (a.sz - b.sz) }; }
static double wrap(double a) { while (a > kPi) a -= 2 * kPi; while (a < -kPi) a += 2 * kPi; return a; }

struct Cfg { bool on = false; double cone = 12, strength = 35, range = 80, head = 0.8; bool npcs = true, animals = true, objects = false; };
static Cfg g_aim;
static std::mutex g_cfg_mtx;
static std::atomic<bool> g_on{false};
static std::atomic<uint64_t> g_frames_aiming{0}, g_snaps{0};
static std::atomic<int> g_last_tag{-1};
static std::atomic<float> g_last_dist{0};

static std::string cfg_path() { return wb::g_cfg.root + "\\snap_aim.json"; }
static json cfg_json(const Cfg& c) { return { {"on", c.on}, {"cone", c.cone}, {"strength", c.strength}, {"range", c.range}, {"head", c.head},
                                              {"npcs", c.npcs}, {"animals", c.animals}, {"objects", c.objects} }; }
static void save_cfg() { std::ofstream(cfg_path()) << cfg_json(g_aim).dump(1); }
static void apply_json(Cfg& c, const json& j) {
    auto num = [&](const char* k, double& v, double lo, double hi) { if (j.contains(k) && (j[k].is_number() || j[k].is_string())) { double x = j[k].is_string() ? atof(j[k].get<std::string>().c_str()) : j[k].get<double>(); v = std::clamp(x, lo, hi); } };
    auto flag = [&](const char* k, bool& v) { if (j.contains(k)) v = j[k].is_boolean() ? j[k].get<bool>() : (j[k].is_number() ? j[k].get<double>() != 0 : v); };
    flag("on", c.on); num("cone", c.cone, 1, 45); num("strength", c.strength, 1, 100); num("range", c.range, 5, 200); num("head", c.head, 0, 1);
    flag("npcs", c.npcs); flag("animals", c.animals); flag("objects", c.objects);
}
static void load_cfg() { std::ifstream f(cfg_path()); if (!f) return; try { json j; f >> j; apply_json(g_aim, j); } catch (...) {} }

// ---- candidate cache (rescanned every 150 ms; positions re-read every frame) ----
struct Cand { uintptr_t owner; uint32_t key; int tag; float height; };
static std::vector<Cand> g_cands;
static ULONGLONG g_last_scan = 0;

static void rescan(uintptr_t game, const Cfg& c, const Pos16& pivot) {
    g_cands.clear();
    if (!kRva_Registry) return;   // not verified on this game version (self-heal)
    const auto reg = trinity::game::ReadActorRegistry(game + kRva_Registry);
    if (!reg.bucketCount) return;
    for (uint32_t b = 0; b < reg.bucketCount && g_cands.size() < 64; ++b)
        for (uint32_t row = 0; row < 31; ++row) {
            const auto a = trinity::game::ReadRegistryActor(reg, b, row); if (!a.owner) continue;
            uintptr_t td = 0, comps = 0, ts = 0; uint8_t tag = 0; Pos16 p{};
            if (!read_as(a.owner + 0x88, td) || !td || !read_as(td + 1, tag)) continue;
            if (!((tag == 3 && c.npcs) || (tag == 6 && c.animals) || (tag == 7 && c.objects))) continue;
            if (!read_as(a.owner + 0x68, comps) || !comps || !read_as(comps + 0x1A0, ts) || !ts || !safe_read(ts + 0xB4, &p, 16)) continue;
            const V3 d = diff(p, pivot); if (d.x * d.x + d.y * d.y + d.z * d.z > c.range * c.range) continue;
            if (tag != 7) {   // alive check (objects have no meaningful HP for this)
                uintptr_t st = 0, root = 0, arr = 0; int64_t hp = 1;
                if (read_as(comps + 0x20, st) && st && read_as(st + 0x18, root) && root && read_as(root + 0x58, arr) && arr && read_as(arr + 0x08, hp) && hp <= 0) continue;
            }
            float ht = tag == 7 ? 0.0f : 1.7f;
            uintptr_t cc = 0, cc140 = 0; float t = 0;
            if (tag != 7 && read_as(comps + 0x40, cc) && cc && read_as(cc + 0x140, cc140) && cc140 && read_as(cc140 + 0x298, t) && t > 0.3f && t < 20.f) ht = t;
            g_cands.push_back({ a.owner, a.key, tag, ht });
        }
}

// The active camera mode (PlayerCameraTPSMode, ...AimMode, ...): camera manager -> scene part -> component -> script -> mode.
// Two of the offsets on that path move with game updates (3462..3999: +0x210 / +0x340, 2.07.03: +0x200 / +0x370), so the
// path is checked by what it leads to: a mode whose rotation (quaternion +0x40) is exactly the one its yaw (+0x1E4) and
// pitch (+0x1E8) give. When no known pair passes, the neighbourhood is searched (at most once a second) and remembered.
static bool cam_mode_valid(uintptr_t game, uintptr_t mode, float* yawOut, float* pitchOut) {
    uintptr_t vt = 0; float yp[2]{}, qt[4]{};
    if (!mode || !read_as(mode, vt) || vt < game || vt > game + 0x20000000ull) return false;
    if (!safe_read(mode + M_Yaw, yp, 8) || !safe_read(mode + 0x40, qt, 16)) return false;
    if (!std::isfinite(yp[0]) || !std::isfinite(yp[1]) || std::fabs(yp[0]) > 3.2f || std::fabs(yp[1]) > 1.6f) return false;
    const double l = (double)qt[0] * qt[0] + (double)qt[1] * qt[1] + (double)qt[2] * qt[2] + (double)qt[3] * qt[3];
    if (!(l > 0.98 && l < 1.02)) return false;
    const double fx = 2.0 * (qt[0] * qt[2] + qt[3] * qt[1]), fy = 2.0 * (qt[1] * qt[2] - qt[3] * qt[0]), fz = 1.0 - 2.0 * (qt[0] * qt[0] + qt[1] * qt[1]);
    const double ex = sin(yp[0]) * cos(yp[1]), ey = -sin(yp[1]), ez = cos(yp[0]) * cos(yp[1]);
    if (std::fabs(fx - ex) > 0.02 || std::fabs(fy - ey) > 0.02 || std::fabs(fz - ez) > 0.02) return false;
    if (yawOut) *yawOut = yp[0]; if (pitchOut) *pitchOut = yp[1];
    return true;
}
static uintptr_t cam_walk(uintptr_t root, uintptr_t o1, uintptr_t o2) {
    uintptr_t compH = 0, comp = 0, script = 0, modeH = 0, mode = 0;
    if (!read_as(root + o1, compH) || compH < 0x10000 || !read_as(compH, comp) || comp < 0x10000 || !read_as(comp + o2, script) || script < 0x10000 ||
        !read_as(script + 0x1A0, modeH) || modeH < 0x10000 || !read_as(modeH, mode) || mode < 0x10000) return 0;
    return mode;
}
bool cam_view(float* yaw, float* pitch, uintptr_t* modeOut) {
    const uintptr_t game = game_base(); if (!game || !kRva_CamGlobal) return false;
    uintptr_t q = 0, cm = 0, sceneP = 0;
    if (!read_as(game + kRva_CamGlobal, q) || !q || !read_as(q, cm) || !cm || !read_as(cm + 0x40, sceneP) || sceneP < 0x10000) return false;
    const uintptr_t root = sceneP - 0x28;
    static std::atomic<uint32_t> s_pair{0};   // learned (o1 << 16) | o2
    static const uint32_t kKnown[] = { (0x200u << 16) | 0x370u, (0x210u << 16) | 0x340u };
    auto try_pair = [&](uint32_t pr) -> bool {
        const uintptr_t mode = cam_walk(root, pr >> 16, pr & 0xFFFF);
        if (!mode || !cam_mode_valid(game, mode, yaw, pitch)) return false;
        if (modeOut) *modeOut = mode;
        return true;
    };
    if (const uint32_t pr = s_pair.load(std::memory_order_relaxed)) { if (try_pair(pr)) return true; }
    for (uint32_t pr : kKnown) if (try_pair(pr)) { s_pair.store(pr, std::memory_order_relaxed); return true; }
    static std::atomic<ULONGLONG> s_lastSearch{0};
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastSearch.load(std::memory_order_relaxed) < 1000) return false;
    s_lastSearch.store(now, std::memory_order_relaxed);
    for (uint32_t o1 = 0x1C0; o1 <= 0x260; o1 += 8)
        for (uint32_t o2 = 0x300; o2 <= 0x3C0; o2 += 8) {
            const uint32_t pr = (o1 << 16) | o2;
            if (try_pair(pr)) { s_pair.store(pr, std::memory_order_relaxed); log("[cam] camera mode path learned: +0x%X / +0x%X", o1, o2); return true; }
        }
    return false;
}

void snap_aim_tick() {
    if (!g_on.load(std::memory_order_relaxed)) return;
    const uintptr_t game = game_base(); if (!game) return;
    uintptr_t mode = 0, vt = 0;
    if (!cam_view(nullptr, nullptr, &mode) || !read_as(mode, vt) || vt != game + kRva_VT_AimMode) return;
    if (overlay_visible()) return;
    ++g_frames_aiming;

    Cfg c; { std::lock_guard<std::mutex> lk(g_cfg_mtx); c = g_aim; }
    float yaw = 0, pitch = 0; Pos16 pivot{}, O{};
    if (!read_as(mode + M_Yaw, yaw) || !read_as(mode + M_Pitch, pitch) || !safe_read(mode + M_Pivot, &pivot, 16) || !safe_read(mode + M_RayOrg, &O, 16)) return;
    if (!std::isfinite(yaw) || !std::isfinite(pitch)) return;

    const double cy = cos(yaw), sy = sin(yaw), cp = cos(pitch), sp = sin(pitch);
    const V3 F{ sy * cp, -sp, cy * cp }, R{ cy, 0.0, -sy }, U{ sy * sp, cp, cy * sp };
    const V3 dO = diff(O, pivot);
    const double r = dO.x * R.x + dO.y * R.y + dO.z * R.z, h = dO.x * U.x + dO.y * U.y + dO.z * U.z;

    const ULONGLONG now = GetTickCount64();
    if (now - g_last_scan > 150) { rescan(game, c, pivot); g_last_scan = now; }

    bool have = false; V3 best{}; double bestAng = c.cone * kPi / 180.0; int bestTag = -1; double bestDist = 0;
    for (auto& k : g_cands) {
        uintptr_t comps = 0, ts = 0; Pos16 p{};
        if (!read_as(k.owner + 0x68, comps) || !comps || !read_as(comps + 0x1A0, ts) || !ts || !safe_read(ts + 0xB4, &p, 16)) continue;
        uint32_t key = 0; if (!read_as(k.owner + 0x60, key) || key != k.key) continue;   // owner freed / reused
        V3 D = diff(p, pivot); D.y += c.head * k.height;
        const double dist = sqrt(D.x * D.x + D.y * D.y + D.z * D.z); if (dist < 1.5 || dist > c.range) continue;
        const V3 dd{ D.x - dO.x, D.y - dO.y, D.z - dO.z };
        const double n = sqrt(dd.x * dd.x + dd.y * dd.y + dd.z * dd.z); if (n < 1e-3) continue;
        const double cosA = (dd.x * F.x + dd.y * F.y + dd.z * F.z) / n; if (cosA <= 0) continue;
        const double ang = acos(std::min(1.0, cosA));
        if (ang < bestAng) { bestAng = ang; best = D; have = true; bestTag = k.tag; bestDist = dist; }
    }
    if (!have) return;

    // exact inverse of the game's crosshair ray (O = pivot + r*R + h*U, direction F)
    const double L = std::hypot(best.x, best.z); if (L < 0.5 || L <= fabs(r)) return;
    double wy = atan2(best.x, best.z) - asin(r / L);
    const double Lf = sqrt(L * L - r * r), rho = std::hypot(Lf, best.y); if (rho <= fabs(h)) return;
    double wp = asin(h / rho) - atan2(best.y, Lf);
    float pmax = 89.f, pmin = -80.f; uintptr_t preset = 0;
    if (read_as(mode + M_Preset, preset) && preset) { read_as(preset + 0x3C, pmax); read_as(preset + 0x40, pmin); }
    if (!std::isfinite(pmax) || !std::isfinite(pmin) || pmin >= pmax) { pmax = 89.f; pmin = -80.f; }
    wp = std::clamp(wp, std::max(-1.56905, pmin * kPi / 180.0), std::min(1.56905, pmax * kPi / 180.0));

    const double ease = c.strength / 100.0, step = (2.0 + c.strength * 0.1) * kPi / 180.0;   // strength 100: snaps in ~1-2 frames
    const double ny = wrap(yaw + std::clamp(wrap(wy - yaw) * ease, -step, step));
    const double np = pitch + std::clamp((wp - pitch) * ease, -step, step);
    const float fy = (float)ny, fp = (float)np;
    safe_write(mode + M_Yaw, &fy, 4); safe_write(mode + M_Pitch, &fp, 4);
    ++g_snaps; g_last_tag = bestTag; g_last_dist = (float)bestDist;
}

json aim_call(const std::string& fn, const json& a) {
    if (fn == "aim.config") {
        { std::lock_guard<std::mutex> lk(g_cfg_mtx); apply_json(g_aim, a); g_on = g_aim.on; save_cfg(); }
        return ok(cfg_json(g_aim));
    }
    if (fn == "aim.status") return ok({ {"config", cfg_json(g_aim)}, {"frames_aiming", g_frames_aiming.load()}, {"snaps", g_snaps.load()},
                                        {"last_tag", g_last_tag.load()}, {"last_dist", g_last_dist.load()}, {"candidates", (int)g_cands.size()} });
    return fail("NOT_FOUND", "no aim call '" + fn + "'");
}
void snap_aim_objects(bool on) { std::lock_guard<std::mutex> lk(g_cfg_mtx); g_aim.objects = on; save_cfg(); g_last_scan = 0; }
void snap_aim_set(bool on) { std::lock_guard<std::mutex> lk(g_cfg_mtx); g_aim.on = on; g_on = on; save_cfg(); }
void snap_aim_init() { std::lock_guard<std::mutex> lk(g_cfg_mtx); load_cfg(); g_on = false; g_aim.on = false; }   // panel turns it on

}  // namespace wb
