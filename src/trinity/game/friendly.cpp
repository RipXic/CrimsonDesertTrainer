// Ported from Trinity (MIT License, Copyright (c) 2026 XeTrinityz; vTweak by ReXooGen/Lian).
// https://github.com/XeTrinityz/Trinity - see ref\trinity\LICENSE. Edited for Crimson Bridge by
// tools\port_sources.py: includes route through trinity_glue.h, teleport hotkey removed.
#include "friendly.h"
namespace wb { void guard_tx_enter(); void guard_tx_leave(); }   // Crimson Bridge guard

#include <cstdint>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <cstring>
#include <algorithm>
#include <windows.h>
#include <MinHook.h>

#include "offsets.h"
#include "player.h"
#include "../mem/safe_memory.h"
#include "../mem/scanner.h"
#include "../core/logger.h"
#include "../core/state.h"

extern thread_local uintptr_t cb_friendly_comp_tls;   // Crimson Bridge (trust_extra.cpp)
bool cb_friendly_old_trust(uintptr_t record, int64_t* old);
bool cb_mount_bond_pet(void* comp, void* record);   // Crimson Bridge (mounts.cpp, feature mount_bond)
namespace trinity::game
{
    using mem::Read16;
    using mem::Read32;
    using mem::Read64;
    using mem::Write32;
    using mem::Write64;

    namespace
    {
        // Direct SetNpc and SetPet Leaf Setters (Gift / Dialogue / Pet Taming records)
        // Strictly isolated to gifting, feeding, and taming interactions.
        using FriendlySet_t = void*(__fastcall*)(void* mapOwner, void* record);
        using FriendlySetNpc_t = void*(__fastcall*)(void* comp, uintptr_t type, void* record);   // Crimson Bridge: TU 2.04 3-arg
        FriendlySetNpc_t oSetNpc = nullptr;
        FriendlySet_t oSetPet = nullptr;
        void* g_npcTarget = nullptr;
        void* g_petTarget = nullptr;

        bool g_hooksInstalled = false;
        bool g_hooksEnabled = false;

        // Tracks last known trust value per record key to scale trust gains accurately (thread-safe)
        std::mutex s_trustMutex;
        std::unordered_map<uint64_t, int64_t> s_lastTrustMap;   // (type,group,key)

        // Crimson Bridge TU 2.04: trust is ONE i64 at rec+kOff_FriendlyRec_Value (+0x08, 0..100). Nothing else is written.
        // Cache key ignores the component on purpose: the server->client copy of the same relationship then sees
        // gain 0 and is not scaled twice. First sighting (save load / first sync) seeds the cache and is never scaled.
        void ApplyTrustMultiplierToRecord(uintptr_t type, void* record, float mult, const char* srcName)
        {
            if (mult <= 1.0f) return;
            const uintptr_t r = reinterpret_cast<uintptr_t>(record);
            if (r < kMinPointer) return;
            uint32_t key = 0; uint16_t group = 0; int64_t incoming = 0;
            if (!Read32(r + kOff_FriendlyRec_Key, &key) || !Read16(r + kOff_FriendlyRec_Group, &group)) return;
            if (key == 0 && group == 0) return;
            if (!Read64(r + kOff_FriendlyRec_Value, &incoming)) return;
            if (incoming < 0 || incoming > kFriendly_Max) return;   // unexpected scale: never touch
            const uint64_t ck = (static_cast<uint64_t>(type & 0xFFFF) << 48) | (static_cast<uint64_t>(group) << 32) | key;
            std::lock_guard<std::mutex> lock(s_trustMutex);
            auto it = s_lastTrustMap.find(ck);
            if (it == s_lastTrustMap.end()) { int64_t prev_ = 0;
                if (!::cb_friendly_old_trust(r, &prev_) || prev_ > incoming) { s_lastTrustMap.emplace(ck, incoming); return; }
                it = s_lastTrustMap.emplace(ck, prev_).first; }
            const int64_t oldVal = it->second;
            const int64_t gain = incoming - oldVal;
            if (gain <= 0) { it->second = incoming; return; }
            int64_t nv = oldVal + static_cast<int64_t>(static_cast<double>(gain) * mult + 0.5);
            if (nv > kFriendly_Max) nv = kFriendly_Max;
            if (nv < incoming) nv = incoming;
            if (nv != incoming) Write64(r + kOff_FriendlyRec_Value, static_cast<uint64_t>(nv));
            it->second = nv;
        }

