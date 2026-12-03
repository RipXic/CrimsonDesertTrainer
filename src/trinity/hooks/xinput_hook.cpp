// Ported from Trinity (MIT License, Copyright (c) 2026 XeTrinityz; vTweak by ReXooGen/Lian).
// https://github.com/XeTrinityz/Trinity - see ref\trinity\LICENSE. Edited for Crimson Bridge by
// tools\port_sources.py: includes route through trinity_glue.h, teleport hotkey removed.
#include "xinput_hook.h"
#include "dualsense.h"

#include <MinHook.h>
#include <atomic>
#include <climits>

#include "../core/state.h"

#pragma comment(lib, "xinput9_1_0.lib")

namespace trinity::hooks
{
    using XInputGetState_t = DWORD (WINAPI*)(DWORD, XINPUT_STATE*);

    // One trampoline per known module. The game and our own overlay may link
    // different xinput versions, and each hook must forward to its own original.
    static XInputGetState_t o_1_4   = nullptr;
    static XInputGetState_t o_1_3   = nullptr;
    static XInputGetState_t o_9_1_0 = nullptr;

    // Any real-state trampoline, used by the menu to read the pad it's blocking.
    static XInputGetState_t g_read = nullptr;

    static void Neutralize(XINPUT_STATE* s)
    {
        // Only strip the buttons the menu itself uses (d-pad, A/B/X, and the
        // LB/RB section switchers). The thumbsticks, triggers and every other
        // button stay live so the player can still move and look around with
        // the menu open.
        constexpr WORD kMenuButtons =
            XINPUT_GAMEPAD_DPAD_UP  | XINPUT_GAMEPAD_DPAD_DOWN |
            XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT |
            XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_X |
            XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER;

        if (s->Gamepad.wButtons & kMenuButtons)
        {
            s->Gamepad.wButtons &= ~kMenuButtons;
            ++s->dwPacketNumber; // bump so the game registers the state as changed
        }
    }

    // Crimson Bridge (2026-11-27, research): forced right-stick Y for the glide pose blend ("RightStickY").
    // INT_MIN = off. With no pad connected a neutral virtual pad is reported while the override is on.
    std::atomic<int> g_forceRY{INT_MIN};
    std::atomic<bool> g_forceAlways{false};   // dev: force even with no pad / idle pad (research)
    static DWORD ApplyForce(DWORD r, DWORD i, XINPUT_STATE* s)
    {
        // 2026-11-27 16:40 live: a virtual pad (no pad connected) or a pose fed to an idle pad switches the game's prompts
        // to controller icons for keyboard players. So the pose is fed only to a real pad used in the last 15 s.
        static ULONGLONG s_padUsedAt = 0;
        if (r == ERROR_SUCCESS && i == 0 && s) {
            const XINPUT_GAMEPAD& g = s->Gamepad;
            if (g.wButtons || g.bLeftTrigger > 30 || g.bRightTrigger > 30 || g.sThumbLX > 8000 || g.sThumbLX < -8000 ||
                g.sThumbLY > 8000 || g.sThumbLY < -8000 || g.sThumbRX > 8000 || g.sThumbRX < -8000 ||
                g.sThumbRY > 8000 || g.sThumbRY < -8000) s_padUsedAt = GetTickCount64();
        }
        const int f = g_forceRY.load(std::memory_order_relaxed);
        if (f == INT_MIN || i != 0 || !s) return r;
        if (g_forceAlways.load(std::memory_order_relaxed)) { if (r != ERROR_SUCCESS) { ZeroMemory(s, sizeof *s); r = ERROR_SUCCESS; } }   // dev research
        else if (r != ERROR_SUCCESS || !s_padUsedAt || GetTickCount64() - s_padUsedAt > 15000) return r;   // keyboard player: leave it alone
        if (s->Gamepad.sThumbRY > 9000 || s->Gamepad.sThumbRY < -9000) return r;   // the player is using the stick
        s->Gamepad.sThumbRY = static_cast<SHORT>(f);
        ++s->dwPacketNumber;
        return r;
    }

