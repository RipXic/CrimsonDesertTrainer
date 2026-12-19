// Crimson Bridge - per-actor speed (hand-written, client module, hot-reloadable). Research: HANDOFF 2026-11-02 "Speed rework".
//
// WHY the old split failed (read-only live, exe 3479): hkLocoStep's move comp -> +0x2C0 is the character PROXY (hknp
// move owner, position +0x90, desired vel +0xC0). Player::GetActor() is the component container and MountDescriptor.owner
// is the SERVER ACTOR (pa::ServerChildOnlyInGameActor, actor key +0x60, NO position at +0x90 - it reads ~0). So the
// owner check (proxy == GetActor), the ridden-owner check (proxy == descriptor.owner) and the 1 m position check
// (garbage position) could never match. g_playerMoveOwner is whatever proxy the input drives - the horse while riding,
// which is why the horse passed as 'the player'.
//
// The link that works: proxy +0x190 = the ACTOR KEY of the actor that owns that proxy (Kliff's proxy +0x190 =
// 0xA0100001 = his server actor +0x60). So every loco sub-step is classified by WHO it belongs to:
//   ctl key   = key of the controlled proxy (g_playerMoveOwner +0x190)
//   mount key = tracked mounts' server actor +0x60 (Rokade 0xB0200019)
//   party key = Player::GetOwner(0..2) +0x60 (Kliff / Damiane / Oongka)
//   riding    = ctl key is a mount key, OR a mount proxy was seen within ride_xz / ride_y of the controlled proxy
//   Super run  -> ONLY the controlled character's own sub-step, only on foot, only at/above runSprintMin.
//   Mount speed-> ONLY a mount's own sub-step (and the rider's step while riding if the horse has no step of its own).
// Each actor's loco step is its own movement, so scaling only that actor's step is 'that actor's own speed'.
// Nothing is written to game data; off = untouched. The old method stays behind superRunLegacy (panel toggle).
// AI doorway: ENGINE.CALL speed.status / speed.config. Diagnostic log lines "[speed] ..." every diag_ms while active.
#include "common.h"
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include "trinity/game/player.h"

