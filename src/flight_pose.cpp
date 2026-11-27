// Crimson Bridge - flight body lean ("Superman" pose), 2026-11-27. RipXic: going up straight, flying forward with the body
// leaned forward like Superman, no falling pose.
//
// How (3840 live, read-only RE):
//   Kliff's client transform = [[client actor+0x68]+0x1A0] (transmog preview: ts; +0xB4 position, +0xA4 facing quat).
//   The struct at ts+0x98 is { +0 scale f3, +0xC quat f4, +0x1C pos f3, +0x30 parent, +0x38 LOCAL scale/quat/pos }.
//   game+0x7EB5D0 (XformFlatten, rcx = struct, rdx = parent id; -1 = none) is called by the actor update every frame:
//   world = world * local (game+0x155A050 unless local is identity, game+0x3EF7E0), then local is reset to identity.
//   So the local quat is a per-frame "extra rotation" slot: we put a pitch about the body's own X axis there for the
//   player's struct only, just before the call, and the game composes and propagates it like any of its own rotations.
//   Only the visual transform turns; the physics proxy (move owner) stays upright, so collision does not change.
// Lean amount: set by the flight code (teleport.cpp) through g_flightLeanDeg; 0 = upright.
// Address: build_gate.json rva "fp.xform_flatten" (3840: 0x7EB5D0), first bytes checked before hooking.
#include "common.h"
#include "MinHook.h"
#include <atomic>
#include <cmath>

namespace wb {

std::atomic<float> g_flightLeanDeg{0.f};      // wanted lean (deg, + = head forward), written by the flight code
std::atomic<bool>  g_flightNoLean{false};     // panel: Upright flight (no lean)
uintptr_t transmog_player_client_comp();      // transmog.cpp

namespace {
using FlattenFn = void(__fastcall*)(uintptr_t, int64_t, uintptr_t);
FlattenFn g_oFlatten = nullptr;
uintptr_t g_fnFlatten = 0;
std::atomic<uintptr_t> g_playerXf{0};         // ts + 0x98 of the player
std::atomic<int> g_state{0};                  // 0 not tried, 1 hooked, -1 refused
std::string g_err;
std::atomic<uint64_t> g_nApplied{0};
float g_lean = 0.f;
std::atomic<float> g_leanTest{NAN};          // dev: forced lean (flight.pose {test})
// 2026-11-27 13:03 live: leaning the ROOT transform also turns what the game derives from it (the map marker pin
// circled with the pitch) and the game moved Kliff to a far safe point. Off until the lean goes on the model's render
// node only. flight.pose {experimental:true} re-enables it for research.
std::atomic<bool> g_leanExperimental{false};                           // smoothed (game thread)
ULONGLONG g_lastT = 0, g_findAt = 0;

bool code_is16(uintptr_t a, const char* hex) {
    uint8_t b[16]{}; if (!safe_read(a, b, 16)) return false;
    char s[40]; for (int i = 0; i < 16; ++i) sprintf_s(s + 2 * i, 3, "%02x", b[i]);
    return _stricmp(s, hex) == 0;
}

void __fastcall hk_flatten(uintptr_t xf, int64_t parent, uintptr_t src) {
    if (xf && xf == g_playerXf.load(std::memory_order_relaxed) && parent == -1) {
        const float lean = g_lean;
        if (fabsf(lean) > 0.5f) {
            const float a = lean * 3.14159265f / 180.f * 0.5f;
            float* q = reinterpret_cast<float*>(xf + 0x38 + 0xC);
            __try {   // only when the local slot is the identity the game left there (nothing else of the game's own is lost)
                if (fabsf(q[0]) < 1e-4f && fabsf(q[1]) < 1e-4f && fabsf(q[2]) < 1e-4f && fabsf(q[3] - 1.f) < 1e-4f) {
                    q[0] = sinf(a); q[3] = cosf(a);
                    g_nApplied.fetch_add(1, std::memory_order_relaxed);
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
    g_oFlatten(xf, parent, src);
}

uintptr_t find_player_xf() {
    const uintptr_t comp = transmog_player_client_comp(); if (!comp) return 0;
    uintptr_t actor = 0, sub = 0, ts = 0;
    if (!read_as(comp + 8, actor) || actor < 0x10000 || !read_as(actor + 0x68, sub) || sub < 0x10000 || !read_as(sub + 0x1A0, ts) || ts < 0x10000) return 0;
    float s[3]{}; if (!safe_read(ts + 0x98, s, 12) || fabsf(s[0] - 1.f) > 0.2f || fabsf(s[1] - 1.f) > 0.2f) return 0;   // scale ~1
    return ts + 0x98;
}

bool install() {
    if (g_state) return g_state > 0;
    const uintptr_t r = build_rva("fp.xform_flatten", {});
    if (!r) { g_err = "address not known on this game version"; g_state = -1; return false; }
    g_fnFlatten = game_base() + r;
    if (!code_is16(g_fnFlatten, "48895c2418574883ec70488bfa488bd9")) { g_err = "code differs at the transform flatten"; g_state = -1; return false; }
    if (MH_CreateHook(reinterpret_cast<void*>(g_fnFlatten), reinterpret_cast<void*>(&hk_flatten), reinterpret_cast<void**>(&g_oFlatten)) != MH_OK ||
        MH_EnableHook(reinterpret_cast<void*>(g_fnFlatten)) != MH_OK) { g_err = "hook failed"; g_state = -1; return false; }
    g_state = 1; log("[flight] body lean hook on game+0x%llX", (unsigned long long)r);
    return true;
}

void tick() {   // main thread, every ~15 ms
    if (g_retired || g_features_off) return;
    if (!g_leanExperimental.load()) { g_lean = 0.f; return; }
    const ULONGLONG now = GetTickCount64();
    const float dt = g_lastT ? std::min(0.1f, (now - g_lastT) / 1000.f) : 0.016f; g_lastT = now;
    const float lt = g_leanTest.load();
    const float want = std::isfinite(lt) ? lt : g_flightNoLean.load() ? 0.f : g_flightLeanDeg.load();
    g_lean += (want - g_lean) * (1.f - expf(-4.f * dt));   // ~0.25 s to settle
    if (fabsf(g_lean) < 0.3f && fabsf(want) < 0.3f) g_lean = 0.f;
    if (g_lean != 0.f || want != 0.f) {
        if (!install()) return;
        if (now - g_findAt > 1000 || !g_playerXf.load()) { g_findAt = now; g_playerXf = find_player_xf(); }
    }
}
}  // namespace

void flight_pose_init() { add_main_tick(tick); }
void flight_pose_off() {   // reload / panic: no lean, hook off
    g_playerXf = 0; g_lean = 0.f;
    if (g_state > 0 && g_fnFlatten) MH_DisableHook(reinterpret_cast<void*>(g_fnFlatten));
    g_state = 0;
}
json flight_pose_call(const json& a) {
    if (a.contains("on")) g_flightNoLean = !a.value("on", true);
    if (a.contains("experimental")) g_leanExperimental = a.value("experimental", false);
    if (a.contains("test")) g_leanTest = a["test"].is_number() ? a["test"].get<float>() : NAN;   // dev: forced lean (null = off)
    return ok({ {"state", g_state.load()}, {"error", g_err}, {"xf", hexstr(g_playerXf.load())}, {"lean", g_lean},
                {"want", g_flightLeanDeg.load()}, {"applied", g_nApplied.load()}, {"on", !g_flightNoLean.load()} });
}

}  // namespace wb