    // A distinct detour per module so each can call the matching trampoline
    // (MinHook can't tell us which target a shared detour was invoked for).
    // Crimson Bridge (2026-12-03): the DualSense / DualShock state is NOT handed to the game here any more. The game
    // reads PlayStation pads natively, so a synthetic XInput pad on top of that made it apply every stick move twice
    // (camera sensitivity doubled, Xbox prompts before the pad was touched; reported on Nexus with a DualSense and
    // a DualSense Edge). The trainer's own reads (XInputReadReal: panel navigation, combos) still include it.
    #define TRINITY_XINPUT_DETOUR(NAME, ORIG)                              \
        static DWORD WINAPI NAME(DWORD i, XINPUT_STATE* s)                 \
        {                                                                  \
            DWORD r = ORIG(i, s);                                          \
            if (r == ERROR_SUCCESS && s && State::Get().menuOpen)          \
                Neutralize(s);                                             \
            return ApplyForce(r, i, s);                                    \
        }
    TRINITY_XINPUT_DETOUR(hk_1_4,   o_1_4)
    TRINITY_XINPUT_DETOUR(hk_1_3,   o_1_3)
    TRINITY_XINPUT_DETOUR(hk_9_1_0, o_9_1_0)
    #undef TRINITY_XINPUT_DETOUR

    struct Target
    {
        const wchar_t*    dll;
        void*             detour;
        XInputGetState_t* original;
        bool              done; // hooked, or confirmed nothing to hook here
    };

    static Target g_targets[] = {
        { L"xinput1_4.dll",   reinterpret_cast<void*>(&hk_1_4),   &o_1_4,   false },
        { L"xinput1_3.dll",   reinterpret_cast<void*>(&hk_1_3),   &o_1_3,   false },
        { L"xinput9_1_0.dll", reinterpret_cast<void*>(&hk_9_1_0), &o_9_1_0, false },
    };

    void EnsureXInputHooks()
    {
        dualsense::Start();

        static bool s_allDone = false;
        if (s_allDone)
            return;

        bool anyPending = false;
        for (auto& t : g_targets)
        {
            if (t.done)
                continue;

            HMODULE mod = GetModuleHandleW(t.dll);
            if (!mod)
            {
                anyPending = true; // may still load (game inits input after us)
                continue;
            }

            FARPROC proc = GetProcAddress(mod, "XInputGetState");
            if (!proc)
            {
                t.done = true; // module present but no export - never retry it
                continue;
            }

            if (MH_CreateHook(reinterpret_cast<void*>(proc), t.detour,
                              reinterpret_cast<void**>(t.original)) != MH_OK)
            {
                anyPending = true; // transient; try again next frame
                continue;
            }

            // Publish the reader before enabling so a concurrent XInputReadReal
            // never falls through to a now-patched plain export.
            if (!g_read)
                g_read = *t.original;

            if (MH_EnableHook(reinterpret_cast<void*>(proc)) == MH_OK)
            {
                t.done = true;
            }
            else
            {
                anyPending = true;
            }
        }

        if (!anyPending)
            s_allDone = true;
    }

    void RemoveXInputHooks()
    {
        dualsense::Stop();

        // The detours are torn down by MH_DisableHook(MH_ALL_HOOKS) /
        // MH_Uninitialize during shutdown; just reset our bookkeeping.
        for (auto& t : g_targets)
        {
            t.done      = false;
            *t.original = nullptr;
        }
        g_read = nullptr;
    }

    DWORD XInputReadReal(DWORD userIndex, XINPUT_STATE* state)
    {
        DWORD r = ERROR_DEVICE_NOT_CONNECTED;
        if (g_read)
            r = g_read(userIndex, state);
        else
            r = XInputGetState(userIndex, state); // hooks not up yet

        if (r != ERROR_SUCCESS && userIndex == 0 && dualsense::IsConnected() && state)
        {
            if (dualsense::GetState(state))
                r = ERROR_SUCCESS;
        }
        return r;
    }

    bool IsDualSenseConnected()
    {
        return dualsense::IsConnected();
    }

    const char* GetDualSenseName()
    {
        return dualsense::GetDeviceName();
    }
}
