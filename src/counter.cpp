// Crimson Bridge - Auto counter v2 (exe 1.0.0.3479). Research: analysis\counter\REPORT.md.
//
// The game's just-guard pipeline (RVA): recorder 0xB37CE0 (per defender, per tick) calls the just-window
// evaluator 0x957F20 for every attacker whose target id == the defender id; consumer 0xB3DDC0 turns the recorded
// attacker id into the perfect-guard event 0x2D. Our hook on the evaluator (player.cpp, port_sources.py
// patch_auto_counter) calls counter_eval() for every non-player evaluation:
//   1. only attacks whose attacker targets OUR active character count ([[att+0x68]+0x90]+0x178 == [player+0x60],
//      live-verified 2026-11-01: attackers target 0xA0100001 = Kliff's client actor id);
//   2. one queue entry per attack (per-attacker cooldown), a worker presses block / counter per entry, spaced by
//      the chain gap, so several attackers are countered one after the other;
//   3. "face attacker": for ~180 ms before the block tap the player's root yaw quaternion is turned toward the
//      attacker. The quaternion offset / sign convention is CALIBRATED live from enemies facing the player while
//      they attack (no turning until calibration agrees); it can be set by hand with counter.config;
//   4. "Counter unblockables (risky)": byte patches in the consumer that drop its unparryable-attack gate
//      (B3DF16 75 1B -> 90 90, B3DF31 72 03 -> EB 03, originals checked, restored on off / all-off / retire), plus
//      evade-window-only attacks (no guard window = heavy / unblockable) are queued too.
//   While an attacker's press is in progress its guard evaluation is forced to 1 (so a slightly late tap still
//   counts as a perfect guard) - only for attacks aimed at the player.
// Everything here is restorable: toggles off = old behaviour minus the "fires for anyone's attack" bug.
#include "common.h"
#include <atomic>
#include <thread>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <chrono>
#include <cmath>
#include "trinity/game/player.h"