        void* __fastcall hkSetNpc(void* mapOwner, uintptr_t type, void* record)
        {
            const State& st = State::Get();
            if (st.trustMult && st.trustMultVal > 1.0f)
            {
                __try
                {
                    ::cb_friendly_comp_tls = reinterpret_cast<uintptr_t>(mapOwner); ApplyTrustMultiplierToRecord(type, record, st.trustMultVal, "SetNpc");
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            { ::wb::guard_tx_enter(); void* r_ = oSetNpc(mapOwner, type, record); ::wb::guard_tx_leave(); return r_; }
        }

        void* __fastcall hkSetPet(void* mapOwner, void* record)
        {
            const State& st = State::Get();
            bool cbMount_ = false;   // Crimson Bridge: mount bond (owned mounts -> max, other mounts x mult)
            __try { cbMount_ = ::cb_mount_bond_pet(mapOwner, record); } __except (EXCEPTION_EXECUTE_HANDLER) { cbMount_ = false; }
            if (!cbMount_ && st.trustMult && st.trustMultVal > 1.0f)
            {
                __try
                {
                    ::cb_friendly_comp_tls = reinterpret_cast<uintptr_t>(mapOwner); ApplyTrustMultiplierToRecord(0xFFFF, record, st.trustMultVal, "SetPet");
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            { ::wb::guard_tx_enter(); void* r_ = oSetPet(mapOwner, record); ::wb::guard_tx_leave(); return r_; }
        }
    }

    bool Friendly::Install()
    {
        // 1. Install SetNpc prologue hook (Strictly for dialogue & gift giving)
        uintptr_t npcAddr = mem::FindPattern(kSig_FriendlySetNpc);
        if (!npcAddr)
            npcAddr = mem::FindPattern(kSig_FriendlySetNpc_Legacy);

        if (npcAddr)
        {
            g_npcTarget = reinterpret_cast<void*>(npcAddr);
            if ([&] { const MH_STATUS cs_ = MH_CreateHook(g_npcTarget, reinterpret_cast<void*>(&hkSetNpc), reinterpret_cast<void**>(&oSetNpc));
                       return cs_ == MH_OK || (cs_ == MH_ERROR_ALREADY_CREATED && oSetNpc); }())
            {
                MH_EnableHook(g_npcTarget);
                LOG_OK("friendly: SetNpc multiplier hook installed & enabled @ 0x%p", g_npcTarget);
                g_hooksInstalled = true;
            }
            else
            {
                LOG_ERR("friendly: failed to create SetNpc hook @ 0x%p", g_npcTarget);
                g_npcTarget = nullptr;
            }
        }
        else
        {
            LOG_WARN("friendly: SetNpc signature NOT FOUND.");
        }

        // 2. Install SetPet prologue hook (Strictly for pet/mount taming & feeding)
        uintptr_t petAddr = mem::FindPattern(kSig_FriendlySetPet);
        if (!petAddr)
            petAddr = mem::FindPattern(kSig_FriendlySetPet_Legacy);

        if (petAddr)
        {
            g_petTarget = reinterpret_cast<void*>(petAddr);
            if ([&] { const MH_STATUS cs_ = MH_CreateHook(g_petTarget, reinterpret_cast<void*>(&hkSetPet), reinterpret_cast<void**>(&oSetPet));
                       return cs_ == MH_OK || (cs_ == MH_ERROR_ALREADY_CREATED && oSetPet); }())
            {
                MH_EnableHook(g_petTarget);
                LOG_OK("friendly: SetPet multiplier hook installed & enabled @ 0x%p", g_petTarget);
                g_hooksInstalled = true;
            }
            else
            {
                LOG_ERR("friendly: failed to create SetPet hook @ 0x%p", g_petTarget);
                g_petTarget = nullptr;
            }
        }
        else
        {
            LOG_WARN("friendly: SetPet signature NOT FOUND.");
        }

        g_hooksEnabled = true;
        return g_hooksInstalled;
    }

    void Friendly::Tick()
    {
    }

    void Friendly::Remove()
    {
        if (g_npcTarget)
        {
            MH_DisableHook(g_npcTarget);   // Crimson Bridge: never MH_RemoveHook - the trampoline must stay valid
            g_npcTarget = nullptr;
        }

        if (g_petTarget)
        {
            MH_DisableHook(g_petTarget);   // Crimson Bridge: never MH_RemoveHook - the trampoline must stay valid
            g_petTarget = nullptr;
        }

        g_hooksInstalled = false;
        g_hooksEnabled = false;

        std::lock_guard<std::mutex> lock(s_trustMutex);
        s_lastTrustMap.clear();
    }

    bool Friendly::Ready()
    {
        return g_hooksInstalled;
    }
}