namespace wb {
extern std::atomic<bool> g_mountSpeedOn, g_runSprintOnly;
extern std::atomic<float> g_mountSpeedMult, g_runSprintMin, g_lastRunSpeed;
std::atomic<bool> g_superRunLegacy{false};   // engine field superRunLegacy: old dt method (all movement the input drives)

namespace {
using trinity::game::Player;
constexpr uintptr_t kProxyOffs[3] = { 0x2C0, 0x2B8, 0x298 };   // comp -> proxy (TU 2.02 / 2.01 / 2.00), same order as hkLocoStep
constexpr uintptr_t kProxyKey = 0x190, kProxyPos = 0x90, kProxyDv = 0xC0, kActorKey = 0x60;

// ---- config (module-local; superRun / mults / sprint / mountSpeed are engine fields)
// 1.0.12: the 2 s "[speed]" window log is a dev diagnostic - off in the public build (a log write every 2 s while
// super run / mount speed is on)
std::atomic<bool> g_diag{false}, g_mountRiddenOnly{false};
std::atomic<int> g_diagMs{2000};
std::atomic<float> g_rideXZ{1.2f}, g_rideY{3.0f};

// ---- raw SEH reads (the hook runs on the game's movement path: no VirtualQuery, no C++ objects in these frames)
bool raw64(uintptr_t a, uint64_t& v) {
    if (a < 0x10000 || a > 0x7FFFFFFFFFF0ull) return false;
    __try { v = *reinterpret_cast<volatile uint64_t*>(a); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool raw32(uintptr_t a, uint32_t& v) {
    if (a < 0x10000 || a > 0x7FFFFFFFFFF0ull) return false;
    __try { v = *reinterpret_cast<volatile uint32_t*>(a); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool rawv3(uintptr_t a, float* o) {
    if (a < 0x10000 || a > 0x7FFFFFFFFFF0ull) return false;
    __try { o[0] = reinterpret_cast<volatile float*>(a)[0]; o[1] = reinterpret_cast<volatile float*>(a)[1]; o[2] = reinterpret_cast<volatile float*>(a)[2]; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return std::isfinite(o[0]) && std::isfinite(o[1]) && std::isfinite(o[2]);
}
bool rdf(float* p, float& v) { if (!p) return false; __try { v = *reinterpret_cast<volatile float*>(p); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
void wrf(float* p, float v) { if (!p) return; __try { *reinterpret_cast<volatile float*>(p) = v; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
using LocoFn = void(__fastcall*)(uintptr_t, float*);
void call_orig(void* fn, uintptr_t comp, float* pDt) {
    if (!fn) return;
    __try { reinterpret_cast<LocoFn>(fn)(comp, pDt); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// comp -> proxy moved with game updates (0x298 / 0x2B8 / 0x2C0 so far). It is also learned live: the slot of a loco comp
// that holds the controlled proxy (speed_loco), so a new layout heals by itself.
std::atomic<uintptr_t> g_learnedProxyOff{0};
uintptr_t proxy_of(uintptr_t comp) {
    if (const uintptr_t lo = g_learnedProxyOff.load(std::memory_order_relaxed)) {
        uint64_t p = 0; if (raw64(comp + lo, p) && p > 0x10000000ull && p < 0x7FFFFFFFFFF0ull) return (uintptr_t)p;
        return 0;
    }
    for (uintptr_t o : kProxyOffs) { uint64_t p = 0; if (raw64(comp + o, p) && p > 0x10000000ull && p < 0x7FFFFFFFFFF0ull) return (uintptr_t)p; }
    return 0;
}
uint32_t key_of_proxy(uintptr_t proxy) { uint32_t k = 0; return proxy && raw32(proxy + kProxyKey, k) ? k : 0; }
uint32_t key_of_actor(uintptr_t actor) { uint32_t k = 0; return actor && raw32(actor + kActorKey, k) ? k : 0; }

// ---- who is who (refreshed every 500 ms by whichever hook call gets there first)
std::atomic<uint32_t> g_pk[4], g_mk[16];
std::atomic<int> g_pkN{0}, g_mkN{0};
std::atomic<ULONGLONG> g_keysAt{0};
std::atomic<bool> g_keysBusy{false};
void refresh_keys(ULONGLONG now) {
    bool f = false;
    if (!g_keysBusy.compare_exchange_strong(f, true)) return;
    g_keysAt.store(now, std::memory_order_relaxed);
    uint32_t pk[4] = {}; int np = 0;
    auto addp = [&](uint32_t k) { if (!k) return; for (int i = 0; i < np; ++i) if (pk[i] == k) return; if (np < 4) pk[np++] = k; };
    for (int i = 0; i < 3; ++i) addp(key_of_actor(Player::GetOwner(i)));
    addp(key_of_actor(Player::GetControlledOwner()));
    uint32_t mk[16] = {}; int nm = 0;
    const int n = Player::GetTrackedMountCount();
    for (int i = 0; i < n && i < 16; ++i) {
        Player::MountDescriptor d{};
        if (!Player::GetMountDescriptor(i, &d) || d.owner < 0x10000) continue;
        const uint32_t k = key_of_actor(d.owner);
        bool dup = !k; for (int j = 0; j < nm && !dup; ++j) dup = mk[j] == k;
        for (int j = 0; j < np && !dup; ++j) dup = pk[j] == k;   // never let a party key count as a mount
        if (!dup) mk[nm++] = k;
    }
    for (int i = 0; i < 4; ++i) g_pk[i].store(i < np ? pk[i] : 0, std::memory_order_relaxed);
    for (int i = 0; i < 16; ++i) g_mk[i].store(i < nm ? mk[i] : 0, std::memory_order_relaxed);
    g_pkN.store(np, std::memory_order_relaxed); g_mkN.store(nm, std::memory_order_relaxed);
    g_keysBusy.store(false);
}
bool is_mount_key(uint32_t k) { if (!k) return false; const int n = g_mkN.load(std::memory_order_relaxed); for (int i = 0; i < n && i < 16; ++i) if (g_mk[i].load(std::memory_order_relaxed) == k) return true; return false; }
bool is_party_key(uint32_t k) { if (!k) return false; const int n = g_pkN.load(std::memory_order_relaxed); for (int i = 0; i < n && i < 4; ++i) if (g_pk[i].load(std::memory_order_relaxed) == k) return true; return false; }

// ---- riding state
enum Kind : uint8_t { K_OTHER = 0, K_CTL = 1, K_MOUNT = 2, K_PARTY = 3 };
enum Act : uint8_t { A_NONE = 0, A_RUN = 1, A_MOUNT = 2, A_RIDER = 3 };
std::atomic<float> g_mx{0}, g_my{0}, g_mz{0}, g_cx{0}, g_cy{0}, g_cz{0};
std::atomic<ULONGLONG> g_mountSeenAt{0}, g_mountScaledAt{0}, g_ctlSeenAt{0};
std::atomic<uint32_t> g_mountNearKey{0};
std::atomic<int> g_ridingWhy{0};   // 0 on foot, 1 controlled proxy is a mount, 2 mount proxy under the controlled proxy
std::atomic<uint32_t> g_ctlKey{0};
std::atomic<uintptr_t> g_ctlProxy{0};

// ---- counters + diagnostic window
std::atomic<unsigned long long> g_calls{0}, g_nRun{0}, g_nMount{0}, g_nRider{0}, g_nSprintSkip{0}, g_nRideBlock{0}, g_nBrakeSkip{0}, g_nFlightBlock{0};
struct Row { uintptr_t proxy; uint32_t key; uint8_t kind, act; uint32_t n, nScaled; float mult, hs; };
constexpr int kRows = 24;
Row g_win[kRows]; int g_winN = 0; uint32_t g_winOther = 0, g_winOtherProxies = 0;
Row g_last[kRows]; int g_lastN = 0; uint32_t g_lastOther = 0; ULONGLONG g_lastAt = 0;
std::atomic<ULONGLONG> g_winStart{0};
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
std::atomic<int> g_lastLoggedWhy{-1};

int app(char* b, size_t n, const char* f, ...) {   // append, returns chars written (never negative)
    if (n < 2) return 0; va_list ap; va_start(ap, f); int r = vsnprintf(b, n, f, ap); va_end(ap);
    return r < 0 ? 0 : (r >= (int)n ? (int)n - 1 : r);
}
const char* kind_s(uint8_t k) { return k == K_CTL ? "you" : k == K_MOUNT ? "mount" : k == K_PARTY ? "party" : "other"; }
const char* act_s(uint8_t a) { return a == A_RUN ? "super-run" : a == A_MOUNT ? "mount-speed" : a == A_RIDER ? "mount-speed(rider step)" : "none"; }
const char* why_s(int w) { return w == 1 ? "controlled proxy is a mount" : w == 2 ? "mount proxy under the controlled proxy" : "on foot"; }

void flush_window(ULONGLONG now, bool active) {
    // caller holds g_lock
    std::memcpy(g_last, g_win, sizeof(g_win)); g_lastN = g_winN; g_lastOther = g_winOther; g_lastAt = now;
    if (active && g_diag.load(std::memory_order_relaxed)) {
        char buf[1800]; int o = 0;
        o += app(buf + o, sizeof(buf) - o, "[speed] %ums: ctl key %08X riding=%d (%s) | ", (unsigned)(now - g_winStart.load()),
                         g_ctlKey.load(), g_ridingWhy.load() != 0, why_s(g_ridingWhy.load()));
        for (int i = 0; i < g_winN && o < (int)sizeof(buf) - 120; ++i) {
            const Row& r = g_win[i];
            if (r.kind == K_OTHER && r.nScaled == 0) continue;
            o += app(buf + o, sizeof(buf) - o, "%s key %08X proxy %llX n=%u scaled=%u %s x%.2f hs %.1f | ",
                             kind_s(r.kind), r.key, (unsigned long long)r.proxy, r.n, r.nScaled, act_s(r.act), r.mult, r.hs);
        }
        app(buf + o, sizeof(buf) - o, "other comps: %u steps, untouched", g_winOther);
        log("%s", buf);
    }
    g_winN = 0; g_winOther = 0;
    g_winStart.store(now, std::memory_order_relaxed);
}

void record(uintptr_t proxy, uint32_t key, uint8_t kind, uint8_t act, float mult, float hs, ULONGLONG now, bool active) {
    if (g_lock.test_and_set(std::memory_order_acquire)) return;   // never block the game: skip this sample
    if (kind == K_OTHER && act == A_NONE) ++g_winOther;
    else {
        int i = 0;
        for (; i < g_winN; ++i) if (g_win[i].proxy == proxy) break;
        if (i == g_winN && g_winN < kRows) { g_win[i] = Row{ proxy, key, kind, act, 0, 0, 1.0f, 0.0f }; ++g_winN; }
        if (i < g_winN) { Row& r = g_win[i]; r.key = key; r.kind = kind; ++r.n; if (act != A_NONE) { ++r.nScaled; r.act = act; r.mult = mult; } r.hs = hs; }
    }
    const int ms = std::max(250, g_diagMs.load(std::memory_order_relaxed));
    if (now - g_winStart.load(std::memory_order_relaxed) >= (ULONGLONG)ms) flush_window(now, active);
    g_lock.clear(std::memory_order_release);
}

void scaled_call(void* orig, uintptr_t comp, float* pDt, float mult) {
    float d0 = 0.0f, d1 = 0.0f;
    if (!(mult > 1.0f) || !rdf(pDt, d0) || !(d0 > 0.0001f && d0 < 0.5f)) { call_orig(orig, comp, pDt); return; }
    rdf(pDt + 1, d1);
    const bool two = d1 > 0.0001f && d1 < 0.5f;
    wrf(pDt, std::min(d0 * mult, 0.25f));
    if (two) wrf(pDt + 1, std::min(d1 * mult, 0.25f));
    call_orig(orig, comp, pDt);
    wrf(pDt, d0);
    if (two) wrf(pDt + 1, d1);
}
} // namespace

// Called from hkLocoStep (port_sources patch_speed_actor) for every loco sub-step while super run / mount speed / flight /
// teleport protection is on and superRunLegacy is off. Always calls the original exactly once.
void speed_loco(uintptr_t comp, float* pDt, void* orig, uintptr_t ctlProxy, bool superRun, float superMult, bool runBlocked, bool menu) {
    const ULONGLONG now = GetTickCount64();
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if (now - g_keysAt.load(std::memory_order_relaxed) > 500) refresh_keys(now);

    if (ctlProxy && comp && !g_learnedProxyOff.load(std::memory_order_relaxed) && (g_calls.load(std::memory_order_relaxed) & 15) == 0) {
        for (uintptr_t o = 0x100; o <= 0x600; o += 8) {
            uint64_t v = 0;
            if (raw64(comp + o, v) && v == ctlProxy) {
                g_learnedProxyOff.store(o, std::memory_order_relaxed);
                log("[speed] loco comp -> proxy offset learned: +0x%llX (built in: 0x2C0 / 0x2B8 / 0x298)", (unsigned long long)o);
                break;
            }
        }
    }
    const uintptr_t proxy = comp ? proxy_of(comp) : 0;
    const uint32_t key = key_of_proxy(proxy);
    uint32_t ctlKey = g_ctlKey.load(std::memory_order_relaxed);
    if (ctlProxy != g_ctlProxy.load(std::memory_order_relaxed) || !ctlKey) {
        ctlKey = key_of_proxy(ctlProxy);
        g_ctlProxy.store(ctlProxy, std::memory_order_relaxed); g_ctlKey.store(ctlKey, std::memory_order_relaxed);
    }

    uint8_t kind = K_OTHER;
    if (key && is_mount_key(key)) kind = K_MOUNT;
    else if (key && key == ctlKey) kind = K_CTL;
    else if (key && is_party_key(key)) kind = K_PARTY;

    float pos[3] = {}, dv[3] = {}; float hs = 0.0f;
    if (kind != K_OTHER) {
        if (rawv3(proxy + kProxyDv, dv)) hs = std::sqrt(dv[0] * dv[0] + dv[2] * dv[2]);
        if (rawv3(proxy + kProxyPos, pos)) {
            if (kind == K_MOUNT) { g_mx.store(pos[0]); g_my.store(pos[1]); g_mz.store(pos[2]); g_mountSeenAt.store(now); g_mountNearKey.store(key); }
            if (proxy == ctlProxy) { g_cx.store(pos[0]); g_cy.store(pos[1]); g_cz.store(pos[2]); g_ctlSeenAt.store(now); }
        }
    }

    // riding: the input drives a mount, or a mount's proxy sits under the controlled proxy
    int why = 0;
    if (ctlKey && is_mount_key(ctlKey)) why = 1;
    else if (now - g_mountSeenAt.load(std::memory_order_relaxed) < 400 && now - g_ctlSeenAt.load(std::memory_order_relaxed) < 400) {
        const float dx = g_mx.load() - g_cx.load(), dz = g_mz.load() - g_cz.load(), dy = g_my.load() - g_cy.load();
        const float rxz = g_rideXZ.load(std::memory_order_relaxed);
        if (dx * dx + dz * dz < rxz * rxz && std::fabs(dy) < g_rideY.load(std::memory_order_relaxed)) why = 2;
    }
    const int prevWhy = g_ridingWhy.exchange(why, std::memory_order_relaxed);
    const bool riding = why != 0;
    const bool mountOn = g_mountSpeedOn.load(std::memory_order_relaxed);
    const float mm = g_mountSpeedMult.load(std::memory_order_relaxed);
    const bool active = superRun || mountOn;
    if (prevWhy != why && active && g_diag.load(std::memory_order_relaxed) && g_lastLoggedWhy.exchange(why) != why)
        log("[speed] riding %s (%s), controlled key %08X", riding ? "ON" : "OFF", why_s(why), ctlKey);

    uint8_t act = A_NONE; float mult = 1.0f;
    if (!menu) {
        if (kind == K_MOUNT) {
            if (mountOn && mm > 1.0f && (!g_mountRiddenOnly.load(std::memory_order_relaxed) || riding)) { act = A_MOUNT; mult = mm; g_mountScaledAt.store(now, std::memory_order_relaxed); }
        } else if (kind == K_CTL) {
            if (riding) {
                if (superRun) g_nRideBlock.fetch_add(1, std::memory_order_relaxed);
                // the rider's own step moves the pair only if the horse has no step of its own (no mount step scaled lately)
                if (mountOn && mm > 1.0f && proxy == ctlProxy && now - g_mountScaledAt.load(std::memory_order_relaxed) > 300) { act = A_RIDER; mult = mm; }
            } else if (superRun && superMult > 1.0f && !runBlocked) {
                g_lastRunSpeed.store(hs, std::memory_order_relaxed);
                // 2026-12-17 (RipXic: "it doesn't stop right away, feels like sliding"): the boost also multiplied the game's own
                // stop - x2 run = twice the distance after the key is released. No boost while the game brakes: its stop state
                // (character control +0x9D bit 0x40, set from key release until he stands), or the speed it asks for is
                // falling (under 80 % of the peak of the last 250 ms; covers builds where that bit is somewhere else).
                // 2026-12-18 (MysticBacon, 1.0.29: "super run doesn't change the speed"): the peak is kept PER PROXY and per
                // thread. The game steps more than one copy of the controlled character (client and server); with one shared
                // peak, a copy that asks for less speed than the other (another mod scales one of them) looked like it was
                // braking on every step and never got the boost.
                struct Peak { uintptr_t proxy; float peak; ULONGLONG at; };
                thread_local Peak t_peak[4] = {};
                Peak* pk = nullptr;
                for (auto& e : t_peak) if (e.proxy == proxy) { pk = &e; break; }
                if (!pk) { pk = &t_peak[0]; for (auto& e : t_peak) if (e.at < pk->at) pk = &e; *pk = Peak{ proxy, hs, now }; }
                if (hs >= pk->peak || now - pk->at > 250) { pk->peak = hs; pk->at = now; }
                bool braking = hs < pk->peak * 0.8f;
                { uint64_t a = 0, c = 0, v = 0; if (proxy == ctlProxy && raw64(ctlProxy + 0x68, a) && a && raw64(a + 0x40, c) && c && raw64(c + 0x98, v) && ((v >> 40) & 0x40)) braking = true; }
                if (g_runSprintOnly.load(std::memory_order_relaxed) && hs < g_runSprintMin.load(std::memory_order_relaxed)) g_nSprintSkip.fetch_add(1, std::memory_order_relaxed);
                else if (braking) g_nBrakeSkip.fetch_add(1, std::memory_order_relaxed);
                else { act = A_RUN; mult = superMult; }
            } else if (kind == K_CTL) { g_lastRunSpeed.store(hs, std::memory_order_relaxed); if (superRun && superMult > 1.0f && runBlocked) g_nFlightBlock.fetch_add(1, std::memory_order_relaxed); }
        }
    }
    if (act == A_RUN) g_nRun.fetch_add(1, std::memory_order_relaxed);
    else if (act == A_MOUNT) g_nMount.fetch_add(1, std::memory_order_relaxed);
    else if (act == A_RIDER) g_nRider.fetch_add(1, std::memory_order_relaxed);

    record(proxy, key, kind, act, mult, hs, now, active);
    if (act != A_NONE) scaled_call(orig, comp, pDt, mult);
    else call_orig(orig, comp, pDt);
}

// One line for the support report: was the run speed boost applied, and if not, which rule held it back.
std::string speed_report_line() {
    char m[80] = "no mount seen";
    if (g_mountSeenAt.load()) sprintf_s(m, "mount %.1f m away", std::sqrt(std::pow(g_mx.load() - g_cx.load(), 2.0f) + std::pow(g_mz.load() - g_cz.load(), 2.0f)));
    char b[400];
    sprintf_s(b, "steps boosted %llu; held back: walking %llu, braking %llu, riding %llu (%s, %s), flight on %llu; movement steps seen %llu; last speed asked %.2f, cutoff %.2f",
              g_nRun.load(), g_nSprintSkip.load(), g_nBrakeSkip.load(), g_nRideBlock.load(), why_s(g_ridingWhy.load()), m, g_nFlightBlock.load(), g_calls.load(),
              g_lastRunSpeed.load(), g_runSprintMin.load());
    return b;
}

// ------------------------------------------------------------------ AI doorway
namespace {
std::string hex32(uint32_t v) { char b[16]; sprintf_s(b, "%08X", v); return b; }
std::string hexp(uintptr_t v) { char b[24]; sprintf_s(b, "0x%llX", (unsigned long long)v); return b; }
// READ-ONLY: the actor's own MoveSpeedRate stat (StatusInfo row 8, stat slot 10 = row +0x11; inferred 2026-11-02, see HANDOFF)
json stat_readout(uintptr_t actor, bool mount) {
    json j; uintptr_t hc = 0, st = 0, root = 0, fin = 0, base = 0, add = 0;
    if (!actor || !read_as(actor + 0x68, hc) || !hc || !read_as(hc + 0x20, st) || !st || !read_as(st + 0x18, root) || !root) return json(nullptr);
    j["key"] = hex32(key_of_actor(actor));
    if (read_as(root + 0x18, fin) && fin) { int64_t v = 0, cap = 0; if (read_as(fin + 10 * 0x20, v)) j["move_speed_rate_final"] = v / 1e9; if (read_as(fin + 10 * 0x20 + 0x10, cap)) j["move_speed_rate_cap"] = cap / 1e9; }
    if (read_as(root + 0x28, base) && base) {
        int64_t v = 0; if (read_as(base + 10 * 8, v)) j["move_speed_rate_base"] = v / 1e9;
        if (mount) { int64_t l[4] = {}; if (safe_read(base + 42 * 8, l, sizeof l)) j["levels_move_acc_rot_jump"] = { l[0] / 1000, l[1] / 1000, l[2] / 1000, l[3] / 1000 }; }
    }
    if (read_as(root + 0x38, add) && add) { int64_t v = 0; if (read_as(add + 10 * 8, v)) j["move_speed_rate_added"] = v / 1e9; }
    return j;
}
float fnum(const json& v, float d) { return v.is_number() ? v.get<float>() : v.is_boolean() ? (v.get<bool>() ? 1.0f : 0.0f) : d; }
bool fbool(const json& v, bool d) { return v.is_boolean() ? v.get<bool>() : v.is_number() ? v.get<double>() != 0 : d; }
} // namespace

json speed_call(const std::string& fn, const json& a) {
    if (fn == "speed.config") {
        auto setf = [&](const char* k, const char* field, float lo, float hi) { if (a.contains(k)) engine_state_set(field, std::clamp(fnum(a[k], 0), lo, hi)); };
        auto setb = [&](const char* k, const char* field) { if (a.contains(k)) engine_state_set(field, fbool(a[k], false) ? 1.0 : 0.0); };
        setb("super_run", "superRun"); setf("mult", "superRunMult", 1.0f, 10.0f);
        setb("sprint_only", "runSprintOnly"); setf("sprint_min", "runSprintMin", 0.0f, 30.0f);
        setb("mount", "mountSpeed"); setf("mount_mult", "mountSpeedMult", 1.0f, 4.0f);
        setb("legacy", "superRunLegacy");
        if (a.contains("diag")) g_diag.store(fbool(a["diag"], true));
        if (a.contains("diag_ms")) g_diagMs.store(std::clamp((int)fnum(a["diag_ms"], 2000), 250, 60000));
        if (a.contains("ride_xz")) g_rideXZ.store(std::clamp(fnum(a["ride_xz"], 1.2f), 0.2f, 5.0f));
        if (a.contains("ride_y")) g_rideY.store(std::clamp(fnum(a["ride_y"], 3.0f), 0.5f, 10.0f));
        if (a.contains("mount_ridden_only")) g_mountRiddenOnly.store(fbool(a["mount_ridden_only"], false));
        if (a.value("reset", false)) { g_calls = 0; g_nRun = 0; g_nMount = 0; g_nRider = 0; g_nSprintSkip = 0; g_nRideBlock = 0; g_nBrakeSkip = 0; g_nFlightBlock = 0; }
        log("[speed] config: %s", a.dump().c_str());
    }
    if (fn != "speed.status" && fn != "speed.config") return fail("UNKNOWN", fn);
    json j; double v = 0;
    json cfg;
    for (const char* f : { "superRun", "superRunMult", "runSprintOnly", "runSprintMin", "mountSpeed", "mountSpeedMult", "superRunLegacy", "lastRunSpeed" })
        if (engine_state_get(f, v)) cfg[f] = v;
    cfg["method"] = g_superRunLegacy.load() ? "legacy (old dt scale on whatever the input drives)" : "per-actor (proxy +0x190 actor key)";
    cfg["diag"] = g_diag.load(); cfg["diag_ms"] = g_diagMs.load(); cfg["ride_xz"] = g_rideXZ.load(); cfg["ride_y"] = g_rideY.load();
    cfg["mount_ridden_only"] = g_mountRiddenOnly.load();
    j["config"] = cfg;
    json pk = json::array(), mk = json::array();
    for (int i = 0; i < g_pkN.load() && i < 4; ++i) pk.push_back(hex32(g_pk[i].load()));
    for (int i = 0; i < g_mkN.load() && i < 16; ++i) mk.push_back(hex32(g_mk[i].load()));
    j["party_keys"] = pk; j["mount_keys"] = mk;
    j["keys_note"] = "party/mount keys refresh only while the loco hook runs (an option on); empty = the hook has not run yet";
    const uintptr_t ctlOwner = Player::GetControlledOwner();
    j["controlled"] = { {"proxy", hexp(g_ctlProxy.load())}, {"proxy_key", hex32(g_ctlKey.load())}, {"server_actor", hexp(ctlOwner)}, {"server_actor_key", hex32(key_of_actor(ctlOwner))} };
    const ULONGLONG now = GetTickCount64();
    j["riding"] = { {"on", g_ridingWhy.load() != 0}, {"why", why_s(g_ridingWhy.load())},
                    {"mount_seen_ms_ago", g_mountSeenAt.load() ? (long long)(now - g_mountSeenAt.load()) : -1},
                    {"mount_key_seen", hex32(g_mountNearKey.load())},
                    {"dist_xz", std::sqrt(std::pow(g_mx.load() - g_cx.load(), 2.0f) + std::pow(g_mz.load() - g_cz.load(), 2.0f))},
                    {"dy", g_my.load() - g_cy.load()} };
    j["counters"] = { {"hook_calls", g_calls.load()}, {"super_run_steps", g_nRun.load()}, {"mount_steps", g_nMount.load()}, {"rider_steps", g_nRider.load()},
                      {"walk_skipped", g_nSprintSkip.load()}, {"super_run_blocked_riding", g_nRideBlock.load()},
                      {"braking_skipped", g_nBrakeSkip.load()}, {"super_run_blocked_flight", g_nFlightBlock.load()} };
    json rows = json::array(); uint32_t other = 0; ULONGLONG at = 0;
    for (int spin = 0; spin < 2000 && g_lock.test_and_set(std::memory_order_acquire); ++spin) Sleep(0);
    for (int i = 0; i < g_lastN; ++i) {
        const Row& r = g_last[i];
        rows.push_back({ {"kind", kind_s(r.kind)}, {"key", hex32(r.key)}, {"proxy", hexp(r.proxy)}, {"steps", r.n}, {"scaled", r.nScaled},
                         {"action", act_s(r.act)}, {"mult", r.mult}, {"horiz_speed", r.hs} });
    }
    other = g_lastOther; at = g_lastAt;
    g_lock.clear(std::memory_order_release);
    j["last_window"] = { {"ms_ago", at ? (long long)(now - at) : -1}, {"actors", rows}, {"other_steps_untouched", other} };
    // read-only stat readout: the game's own per-actor MoveSpeedRate (candidate for a future stat-based method)
    json stats;
    stats["you"] = stat_readout(ctlOwner, false);
    Player::MountDescriptor d{};
    if (Player::GetTrackedMountCount() > 0 && Player::GetMountDescriptor(0, &d)) stats["active_mount"] = stat_readout(d.owner, true);
    stats["note"] = "READ-ONLY, inferred layout: root+0x18 final (0x20 entries), +0x28 base, +0x38 added; MoveSpeedRate = slot 10, 1e9 = 100%, cap 2.0";
    j["own_speed_stats"] = stats;
    return ok(j);
}

} // namespace wb