namespace wb {
extern std::atomic<bool> g_autoBlock, g_autoCounter;
extern std::atomic<int> g_counterVk;
extern std::atomic<uintptr_t> g_justClient[3];

std::atomic<bool> g_ctrMeOnly{true}, g_ctrFace{true}, g_ctrUnblock{false};
std::atomic<int> g_ctrGapMs{280}, g_ctrCooldownMs{450};

// consumer: unparryable / big-attacker gate. 3479: B3DF16/B3DF31; 3527: B3EF96/B3EFB1 (consumer 0xB3EE40, same code, port3527.json "C")
// other builds: self-healed anchors (src/heal.cpp, heal_db.json "counter.gate_a/b"); 0 = not verified -> patch refused
#define kRvaGateA build_rva("counter.gate_a", { {3479, 0xB3DF16}, {3527, 0xB3EF96} })
#define kRvaGateB build_rva("counter.gate_b", { {3479, 0xB3DF31}, {3527, 0xB3EFB1} })
static const uint8_t kOrigA[2] = { 0x75, 0x1B }, kPatchA[2] = { 0x90, 0x90 };
static const uint8_t kOrigB[2] = { 0x72, 0x03 }, kPatchB[2] = { 0xEB, 0x03 };
static std::atomic<bool> g_patched{false};
static std::mutex g_patchMtx;

static std::atomic<unsigned> st_evals{0}, st_notMe{0}, st_queued{0}, st_fired{0}, st_dropped{0}, st_forced{0},
                             st_faceWrites{0}, st_unblockQueued{0}, st_calSamples{0};
static std::atomic<unsigned> st_lastAid{0};

// ------------------------------------------------------------------ fast SEH reads (game thread, hot path)
static bool rd(uintptr_t a, void* o, size_t n) {
    if (a < 0x10000) return false;
    __try { memcpy(o, reinterpret_cast<const void*>(a), n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool wr(uintptr_t a, const void* in, size_t n) {
    if (a < 0x10000) return false;
    __try { memcpy(reinterpret_cast<void*>(a), in, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static uintptr_t p64(uintptr_t a) { uintptr_t v = 0; return rd(a, &v, 8) && v >= 0x10000 ? v : 0; }
static uintptr_t actor_of_mgr(uintptr_t mgr) { return mgr ? p64(p64(mgr + 0x28) + 8) : 0; }
static bool actor_id(uintptr_t actor, uint32_t& id) { return actor && rd(actor + 0x60, &id, 4); }
static bool actor_target(uintptr_t actor, uint32_t& t) { const uintptr_t c = p64(p64(actor + 0x68) + 0x90); return c && rd(c + 0x178, &t, 4); }
static uintptr_t actor_ts(uintptr_t actor) { return p64(p64(actor + 0x68) + 0x1A0); }
struct P3 { double x, y, z; };
static bool actor_pos(uintptr_t actor, P3& p) {   // Pos16 at ts+0xB4: x,y,z f32 + sector x/z i16 (1000 m), same as snap_aim
    const uintptr_t ts = actor_ts(actor); if (!ts) return false;
    uint8_t b[16]; if (!rd(ts + 0xB4, b, 16)) return false;
    float f[3]; int16_t s[2]; memcpy(f, b, 12); memcpy(s, b + 12, 4);
    if (!std::isfinite(f[0]) || !std::isfinite(f[1]) || !std::isfinite(f[2])) return false;
    p = { f[0] + 1000.0 * s[0], f[1], f[2] + 1000.0 * s[1] }; return true;
}
static bool read_quat(uintptr_t actor, uintptr_t off, float q[4]) {
    const uintptr_t ts = actor_ts(actor); if (!ts || !rd(ts + off, q, 16)) return false;
    const float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    return std::isfinite(n) && fabsf(n - 1.0f) < 0.02f && fabsf(q[0]) < 0.05f && fabsf(q[2]) < 0.05f;   // yaw-only, unit
}
static double wrapr(double a) { while (a > 3.14159265358979) a -= 6.28318530717959; while (a < -3.14159265358979) a += 6.28318530717959; return a; }

// active character's client actor + id (cached 200 ms)
static std::atomic<uintptr_t> g_pActor{0}; static std::atomic<uint32_t> g_pId{0}; static std::atomic<ULONGLONG> g_pAt{0};
static uintptr_t player_actor(uint32_t& id, ULONGLONG now) {
    if (now - g_pAt.load(std::memory_order_relaxed) > 200) {
        int act = 0; __try { act = trinity::game::Player::GetActiveCharacterIdx(); } __except (EXCEPTION_EXECUTE_HANDLER) { act = 0; }
        if (act < 0 || act > 2) act = 0;
        uintptr_t mgr = g_justClient[act].load(std::memory_order_relaxed);
        if (!mgr) mgr = g_justClient[0].load(std::memory_order_relaxed);
        const uintptr_t a = actor_of_mgr(mgr);
        uint32_t pid = 0;
        // round trip: [[a+0x68]+0x40]+0xC0 must be the manager again
        if (a && p64(p64(p64(a + 0x68) + 0x40) + 0xC0) == mgr && actor_id(a, pid)) { g_pActor = a; g_pId = pid; }
        else { g_pActor = 0; g_pId = 0; }
        g_pAt = now;
    }
    id = g_pId.load(std::memory_order_relaxed); return g_pActor.load(std::memory_order_relaxed);
}

// ------------------------------------------------------------------ facing calibration
// convention: toward(attacker->player) = sign * yaw(quat) + off, yaw(quat) = 2*atan2(qy, qw), toward = atan2(dx, dz)
struct Cal { double c = 0, s = 0, w = 0; unsigned n = 0; };
static Cal g_cal[2][2];                               // [quat 0xA4 / 0xDC][sign +1 / -1]
static const uintptr_t kQuatOff[2] = { 0xA4, 0xDC };
static std::atomic<int> g_faceQ{-1}, g_faceSign{1}; static std::atomic<float> g_faceOff{0.f};
static std::atomic<bool> g_faceManual{false};
static void cal_sample(double toward, const float qa[4], const float qb[4], bool ha, bool hb) {
    for (int qi = 0; qi < 2; ++qi) {
        if (!(qi ? hb : ha)) continue;
        const float* q = qi ? qb : qa; const double yq = 2.0 * atan2(q[1], q[3]);
        for (int si = 0; si < 2; ++si) {
            const double off = wrapr(toward - (si ? -yq : yq));
            Cal& c = g_cal[qi][si]; c.c = c.c * 0.9 + cos(off); c.s = c.s * 0.9 + sin(off); c.w = c.w * 0.9 + 1.0; ++c.n;
        }
    }
    st_calSamples.fetch_add(1, std::memory_order_relaxed);
    if (g_faceManual.load()) return;
    int bq = -1, bs = 0; double bR = 0;
    for (int qi = 0; qi < 2; ++qi) for (int si = 0; si < 2; ++si) {
        const Cal& c = g_cal[qi][si]; if (c.n < 5 || c.w <= 0) continue;
        const double R = hypot(c.c, c.s) / c.w; if (R > bR) { bR = R; bq = qi; bs = si; }
    }
    if (bq >= 0 && bR >= 0.9) {
        double off = atan2(g_cal[bq][bs].s, g_cal[bq][bs].c);
        const double q90 = 1.5707963267949 * floor(off / 1.5707963267949 + 0.5);
        if (fabs(wrapr(off - q90)) < 0.26) off = q90;      // snap to a quarter turn when within 15 deg
        g_faceQ = bq; g_faceSign = bs ? -1 : 1; g_faceOff = (float)off;
    } else g_faceQ = -1;
}

// ------------------------------------------------------------------ per-attacker slots + queue
namespace {   // 2026-11-04: internal linkage - bp.cpp has a different wb::Slot (ODR clash)
struct Slot { std::atomic<uint32_t> aid{0}; std::atomic<ULONGLONG> lastWin{0}, lastQueued{0}, lastGuardWin{0}, evadeAt{0}, forceUntil{0}, used{0}; };
}  // namespace
static Slot g_slots[24];
static std::atomic_flag g_spin = ATOMIC_FLAG_INIT;
static Slot* slot_for(uint32_t aid, ULONGLONG now) {
    Slot* old = &g_slots[0];
    for (auto& s : g_slots) { if (s.aid.load() == aid) { s.used = now; return &s; } if (s.used.load() < old->used.load()) old = &s; }
    old->aid = aid; old->lastWin = 0; old->lastQueued = 0; old->lastGuardWin = 0; old->evadeAt = 0; old->forceUntil = 0; old->used = now;
    return old;
}
struct Job { uint32_t aid; uintptr_t mgr; ULONGLONG at; bool unblock; };
static std::mutex g_qMtx; static std::condition_variable g_qCv; static std::deque<Job> g_q;
static std::atomic<bool> g_workerUp{false}, g_stop{false};
static std::atomic<uint32_t> g_faceAid{0}; static std::atomic<ULONGLONG> g_faceUntil{0};

static void tap2(int vk, int holdMs) {
    INPUT in[2] = {};
    if (vk == VK_LBUTTON || vk == VK_RBUTTON) {
        in[0].type = in[1].type = INPUT_MOUSE;
        in[0].mi.dwFlags = vk == VK_LBUTTON ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_RIGHTDOWN;
        in[1].mi.dwFlags = vk == VK_LBUTTON ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_RIGHTUP;
    } else { in[0].type = in[1].type = INPUT_KEYBOARD; in[0].ki.wVk = in[1].ki.wVk = (WORD)vk; in[1].ki.dwFlags = KEYEVENTF_KEYUP; }
    SendInput(1, &in[0], sizeof(INPUT)); Sleep(holdMs); SendInput(1, &in[1], sizeof(INPUT));
}
static bool game_foreground() { DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid); return pid == GetCurrentProcessId(); }

static void worker() {
    for (;;) {
        Job j{};
        {
            std::unique_lock<std::mutex> lk(g_qMtx);
            g_qCv.wait_for(lk, std::chrono::milliseconds(500), [] { return !g_q.empty() || g_stop.load(); });
            if (g_stop.load()) { g_q.clear(); g_workerUp = false; return; }
            if (g_q.empty()) continue;
            j = g_q.front(); g_q.pop_front();
        }
        const ULONGLONG now = GetTickCount64();
        const bool blk = g_autoBlock.load(), ctr = g_autoCounter.load();
        if ((!blk && !ctr) || now - j.at > 900 || overlay_visible() || !game_foreground()) { st_dropped.fetch_add(1); continue; }
        for (auto& s : g_slots) if (s.aid.load() == j.aid) s.forceUntil = now + 520;   // keep this attacker's guard check true while we press
        if (g_ctrFace.load() && game_build() < 3840) { g_faceAid = j.aid; g_faceUntil = now + 200; Sleep(30); }   // turn toward it for a couple of frames first
        st_lastAid = j.aid; st_fired.fetch_add(1);
        if (blk) tap2(VK_RBUTTON, 220);
        if (ctr) { if (blk) Sleep(120); tap2(g_counterVk.load(), 60); }
        g_faceUntil = 0;
        int gap = g_ctrGapMs.load(); if (gap < 100) gap = 100; if (gap > 1500) gap = 1500;
        Sleep(gap);
    }
}
static void enqueue(uint32_t aid, uintptr_t mgr, ULONGLONG now, bool unblock) {
    if (!g_qMtx.try_lock()) return;
    bool dup = false; for (auto& j : g_q) dup |= j.aid == aid;
    if (!dup && g_q.size() < 6) { g_q.push_back({ aid, mgr, now, unblock }); st_queued.fetch_add(1); if (unblock) st_unblockQueued.fetch_add(1); }
    g_qMtx.unlock();
    g_qCv.notify_one();
    if (!g_workerUp.exchange(true)) { g_stop = false; std::thread(worker).detach(); }
}

// ------------------------------------------------------------------ the hook's entry (game thread, never blocks)
// returns true = force this (non-player) evaluation's result to 1
bool counter_eval(uintptr_t mgr, uint8_t isGuard, uint8_t result) {
    const bool blk = g_autoBlock.load(std::memory_order_relaxed), ctr = g_autoCounter.load(std::memory_order_relaxed);
    if (!blk && !ctr) return false;
    if (g_spin.test_and_set(std::memory_order_acquire)) return false;   // another thread is in here: skip this one
    bool force = false;
    st_evals.fetch_add(1, std::memory_order_relaxed);
    const ULONGLONG now = GetTickCount64();
    uint32_t pid = 0, aid = 0, tgt = 0;
    const uintptr_t pa = player_actor(pid, now);
    const uintptr_t att = actor_of_mgr(mgr);
    if (att && actor_id(att, aid) && actor_target(att, tgt)) {
        const bool me = pid && tgt == pid;
        if (!me && (g_ctrMeOnly.load(std::memory_order_relaxed) || !pid)) st_notMe.fetch_add(1, std::memory_order_relaxed);
        else {
            Slot* s = slot_for(aid, now);
            const int cd = g_ctrCooldownMs.load(std::memory_order_relaxed);
            const bool unb = g_ctrUnblock.load(std::memory_order_relaxed);
            if (result) {
                if (isGuard) s->lastGuardWin = now;
                const bool trig = isGuard || (unb && now - s->lastGuardWin.load() > 1500);   // evade-only window = heavy / unblockable
                if (trig) {
                    if (isGuard) {
                        if (now - s->lastWin.load() > 250 && now - s->lastQueued.load() >= (ULONGLONG)cd) { enqueue(aid, mgr, now, false); s->lastQueued = now; }
                        s->lastWin = now; s->evadeAt = 0;
                    } else if (!s->evadeAt.load()) s->evadeAt = now;
                }
                // calibration sample: an attacker in its window faces its target (the player)
                if (me && pa && now - s->lastWin.load() < 5) {
                    P3 ap, pp; float qa[4], qb[4];
                    if (actor_pos(att, ap) && actor_pos(pa, pp)) {
                        const double dx = pp.x - ap.x, dz = pp.z - ap.z, d = hypot(dx, dz);
                        if (d > 0.6 && d < 12.0) {
                            const bool ha = read_quat(att, kQuatOff[0], qa), hb = read_quat(att, kQuatOff[1], qb);
                            if (ha || hb) cal_sample(atan2(dx, dz), qa, qb, ha, hb);
                        }
                    }
                }
            }
            // evade window opened, still no guard window 60 ms later -> treat as an unblockable and queue it
            const ULONGLONG ev = s->evadeAt.load();
            if (unb && ev && now - ev >= 60 && s->lastGuardWin.load() < ev) {
                if (now - s->lastQueued.load() >= (ULONGLONG)cd) { enqueue(aid, mgr, now, true); s->lastQueued = now; }
                s->evadeAt = 0; s->lastWin = now;
            } else if (ev && now - ev > 1000) s->evadeAt = 0;
            // force: while we are pressing for this attacker, its guard check counts as a perfect-guard moment
            if (me && isGuard && !result && blk && now < s->forceUntil.load()) { force = true; st_forced.fetch_add(1, std::memory_order_relaxed); }
            // face: turn the player's root toward this attacker while the worker asks for it
            // 1.0.10: off on game 1.0.0.3840+ - the quaternion offsets are from 3479, and writing them on 2.06 sometimes
            // teleported the player into the sky / far away (RipXic's test 2026-11-29). Back once re-verified.
            if (me && pa && game_build() < 3840 && g_ctrFace.load(std::memory_order_relaxed) && aid == g_faceAid.load() && now < g_faceUntil.load()) {
                const int qi = g_faceQ.load();
                P3 ap, pp; float cur[4];
                if (qi >= 0 && actor_pos(att, ap) && actor_pos(pa, pp) && read_quat(pa, kQuatOff[qi], cur)) {
                    const double dx = ap.x - pp.x, dz = ap.z - pp.z;
                    if (hypot(dx, dz) > 0.3 && hypot(dx, dz) < 15.0) {
                        const double yq = g_faceSign.load() * (atan2(dx, dz) - g_faceOff.load());
                        float q[4] = { 0.f, (float)sin(yq * 0.5), 0.f, (float)cos(yq * 0.5) };
                        const uintptr_t ts = actor_ts(pa);
                        if (ts && wr(ts + kQuatOff[qi], q, 16)) st_faceWrites.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
    g_spin.clear(std::memory_order_release);
    return force;
}

// ------------------------------------------------------------------ unblockable byte patch (restorable)
static bool patch2(uintptr_t addr, const uint8_t expect[2], const uint8_t put[2]) {
    uint8_t cur[2]; if (!safe_read(addr, cur, 2) || cur[0] != expect[0] || cur[1] != expect[1]) return false;
    const uintptr_t q = addr & ~uintptr_t(7); const unsigned sh = unsigned(addr - q);
    if (sh > 6) return safe_write(addr, put, 2);
    DWORD old = 0; if (!VirtualProtect((LPVOID)q, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    volatile LONG64* p = reinterpret_cast<volatile LONG64*>(q);
    for (int i = 0; i < 16; ++i) {   // one atomic 8-byte swap: a game thread never sees half an instruction
        LONG64 o = *p, n = o; uint8_t* nb = reinterpret_cast<uint8_t*>(&n);
        if (nb[sh] != expect[0] || nb[sh + 1] != expect[1]) break;
        nb[sh] = put[0]; nb[sh + 1] = put[1];
        if (InterlockedCompareExchange64(p, n, o) == o) break;
    }
    DWORD t; VirtualProtect((LPVOID)q, 8, old, &t); FlushInstructionCache(GetCurrentProcess(), (LPCVOID)q, 8);
    uint8_t now[2]; return safe_read(addr, now, 2) && now[0] == put[0] && now[1] == put[1];
}
static std::string g_patchMsg = "off";
bool counter_set_unblock(bool on) {
    std::lock_guard<std::mutex> lk(g_patchMtx);
    const uintptr_t gb = game_base(); if (!gb) { g_patchMsg = "no game base"; return false; }
    const uintptr_t ra = kRvaGateA, rb = kRvaGateB;
    if (on && !g_patched && (!ra || !rb)) { g_patchMsg = "refused: gate sites not verified on this game version (auto-heal)"; g_ctrUnblock = false; return false; }
    const uintptr_t a = gb + ra, b = gb + rb;
    if (on && !g_patched) {
        if (!patch2(a, kOrigA, kPatchA)) { g_patchMsg = "refused: gate A bytes differ (other game version?)"; log("[counter] unblockable patch refused at A"); g_ctrUnblock = false; return false; }
        if (!patch2(b, kOrigB, kPatchB)) { patch2(a, kPatchA, kOrigA); g_patchMsg = "refused: gate B bytes differ"; log("[counter] unblockable patch refused at B (A restored)"); g_ctrUnblock = false; return false; }
        g_patched = true; g_patchMsg = "patched"; log("[counter] unblockable gate patched (game+%llX / game+%llX)", (unsigned long long)kRvaGateA, (unsigned long long)kRvaGateB);
    } else if (!on && g_patched) {
        const bool ra = patch2(a, kPatchA, kOrigA), rb = patch2(b, kPatchB, kOrigB);
        g_patched = false; g_patchMsg = (ra && rb) ? "restored" : "restore: bytes were not ours";
        log("[counter] unblockable gate restored (%d/%d)", (int)ra, (int)rb);
    }
    return true;
}
void counter_on_field(const std::string& f) { if (f == "counterUnblock") counter_set_unblock(g_ctrUnblock.load()); }
void counter_all_off() {
    g_ctrUnblock = false; counter_set_unblock(false);
    g_stop = true; g_qCv.notify_all(); g_faceUntil = 0;
}

// ------------------------------------------------------------------ ENGINE.CALL counter.status / counter.config
bool engine_state_set(const std::string& field, double v);
json counter_call(const std::string& fn, const json& a) {
    if (fn == "counter.config") {
        auto setb = [&](const char* k, const char* field) { if (a.contains(k)) engine_state_set(field, a[k].is_boolean() ? (a[k].get<bool>() ? 1 : 0) : a[k].get<double>()); };
        setb("on", "autoCounter"); setb("block", "autoBlock"); setb("me_only", "counterMeOnly"); setb("face", "counterFace"); setb("unblockable", "counterUnblock");
        if (a.contains("gap_ms")) engine_state_set("counterGapMs", a["gap_ms"].get<double>());
        if (a.contains("cooldown_ms")) engine_state_set("counterCooldownMs", a["cooldown_ms"].get<double>());
        if (a.contains("counter_vk")) engine_state_set("counterVk", a["counter_vk"].get<double>());
        if (a.contains("face_manual")) g_faceManual = a["face_manual"].get<bool>();
        if (a.contains("face_quat")) { const int v = a["face_quat"].get<int>(); g_faceQ = v == 0xDC || v == 1 ? 1 : v < 0 ? -1 : 0; }
        if (a.contains("face_sign")) g_faceSign = a["face_sign"].get<int>() < 0 ? -1 : 1;
        if (a.contains("face_off_deg")) g_faceOff = (float)(a["face_off_deg"].get<double>() * 3.14159265358979 / 180.0);
        if (a.value("reset_calibration", false)) { for (auto& r : g_cal) for (auto& c : r) c = Cal{}; if (!g_faceManual) g_faceQ = -1; st_calSamples = 0; }
    } else if (fn != "counter.status") return fail("NOT_FOUND", "counter.status | counter.config");
    json cal = json::array();
    for (int qi = 0; qi < 2; ++qi) for (int si = 0; si < 2; ++si) { const Cal& c = g_cal[qi][si];
        cal.push_back({ {"quat", hexstr(kQuatOff[qi])}, {"sign", si ? -1 : 1}, {"n", c.n}, {"R", c.w > 0 ? hypot(c.c, c.s) / c.w : 0.0},
                        {"off_deg", atan2(c.s, c.c) * 180.0 / 3.14159265358979} }); }
    uint32_t pid = 0; const uintptr_t pa = player_actor(pid, GetTickCount64());
    size_t qn = 0; { std::lock_guard<std::mutex> lk(g_qMtx); qn = g_q.size(); }
    return ok({ {"auto_counter", g_autoCounter.load()}, {"auto_block", g_autoBlock.load()}, {"me_only", g_ctrMeOnly.load()}, {"face", g_ctrFace.load()},
                {"unblockable", g_ctrUnblock.load()}, {"unblock_patch", g_patchMsg}, {"gap_ms", g_ctrGapMs.load()}, {"cooldown_ms", g_ctrCooldownMs.load()},
                {"counter_vk", g_counterVk.load()}, {"player_actor", hexstr(pa)}, {"player_id", pid}, {"queue", qn}, {"worker", g_workerUp.load()},
                {"face_ready", g_faceQ.load() >= 0}, {"face_quat", g_faceQ.load() >= 0 ? hexstr(kQuatOff[g_faceQ.load()]) : "none"}, {"face_sign", g_faceSign.load()},
                {"face_off_deg", g_faceOff.load() * 180.0 / 3.14159265358979}, {"face_manual", g_faceManual.load()}, {"calibration", cal},
                {"stats", { {"evals", st_evals.load()}, {"not_me", st_notMe.load()}, {"queued", st_queued.load()}, {"unblock_queued", st_unblockQueued.load()},
                            {"fired", st_fired.load()}, {"dropped", st_dropped.load()}, {"forced", st_forced.load()}, {"face_writes", st_faceWrites.load()},
                            {"cal_samples", st_calSamples.load()}, {"last_attacker", st_lastAid.load()} }} });
}

} // namespace wb
