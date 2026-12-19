// Ported from Trinity (MIT License, Copyright (c) 2026 XeTrinityz; vTweak by ReXooGen/Lian).
// https://github.com/XeTrinityz/Trinity - see ref\trinity\LICENSE. Edited for Crimson Bridge by
// tools\port_sources.py: includes route through trinity_glue.h, teleport hotkey removed.
#include "teleport.h"
namespace wb { void guard_tx_enter(); void guard_tx_leave(); }   // Crimson Bridge guard
#include <cstdint>
#include <string_view>
namespace wb { uintptr_t move_update_under_foreign_jump(); bool sig_gate_allows(std::string_view pattern, const char* name); }   // public_info.cpp / sigs.cpp
#include <atomic>
namespace wb { extern std::atomic<bool> g_features_off; }   // hot reload: this copy handed its features over
#include <cmath>
#include <algorithm>
namespace wb { extern std::atomic<bool> g_autoParry, g_autoEvade, g_autoCounter, g_glideFlight;
  extern std::atomic<float> g_glideSpeed, g_glideLift; extern std::atomic<int> g_counterVk;
  inline std::atomic<bool> g_flightOnGround{false}, g_flightFromJump{false};
  extern std::atomic<bool> g_trueFlight, g_trueFlightActive, g_flightClassic; extern std::atomic<float> g_flightSmooth, g_flightLeanDeg;
  extern std::atomic<unsigned> g_justCalls[2], g_justPlayer[2], g_justForced[2]; void auto_counter_fire();
  extern std::atomic<uintptr_t> g_justCand[4], g_justLastMgr, g_justClient[3]; extern std::atomic<int> g_justWhich;
  void just_record(uintptr_t mgr, uintptr_t ret, int guard, int result, bool player); void just_window_open(); }
#include <intrin.h>
#include <climits>
namespace wb { bool cam_view(float* yaw, float* pitch, uintptr_t* mode); }   // snap_aim.cpp: the active camera mode
namespace trinity::hooks { extern std::atomic<int> g_forceRY; }   // xinput_hook.cpp: glide pose stick
namespace wb { void guard_tx_enter(); void guard_tx_leave(); }   // Crimson Bridge guard
namespace wb { bool tx_active(); bool tx_in_flight(); void keep_items_tick(); void snap_aim_tick(); void trust_tick(); }   // Crimson Bridge 298648703 guard
#include "../core/tick_metrics.h"

#include <Windows.h>
#include <TlHelp32.h>
#include <Xinput.h>
#include <intrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

#include <MinHook.h>

#include "offsets.h"
#include "map_marker.h"
#include "marker_teleport_logic.h"
#include "player.h"
#include "world.h"
#include "inventory.h"
#include "dye.h"
#include "equipment.h"
#include "friendly.h"
#include "../mem/scanner.h"
#include "../mem/safe_memory.h"
#include "../mem/hooks.h"
#include "../hooks/xinput_hook.h"
#include "../core/logger.h"
#include "../core/state.h"
namespace wb { bool tbl_lazy(); uintptr_t scene_node_stride(uintptr_t nodeArray); }   // Crimson Bridge: src/tables.cpp

namespace wb { extern std::atomic<bool> g_runSprintOnly; extern std::atomic<float> g_runSprintMin, g_lastRunSpeed; }   // Crimson Bridge
namespace wb { extern std::atomic<bool> g_mountSpeedOn; extern std::atomic<float> g_mountSpeedMult; }   // Crimson Bridge
namespace wb { extern std::atomic<bool> g_superRunLegacy; void speed_loco(uintptr_t comp, float* pDt, void* orig, uintptr_t ctlProxy, bool superRun, float superMult, bool runBlocked, bool menu); }   // Crimson Bridge: src/speed.cpp
namespace wb { void tpland_begin(uintptr_t owner, float x, float y, float z); void tpland_tick(uintptr_t owner); }   // Crimson Bridge: tp_land.cpp
namespace wb { void nexus_tick(); }   // Crimson Bridge: nexus.cpp (Nexus travel queue + landing log)
namespace trinity::game
{
    using mem::ReadPtr;
    using mem::Read32;
    using mem::Read8;
    using mem::ReadFloat;
    using mem::Write8;
    using mem::Write16;
    using mem::Write32;
    using mem::WriteFloat;
    using mem::ReadCString;
    using mem::ReadVec3;
    using mem::ReadEngineString;

    namespace
    {
        std::atomic<float>    g_posX{0.0f}, g_posY{0.0f}, g_posZ{0.0f};
        std::atomic<bool>     g_posValid{false};

        // sub_3A3E140(rcx=moveController, rdx, r8, r9, stackArg5, stackArg6,
        // stackArg7) - only rcx matters to us; the rest are passed through
        // untouched so the original keeps working exactly as before.
        using MoveUpdate_t = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
        MoveUpdate_t oMoveUpdate = nullptr;
        void* g_moveUpdateTarget = nullptr;

        // --- Fast-travel catalog / trigger ---------------------------------
        // sub_505140(ignored, sceneId, nodeIndex, flag) - the game's own fast travel.
        using TravelFn = char(__fastcall*)(void*, int, unsigned int, unsigned int);
        TravelFn   g_travelFn = nullptr;

        // Data-table resolvers, found by the string-anchored scan in Install()
        // (their bodies are shared template clones - a byte pattern matches ~25
        // sibling resolvers, so each is anchored on its unique table-name
        // string; see offsets.h). Each takes &key and returns the row pointer,
        // lazy-loading the row on first touch => call on the game thread only.
        using TableResolve_t = uintptr_t(__fastcall*)(uint32_t*, uint32_t);   // Crimson Bridge: TU 2.04 key in EDX, older *RCX
        TableResolve_t g_sceneResolver = nullptr; // LevelGimmickSceneObjectInfo
        uintptr_t      g_registryGlobal = 0;      // qword holding the scene registry ptr
        TableResolve_t g_lvlResolver = nullptr;   // FieldLevelNameTableInfo (area names)
        uintptr_t      g_lvlRegistryGlobal = 0;

        // Locomotion sub-step driver (IDB sub_1435C1EE0 / 0x1435C1EE0) - Super Run's hook point.
        // Prototype: void __fastcall hkLocoStep(uintptr_t comp, float* pDt)
        // RCX = comp, RDX = pDt (sub-step delta time pointer, [rdx] = dt0, [rdx+4] = dt1).
        using LocoStep_t = void(__fastcall*)(uintptr_t comp, float* pDt);
        LocoStep_t oLocoStep = nullptr;
        void* g_locoStepTarget = nullptr;


        // A travel request queued from the menu thread, fired once on the game
        // thread inside hkMoveUpdate (matching how the game itself calls it).
        std::atomic<int>  g_pendScene{-1};
        std::atomic<int>  g_pendIndex{-1};
        std::atomic<bool> g_pendValid{false};

        // A node carries its own source sceneId (not just its index) because a
        // curated category can merge nodes from several raw engine scenes -
        // TravelToNode needs the scene the node actually came from.
        struct TpNode { int sceneId = 0; int index = 0; float x = 0.0f, y = 0.0f, z = 0.0f; std::string label; };
        struct TpCategory
        {
            std::string name;
            std::vector<TpNode> nodes;
            // Label-assignment bookkeeping only (running "#N" counters, keyed
            // by whatever prefix that node's LabelMode produces) - build-time
            // scratch state, not part of the public catalog surface.
            std::map<std::string, int> counters;
        };
        std::vector<TpCategory> g_categories;

        // The catalog is built ON THE GAME THREAD (inside hkMoveUpdate): the
        // area-box table lazy-loads rows on first touch, so its resolver must
        // only ever be called where the game itself would call it. The menu
        // thread requests a build and polls the ready flag; g_categories is
        // never mutated again once ready - the whole catalog (every scene in
        // the curated table below) is built in one eager pass.
        std::atomic<bool> g_catalogRequested{false};
        std::atomic<bool> g_catalogReady{false};

        // Named world-space AABBs from FieldLevelNameTableInfo (game data:
        // every level chunk has a name + bounds). Built once, game thread.
        struct AreaBox { float mn[3] = {}; float mx[3] = {}; std::string name; };
        std::vector<AreaBox> g_areaBoxes;
        bool g_areaBoxesBuilt = false;

        // --- Map Marker Teleport state & hooks (clean-room marker capture) --
        struct Vec3
        {
            float x = 0.0f;
            float y = 0.0f;
            float z = 0.0f;
        };

        struct CandidateSlot
        {
            alignas(8) std::atomic<uint64_t> xyBits{0};
            std::atomic<uint32_t>            zBits{0};
            alignas(4) std::atomic<uint32_t> writer{0};
            std::atomic<uint32_t>            valid{0};
            alignas(8) std::atomic<uint64_t> seq{0};
        };

        struct InlineHook
        {
            uintptr_t target = 0;
            size_t length = 0;
            std::array<uint8_t, 32> original{};
            void* stub = nullptr;
        };

        alignas(8) std::atomic<uintptr_t> g_markerPlayer{0};
        std::atomic<uintptr_t> g_playerMoveOwner{0};
        std::atomic<DWORD>     g_moveHookTid{0};       // thread the player's move update runs on (1.0.6)
        std::atomic<ULONGLONG> g_moveHookLastMs{0};    // when it last ran
        constexpr uintptr_t    kOff_MoveComp_MoveOwner       = 0x298; // TU 2.00
        constexpr uintptr_t    kOff_MoveComp_MoveOwner_TU201 = 0x2B8; // TU 2.01
        constexpr uintptr_t    kOff_MoveComp_MoveOwner_TU202 = 0x2C0; // TU 2.02.00 (PE 1.0.0.2944)

        std::array<CandidateSlot, kExpected_MarkerMatches> g_markerCandidates{};
        std::atomic<uint64_t> g_markerProtectFlag{0};
        std::atomic<uint64_t> g_markerProtectDeadline{0};
        std::atomic<uint64_t> g_protectionStartTime{0};
        std::atomic<bool> g_pendingMarkerTp{false};
        std::atomic<bool> g_pendingMarkerNotify{false};
        std::atomic<bool> g_pendingFromMapMarker{false};
        std::atomic<unsigned int> g_pendingMarkerAttempts{0};
        std::atomic<float> g_pendingDestX{0.0f};
        std::atomic<float> g_pendingDestY{0.0f};
        std::atomic<float> g_pendingDestZ{0.0f};
        std::atomic<Teleport::MarkerStatus> g_markerResult{Teleport::MarkerStatus::WriteFailed};
        std::atomic<bool> g_markerResultReady{false};

        bool WriteTeleportPosition(void*, uintptr_t address, const MapMarkerPosition& value)
        {
            __try
            {
                *reinterpret_cast<Vec3*>(address) = {value.x, value.y, value.z};
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool ReadTeleportPosition(void*, uintptr_t address, MapMarkerPosition& value)
        {
            return mem::ReadVec3(address, &value.x);
        }

        bool ReadMarkerPointer(uintptr_t address, uintptr_t* out)
        {
            return mem::ReadPtr(address, out);
        }

        bool ReadMarkerPosition(uintptr_t address, float* out)
        {
            return mem::ReadVec3(address, out);
        }

        bool ReadMarkerByte(uintptr_t address, uint8_t* out)
        {
            return mem::Read8(address, out);
        }

        uintptr_t g_markerOriginAddress = 0;
        uintptr_t g_markerDestinationGlobal = 0;
        int g_markerCachedCandidate = -1;
        bool g_markerReady = false;
        bool g_markerProtectionReady = false;
        std::vector<InlineHook> g_markerHooks;

        // Native SetDestinationMarker hook (sub_140D63C90)
        using SetDestinationMarker_t = void(__fastcall*)(uintptr_t, const float*);
        SetDestinationMarker_t oSetDestinationMarker = nullptr;
        void* g_setDestMarkerTarget = nullptr;
        uintptr_t g_destMarkerExpectedRet = 0;
        std::atomic<uintptr_t> g_destMarkerController{ 0 };
        alignas(8) std::atomic<uint64_t> g_destMarkerXY{ 0 };
        std::atomic<uint32_t> g_destMarkerZ{ 0 };
        std::atomic<bool> g_destMarkerHasCoords{ false };
        bool g_authoritativeHooksInstalled = false;
        alignas(8) std::atomic<uint8_t> g_destMarkerPinLogged{ 0 };
        alignas(8) std::atomic<uint8_t> g_destMarkerClearLogged{ 0 };

        void __fastcall hkSetDestinationMarker(uintptr_t controller, const float* coords)
        {
            const uintptr_t authCtrl = g_destMarkerController.load(std::memory_order_acquire);
            if (authCtrl != 0)
            {
                // Authoritative destination pin is active:
                // ONLY allow updates if controller is the authoritative controller.
                // This completely eliminates route particle / breadcrumb spam from overwriting our pin!
                if (controller != authCtrl)
                {
                    if (oSetDestinationMarker)
                        oSetDestinationMarker(controller, coords);
                    return;
                }
            }
            else if (g_authoritativeHooksInstalled)
            {
                // If authoritative hooks are active and authCtrl is 0, no destination pin is active.
                // Ignore any generic icon / route updates.
                if (oSetDestinationMarker)
                    oSetDestinationMarker(controller, coords);
                return;
            }

            // Fallback for legacy builds or if controller matches authCtrl:
            const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
            bool isTargetCaller = false;
            if (g_destMarkerExpectedRet != 0)
            {
                if (retAddr == g_destMarkerExpectedRet)
                    isTargetCaller = true;
            }
            else if (retAddr >= kMinPointer)
            {
                // Confirmation bytes at return site in WorldMapManager destination dispatcher:
                // 48 8B 5C 24 58 48 83 C4 30 5E C3
                // (mov rbx, [rsp+0x58]; add rsp, 0x30; pop rsi; ret)
                static const uint8_t kExpectedRetBytes[11] = {
                    0x48, 0x8B, 0x5C, 0x24, 0x58, 0x48, 0x83, 0xC4, 0x30, 0x5E, 0xC3
                };
                if (memcmp(reinterpret_cast<const void*>(retAddr), kExpectedRetBytes, sizeof(kExpectedRetBytes)) == 0)
                {
                    isTargetCaller = true;
                }
            }

            if (isTargetCaller && coords)
            {
                // Ignore dummy / map-center reset coordinates (e.g. 0.0, 1000.15, 0.0)
                // Real world destination pins have absolute coordinates far from (0, 0).
                if (std::abs(coords[0]) >= 2.0f || std::abs(coords[2]) >= 2.0f)
                {
                    g_destMarkerController.store(controller, std::memory_order_release);
                    uint64_t xy = 0;
                    uint32_t z = 0;
                    memcpy(&xy, coords, 8);
                    memcpy(&z, coords + 2, 4);
                    g_destMarkerXY.store(xy, std::memory_order_release);
                    g_destMarkerZ.store(z, std::memory_order_release);
                    g_destMarkerHasCoords.store(true, std::memory_order_release);

                    static float s_lastLoggedX = 0.0f;
                    static float s_lastLoggedZ = 0.0f;
                    if (std::abs(coords[0] - s_lastLoggedX) > 1.0f || std::abs(coords[2] - s_lastLoggedZ) > 1.0f)
                    {
                        s_lastLoggedX = coords[0];
                        s_lastLoggedZ = coords[2];
                        LOG_OK("teleport: destination marker pin set! ctrl=0x%p coords=(%.2f, %.2f, %.2f)",
                               reinterpret_cast<void*>(controller), coords[0], coords[1], coords[2]);
                    }
                }
            }

            if (oSetDestinationMarker)
            {
                oSetDestinationMarker(controller, coords);
            }
        }


        class ThreadSuspender final
        {
        public:
            bool SuspendOthersAvoiding(uintptr_t rangeStart, size_t rangeLength)
            {
                for (unsigned attempt = 0; attempt < 64; ++attempt)
                {
                    if (!CollectAndSuspend()) return false;
                    bool conflict = false;
                    if (rangeLength != 0)
                    {
                        for (HANDLE thread : handles_)
                        {
                            CONTEXT context{};
                            context.ContextFlags = CONTEXT_CONTROL;
                            if (!GetThreadContext(thread, &context))
                            {
                                conflict = true;
                                break;
                            }
                            const uintptr_t rip = static_cast<uintptr_t>(context.Rip);
                            if (rip >= rangeStart && rip < rangeStart + rangeLength)
                            {
                                conflict = true;
                                break;
                            }
                        }
                    }
                    if (!conflict) return true;
                    ResumeAll();
                    Sleep(1);
                }
                return false;
            }

            ~ThreadSuspender()
            {
                ResumeAll();
            }

        private:
            bool CollectAndSuspend()
            {
                const DWORD processId = GetCurrentProcessId();
                const DWORD currentThreadId = GetCurrentThreadId();
                HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                if (snapshot == INVALID_HANDLE_VALUE) return false;

                THREADENTRY32 entry{ sizeof(entry) };
                if (Thread32First(snapshot, &entry))
                {
                    do
                    {
                        if (entry.th32OwnerProcessID != processId || entry.th32ThreadID == currentThreadId)
                            continue;
                        HANDLE thread = OpenThread(
                            THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                            FALSE, entry.th32ThreadID);
                        if (thread == nullptr)
                        {
                            const DWORD error = GetLastError();
                            if (error == ERROR_INVALID_PARAMETER) continue;
                            CloseHandle(snapshot);
                            ResumeAll();
                            return false;
                        }
                        handles_.push_back(thread);
                    } while (Thread32Next(snapshot, &entry));
                }
                CloseHandle(snapshot);

                for (HANDLE thread : handles_)
                {
                    if (SuspendThread(thread) == static_cast<DWORD>(-1))
                    {
                        ResumeAll();
                        return false;
                    }
                    ++suspendedCount_;
                }
                return true;
            }

            void ResumeAll()
            {
                while (suspendedCount_ != 0)
                {
                    --suspendedCount_;
                    ResumeThread(handles_[suspendedCount_]);
                }
                for (HANDLE thread : handles_)
                    CloseHandle(thread);
                handles_.clear();
            }

            std::vector<HANDLE> handles_;
            size_t suspendedCount_{ 0 };
        };

        void* AllocateNear(uintptr_t target, size_t size)
        {
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            const uintptr_t granularity = info.dwAllocationGranularity;
            const uintptr_t aligned = target & ~(granularity - 1);
            constexpr uintptr_t kMaxDistance = 0x7FFF0000ULL;

            for (uintptr_t distance = 0; distance <= kMaxDistance; distance += granularity)
            {
                const uintptr_t high = aligned + distance;
                if (high >= aligned)
                {
                    if (void* block = VirtualAlloc(reinterpret_cast<void*>(high), size,
                                                   MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
                        return block;
                }
                if (distance != 0 && aligned > distance)
                {
                    const uintptr_t low = aligned - distance;
                    if (void* block = VirtualAlloc(reinterpret_cast<void*>(low), size,
                                                   MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
                        return block;
                }
            }
            return nullptr;
        }

        void AppendBytes(std::vector<uint8_t>& code, std::initializer_list<uint8_t> bytes)
        {
            code.insert(code.end(), bytes.begin(), bytes.end());
        }

        template <typename T>
        void AppendVal(std::vector<uint8_t>& code, T value)
        {
            const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
            code.insert(code.end(), bytes, bytes + sizeof(T));
        }

        bool AppendRel32Jump(std::vector<uint8_t>& code, uintptr_t codeBase, uintptr_t destination)
        {
            const uintptr_t instructionEnd = codeBase + code.size() + 5;
            const auto delta = static_cast<int64_t>(destination) - static_cast<int64_t>(instructionEnd);
            if (delta < (std::numeric_limits<int32_t>::min)() || delta > (std::numeric_limits<int32_t>::max)())
                return false;
            code.push_back(0xE9);
            AppendVal(code, static_cast<int32_t>(delta));
            return true;
        }

        bool PatchTarget(InlineHook& hook, const std::vector<uint8_t>& stubCode, const uint8_t* expectedBytes)
        {
            if (hook.length < 5 || hook.length > hook.original.size() || hook.stub == nullptr)
                return false;
            memcpy(hook.original.data(), reinterpret_cast<const void*>(hook.target), hook.length);
            memcpy(hook.stub, stubCode.data(), stubCode.size());

            const auto delta = static_cast<int64_t>(reinterpret_cast<uintptr_t>(hook.stub)) -
                               static_cast<int64_t>(hook.target + 5);
            if (delta < (std::numeric_limits<int32_t>::min)() || delta > (std::numeric_limits<int32_t>::max)())
                return false;

            ThreadSuspender suspension;
            suspension.SuspendOthersAvoiding(hook.target, hook.length); // Best-effort suspension
            if (memcmp(reinterpret_cast<const void*>(hook.target), expectedBytes, hook.length) != 0)
                return false;

            DWORD oldProtect = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(hook.target), hook.length,
                                PAGE_EXECUTE_READWRITE, &oldProtect))
                return false;

            auto* target = reinterpret_cast<uint8_t*>(hook.target);
            target[0] = 0xE9;
            const auto relative = static_cast<int32_t>(delta);
            memcpy(target + 1, &relative, sizeof(relative));
            std::fill(target + 5, target + hook.length, static_cast<uint8_t>(0x90));
            FlushInstructionCache(GetCurrentProcess(), target, hook.length);
            DWORD ignored = 0;
            VirtualProtect(target, hook.length, oldProtect, &ignored);
            return true;
        }

        bool InstallMarkerHook(uintptr_t target, CandidateSlot& slot)
        {
            static const uint8_t kExpected[7] = { 0xC5, 0xFB, 0x11, 0x02, 0x8B, 0x47, 0x08 };
            InlineHook hook{ target, 7 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 160);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;
            code.push_back(0x9C);                                         // pushfq
            code.push_back(0x51);                                         // push rcx
            AppendBytes(code, { 0x41, 0x53 });                            // push r11
            AppendBytes(code, { 0x49, 0xBB });                            // mov r11, &slot.writer
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.writer));
            AppendBytes(code, { 0x31, 0xC0 });                            // xor eax, eax
            AppendBytes(code, { 0xB9, 0x01, 0x00, 0x00, 0x00 });         // mov ecx, 1
            AppendBytes(code, { 0xF0, 0x41, 0x0F, 0xB1, 0x0B });         // lock cmpxchg [r11], ecx
            const size_t jumpIfBusy = code.size();
            AppendBytes(code, { 0x75, 0x00 });                            // jne busyReplay
            AppendBytes(code, { 0x41, 0x5B });                            // pop r11
            code.push_back(0x59);                                         // pop rcx
            code.push_back(0x9D);                                         // popfq
            AppendBytes(code, { 0x48, 0x8B, 0x07 });                      // mov rax, [rdi]
            AppendBytes(code, { 0x48, 0xA3 });                            // mov [abs], rax
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.xyBits));
            AppendBytes(code, { 0x8B, 0x47, 0x08 });                      // mov eax, [rdi+8]
            code.push_back(0xA3);                                         // mov [abs], eax
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.zBits));
            code.push_back(0x50);                                         // push rax
            AppendBytes(code, { 0xB8, 0x01, 0x00, 0x00, 0x00 });         // mov eax, 1
            code.push_back(0xA3);                                         // mov [abs], eax
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.valid));
            AppendBytes(code, { 0x48, 0xB8 });                            // mov rax, &slot.seq
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.seq));
            AppendBytes(code, { 0xF0, 0x48, 0xFF, 0x00 });                // lock inc qword ptr [rax]
            AppendBytes(code, { 0x48, 0xB8 });                            // mov rax, &slot.writer
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.writer));
            AppendBytes(code, { 0xC7, 0x00, 0x00, 0x00, 0x00, 0x00 });   // mov dword ptr [rax], 0
            code.push_back(0x58);                                         // pop rax
            AppendBytes(code, { 0xC5, 0xFB, 0x11, 0x02 });                // original store XY
            AppendBytes(code, { 0x8B, 0x47, 0x08 });                      // original load Z
            if (!AppendRel32Jump(code, stubBase, target + hook.length))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }

            const size_t busyReplay = code.size();
            AppendBytes(code, { 0x41, 0x5B });                            // pop r11
            code.push_back(0x59);                                         // pop rcx
            code.push_back(0x9D);                                         // popfq
            AppendBytes(code, { 0xC5, 0xFB, 0x11, 0x02 });                // original store XY
            AppendBytes(code, { 0x8B, 0x47, 0x08 });                      // original load Z
            if (!AppendRel32Jump(code, stubBase, target + hook.length))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }

            const auto busyDelta = static_cast<int64_t>(busyReplay) - static_cast<int64_t>(jumpIfBusy + 2);
            if (busyDelta < (std::numeric_limits<int8_t>::min)() || busyDelta > (std::numeric_limits<int8_t>::max)())
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            code[jumpIfBusy + 1] = static_cast<uint8_t>(static_cast<int8_t>(busyDelta));

            if (!PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }



        bool InstallMarkerPlayerHook(uintptr_t target)
        {
            static const uint8_t kExpected[8] = { 0xC5, 0xF8, 0x11, 0x88, 0xB0, 0x01, 0x00, 0x00 };
            InlineHook hook{ target, 8 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 128);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;
            AppendBytes(code, { 0x48, 0xA3 });                            // mov [abs], rax
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_markerPlayer));
            AppendBytes(code, { 0xC5, 0xF8, 0x11, 0x88, 0xB0, 0x01, 0x00, 0x00 }); // original
            if (!AppendRel32Jump(code, stubBase, target + hook.length) ||
                !PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }

        bool InstallMarkerProtectionHook(uintptr_t target)
        {
            static const uint8_t kExpected[7] = { 0x48, 0x8B, 0x46, 0x08, 0x48, 0x89, 0xF1 };
            InlineHook hook{ target, 7 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 160);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;
            code.push_back(0x9C);                                         // pushfq
            AppendBytes(code, { 0x48, 0xA1 });                            // mov rax, [abs]
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_markerProtectFlag));
            AppendBytes(code, { 0x48, 0x85, 0xC0 });                      // test rax, rax
            const size_t jumpIfOff = code.size();
            AppendBytes(code, { 0x74, 0x00 });                            // jz replay
            AppendBytes(code, { 0x80, 0x3E, 0x00 });                      // cmp byte ptr [rsi], 0
            const size_t jumpIfBusy = code.size();
            AppendBytes(code, { 0x75, 0x00 });                            // jne replay
            AppendBytes(code, { 0x48, 0x8B, 0x46, 0x18 });                // mov rax, [rsi+18]
            AppendBytes(code, { 0x48, 0x89, 0x46, 0x08 });                // mov [rsi+8], rax
            const size_t replay = code.size();
            code[jumpIfOff + 1] = static_cast<uint8_t>(replay - (jumpIfOff + 2));
            code[jumpIfBusy + 1] = static_cast<uint8_t>(replay - (jumpIfBusy + 2));
            code.push_back(0x9D);                                         // popfq
            AppendBytes(code, { 0x48, 0x8B, 0x46, 0x08 });                // original: mov rax, [rsi+8]
            AppendBytes(code, { 0x48, 0x89, 0xF1 });                      // original: mov rcx, rsi
            if (!AppendRel32Jump(code, stubBase, target + hook.length) ||
                !PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }

        bool InstallAuthoritativeSetPinHook(uintptr_t target)
        {
            // Crimson Bridge 1.0.0.3999 (2.07): the clicked-coordinate field moved (+0x5B0 on 2.04-2.06, +0x798 now).
            // The field offset is read from the game's own `vmovups xmm0, [rdi+disp32]`, so the pattern wildcards it.
            uint8_t kExpected[16] = {
                0xC5, 0xF8, 0x10, 0x87, 0xB0, 0x05, 0x00, 0x00,
                0xC5, 0xF8, 0x11, 0x83, 0xF8, 0x01, 0x00, 0x00
            };
            InlineHook hook{ target, 16 };
            const auto* tb = reinterpret_cast<const uint8_t*>(target);
            if (memcmp(tb, kExpected, 4) != 0 || memcmp(tb + 8, kExpected + 8, 8) != 0 || tb[6] != 0 || tb[7] != 0)
                return false;
            memcpy(kExpected + 4, tb + 4, 4);
            uint32_t fieldOff = 0; memcpy(&fieldOff, tb + 4, 4);
            const uint32_t fieldOffZ = fieldOff + 8;

            hook.stub = AllocateNear(target, 160);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;

            // pushfq, push rax, push rcx, push rdx
            code.push_back(0x9C);
            code.push_back(0x50);
            code.push_back(0x51);
            code.push_back(0x52);

            // mov rax, rbx (authoritative destination marker controller)
            AppendBytes(code, { 0x48, 0x89, 0xD8 });

            // mov rcx, &g_destMarkerController; mov [rcx], rax
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerController));
            AppendBytes(code, { 0x48, 0x89, 0x01 });

            // mov rax, [rdi + 0x5F0] (X, Y floats)
            AppendBytes(code, { 0x48, 0x8B, 0x87 }); AppendVal(code, fieldOff);

            // mov rcx, &g_destMarkerXY; mov [rcx], rax
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerXY));
            AppendBytes(code, { 0x48, 0x89, 0x01 });

            // mov eax, [rdi + 0x5F8] (Z float)
            AppendBytes(code, { 0x8B, 0x87 }); AppendVal(code, fieldOffZ);

            // mov rcx, &g_destMarkerZ; mov [rcx], eax
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerZ));
            AppendBytes(code, { 0x89, 0x01 });

            // mov rcx, &g_destMarkerHasCoords; mov byte ptr [rcx], 1
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerHasCoords));
            AppendBytes(code, { 0xC6, 0x01, 0x01 });

            // mov rcx, &g_destMarkerPinLogged; mov byte ptr [rcx], 1
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerPinLogged));
            AppendBytes(code, { 0xC6, 0x01, 0x01 });

            // pop rdx, pop rcx, pop rax, popfq
            code.push_back(0x5A);
            code.push_back(0x59);
            code.push_back(0x58);
            code.push_back(0x9D);

            // original instructions:
            // vmovups xmm0, [rdi + 0x5F0]
            AppendBytes(code, { 0xC5, 0xF8, 0x10, 0x87 }); AppendVal(code, fieldOff);
            // vmovups [rbx + 0x1F8], xmm0
            AppendBytes(code, { 0xC5, 0xF8, 0x11, 0x83, 0xF8, 0x01, 0x00, 0x00 });

            if (!AppendRel32Jump(code, stubBase, target + hook.length) ||
                !PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }

        bool InstallAuthoritativeClearPinHook(uintptr_t target)
        {
            static const uint8_t kExpected[16] = {
                0x66, 0xC7, 0x87, 0xED, 0x01, 0x00, 0x00, 0x00, 0x03,
                0xC6, 0x87, 0xEF, 0x01, 0x00, 0x00, 0x00
            };
            InlineHook hook{ target, 16 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 128);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;

            // pushfq, push rax, push rcx
            code.push_back(0x9C);
            code.push_back(0x50);
            code.push_back(0x51);

            // mov rcx, &g_destMarkerController; mov qword ptr [rcx], 0
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerController));
            AppendBytes(code, { 0x48, 0xC7, 0x01, 0x00, 0x00, 0x00, 0x00 });

            // mov rcx, &g_destMarkerHasCoords; mov byte ptr [rcx], 0
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerHasCoords));
            AppendBytes(code, { 0xC6, 0x01, 0x00 });

            // mov rcx, &g_destMarkerClearLogged; mov byte ptr [rcx], 1
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerClearLogged));
            AppendBytes(code, { 0xC6, 0x01, 0x01 });

            // pop rcx, pop rax, popfq
            code.push_back(0x59);
            code.push_back(0x58);
            code.push_back(0x9D);

            // original instructions:
            // mov word ptr [rdi + 0x1ED], 0x300
            AppendBytes(code, { 0x66, 0xC7, 0x87, 0xED, 0x01, 0x00, 0x00, 0x00, 0x03 });
            // mov byte ptr [rdi + 0x1EF], 0
            AppendBytes(code, { 0xC6, 0x87, 0xEF, 0x01, 0x00, 0x00, 0x00 });

            if (!AppendRel32Jump(code, stubBase, target + hook.length) ||
                !PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }

        void RemoveMarkerHooks()
        {
            mem::RemoveHook(&g_setDestMarkerTarget);
            g_destMarkerController.store(0, std::memory_order_relaxed);
            g_destMarkerHasCoords.store(false, std::memory_order_relaxed);
            g_authoritativeHooksInstalled = false;

            for (auto it = g_markerHooks.rbegin(); it != g_markerHooks.rend(); ++it)
            {
                ThreadSuspender suspension;
                if (!suspension.SuspendOthersAvoiding(it->target, it->length))
                    continue;
                auto* target = reinterpret_cast<uint8_t*>(it->target);
                int32_t relative = 0;
                if (target[0] != 0xE9) continue;
                memcpy(&relative, target + 1, sizeof(relative));
                if (it->target + 5 + relative != reinterpret_cast<uintptr_t>(it->stub))
                    continue;

                DWORD oldProtect = 0;
                if (VirtualProtect(reinterpret_cast<void*>(it->target), it->length,
                                   PAGE_EXECUTE_READWRITE, &oldProtect))
                {
                    memcpy(reinterpret_cast<void*>(it->target), it->original.data(), it->length);
                    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(it->target), it->length);
                    DWORD ignored = 0;
                    VirtualProtect(reinterpret_cast<void*>(it->target), it->length, oldProtect, &ignored);
                }
                it->stub = nullptr;   // Crimson Bridge: stub stays allocated - a thread may still be inside it
            }
            g_markerHooks.clear();
        }

        void ServiceProtectionExpiry()
        {
            const uint64_t deadline = g_markerProtectDeadline.load(std::memory_order_relaxed);
            if (deadline != 0 && GetTickCount64() >= deadline)
            {
                g_markerProtectFlag.store(0, std::memory_order_release);
                g_markerProtectDeadline.store(0, std::memory_order_relaxed);
            }

            if (g_destMarkerPinLogged.exchange(0, std::memory_order_acq_rel) != 0)
            {
                float x = 0.0f, y = 0.0f, z = 0.0f;
                uint64_t xy = g_destMarkerXY.load(std::memory_order_acquire);
                uint32_t zBits = g_destMarkerZ.load(std::memory_order_acquire);
                memcpy(&x, &xy, 4);
                memcpy(&y, reinterpret_cast<const char*>(&xy) + 4, 4);
                memcpy(&z, &zBits, 4);
                const uintptr_t ctrl = g_destMarkerController.load(std::memory_order_acquire);
                LOG_OK("teleport: destination marker pin set (authoritative)! ctrl=0x%p coords=(%.2f, %.2f, %.2f)",
                       reinterpret_cast<void*>(ctrl), x, y, z);
            }

            if (g_destMarkerClearLogged.exchange(0, std::memory_order_acq_rel) != 0)
            {
                LOG_INFO("teleport: destination marker pin cleared.");
            }
        }

        bool InitMarkerSubsystem()
        {
            g_markerReady = false;
            g_markerProtectionReady = false;
            g_authoritativeHooksInstalled = false;
            g_markerProtectDeadline.store(0, std::memory_order_relaxed);
            g_markerPlayer.store(0, std::memory_order_relaxed);
            g_markerProtectFlag.store(0, std::memory_order_relaxed);
            g_protectionStartTime.store(0, std::memory_order_relaxed);
            g_markerCachedCandidate = -1;
            g_destMarkerController.store(0, std::memory_order_relaxed);
            g_destMarkerHasCoords.store(false, std::memory_order_relaxed);
            g_destMarkerPinLogged.store(0, std::memory_order_relaxed);
            g_destMarkerClearLogged.store(0, std::memory_order_relaxed);
            g_destMarkerExpectedRet = 0;
            g_markerOriginAddress = 0;

            for (auto& slot : g_markerCandidates)
            {
                slot.writer.store(0, std::memory_order_relaxed);
                slot.valid.store(0, std::memory_order_relaxed);
            }

            // 0. Resolve Destination Marker UI Global (authoritative map waypoint read from UI state)
            g_markerDestinationGlobal = 0;
            const auto destinationRefs = mem::FindAllMatches(kSig_DestinationMarker_GlobalRef, 2);
            if (!destinationRefs.empty())
            {
                g_markerDestinationGlobal = mem::ResolveRipAt(destinationRefs.front(), 7);
                LOG_OK("teleport: destination marker UI global resolved to 0x%p (from %s).",
                       reinterpret_cast<void*>(g_markerDestinationGlobal), kSig_DestinationMarker_GlobalRef);
            }

            // 1. Install Authoritative Destination Marker Set Hook (sub_14374FA00)
            const uintptr_t authSetPin = mem::FindPattern(kSig_Authoritative_SetPin);
            if (authSetPin)
            {
                if (InstallAuthoritativeSetPinHook(authSetPin))
                {
                    g_authoritativeHooksInstalled = true;
                    LOG_OK("teleport: authoritative destination pin setter hooked @ 0x%p.",
                           reinterpret_cast<void*>(authSetPin));
                }
                else
                {
                    LOG_WARN("teleport: authoritative destination pin setter hook failed.");
                }
            }

            // 1. Resolve Destination Marker Dispatcher to identify the specific return address
            const uintptr_t dispMatch = mem::FindPattern(kSig_SetDestinationMarker_Dispatcher);
            if (dispMatch)
            {
                // In dispatcher: C6 44 24 28 0C FF 90 48 05 00 00 48 85 C0 0F 84 ?? ?? ?? ?? 48 8B D6 48 8B C8 E8
                // Offset of E8 (call 0xd63c90) is +26. Return address is +26 + 5 = +31 (0x1F).
                g_destMarkerExpectedRet = dispMatch + 31;
                LOG_OK("teleport: destination marker dispatcher resolved (call at 0x%p, expectedRet=0x%p).",
                       reinterpret_cast<void*>(dispMatch + 26), reinterpret_cast<void*>(g_destMarkerExpectedRet));
            }
            else
            {
                LOG_WARN("teleport: destination marker dispatcher signature not found.");
            }

            // 2. Hook SetDestinationMarker (sub_140D63C90)
            if (!mem::InstallHook("teleport: destination-marker-setter", kSig_SetDestinationMarker_Fn,
                                  "native destination marker hook failed",
                                  &hkSetDestinationMarker, &oSetDestinationMarker, &g_setDestMarkerTarget))
            {
                mem::InstallHook("teleport: destination-marker-setter legacy", kSig_SetDestinationMarker_Legacy,
                                 "legacy native destination marker hook failed",
                                 &hkSetDestinationMarker, &oSetDestinationMarker, &g_setDestMarkerTarget);
            }

            // 3. Resolve marker origins for candidate fallback
            const auto origins = mem::FindAllMatches(kSig_MarkerOriginPrefix, 64);
            if (!origins.empty())
            {
                std::unordered_map<uintptr_t, size_t> originVotes;
                for (const uintptr_t hit : origins)
                {
                    int32_t displacement = 0;
                    memcpy(&displacement, reinterpret_cast<const void*>(hit + 4), sizeof(displacement));
                    const uintptr_t resolved = hit + 8 + displacement;
                    if (resolved >= kMinPointer)
                    {
                        originVotes[resolved]++;
                    }
                }

                uintptr_t origin = 0;
                size_t maxVotes = 0;
                for (const auto& [cand, count] : originVotes)
                {
                    if (count > maxVotes)
                    {
                        maxVotes = count;
                        origin = cand;
                    }
                }
                g_markerOriginAddress = origin;
                if (g_markerOriginAddress)
                {
                    LOG_OK("teleport: marker origin address resolved to 0x%p (%zu votes).",
                           reinterpret_cast<void*>(g_markerOriginAddress), maxVotes);
                }
            }

            // 4. Install candidate inline hooks
            const auto players = mem::FindAllMatches(kSig_MarkerPlayer, 2);
            const auto markers = mem::FindAllMatches(kSig_MarkerPattern, 16);
            const auto protections = mem::FindAllMatches(kSig_MarkerProtection, 2);

            if (players.size() == 1)
            {
                if (!InstallMarkerPlayerHook(players.front() + 3))
                    LOG_WARN("teleport: marker player hook failed (fallback to move-owner).");
            }

            size_t installedHooks = 0;
            for (size_t i = 0; i < markers.size(); ++i)
            {
                if (InstallMarkerHook(markers[i] + 4, g_markerCandidates[i]))
                {
                    ++installedHooks;
                }
                else
                {
                    LOG_WARN("teleport: marker hook index %zu skipped (best-effort).", i);
                }
            }

            if (protections.size() == 1)
                g_markerProtectionReady = InstallMarkerProtectionHook(protections.front());

            g_markerReady = (g_markerDestinationGlobal != 0 || g_authoritativeHooksInstalled || g_setDestMarkerTarget != nullptr || installedHooks > 0);
            LOG_OK("teleport: map marker teleport subsystem initialized (destUI=0x%p, authHooks=%s, destMarkerHook=%s, hooks=%zu/%zu, ready=%s).",
                   reinterpret_cast<void*>(g_markerDestinationGlobal),
                   g_authoritativeHooksInstalled ? "yes" : "no",
                   g_setDestMarkerTarget ? "yes" : "no",
                   installedHooks, markers.size(),
                   g_markerReady ? "yes" : "no");
            return g_markerReady;
        }

        bool FiniteCoordinate(const Vec3& value)
        {
            if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
                return false;
            if (std::abs(value.x) > kMarker_CoordLimit || std::abs(value.y) > kMarker_CoordLimit ||
                std::abs(value.z) > kMarker_CoordLimit)
                return false;
            return true;
        }

        bool ValidMarker(const Vec3& value)
        {
            return FiniteCoordinate(value) && (value.x != 0.0f || value.y != 0.0f || value.z != 0.0f);
        }

        bool ReadMarkerCandidate(size_t index, Vec3& value, uint64_t& outSeq)
        {
            if (index >= g_markerCandidates.size()) return false;
            CandidateSlot& slot = g_markerCandidates[index];
            uint32_t expected = 0;
            if (!slot.writer.compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed))
                return false;
            const bool valid = (slot.valid.load(std::memory_order_relaxed) != 0);
            const uint64_t xy = slot.xyBits.load(std::memory_order_relaxed);
            const uint32_t z = slot.zBits.load(std::memory_order_relaxed);
            outSeq = slot.seq.load(std::memory_order_relaxed);
            slot.writer.store(0, std::memory_order_release);
            if (!valid) return false;
            memcpy(&value.x, &xy, sizeof(xy));
            memcpy(&value.z, &z, sizeof(z));
            return ValidMarker(value);
        }

        bool FindActiveMarker(Vec3& marker)
        {
            if (g_markerDestinationGlobal != 0)
            {
                MapMarkerPosition current{};
                if (ReadCurrentMapMarker(g_markerDestinationGlobal, &ReadMarkerPointer,
                                         &ReadMarkerPosition, current))
                {
                    marker = { current.x, current.y, current.z };
                    return true;
                }
            }

            const uintptr_t ctrl = g_destMarkerController.load(std::memory_order_acquire);
            if (ctrl >= kMinPointer)
            {
                uint8_t active = 0;
                const bool hasActiveFlag = (Read8(ctrl + kOff_DestMarker_Active, &active) && active != 0);
                const bool hasCoords = g_destMarkerHasCoords.load(std::memory_order_acquire);
                if (hasActiveFlag || hasCoords)
                {
                    if (hasCoords)
                    {
                        uint64_t xy = g_destMarkerXY.load(std::memory_order_acquire);
                        uint32_t zBits = g_destMarkerZ.load(std::memory_order_acquire);
                        memcpy(&marker.x, &xy, 8);
                        memcpy(&marker.z, &zBits, 4);
                        if (ValidMarker(marker) && (std::abs(marker.x) >= 2.0f || std::abs(marker.z) >= 2.0f))
                            return true;
                    }
                    float x = 0.0f, y = 0.0f, z = 0.0f;
                    if (ReadFloat(ctrl + kOff_DestMarker_Coord3D, &x) &&
                        ReadFloat(ctrl + kOff_DestMarker_Coord3D + 4, &y) &&
                        ReadFloat(ctrl + kOff_DestMarker_Coord3D + 8, &z))
                    {
                        Vec3 v{ x, y, z };
                        if (ValidMarker(v) && (std::abs(v.x) >= 2.0f || std::abs(v.z) >= 2.0f))
                        {
                            marker = v;
                            return true;
                        }
                    }
                    if (ReadFloat(ctrl + kOff_DestMarker_X, &x) &&
                        ReadFloat(ctrl + kOff_DestMarker_Y, &y) &&
                        ReadFloat(ctrl + kOff_DestMarker_Z, &z))
                    {
                        Vec3 v{ x, y, z };
                        if (ValidMarker(v) && (std::abs(v.x) >= 2.0f || std::abs(v.z) >= 2.0f))
                        {
                            marker = v;
                            return true;
                        }
                    }
                }
            }
            else if (g_destMarkerHasCoords.load(std::memory_order_acquire))
            {
                uint64_t xy = g_destMarkerXY.load(std::memory_order_acquire);
                uint32_t zBits = g_destMarkerZ.load(std::memory_order_acquire);
                memcpy(&marker.x, &xy, 8);
                memcpy(&marker.z, &zBits, 4);
                if (ValidMarker(marker) && (std::abs(marker.x) >= 2.0f || std::abs(marker.z) >= 2.0f))
                    return true;
            }

            // Candidate fallback (navigation route capture)
            uint64_t bestSeq = 0;
            Vec3 bestMarker{};
            bool found = false;

            for (size_t i = 0; i < g_markerCandidates.size(); ++i)
            {
                Vec3 cand{};
                uint64_t seq = 0;
                if (ReadMarkerCandidate(i, cand, seq))
                {
                    if (!found || seq >= bestSeq)
                    {
                        bestSeq = seq;
                        bestMarker = cand;
                        found = true;
                    }
                }
            }
            if (found)
            {
                marker = bestMarker;
                return true;
            }
            return false;
        }

        void ClearActiveMarker()
        {
            for (auto& slot : g_markerCandidates)
            {
                slot.valid.store(0, std::memory_order_relaxed);
                slot.xyBits.store(0, std::memory_order_relaxed);
                slot.zBits.store(0, std::memory_order_relaxed);
            }
        }

        // Calls a data-table resolver (game thread only - it lazy-loads the
        // row from the data table on first touch).
        // 3840+: the scene table is a lazy table; tables.cpp keeps every row loaded - this stands in for the old resolver.
        // Its manager only exists once the game has loaded its data, so the global is looked up on use, not only at install.
        uintptr_t __fastcall LazySceneRow(uint32_t*, uint32_t key);
        void LazySceneFill()
        {
            if (!g_registryGlobal && g_sceneResolver == &LazySceneRow) g_registryGlobal = ::wb::tbl_compat_global("levelgimmicksceneobjectinfo");
        }
        uintptr_t __fastcall LazySceneRow(uint32_t*, uint32_t key)
        {
            LazySceneFill();
            uintptr_t reg = 0, rows = 0, row = 0; uint32_t cnt = 0;
            if (!g_registryGlobal || !ReadPtr(g_registryGlobal, &reg) || !Read32(reg + 8, &cnt) || key >= cnt) return 0;
            if (!ReadPtr(reg + 0x58, &rows) || !ReadPtr(rows + 8ull * key, &row)) return 0;
            return row;
        }

        uintptr_t CallTableResolver(TableResolve_t fn, uint32_t key)
        {
            if (!fn) return 0;
            __try { return fn(&key, key); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
        }

        uintptr_t Registry()
        {
            LazySceneFill();
            uintptr_t r = 0;
            if (g_registryGlobal && ReadPtr(g_registryGlobal, &r) && r >= kMinPointer) return r;
            return 0;
        }

        // The gimmick object's first std::string (inline or heap) is the node's
        // sector key - the cheap per-node label for the POI browser.
        std::string ReadNodeLabel(uintptr_t gimmick)
        {
            if (gimmick < kMinPointer) return std::string();
            char buf[80];
            uintptr_t p = 0;
            if (ReadPtr(gimmick, &p) && ReadCString(p, buf, sizeof(buf))) return std::string(buf);
            if (ReadCString(gimmick, buf, sizeof(buf))) return std::string(buf);
            return std::string();
        }

        // --- Named area boxes (FieldLevelNameTableInfo) ---------------------

        // Level names that are streaming/technical chunks, not places.
        bool IsNoiseAreaName(const char* s)
        {
            static const char* kSkip[] = {
                "sector_", "fx_", "TerrainHeight_", "RoadLevel", "ExportRoadLevel",
                "TwoLaneTrafficLight", "GameRoadLevel",
            };
            for (const char* p : kSkip)
                if (strncmp(s, p, strlen(p)) == 0) return true;
            return false;
        }

        // Builds the global list of named area boxes. Game thread only.
        void BuildAreaBoxes()
        {
            if (g_areaBoxesBuilt) return;
            g_areaBoxesBuilt = true; // one attempt; partial results are fine
            if (!g_lvlResolver || !g_lvlRegistryGlobal) return;

            uintptr_t reg = 0;
            if (!ReadPtr(g_lvlRegistryGlobal, &reg) || reg < kMinPointer) return;
            uint32_t fieldCount = 0;
            if (!Read32(reg + kOff_Registry_SceneCount, &fieldCount) ||
                fieldCount == 0 || fieldCount > 4096)
                return;

            for (uint32_t f = 0; f < fieldCount; ++f)
            {
                const uintptr_t row = CallTableResolver(g_lvlResolver, f);
                if (row < kMinPointer) continue;

                uint32_t buckets = 0, size = 0;
                if (!Read32(row + kOff_LvlRow_BucketCount, &buckets) ||
                    !Read32(row + kOff_LvlRow_Size, &size))
                    continue;
                if (buckets == 0 || buckets > 100000 || size == 0 || size > 1000000)
                    continue;
                uintptr_t bArr = 0, eArr = 0;
                if (!ReadPtr(row + kOff_LvlRow_Buckets, &bArr) || bArr < kMinPointer) continue;
                if (!ReadPtr(row + kOff_LvlRow_Entries, &eArr) || eArr < kMinPointer) continue;

                for (uint32_t b = 0; b < buckets; ++b)
                {
                    const uintptr_t bucket = bArr + kLvlBucket_Stride * b;
                    uint32_t n = 0;
                    if (!Read32(bucket, &n) || n == 0 || n > 31) continue;
                    for (uint32_t k = 0; k < n; ++k)
                    {
                        uint32_t idx = 0;
                        if (!Read32(bucket + kOff_LvlBucket_Pairs + 8ull * k + 4, &idx)) continue;
                        uintptr_t e = 0;
                        if (!ReadPtr(eArr + 8ull * idx, &e) || e < kMinPointer) continue;

                        uint8_t isSector = 0;
                        if (!Read8(e + kOff_LvlEntry_IsSector, &isSector) || isSector) continue;

                        char name[96];
                        if (!ReadEngineString(e + kOff_LvlEntry_Name, name, sizeof(name))) continue;
                        if (IsNoiseAreaName(name)) continue;

                        float box[6];
                        bool ok = ReadVec3(e + kOff_LvlEntry_Box, box) &&
                                  ReadVec3(e + kOff_LvlEntry_Box + 12, box + 3);
                        if (!ok) continue;
                        bool sane = true;
                        for (float v : box) if (!(v > -200000.0f && v < 200000.0f)) { sane = false; break; }
                        if (!sane || box[0] > box[3] || box[1] > box[4] || box[2] > box[5]) continue;

                        AreaBox ab;
                        ab.mn[0] = box[0]; ab.mn[1] = box[1]; ab.mn[2] = box[2];
                        ab.mx[0] = box[3]; ab.mx[1] = box[4]; ab.mx[2] = box[5];
                        ab.name  = name;
                        g_areaBoxes.push_back(std::move(ab));
                    }
                }
            }
        }

        // Smallest named box containing (x,z), with some vertical slack - the
        // game's own area name for a position.
        const AreaBox* AreaAt(float x, float y, float z)
        {
            const AreaBox* best = nullptr;
            float bestArea = 3.4e38f;
            for (const AreaBox& b : g_areaBoxes)
            {
                if (x < b.mn[0] || x > b.mx[0] || z < b.mn[2] || z > b.mx[2]) continue;
                if (y < b.mn[1] - 64.0f || y > b.mx[1] + 64.0f) continue;
                const float area = (b.mx[0] - b.mn[0]) * (b.mx[2] - b.mn[2]);
                if (area < bestArea) { bestArea = area; best = &b; }
            }
            return best;
        }

        // --- Curated fast-travel menu -----------------------------------------
        // The engine exposes ~150 gimmick scenes and 15k+ nodes (chests, ore
        // veins, quest bells, ...); most are noise. This table is a manual
        // allowlist built from a live raw-string dump: only a scene whose
        // _stringKey appears here is shown at all, and several raw scenes can
        // fold into one merged menu category. Every raw scene key must match
        // the engine's string EXACTLY - a game update that renames one
        // silently drops that scene from the menu until this table is
        // updated to match.
        enum class LabelMode
        {
            RegionMiddle,    // raw "<x>_<Tok>_<digits>" -> "{Region} #n" (per-region counter)
            RegionSuffix,    // raw "..._<Tok>" (last token) -> "{Region} {noun} #n" (per-region counter)
            RegionPrefix,    // raw "{prefix}<Tok>[_digits]" -> "{Region|token} {noun} #n" (per-token counter)
            LastToken,       // raw's last '_'-token, renamed via kBellRenames, no index
            Sequential,      // "{labelBase} #n", plain running counter, raw content ignored
            PerSceneName,    // fixed sceneName; "#n" appended only if the scene has >1 node
            RawPassthrough,  // keep whatever label the existing box/gimmick read already produced
        };

        struct SceneRule
        {
            const char* rawKey;     // exact scene _stringKey to match
            const char* category;   // destination (possibly merged) menu category
            LabelMode   mode;
            const char* noun;       // RegionSuffix / RegionPrefix: trailing word ("Artifact", "Boss")
            const char* prefix;     // RegionPrefix: literal prefix before the token ("BossRematch_")
            const char* sceneName;  // PerSceneName: this scene's fixed label ("Mine Fortress")
            const char* labelBase;  // Sequential: per-node prefix (defaults to `category` if null)
        };

        constexpr SceneRule kSceneRules[] = {
            { "AbyssRuins_Field",                        "Abyss Nexus (Land)",   LabelMode::RegionMiddle, nullptr,    nullptr,        nullptr,            nullptr },
            { "AbyssRuins_AbyssIsland",                  "Abyss Nexus (Abyss)",  LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Nexus" },
            { "AbyssBridge_AbyssIsland",                 "Abyss Nexus (Abyss)",  LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Nexus" },
            { "AbyssGate",                                "Abyss Gate",           LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Gate" },
            { "Puzzle_StandStone",                        "Abyss Cresset",        LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Cresset" },
            { "Adventure_StandStone",                     "Abyss Cresset",        LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Cresset" },
            { "Challenge_Sealed_Artifact",                "Sealed Artifact",      LabelMode::RegionSuffix, "Artifact", nullptr,        nullptr,            nullptr },
            { "Quest_Bell",                               "Bells",                LabelMode::LastToken,    nullptr,    nullptr,        nullptr,            nullptr },
            { "Visione_Chip_Boss",                        "Boss Rematch",         LabelMode::RegionPrefix, "Boss",     "BossRematch_", nullptr,            nullptr },
            { "Vision_Chip",                              "Vision Memories",      LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Memory" },
            { "Vision_Chip_Sector",                       "Vision Memories",      LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Memory" },
            { "TreasureBox",                              "Treasure Box",         LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Treasure Box" },
            { "TreasureBox_Sector",                       "Treasure Box",         LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Treasure Box" },
            { "Neut_ATAG_Tunnel_Common",                  "A.T.A.G. Repair Shop", LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Repair Shop" },
            { "Neut_ATAG_Tunnel_Defence",                 "A.T.A.G. Repair Shop", LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Repair Shop" },
            { "Neut_ATAG_Tunnel_Tutorial",                "A.T.A.G. Repair Shop", LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Repair Shop" },
            { "Marni_Teleportation_Gate_MineFortress",    "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Mine Fortress",    nullptr },
            { "Marni_Teleportation_Gate_MarniLab",        "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Marni Lab",        nullptr },
            { "Marni_Teleportation_Gate_BarrierFortress", "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Barrier Fortress", nullptr },
            { "Marni_Teleportation_Gate_SecretBase",      "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Secret Base",      nullptr },
            { "Marni_Teleportation_Gate_MarniMansion",    "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Marni Mansion",    nullptr },
            { "Shop",                                     "Shop",                 LabelMode::RawPassthrough, nullptr, nullptr,        nullptr,            nullptr },

            // Resources - many level-index/variant scenes merge into one material.
            { "MineBlueStone_01", "Azurite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Azurite Mine" },
            { "MineBlueStone_03", "Azurite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Azurite Mine" },
            { "MineBlueStone_04", "Azurite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Azurite Mine" },
            { "MineCopper_01", "Copper Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Copper Mine" },
            { "MineCopper_03", "Copper Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Copper Mine" },
            { "MineCopper_04", "Copper Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Copper Mine" },
            { "MineDiamond_01", "Diamond Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Diamond Mine" },
            { "MineDiamond_02", "Diamond Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Diamond Mine" },
            { "MineDiamond_04", "Diamond Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Diamond Mine" },
            { "MineGreenstone_01", "Epidote Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Epidote Mine" },
            { "MineGreenstone_02", "Epidote Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Epidote Mine" },
            { "MineGreenstone_04", "Epidote Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Epidote Mine" },
            { "MineIron_01", "Iron Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Iron Mine" },
            { "MineIron_02", "Iron Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Iron Mine" },
            { "MineIron_04", "Iron Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Iron Mine" },
            { "MineRedstone_01", "Bloodstone Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bloodstone Mine" },
            { "MineRedstone_04", "Bloodstone Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bloodstone Mine" },
            { "MineRuby_01", "Garnet Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Garnet Mine" },
            { "MineRuby_02", "Garnet Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Garnet Mine" },
            { "MineRuby_04", "Garnet Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Garnet Mine" },
            { "MineWhitestone_01", "Scolecite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Scolecite Mine" },
            { "MineWhitestone_02", "Scolecite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Scolecite Mine" },
            { "MineWhitestone_04", "Scolecite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Scolecite Mine" },
            { "MineBismuth_01", "Bismuth Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bismuth Mine" },
            { "MineBismuth_02", "Bismuth Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bismuth Mine" },
            { "MineBismuth_04", "Bismuth Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bismuth Mine" },
            { "SulfurStone_01", "Sulfur Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Sulfur Mine" },
            { "SulfurStone_02", "Sulfur Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Sulfur Mine" },
            { "SulfurStone_03", "Sulfur Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Sulfur Mine" },
            { "SulfurStone_04", "Sulfur Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Sulfur Mine" },
            { "Mercury",  "Mercury",      LabelMode::Sequential, nullptr, nullptr, nullptr, "Mercury" },
            { "Rubber",   "Rubber",       LabelMode::Sequential, nullptr, nullptr, nullptr, "Rubber" },
            { "Jijeongta_leaf", "Palmar Leaf",  LabelMode::Sequential, nullptr, nullptr, nullptr, "Palmar Leaf" },
            { "Opuntia",  "Prickly Pear", LabelMode::Sequential, nullptr, nullptr, nullptr, "Prickly Pear" },
            { "Chaya",    "Chaya",        LabelMode::Sequential, nullptr, nullptr, nullptr, "Chaya" },
            { "Ensete",   "Enset",        LabelMode::Sequential, nullptr, nullptr, nullptr, "Enset" },
            { "Chlorella","Green Algae",  LabelMode::Sequential, nullptr, nullptr, nullptr, "Green Algae" },
            { "Dulse",    "Red Seaweed",  LabelMode::Sequential, nullptr, nullptr, nullptr, "Red Seaweed" },
            { "Amaranth", "Amaranth",     LabelMode::Sequential, nullptr, nullptr, nullptr, "Amaranth" },
            { "Taro",     "Taro",         LabelMode::Sequential, nullptr, nullptr, nullptr, "Taro" },

            { "Vein_Minerals_South_Gold_Levelindex_01", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_South_Gold_Levelindex_04", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_South_Gold_Levelindex_05", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_South_Gold_Levelindex_10", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_North_Gold_Levelindex_02", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_North_Gold_Levelindex_03", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_06", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_07", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_08", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_09", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_11", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_North_Silver_Levelindex_61", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_62", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_63", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_64", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_65", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_66", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_68", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_69", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_70", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_Desert_Silver_Levelindex_67", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_Desert_Silver_Levelindex_71", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
        };

        const SceneRule* FindSceneRule(const char* rawKey)
        {
            for (const SceneRule& r : kSceneRules)
                if (strcmp(r.rawKey, rawKey) == 0) return &r;
            return nullptr;
        }

        // A category's on-screen position follows the order its FIRST rule
        // appears in kSceneRules above, not raw engine scan order.
        int CategoryDeclRank(const std::string& name)
        {
            for (size_t i = 0; i < std::size(kSceneRules); ++i)
                if (name == kSceneRules[i].category) return static_cast<int>(i);
            return static_cast<int>(std::size(kSceneRules));
        }

        // Region codes used throughout the raw location strings
        // ("AbyssRuins_Her_0021", "Challenge_Sealed_Artifact_Del", ...).
        const char* PrettyRegionToken(const std::string& tok)
        {
            if (tok == "Her") return "Hernand";
            if (tok == "Dem") return "Demeniss";
            if (tok == "Del") return "Delesyia";
            if (tok == "Kwe") return "Kweiden";
            if (tok == "CD")  return "Crimson Desert";
            return nullptr;
        }

        // Manual per-value renames for LabelMode::LastToken (Bells).
        const char* RenameLastToken(const std::string& tok)
        {
            if (tok == "ScholastoneInstitute") return "Scholastone Institute";
            return nullptr;
        }

        // "AbyssRuins_CD_0001" -> "CD" (token between the 1st and 2nd '_').
        std::string MiddleToken(const std::string& raw)
        {
            const size_t a = raw.find('_');
            if (a == std::string::npos) return std::string();
            const size_t b = raw.find('_', a + 1);
            if (b == std::string::npos) return std::string();
            return raw.substr(a + 1, b - a - 1);
        }

        // "Challenge_Sealed_Artifact_Del" -> "Del" (token after the last '_').
        std::string LastToken(const std::string& raw)
        {
            const size_t p = raw.rfind('_');
            return p == std::string::npos ? raw : raw.substr(p + 1);
        }

        std::string NextIndexed(TpCategory& cat, const std::string& base)
        {
            char buf[16];
            snprintf(buf, sizeof(buf), " #%d", ++cat.counters[base]);
            return base + buf;
        }

        std::string ApplyLabelMode(TpCategory& cat, const SceneRule& rule,
                                   const std::string& raw, uint32_t sceneNodeCount)
        {
            switch (rule.mode)
            {
            case LabelMode::Sequential:
                return NextIndexed(cat, rule.labelBase ? rule.labelBase : cat.name);

            case LabelMode::RegionMiddle:
            {
                const std::string tok = MiddleToken(raw);
                const char* pretty = PrettyRegionToken(tok);
                return NextIndexed(cat, pretty ? pretty : (tok.empty() ? raw : tok));
            }

            case LabelMode::RegionSuffix:
            {
                const std::string tok = LastToken(raw);
                const char* pretty = PrettyRegionToken(tok);
                return NextIndexed(cat, std::string(pretty ? pretty : tok) + " " + rule.noun);
            }

            case LabelMode::RegionPrefix:
            {
                const size_t plen = strlen(rule.prefix);
                std::string tok;
                if (raw.compare(0, plen, rule.prefix) == 0)
                {
                    const std::string rest = raw.substr(plen);
                    const size_t us = rest.find('_');
                    tok = (us == std::string::npos) ? rest : rest.substr(0, us);
                }
                const char* pretty = PrettyRegionToken(tok);
                const std::string name = pretty ? pretty : (tok.empty() ? raw : tok);
                return NextIndexed(cat, name + " " + rule.noun);
            }

            case LabelMode::LastToken:
            {
                const std::string tok = LastToken(raw);
                const char* renamed = RenameLastToken(tok);
                return renamed ? renamed : tok;
            }

            case LabelMode::PerSceneName:
                return sceneNodeCount > 1 ? NextIndexed(cat, rule.sceneName) : std::string(rule.sceneName);

            case LabelMode::RawPassthrough:
            default:
                return raw;
            }
        }

        bool BuildCatalogGameThread()
        {
            uintptr_t reg = Registry();
            if (!reg || !g_sceneResolver) return false;
            uint32_t sceneCount = 0;
            if (!Read32(reg + kOff_Registry_SceneCount, &sceneCount) ||
                sceneCount == 0 || sceneCount > 100000)
                return false;

            BuildAreaBoxes();

            std::vector<TpCategory> cats;

            for (uint32_t s = 0; s < sceneCount; ++s)
            {
                // The resolver (not the raw table slot): it lazy-loads the row,
                // which is exactly why this build runs on the game thread.
                uintptr_t d = CallTableResolver(g_sceneResolver, s);
                if (d < kMinPointer) continue;
                uint32_t nc = 0;
                uintptr_t na = 0;
                if (!Read32(d + kOff_SceneDesc_NodeCount, &nc) || nc == 0 || nc > 1000000) continue;
                if (!ReadPtr(d + kOff_SceneDesc_NodeArray, &na) || na < kMinPointer) continue;

                uint8_t blocked = 0, useTeleport = 0;
                Read8(d + kOff_SceneDesc_IsBlocked, &blocked);
                Read8(d + kOff_SceneDesc_UseTeleport, &useTeleport);
                if (blocked) continue;

                char sceneKey[96];
                if (!ReadEngineString(::wb::tbl_key_field(d) + kOff_SceneDesc_StringKey, sceneKey, sizeof(sceneKey)))
                    continue; // no key -> can't match the curated table below

                const SceneRule* rule = FindSceneRule(sceneKey);
                if (!rule) continue; // not on the curated list - drop entirely

                TpCategory* cat = nullptr;
                for (TpCategory& c : cats)
                    if (c.name == rule->category) { cat = &c; break; }
                if (!cat)
                {
                    cats.emplace_back();
                    cat = &cats.back();
                    cat->name = rule->category;
                }

                static const bool isModernTU = (mem::FindPattern(kSig_TravelToNode) != 0);   // Crimson Bridge: scan once
                const uintptr_t nodeStride = isModernTU ? ::wb::scene_node_stride(na) : kNode_Stride_Legacy;   // 0xC0 on 3840 (measured)
                if (!nodeStride) continue;
                const uintptr_t posOffset  = isModernTU ? kOff_Node_Position : kOff_Node_Position_Legacy;

                for (uint32_t i = 0; i < nc; ++i)
                {
                    const uintptr_t node = na + nodeStride * i;
                    float pos[3] = { 0.0f, 0.0f, 0.0f };
                    ReadVec3(node + posOffset, pos);

                    // Raw per-node label, same source the manual mapping above
                    // was built from: the area-box name for a real fast-travel
                    // (_useTeleport) scene, or the gimmick's own string for a
                    // POI scene.
                    std::string raw;
                    if (useTeleport)
                    {
                        if (const AreaBox* box = AreaAt(pos[0], pos[1], pos[2]))
                            raw = box->name;
                    }
                    else
                    {
                        uintptr_t g = 0;
                        if (ReadPtr(node + kOff_Node_Gimmick, &g)) raw = ReadNodeLabel(g);
                    }
                    if (raw.empty())
                    {
                        char b[24];
                        snprintf(b, sizeof(b), "#%u", i);
                        raw = b;
                    }

                    TpNode n;
                    n.sceneId = static_cast<int>(s);
                    n.index   = static_cast<int>(i);
                    n.x = pos[0]; n.y = pos[1]; n.z = pos[2];
                    n.label   = ApplyLabelMode(*cat, *rule, raw, nc);
                    cat->nodes.push_back(std::move(n));
                }
            }

            if (cats.empty()) return false;

            std::stable_sort(cats.begin(), cats.end(),
                             [](const TpCategory& a, const TpCategory& b)
                             { return CategoryDeclRank(a.name) < CategoryDeclRank(b.name); });

            g_categories = std::move(cats);
            return true;
        }

        // Write a float to game memory by its bit pattern (Write32 takes the
        // raw dword; the proxy velocity fields are plain f32).
        void WriteFloat(uintptr_t addr, float f)
        {
            uint32_t bits = 0;
            memcpy(&bits, &f, sizeof(bits));
            Write32(addr, bits);
        }

        // Super Jump: scale the physics proxy's desired-velocity vector
        // (moveOwner+0xC0) BEFORE the integrator consumes it. Rising-only
        // (positive up-component above the threshold) so falling and walking
        // over steps are never amplified. A jump is a one-shot impulse, not
        // sustained per-frame scaling, so the fast/slow-path heuristic below
        // doesn't meaningfully apply to it.
        void ApplyJumpScaling(uintptr_t moveOwner)
        {
            const State& st = State::Get();
            if (!st.superJump || st.superJumpMult == 1.0f) return;

            const uintptr_t vel = moveOwner + kOff_MoveOwner_DesiredVel;
            float v[3];
            if (!ReadVec3(vel, v)) return;
            if (v[kIdx_MoveOwner_Up] <= kSuperJump_RiseThreshold) return;

            WriteFloat(vel + 4u * kIdx_MoveOwner_Up,
                       v[kIdx_MoveOwner_Up] * st.superJumpMult);
        }

        // Super Run: scale the locomotion servo's DRIVE VELOCITY at its
        // source, before the movement component feeds it to physics (see
        // offsets.h kSig_LocoStepper for why every downstream layer fails:
        // the servo measures the resulting displacement per tick and cancels
        // any velocity injected later). arg3 is the caller's stack vector,
        // rewritten fresh every sub-step - scaling it is stateless, nothing
        // to restore. Horizontal only: gravity rides in the vertical
        // component (~-55 while grounded) and must pass through unscaled.
        // Live-verified (Frida arg3 scaling): smooth at any multiplier,
        // uphill included.
        // Raw SEH-guarded float access for a pointer the game hands us
        // directly as an argument. This deliberately bypasses mem::Read32 /
        // Write32, whose kMinPointer (0x10000000) floor rejects the drive
        // vector outright: the engine passes a scratch buffer at a very low
        // address (~0x013FDD70) and the shared helpers would silently fail,
        // leaving the scale a no-op. That floor exists to reject garbage while
        // walking pointer CHAINS through engine objects; an argument the
        // callee is about to dereference needs crash safety, not a
        // plausibility heuristic.
        bool RawReadFloat(const float* p, float* out)
        {
            __try { *out = *reinterpret_cast<const volatile float*>(p); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }
        bool RawWriteFloat(float* p, float v)
        {
            __try { *reinterpret_cast<volatile float*>(p) = v; return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }
        // True on frames where Free Flight is actively driving the player's
        // vertical velocity (a direction key/button is held).
        // There is no hover clamp: releasing simply stops writing and
        // hands control straight back to the game's physics, so jumps and aerial
        // attacks are never touched. Published so the HUD can light "FLY".
        std::atomic<bool> g_flightEngaged{false};

        struct FlyInputState
        {
            float moveX = 0.0f; // -1.0 (left) to +1.0 (right)
            float moveZ = 0.0f; // -1.0 (backward) to +1.0 (forward)
            bool  up    = false;
            bool  down  = false;
        };

        // letterKeys: E / Q climb and dive only in true flight (F in the air) and while gliding. E is the game's
        // interact key; with Free Flight on, pressing it to talk / pick up lifted the player off the ground.
        FlyInputState PollFlyInputs(const State& st, bool letterKeys)
        {
            FlyInputState in{};

            // Keyboard movement: WASD / Arrow keys
            if ((GetAsyncKeyState('W') & 0x8000) != 0 || (GetAsyncKeyState(VK_UP) & 0x8000) != 0)
                in.moveZ += 1.0f;
            if ((GetAsyncKeyState('S') & 0x8000) != 0 || (GetAsyncKeyState(VK_DOWN) & 0x8000) != 0)
                in.moveZ -= 1.0f;
            if ((GetAsyncKeyState('A') & 0x8000) != 0 || (GetAsyncKeyState(VK_LEFT) & 0x8000) != 0)
                in.moveX -= 1.0f;
            if ((GetAsyncKeyState('D') & 0x8000) != 0 || (GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0)
                in.moveX += 1.0f;

            if (st.flyUpKeyVk != 0 && (GetAsyncKeyState(st.flyUpKeyVk) & 0x8000) != 0)
                in.up = true;
            if (letterKeys && (GetAsyncKeyState('E') & 0x8000) != 0)
                in.up = true;
            if (st.flyDownKeyVk != 0 && (GetAsyncKeyState(st.flyDownKeyVk) & 0x8000) != 0)
                in.down = true;
            if (letterKeys && (GetAsyncKeyState('Q') & 0x8000) != 0)
                in.down = true;

            // Controller polling (Iterate slots 0-3 for all gamepads)
            XINPUT_STATE xs{};
            for (DWORD i = 0; i < 4; ++i)
            {
                if (hooks::XInputReadReal(i, &xs) == ERROR_SUCCESS)
                {
                    unsigned mask = xs.Gamepad.wButtons;
                    if (xs.Gamepad.bLeftTrigger  > 64) mask |= kPadLTrigger;
                    if (xs.Gamepad.bRightTrigger > 64) mask |= kPadRTrigger;

                    if (st.flyUpPadMask && (mask & st.flyUpPadMask) == st.flyUpPadMask)
                        in.up = true;
                    if (st.flyDownPadMask && (mask & st.flyDownPadMask) == st.flyDownPadMask)
                        in.down = true;

                    // Left Stick analog movement
                    constexpr SHORT kDeadzone = 7849;
                    const SHORT sx = xs.Gamepad.sThumbLX;
                    const SHORT sy = xs.Gamepad.sThumbLY;
                    if (std::abs(sx) > kDeadzone)
                        in.moveX += static_cast<float>(sx) / 32767.0f;
                    if (std::abs(sy) > kDeadzone)
                        in.moveZ += static_cast<float>(sy) / 32767.0f;

                    break;
                }
            }

            if (in.moveX > 1.0f) in.moveX = 1.0f;
            if (in.moveX < -1.0f) in.moveX = -1.0f;
            if (in.moveZ > 1.0f) in.moveZ = 1.0f;
            if (in.moveZ < -1.0f) in.moveZ = -1.0f;

            return in;
        }

        void ApplyRunAndFlight(uintptr_t moveOwner)
        {
            const State& st = State::Get();
            const bool isProtected = Teleport::IsProtected();
            const uintptr_t vel = moveOwner + kOff_MoveOwner_DesiredVel;
            float v[3];
            if (!ReadVec3(vel, v)) return;

            // Safe Landing cushion after teleport
            if (isProtected)
            {
                if (v[kIdx_MoveOwner_Up] < -45.0f)
                {
                    WriteFloat(vel + 4u * kIdx_MoveOwner_Up, -45.0f);
                }
                if (std::abs(v[kIdx_MoveOwner_Up]) < 0.5f)
                {
                    static int s_landedTicks = 0;
                    if (++s_landedTicks > 20)
                    {
                        g_markerProtectDeadline.store(0, std::memory_order_relaxed);
                        g_markerProtectFlag.store(0, std::memory_order_release);
                        s_landedTicks = 0;
                    }
                }
            }

            // Free Flight
            static bool s_flightAscended = false;
            static float s_lastFlightY = 0.0f;
            static int s_groundedFrames = 0;
            static int s_forceLandFrames = 0;
            static bool s_airKnownNow = false;   // the game's own air / ground state is usable (set below)
            bool flyingNow = false;

            // Crimson Bridge true flight: F (or LB + A) while airborne -> hover flight on the free-flight engine
            // (E / Q or the fly buttons climb and dive, WASD / stick steer). F again, or landing, ends it.
            // 2026-11-27 natural flight (RipXic: "feels like floating and adjusting the height"): the game's own glide pose
            // (cloak wings, Space in the air) is opened for you once you are flying, then the trainer flies it with momentum.
            // The glide is the game's own state, opened the way a player does (a Space press); our flight keeps it alive by
            // never letting it land. Our own Space press is ignored by the stop-flying check below (s_glideKeyQuietUntil).
            static int s_glideStep = 0;                 // 0 not asked this flight, 1 key down sent, 2 done
            static ULONGLONG s_glideAt = 0, s_glideKeyQuietUntil = 0, s_flyAirSince = 0, s_jumpUpAt = 0; static float s_flyStartY = 0.0f, s_groundRef = 0.0f, s_glideTryY = 0.0f; static bool s_flyFromAir = false;
            static bool s_tf = false, s_tfKey = false, s_tfCancel = false, s_tfHeld = true; static int s_airF = 0, s_tfTakeoff = 0; static ULONGLONG s_tfTakeoffEnd = 0; static float s_tfTakeoffY = 0.0f;
            {
                // airborne = live height (read straight from the move owner) spans > 0.12 m within a 300 ms window,
                // or the game's own vertical input velocity is non-zero. Hold F (~0.35 s) takes off from anywhere,
                // so flight never depends on this check alone.
                static float s_wMin = 0.0f, s_wMax = 0.0f, s_lastRange = 0.0f; static ULONGLONG s_wStart = 0, s_airUntil = 0, s_tfDownAt = 0;
                const ULONGLONG now_ = GetTickCount64();
                float p_[3]; const bool pv_ = ReadVec3(moveOwner + kOff_MoveOwner_Position, p_);
                const float y0 = pv_ ? p_[1] : g_posY.load(std::memory_order_relaxed);
                const float vy0 = v[kIdx_MoveOwner_Up];
                if (now_ - s_wStart >= 300) { s_lastRange = s_wMax - s_wMin; if (s_lastRange > 0.12f) s_airUntil = now_ + 500; s_wStart = now_; s_wMin = s_wMax = y0; }
                else { if (y0 < s_wMin) s_wMin = y0; if (y0 > s_wMax) s_wMax = y0; }
                if (vy0 > 0.5f || vy0 < -0.5f) s_airUntil = now_ + 500;
                s_airF = now_ < s_airUntil ? 1 : 0;
                // 2026-11-27 (RipXic: LB+A on the ground made him race along the ground, then fall into a glide):
                // the game's own "in the air" value - pa::ServerInteractionActorComponent [[owner+0x68]+0x98] float +0x164
                // is 0 while standing and non-zero while airborne (jump, fall, hover, glide; 3840 live). Flight only
                // starts in the air; on the ground F / LB+A do nothing, so walking and running stay normal.
                // 15:52 live: the interaction "in air" value is also non-zero on the ground at times (a flight started while
                // running) - not used any more. In the air = the game's glide is open, or the game's own vertical speed is
                // clearly non-zero (jump / fall); standing, walking and running keep it at 0.
                bool glideOpen_ = false;
                // 2026-12-17 (2.07.03 live): the same component's byte +0x9C is the game's own air state - 0x20 while
                // jumping, 0x80 while falling (also during our hover), 0 on the ground (standing, walking, running, landing).
                // Used once it has been seen set in this session, so a build where it means something else changes nothing.
                bool ccOk_ = false; uint8_t air9C_ = 0, glide9D_ = 0; static bool s_airSeen = false;
                {
                    const uintptr_t own = Player::GetControlledOwner(); uintptr_t sub = 0, cc = 0; uint8_t g0 = 0, g1 = 0;
                    if (own >= kMinPointer && ReadPtr(own + 0x68, &sub) && sub >= kMinPointer && ReadPtr(sub + 0x40, &cc) && cc >= kMinPointer &&
                        Read8(cc + 0x9D, &g0) && Read8(cc + 0x9F, &g1)) { glideOpen_ = (g0 & 1) && (g1 & 0x80); glide9D_ = g0; ccOk_ = Read8(cc + 0x9C, &air9C_); }
                }
                // +0x9D bit 0 stays set while the glide closes (the dive key closes it: +0x9F is clear then, +0x9C still 0)
                const bool gameAir_ = ccOk_ && ((air9C_ & 0xA0) != 0 || (glide9D_ & 1) != 0);
                if (gameAir_ && std::fabs(y0 - s_wMin) > 0.02f) s_airSeen = true;
                const bool airKnown_ = ccOk_ && s_airSeen;
                s_airKnownNow = airKnown_;
                static ULONGLONG s_vyMovingSince = 0;   // single-frame spikes (~-30) happen while standing: need 120 ms in a row
                if (std::fabs(vy0) > 1.0f) { if (!s_vyMovingSince) s_vyMovingSince = now_; } else s_vyMovingSince = 0;
                // with the game's air state known, only that counts: its vertical speed is also non-zero running down a
                // slope or stairs, and a flight started there raced along the ground at flight speed (RipXic 2026-12-17)
                const bool airborne_ = glideOpen_ || (airKnown_ ? gameAir_ : (s_vyMovingSince && now_ - s_vyMovingSince >= 120));
                static ULONGLONG s_tfStartedAt = 0;
                // feet on the ground (the game's own state, 150 ms in a row) while flying = landed. Not during a take-off.
                static ULONGLONG s_gndSince = 0, s_ascendAt = 0; static bool s_ascPrev = false;
                if (s_flightAscended && !s_ascPrev) s_ascendAt = now_;
                s_ascPrev = s_flightAscended;
                if (airKnown_ && !gameAir_ && !glideOpen_) { if (!s_gndSince) s_gndSince = now_; } else s_gndSince = 0;
                const bool gameGround_ = s_gndSince && now_ - s_gndSince >= 150;
                // 16:00 live: during a jump the game moves him by animation - its vertical speed stays ~0. So from the ground
                // the flight starts only for a REAL jump: Space / pad A pressed close to F / LB+A, and he rose >= 0.5 m.
                static ULONGLONG s_jumpAt = 0; static bool s_jumpKeyWas = false; static float s_pendY = 0.0f, s_jumpY = 0.0f, s_jumpMaxY = 0.0f;
                {
                    XINPUT_STATE xj{}; bool jk = (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0 && now_ >= s_glideKeyQuietUntil;
                    if (!jk && hooks::XInputReadReal(0, &xj) == ERROR_SUCCESS) jk = (xj.Gamepad.wButtons & XINPUT_GAMEPAD_A) != 0;
                    if (jk && !s_jumpKeyWas) { s_jumpAt = now_; s_jumpY = s_jumpMaxY = y0; }
                    if (s_jumpAt && now_ - s_jumpAt < 1500) s_jumpMaxY = std::max(s_jumpMaxY, y0);
                    s_jumpKeyWas = jk;
                }
                static ULONGLONG s_tfPendingAt = 0, s_groundSince = 0;
                bool key_ = (GetAsyncKeyState('F') & 0x8000) != 0;
                XINPUT_STATE xs_{};
                if (!key_ && hooks::XInputReadReal(0, &xs_) == ERROR_SUCCESS)
                    key_ = (xs_.Gamepad.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) && (xs_.Gamepad.wButtons & XINPUT_GAMEPAD_A);
                const bool edge_ = key_ && !s_tfKey, release_ = !key_ && s_tfKey; s_tfKey = key_;
                if (edge_) s_tfDownAt = now_;
                bool cancel_ = ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0 && GetTickCount64() >= s_glideKeyQuietUntil) || (xs_.Gamepad.wButtons & XINPUT_GAMEPAD_X) != 0;
                const bool cancelEdge_ = cancel_ && !s_tfCancel; s_tfCancel = cancel_;
                if (s_jumpUpAt && now_ >= s_jumpUpAt) { INPUT ki{}; ki.type = INPUT_KEYBOARD; ki.ki.wScan = 0x39; ki.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP; SendInput(1, &ki, sizeof ki); s_jumpUpAt = 0; }
                if (s_tf && cancelEdge_ && !st.menuOpen && s_tfTakeoff == 0) { LOG("[flight] off: Space / X"); s_tf = false; if (!st.freeFlight) s_flightAscended = false; }
                if (!::wb::g_trueFlight.load(std::memory_order_relaxed) || isProtected) { if (s_tf) { LOG("[flight] off: toggle off or teleport protection"); if (!st.freeFlight) s_flightAscended = false; } s_tf = false; }
                else if (!st.menuOpen) {
                    if (edge_) {
                        if (s_tf && now_ - s_tfStartedAt < 500) { /* the same press (LB+A pressed twice / bounced) */ }
                        else if (s_tf) { LOG("[flight] off: F pressed"); s_tf = false; if (!st.freeFlight) s_flightAscended = false; s_tfHeld = true; }
                        else if (airborne_) { s_tfStartedAt = now_; ::wb::g_flightFromJump.store(false, std::memory_order_relaxed); LOG("[flight] ON in air (vy %.2f, y-range %.2f, y %.1f, pos %d)", vy0, s_lastRange, y0, (int)pv_); s_tf = true; s_flightAscended = true; s_groundedFrames = 0; s_lastFlightY = y0; s_tfHeld = true;
                            // still rising from a jump, or anywhere in the game's jump state (2026-12-17: a jump is ~0.6 m high and
                            // the game's vertical speed reads 0 in it - F there started a hover at knee height that sank back onto
                            // the ground): lift clear of the ground first
                            if (vy0 > 0.5f || (ccOk_ && (air9C_ & 0x20))) { s_tfTakeoff = 1; s_tfTakeoffEnd = now_ + 800; s_tfTakeoffY = y0; ::wb::g_flightFromJump.store(true, std::memory_order_relaxed); } }
                        else { s_tfPendingAt = now_; s_pendY = y0; s_tfHeld = true; }   // on the ground: only together with a real jump
                    }
                    // LB+A on a pad: A is also the jump - start once that jump has him in the air (0.7 s window)
                    const bool jumped_ = s_jumpAt && (s_jumpAt > s_tfPendingAt ? s_jumpAt - s_tfPendingAt : s_tfPendingAt - s_jumpAt) <= 600 && s_jumpMaxY - s_jumpY >= 0.1f;   // left the ground (>= 0.1 m) after the jump press
                    if (!s_tf && s_tfPendingAt && now_ - s_tfPendingAt <= 900 && (airborne_ || jumped_)) {
                        LOG("[flight] ON after the jump (y %.1f)", y0); s_tfPendingAt = 0; s_tfStartedAt = now_; ::wb::g_flightFromJump.store(true, std::memory_order_relaxed);
                        s_tfTakeoff = 1; s_tfTakeoffEnd = now_ + 800; s_tfTakeoffY = y0;   // lift ~6 m off the jump before hovering (a hover at jump height sits on the ground)
                        s_tf = true; s_flightAscended = true; s_groundedFrames = 0; s_lastFlightY = y0; s_tfHeld = true;
                    }
                    if (s_tfPendingAt && now_ - s_tfPendingAt > 900) {
                        LOG("[flight] F on the ground ignored (no jump: jump key %lld ms from F, rose %.2f m, vy %.2f, glide %d)",
                            s_jumpAt ? (long long)s_jumpAt - (long long)s_tfPendingAt : -99999LL, s_jumpMaxY - s_jumpY, vy0, (int)glideOpen_);
                        s_tfPendingAt = 0;
                    }
                }
                if (s_tf) { static int s_tfLog = 0; if ((++s_tfLog % 60) == 0) LOG("[flight] flying: vy %.2f y %.1f ascended %d", vy0, y0, (int)s_flightAscended); }
                if (s_tf && !s_flightAscended && s_tfTakeoff == 0) { LOG("[flight] off: landed"); s_tf = false; }   // landed (down near the ground)
                {   // standing on the ground for 0.3 s while flying = landed (no racing along the ground at flight speed)
                    const bool climbKey_ = (st.flyUpKeyVk && (GetAsyncKeyState(st.flyUpKeyVk) & 0x8000)) ||
                                           (st.flyUpPadMask && (xs_.Gamepad.wButtons & st.flyUpPadMask) == st.flyUpPadMask);
                    // 15:26 live: during a normal JUMP the value is 0 and there is no glide yet -> it looked like ground.
                    // So also require: height still within 4 cm for a whole second (a hover always bobs ~±19 cm, a jump
                    // moves) and the flight on for at least a second.
                    static float s_gMin = 0.0f, s_gMax = 0.0f; static ULONGLONG s_gStart = 0; static bool s_gStill = false;
                    if (now_ - s_gStart >= 1000) { s_gStill = (s_gMax - s_gMin) < 0.04f; s_gStart = now_; s_gMin = s_gMax = y0; }
                    else { s_gMin = std::min(s_gMin, y0); s_gMax = std::max(s_gMax, y0); }
                    const bool onGround_ = airKnown_ ? gameGround_ : (!glideOpen_ && s_gStill && now_ - s_tfStartedAt >= 1000);
                    const bool climbE_ = s_tf && (GetAsyncKeyState('E') & 0x8000) != 0;
                    if (airKnown_) {   // true flight and free flight alike: touching the ground ends the flight, walking is normal again
                        if ((s_tf || s_flightAscended) && gameGround_ && !climbKey_ && !climbE_ && s_tfTakeoff == 0 && now_ - s_ascendAt >= 400 && now_ - s_tfStartedAt >= 400) {
                            LOG("[flight] landed (the game has him on the ground, y %.1f)", y0);
                            s_tf = false; s_flightAscended = false; s_groundedFrames = 0;
                        }
                        s_groundSince = 0;
                    } else if (s_tf && onGround_ && !climbKey_) {
                        if (!s_groundSince) s_groundSince = now_;
                        if (now_ - s_groundSince >= 300) { LOG("[flight] off: on the ground"); s_tf = false; s_flightAscended = false; s_groundSince = 0; }
                    } else s_groundSince = 0;
                    ::wb::g_flightOnGround.store(onGround_, std::memory_order_relaxed);
                }
                if (!s_tf) s_tfTakeoff = 0;
                ::wb::g_trueFlightActive.store(s_tf, std::memory_order_relaxed);
            }

            if (st.freeFlight || s_tf)
            {
                FlyInputState in = PollFlyInputs(st, s_tf);   // classic Free Flight climbs with its own keys (Caps Lock / Ctrl)
                if (s_tfTakeoff > 0) {   // 0.8 s, and at a low Flight speed until he is 4 m up (1.6 s at most)
                    const ULONGLONG tn_ = GetTickCount64(); float pt_[3];
                    const bool high_ = !ReadVec3(moveOwner + kOff_MoveOwner_Position, pt_) || pt_[1] - s_tfTakeoffY >= 4.0f;
                    if (tn_ >= s_tfTakeoffEnd + 800 || (tn_ >= s_tfTakeoffEnd && high_)) s_tfTakeoff = 0;
                    else if (!st.menuOpen && !st.textCapture) { in.up = true; in.down = false; }
                }
                const bool hasHoriz = (std::abs(in.moveX) > 0.05f || std::abs(in.moveZ) > 0.05f);

                if (in.up)
                {
                    s_flightAscended = true;
                    s_groundedFrames = 0;
                }

                // "diving but the height does not change = on the ground": only without the game's own ground state. With
                // momentum a dive starts slowly - under 5 cm a frame at a low Flight speed or a high frame rate - so this
                // ended the flight the moment the dive key went down and dropped him (2026-12-17, speed 1 at 120 fps).
                if (s_flightAscended && in.down && !s_airKnownNow)
                {
                    const float curY = g_posY.load(std::memory_order_relaxed);
                    if (std::abs(curY - s_lastFlightY) < 0.05f)
                    {
                        if (++s_groundedFrames > 10)
                        {
                            s_flightAscended = false;
                            s_groundedFrames = 0;
                            s_forceLandFrames = 2;
                        }
                    }
                    else
                    {
                        s_groundedFrames = 0;
                    }
                    s_lastFlightY = curY;
                }

                // ---- natural flight (2026-11-27): momentum + drifting hover + the game's glide pose
                static float s_fv[3] = { 0.0f, 0.0f, 0.0f };   // the velocity we fly with (smoothed)
                static LARGE_INTEGER s_qf{}, s_qLast{}; if (!s_qf.QuadPart) QueryPerformanceFrequency(&s_qf);
                LARGE_INTEGER qNow; QueryPerformanceCounter(&qNow);
                float dt = s_qLast.QuadPart ? (float)((double)(qNow.QuadPart - s_qLast.QuadPart) / (double)s_qf.QuadPart) : 0.016f;
                s_qLast = qNow; if (dt <= 0.0f || dt > 0.25f) dt = 0.016f;
                const float smooth = std::clamp(::wb::g_flightSmooth.load(std::memory_order_relaxed), 0.0f, 3.0f);
                auto follow = [&](float cur, float tgt, float rate) {   // exponential approach; smooth 0 = instant
                    if (smooth < 0.05f) return tgt;
                    return cur + (tgt - cur) * (1.0f - std::exp(-rate / smooth * dt));
                };
                const double tSec = (double)qNow.QuadPart / (double)s_qf.QuadPart;
                const float bob = 0.35f * (float)std::sin(tSec * 2.0 * 3.14159265 * 0.30);   // gentle drift while hovering

                if (s_flightAscended)
                {
                    const ULONGLONG nowF = GetTickCount64();
                    float pNow_[3]; const float yNow_ = ReadVec3(moveOwner + kOff_MoveOwner_Position, pNow_) ? pNow_[1] : g_posY.load(std::memory_order_relaxed);
                    const bool now_ms_fromJump_ok = !::wb::g_flightFromJump.load(std::memory_order_relaxed);   // a jump start is near the ground: keep the 6 m rule
                    if (!s_flyAirSince) { s_flyAirSince = nowF; s_flyStartY = yNow_; s_flyFromAir = s_tf && s_tfTakeoff == 0 && v[1] < -1.5f && now_ms_fromJump_ok; s_groundRef = s_flyFromAir ? yNow_ - 30.0f : yNow_; for (float& c : s_fv) c = 0.0f; s_fv[1] = v[1] > 0.0f ? v[1] : 0.0f;
                        // take-off from the ground: start at full climb speed - the game snaps small upward speeds back to the ground
                        if (s_tfTakeoff > 0 || in.up) s_fv[1] = std::max(s_fv[1], std::clamp(st.flightSpeed, 3.0f, 35.0f)); }
                    // Is the game's glide open? 3840 live (2026-11-27): pa::ServerCharacterControlActorComponent = [[owner+0x68]+0x40],
                    // byte +0x9D bit 0 and +0x9F bit 7 are set only while gliding (ground / plain fall: 0, 0; +0x9A 4 -> 0).
                    auto glide_open = []() -> int {   // 1 open, 0 closed, -1 unknown
                        const uintptr_t own = Player::GetControlledOwner(); uintptr_t sub = 0, cc = 0; uint8_t b[2]{};
                        if (own < kMinPointer || !ReadPtr(own + 0x68, &sub) || sub < kMinPointer || !ReadPtr(sub + 0x40, &cc) || cc < kMinPointer) return -1;
                        if (!Read8(cc + 0x9D, &b[0]) || !Read8(cc + 0x9F, &b[1])) return -1;
                        return ((b[0] & 1) && (b[1] & 0x80)) ? 1 : 0;
                    };
                    static ULONGLONG s_glideClosedSince = 0, s_glideLastTry = 0;
                    // open the game's glide once we are clearly in the air, key held until the game opens it (max 1.2 s)
                    if (!::wb::g_flightClassic.load(std::memory_order_relaxed) && !st.menuOpen && !st.textCapture) {
                        const int gOpen = glide_open();
                        // the glide closed (terrain touch, landing on a ledge...): ask again after 0.5 s, at most every 2.5 s
                        if (s_glideStep == 2 && gOpen == 0) {
                            if (!s_glideClosedSince) s_glideClosedSince = nowF;
                            // 2026-12-17: 4 m is enough room (an attempt gives up after losing 2.5 m). With 10 m a hover 8 m up stayed
                            // in the falling pose for good and the game's stuck reset moved him after ~9 s (RipXic's recording).
                            if (nowF - s_glideClosedSince >= 500 && nowF - s_glideLastTry >= 2500 && yNow_ - s_groundRef >= 4.0f && !in.down) { s_glideStep = 0; LOG("[flight] glide closed - opening it again"); }
                        } else s_glideClosedSince = 0;
                        // 2026-12-17: the glide is already open (the player opened it with his own jump before F): done. Space is
                        // also the game's "close the glide" key - our own press closed it and left him hovering in the falling pose.
                        if (s_glideStep == 0 && gOpen == 1) { s_glideStep = 2; LOG("[flight] glide already open - kept"); }
                        // not while the take-off still pushes him up (the game opens the glide only while falling), and >= 6 m above the ground
                        if (s_glideStep == 0 && s_tfTakeoff == 0 && nowF - s_flyAirSince >= 450 && (s_flyFromAir || yNow_ - s_groundRef >= 10.0f) && GetForegroundWindow()) {
                            INPUT ki{}; ki.type = INPUT_KEYBOARD; ki.ki.wScan = 0x39; ki.ki.dwFlags = KEYEVENTF_SCANCODE;
                            SendInput(1, &ki, sizeof ki);
                            s_glideStep = 1; s_glideAt = nowF; s_glideLastTry = nowF; s_glideKeyQuietUntil = nowF + 1700; s_glideTryY = yNow_;
                            LOG("[flight] opening the glide pose (Space down)");
                        } else if (s_glideStep == 1 && (nowF - s_glideAt >= 700 || (gOpen == 1 && nowF - s_glideAt >= 150) || yNow_ < s_glideTryY - 2.5f)) {   // also: lost 2.5 m - stop, take control back   // not open in 0.7 s: take control back (drop ~2 m max)
                            INPUT ki{}; ki.type = INPUT_KEYBOARD; ki.ki.wScan = 0x39; ki.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
                            SendInput(1, &ki, sizeof ki);
                            s_glideStep = 2; s_glideKeyQuietUntil = nowF + 400;
                        }
                    }
                    if (st.menuOpen || st.textCapture)
                    {
                        for (float& c : s_fv) c = 0.0f;
                        WriteFloat(vel, 0.0f);
                        WriteFloat(vel + 4, 0.0f);
                        WriteFloat(vel + 8, 0.0f);
                        flyingNow = true;
                    }
                    else
                    {
                        constexpr float kMaxSafeVerticalSpeed = 35.0f;
                        const bool boost = (GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0;
                        float climb = (st.flightSpeed > kMaxSafeVerticalSpeed) ? kMaxSafeVerticalSpeed : st.flightSpeed;
                        if (climb < 3.0f) climb = 3.0f;
                        float ty = in.up && !in.down ? climb : in.down && !in.up ? -climb * 1.3f : bob;

                        float tx = 0.0f, tz = 0.0f;
                        if (hasHoriz)
                        {
                            const float horizMult = (st.flightSpeed >= 1.0f) ? (st.flightSpeed * 0.75f + 1.0f) : 1.0f;
                            const float speedMult = (st.superRun && st.superRunMult > 1.0f) ? st.superRunMult : 1.0f;
                            constexpr float kMaxSafeFlightSpeed = 35.0f;
                            // 2026-12-17: steer by the camera and the keys / stick themselves. The game's own movement speed
                            // (used before) fades to zero within ~2 s while he is in its falling state - low after a
                            // take-off, before the glide opens - and the flight stalled there: hovering, no steering.
                            float camYaw = 0.0f;
                            if (::wb::cam_view(&camYaw, nullptr, nullptr)) {
                                const float sy = std::sin(camYaw), cy = std::cos(camYaw);
                                float dx = sy * in.moveZ + cy * in.moveX, dz = cy * in.moveZ - sy * in.moveX;   // forward (sy, cy), right (cy, -sy)
                                const float dl = std::sqrt(dx * dx + dz * dz);
                                if (dl > 1.0f) { dx /= dl; dz /= dl; }
                                // Flight speed 1 = slow (5), 8 (default) = 30, as fast as the old flight was in the glide,
                                // 40 = the cap (35). Before, everything from ~3.5 up already ran into the cap. (The game moves
                                // him twice this distance per second: 30 here is ~60 m/s.)
                                const float fsp = std::clamp(st.flightSpeed, 1.0f, 40.0f);
                                const float base = fsp <= 8.0f ? 5.0f + (fsp - 1.0f) * (25.0f / 7.0f) : 30.0f + (fsp - 8.0f) * (5.0f / 32.0f);
                                const float spd = std::min(kMaxSafeFlightSpeed, base * speedMult * (boost ? 1.6f : 1.0f));
                                tx = dx * spd; tz = dz * spd;
                            } else {   // no camera (unknown game version): the old way
                                tx = v[0] * horizMult * speedMult * (boost ? 1.6f : 1.0f);
                                tz = v[2] * horizMult * speedMult * (boost ? 1.6f : 1.0f);
                                const float m = std::sqrt(tx * tx + tz * tz);
                                if (m > kMaxSafeFlightSpeed) { tx *= kMaxSafeFlightSpeed / m; tz *= kMaxSafeFlightSpeed / m; }
                            }
                        }
                        // speeding up is quicker than slowing down: you coast a little after letting go
                        const float rH = hasHoriz ? 2.6f : 1.1f, rV = s_glideStep == 1 ? 12.0f : (in.up || in.down) ? 3.5f : 2.6f;
                        s_fv[0] = follow(s_fv[0], tx, rH);
                        s_fv[2] = follow(s_fv[2], tz, rH);
                        s_fv[1] = follow(s_fv[1], ty, rV);
                        if (s_glideStep == 1) {   // opening the glide: a gentle controlled drop (letting go entirely dropped him
                            // 13 m in a second - the game builds its own fall speed in the background while we hover)
                            s_fv[1] = -3.0f;
                            WriteFloat(vel, s_fv[0]); WriteFloat(vel + 4, s_fv[1]); WriteFloat(vel + 8, s_fv[2]);
                            ::wb::g_flightLeanDeg.store(0.0f, std::memory_order_relaxed);
                        } else {
                            // body lean (flight_pose.cpp): angle of travel from straight up - climbing = upright, level = ~85 deg
                            const float hsL = std::sqrt(s_fv[0] * s_fv[0] + s_fv[2] * s_fv[2]);
                            float lean = hsL > 0.3f ? std::atan2(hsL, s_fv[1]) * 57.29578f : 0.0f;
                            lean = std::min(lean, 85.0f) * std::clamp((hsL - 1.0f) / 7.0f, 0.0f, 1.0f);   // slow drift stays upright
                            ::wb::g_flightLeanDeg.store(lean, std::memory_order_relaxed);
                            // Superman pose (2026-11-27): the glide's own blend space (gliding_normal.motionblending) blends the
                            // head-first skydive pose by "RightStickY" (down = dive). We feed that stick value (xinput_hook.cpp)
                            // from the forward speed: hovering / climbing straight = 0 (open wings), fast forward = full dive pose.
                            // Diving down adds to it, climbing takes some away. A real right stick being pushed always wins.
                            if (!::wb::g_flightClassic.load(std::memory_order_relaxed)) {
                                float dive = std::clamp((hsL - 4.0f) / 10.0f, 0.0f, 1.0f);
                                dive = std::clamp(dive - std::clamp(s_fv[1] / 20.0f, -0.4f, 0.5f), 0.0f, 1.0f);
                                static float s_poseRY = 0.0f;
                                s_poseRY += (dive - s_poseRY) * std::min(1.0f, 4.0f * dt);   // ~0.25 s blend
                                ::trinity::hooks::g_forceRY.store(s_poseRY > 0.02f ? -static_cast<int>(s_poseRY * 32767.0f) : 0, std::memory_order_relaxed);
                            }
                            if (::wb::g_flightOnGround.load(std::memory_order_relaxed) && !in.up) { s_fv[0] = v[0]; s_fv[2] = v[2]; }   // feet on the ground: the game's own speed
                            else { WriteFloat(vel, s_fv[0]); WriteFloat(vel + 8, s_fv[2]); }
                            WriteFloat(vel + 4, s_fv[1]);
                        }
                        flyingNow = true;
                    }
                }
                else {
                    s_flyAirSince = 0;
                    if (s_glideStep == 1) { INPUT ki{}; ki.type = INPUT_KEYBOARD; ki.ki.wScan = 0x39; ki.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP; SendInput(1, &ki, sizeof ki); }
                    s_glideStep = 0;
                }
            }
            else
            {
                if (s_flightAscended) s_forceLandFrames = 2;
                s_flightAscended = false;
                s_groundedFrames = 0;
                s_flyAirSince = 0;
                if (s_glideStep == 1) { INPUT ki{}; ki.type = INPUT_KEYBOARD; ki.ki.wScan = 0x39; ki.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP; SendInput(1, &ki, sizeof ki); }
                s_glideStep = 0;
            }

            // Crimson Bridge glide flight
            if (!flyingNow && ::wb::g_glideFlight.load(std::memory_order_relaxed) && !::wb::g_trueFlight.load(std::memory_order_relaxed) && !st.menuOpen)
            {
                static int s_glideFrames = 0;
                const float vy = v[kIdx_MoveOwner_Up];
                const float hs = std::sqrt(v[0] * v[0] + v[2] * v[2]);
                const bool sinking = vy < -0.3f && vy > -18.0f && hs > 2.5f;
                s_glideFrames = sinking ? std::min(s_glideFrames + 1, 1000) : (vy >= -0.3f && s_glideFrames > 24 && hs > 2.5f ? s_glideFrames : 0);
                if (s_glideFrames > 24)
                {
                    const FlyInputState gin = PollFlyInputs(st, true);   // gliding = already airborne
                    const float lift = ::wb::g_glideLift.load(), spd = ::wb::g_glideSpeed.load();
                    float ny = gin.up && !gin.down ? 12.0f : gin.down && !gin.up ? -14.0f : lift;
                    WriteFloat(vel + 4u * kIdx_MoveOwner_Up, ny);
                    if (spd > 1.0f) { float tx = v[0] * spd, tz = v[2] * spd; const float m = std::sqrt(tx * tx + tz * tz);
                        if (m > 40.0f) { tx *= 40.0f / m; tz *= 40.0f / m; } WriteFloat(vel, tx); WriteFloat(vel + 8, tz); }
                    flyingNow = true;
                }
            }
            g_flightEngaged.store(flyingNow, std::memory_order_relaxed);
            if (!flyingNow || st.menuOpen) ::wb::g_flightLeanDeg.store(0.0f, std::memory_order_relaxed);
            {   // the pose stick drive is only for our own flight: hand the stick back as soon as we are not flying
                static bool s_poseWas = false;
                const bool poseNow = flyingNow && !st.menuOpen && (st.freeFlight || ::wb::g_trueFlightActive.load(std::memory_order_relaxed));
                if (!poseNow && s_poseWas) ::trinity::hooks::g_forceRY.store(INT_MIN, std::memory_order_relaxed);
                s_poseWas = poseNow;
            }

            if (s_forceLandFrames > 0)
            {
                WriteFloat(vel, 0.0f);
                WriteFloat(vel + 4, -4.0f);
                WriteFloat(vel + 8, 0.0f);
                s_forceLandFrames--;
            }

            // Super Run is handled smoothly inside hkLocoStep directly on the drive velocity vector.
        }

        void __fastcall hkLocoStep(uintptr_t comp, float* pDt)
        {
            if (::wb::g_features_off.load(std::memory_order_relaxed))   // reload in progress: original only
            {
                if (oLocoStep) oLocoStep(comp, pDt);
                return;
            }
            const State& st = State::Get();
            const bool isProtected = Teleport::IsProtected();

            if (!st.superRun && !st.freeFlight && !isProtected && !::wb::g_mountSpeedOn.load(std::memory_order_relaxed))
            {
                if (oLocoStep) oLocoStep(comp, pDt);
                return;
            }

            if (!::wb::g_superRunLegacy.load(std::memory_order_relaxed))
            {   // Crimson Bridge: per-actor speed (src/speed.cpp, patch_speed_actor) - calls the original exactly once
                ::wb::speed_loco(comp, pDt, reinterpret_cast<void*>(oLocoStep), g_playerMoveOwner.load(std::memory_order_relaxed),
                                 st.superRun, st.superRunMult,
                                 st.freeFlight || ::wb::g_trueFlightActive.load(std::memory_order_relaxed),
                                 st.menuOpen || st.textCapture);
                return;
            }
            bool isPlayer = false, isMount = false;   // Crimson Bridge: mount split from the player
            if (comp)
            {
                const uintptr_t player = g_playerMoveOwner.load(std::memory_order_relaxed);
                uintptr_t owner = 0;
                if (ReadPtr(comp + kOff_MoveComp_MoveOwner_TU202, &owner) && owner >= kMinPointer)
                {
                    if (player >= kMinPointer && owner == player)
                        isPlayer = true;
                }
                else if (ReadPtr(comp + kOff_MoveComp_MoveOwner_TU201, &owner) && owner >= kMinPointer)
                {
                    if (player >= kMinPointer && owner == player)
                        isPlayer = true;
                }
                else if (ReadPtr(comp + kOff_MoveComp_MoveOwner, &owner) && owner >= kMinPointer)
                {
                    if (player >= kMinPointer && owner == player)
                        isPlayer = true;
                }

                if (!isPlayer && owner >= kMinPointer)
                {
                    for (int p = 0; p < 3; ++p)
                    {
                        const uintptr_t act = Player::GetActor(p);
                        if (act >= kMinPointer && owner == act)
                        {
                            isPlayer = true;
                            break;
                        }
                    }
                }
                if (!isPlayer && owner >= kMinPointer)
                {
                    float compPos[3];
                    if (ReadVec3(owner + kOff_MoveOwner_Position, compPos))
                    {
                        const float dx = compPos[0] - g_posX.load(std::memory_order_relaxed);
                        const float dy = compPos[1] - g_posY.load(std::memory_order_relaxed);
                        const float dz = compPos[2] - g_posZ.load(std::memory_order_relaxed);
                        if ((dx * dx + dy * dy + dz * dz) < 4.0f) // within 2m: the mount you ride (was treated as the player)
                        {
                            isMount = true;
                        }
                    }
                }
            }

            {   // Crimson Bridge: the ridden horse is never 'the player' (patch_ridden_mount)
                static std::atomic<uintptr_t> s_ridden{0}; static std::atomic<ULONGLONG> s_riddenAt{0}; static std::atomic<bool> s_riding{false};
                const ULONGLONG now_ = GetTickCount64();
                if (now_ - s_riddenAt.load(std::memory_order_relaxed) > 250) {
                    s_riddenAt.store(now_, std::memory_order_relaxed); uintptr_t r_ = 0; bool riding_ = false;
                    __try { const int n_ = Player::GetTrackedMountCount();
                        for (int i_ = 0; i_ < n_ && i_ < 16; ++i_) { Player::MountDescriptor d_{}; if (!Player::GetMountDescriptor(i_, &d_) || d_.owner < kMinPointer) continue; float hp_[3]; const bool close_ = ReadVec3(d_.owner + kOff_MoveOwner_Position, hp_) && ((hp_[0]-g_posX.load())*(hp_[0]-g_posX.load()) + (hp_[2]-g_posZ.load())*(hp_[2]-g_posZ.load())) < 1.0f && fabsf(hp_[1]-g_posY.load()) < 2.5f; if (d_.isRidden || close_) { r_ = d_.owner; riding_ = true; break; } } } /* isRidden reads false while riding on 3479: the horse under you is within 1 m of your position */
                    __except (EXCEPTION_EXECUTE_HANDLER) { r_ = 0; }
                    s_ridden.store(r_, std::memory_order_relaxed); s_riding.store(riding_, std::memory_order_relaxed);
                }
                uintptr_t own_ = 0; const uintptr_t rid_ = s_ridden.load(std::memory_order_relaxed);
                if (comp && rid_ >= kMinPointer && (
                        (ReadPtr(comp + kOff_MoveComp_MoveOwner_TU202, &own_) && own_ == rid_) ||
                        (ReadPtr(comp + kOff_MoveComp_MoveOwner_TU201, &own_) && own_ == rid_) ||
                        (ReadPtr(comp + kOff_MoveComp_MoveOwner, &own_) && own_ == rid_)))
                { isPlayer = false; isMount = true; }
                // 2026-11-02 v3: while riding (mount at < 0.6 m) the horse may be driven by YOUR move comp - no super run for it
                if (s_riding.load(std::memory_order_relaxed) && isPlayer) { isPlayer = false; isMount = true; }
            }
            // Super Run: scale sub-step delta time (dt) in-place during the call
            if (isMount && !isPlayer && ::wb::g_mountSpeedOn.load(std::memory_order_relaxed) && pDt && !st.menuOpen && !st.textCapture)
            {   // Crimson Bridge: separate horse / mount speed
                const float mm_ = ::wb::g_mountSpeedMult.load(std::memory_order_relaxed);
                float d0_ = 0.0f, d1_ = 0.0f;
                if (mm_ > 1.0f && RawReadFloat(pDt, &d0_) && d0_ > 0.0001f && d0_ < 0.5f)
                {
                    RawReadFloat(pDt + 1, &d1_);
                    RawWriteFloat(pDt, std::min(d0_ * mm_, 0.25f));
                    if (d1_ > 0.0001f && d1_ < 0.5f) RawWriteFloat(pDt + 1, std::min(d1_ * mm_, 0.25f));
                    __try { if (oLocoStep) oLocoStep(comp, pDt); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                    RawWriteFloat(pDt, d0_);
                    if (d1_ > 0.0001f && d1_ < 0.5f) RawWriteFloat(pDt + 1, d1_);
                    return;
                }
            }
            bool sprintOk_ = true;   // Crimson Bridge: super run only while sprinting
            if (isPlayer)
            {
                const uintptr_t pmo_ = g_playerMoveOwner.load(std::memory_order_relaxed);
                float dv_[3] = {};
                if (pmo_ >= kMinPointer && ReadVec3(pmo_ + kOff_MoveOwner_DesiredVel, dv_))
                {
                    const float hs_ = std::sqrt(dv_[0] * dv_[0] + dv_[2] * dv_[2]);
                    ::wb::g_lastRunSpeed.store(hs_, std::memory_order_relaxed);
                    if (::wb::g_runSprintOnly.load(std::memory_order_relaxed)) sprintOk_ = hs_ >= ::wb::g_runSprintMin.load(std::memory_order_relaxed);
                }
            }
            if (isPlayer && sprintOk_ && st.superRun && !st.freeFlight && !::wb::g_trueFlightActive.load(std::memory_order_relaxed) && st.superRunMult > 1.0f && pDt && !st.menuOpen && !st.textCapture)
            {
                float origDt0 = 0.0f, origDt1 = 0.0f;
                if (RawReadFloat(pDt, &origDt0) && origDt0 > 0.0001f && origDt0 < 0.5f)
                {
                    RawReadFloat(pDt + 1, &origDt1);
                    float scaledDt0 = origDt0 * st.superRunMult;
                    if (scaledDt0 > 0.25f) scaledDt0 = 0.25f;
                    RawWriteFloat(pDt, scaledDt0);
                    if (origDt1 > 0.0001f && origDt1 < 0.5f)
                    {
                        float scaledDt1 = origDt1 * st.superRunMult;
                        if (scaledDt1 > 0.25f) scaledDt1 = 0.25f;
                        RawWriteFloat(pDt + 1, scaledDt1);
                    }

                    __try
                    {
                        if (oLocoStep) oLocoStep(comp, pDt);
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER) {}

                    RawWriteFloat(pDt, origDt0);
                    if (origDt1 > 0.0001f && origDt1 < 0.5f)
                        RawWriteFloat(pDt + 1, origDt1);
                    return;
                }
            }

            __try
            {
                if (oLocoStep) oLocoStep(comp, pDt);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        uint64_t __fastcall hkMoveUpdate(uint64_t moveOwner, uint64_t a2, uint64_t a3, uint64_t a4,
                                          uint64_t a5, uint64_t a6, uint64_t a7)
        {
            if (::wb::g_features_off.load(std::memory_order_relaxed))   // reload in progress: original only
                return oMoveUpdate(moveOwner, a2, a3, a4, a5, a6, a7);
            const uintptr_t owner = static_cast<uintptr_t>(moveOwner);

            // Publish the local player's move-owner so the loco-stepper can tell
            // the player apart from the NPCs it also fires for (Free Flight gates
            // on this). This hook tracks the player's own position, so its
            // moveOwner is the player's proxy.
            g_playerMoveOwner.store(owner, std::memory_order_relaxed);
            g_moveHookTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
            g_moveHookLastMs.store(GetTickCount64(), std::memory_order_relaxed);

            // Super Jump scales the desired velocity before the integrator
            // reads it (+0xC0).
            ApplyJumpScaling(owner);

            // Super Run and Free Flight safely scale velocity at moveOwner+0xC0
            // without any risky sub-step detours.
            ApplyRunAndFlight(owner);

            const uint64_t result = oMoveUpdate(moveOwner, a2, a3, a4, a5, a6, a7);

            // The engine updates +0x90 inside oMoveUpdate. Apply a queued
            // teleport afterwards so the same frame cannot overwrite it.
            if (g_pendingMarkerTp.load(std::memory_order_acquire))
            {
                const MapMarkerPosition destination{
                    g_pendingDestX.load(std::memory_order_relaxed),
                    g_pendingDestY.load(std::memory_order_relaxed),
                    g_pendingDestZ.load(std::memory_order_relaxed)
                };
                const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);
                const bool applied = ApplyMarkerTeleportDestination(
                    owner, markerPlayer >= kMinPointer ? markerPlayer : 0, destination, nullptr,
                    &WriteTeleportPosition, &ReadTeleportPosition);

                if (applied)
                {
                    g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
                    Teleport::ActivateProtection(120000);
                    ::wb::tpland_begin(owner, destination.x, destination.y, destination.z);   // Crimson Bridge: landing guard + settle log
                    if (g_pendingFromMapMarker.exchange(false, std::memory_order_relaxed))
                        ClearActiveMarker();
                    if (g_pendingMarkerNotify.exchange(false, std::memory_order_relaxed))
                    {
                        LOG_OK("teleport: map marker applied and verified at (%.2f, %.2f, %.2f).",
                               destination.x, destination.y, destination.z);
                        g_markerResult.store(Teleport::MarkerStatus::Success, std::memory_order_relaxed);
                        g_markerResultReady.store(true, std::memory_order_release);
                    }
                    // Publish availability last so a render-thread request
                    // cannot replace this transaction while it is finalized.
                    g_pendingMarkerTp.store(false, std::memory_order_release);
                }
                else if (g_pendingMarkerAttempts.fetch_add(1, std::memory_order_relaxed) + 1 >= 3)
                {
                    g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
                    g_pendingFromMapMarker.store(false, std::memory_order_relaxed);
                    if (g_pendingMarkerNotify.exchange(false, std::memory_order_relaxed))
                    {
                        LOG_WARN("teleport: map marker write failed verification after 3 attempts.");
                        g_markerResult.store(Teleport::MarkerStatus::WriteFailed, std::memory_order_relaxed);
                        g_markerResultReady.store(true, std::memory_order_release);
                    }
                    g_pendingMarkerTp.store(false, std::memory_order_release);
                }
            }

            ::wb::tpland_tick(owner);   // Crimson Bridge: teleport landing (tp_land.cpp)

            // Per-frame, game-thread driver for the churn-proof player resolve:
            // refresh the current-player stat entries from a fresh char-manager
            // walk so god mode / infinite stamina / spirit always target the
            // live player (this is the movement tick the mod already owns).
            LONGLONG tickStart = core::TickMetrics::Now();
            Player::Tick();
            core::TickMetrics::Record(core::TickPart::Player, tickStart);

            // Apply Game Speed here too: the fixed-timestep override must be
            // held on the game thread, once per frame, same as the resolve.
            tickStart = core::TickMetrics::Now();
            World::Tick();
            core::TickMetrics::Record(core::TickPart::World, tickStart);

            // Slot Size / Max Stack Size table overrides: same reasoning as
            // Game Speed - held/retried on the game thread, not the render one.
            tickStart = core::TickMetrics::Now();
            if (!::wb::tx_active()) Inventory::Tick();   // guard gate
            else if (!::wb::tx_in_flight()) Inventory::TickQueuedAddsOnly();   // 1.0.5: a long-waiting add is not starved by back-to-back commits
            if (!::wb::tx_active()) ::wb::keep_items_tick();   // Crimson Bridge: items don't decrease
            ::wb::snap_aim_tick();   // Crimson Bridge: bow snap aim (camera yaw/pitch only)
            if (!::wb::tx_active()) ::wb::trust_tick();   // Crimson Bridge: max trust request
            core::TickMetrics::Record(core::TickPart::Inventory, tickStart);

            // Run a queued armor-dye apply (calls engine code, so it must be
            // here on the game thread, same as the inventory add path).
            tickStart = core::TickMetrics::Now();
            if (!::wb::tx_active()) Dye::Tick();   // guard gate
            core::TickMetrics::Record(core::TickPart::Dye, tickStart);

            // Re-apply equipped effects after an abyss-gear socket edit (same
            // engine pass, same game-thread requirement as the dye apply).
            tickStart = core::TickMetrics::Now();
            if (!::wb::tx_active()) Equipment::Tick();   // guard gate
            core::TickMetrics::Record(core::TickPart::Equipment, tickStart);

            // Upkeep Trust Multiplier hook state (only engaged when toggle is on)
            if (!::wb::tx_active()) Friendly::Tick();   // guard gate

            // Expire marker teleport temporary fall protection
            ServiceProtectionExpiry();

            ::wb::nexus_tick();   // Crimson Bridge: Nexus travel (nexus.cpp), game thread

            // Fire a queued fast-travel on the game thread (matching the game).
            if (g_pendValid.load(std::memory_order_acquire) && g_travelFn)
            {
                const int scene = g_pendScene.load(std::memory_order_relaxed);
                const int index = g_pendIndex.load(std::memory_order_relaxed);
                g_pendValid.store(false, std::memory_order_release);
                if (scene >= 0 && index >= 0)
                {
                    __try { g_travelFn(nullptr, scene, static_cast<unsigned int>(index), 0); }
                    __except (EXCEPTION_EXECUTE_HANDLER) {}
                }
            }

            // Build the catalog here: the area-name table lazy-loads its rows,
            // so this must run where the game itself would run it.
            if (g_catalogRequested.load(std::memory_order_acquire) &&
                !g_catalogReady.load(std::memory_order_acquire))
            {
                if (BuildCatalogGameThread())
                {
                    g_catalogReady.store(true, std::memory_order_release);
                    g_catalogRequested.store(false, std::memory_order_release);
                }
                else
                {
                    // Registry not up yet (not in-world). Retry on a later tick;
                    // clear the request so the menu re-arms it while open.
                    g_catalogRequested.store(false, std::memory_order_release);
                }
            }

            float pos[3];
            if (ReadVec3(static_cast<uintptr_t>(moveOwner) + kOff_MoveOwner_Position, pos))
            {
                g_posX.store(pos[0], std::memory_order_relaxed);
                g_posY.store(pos[1], std::memory_order_relaxed);
                g_posZ.store(pos[2], std::memory_order_relaxed);
                g_posValid.store(true, std::memory_order_relaxed);
            }
            return result;
        }

        // --- Data-table resolver discovery -----------------------------------
        // The resolver body is a template clone shared by ~25 data-table
        // resolvers, so we anchor on the unique table-name string instead:
        // find the `lea r8, "<TableName>"` (the lazy-load path passes the
        // table name), then walk back to the clone's prologue.
        //
        // Each string has SEVERAL `lea r8` references (the table-open helper
        // and sibling functions reference it too), so the prologue check is
        // part of the match test: only the lea that sits INSIDE the resolver
        // clone has the prologue within range above it.
        //
        // Two clone variants exist, differing only in the key load: 32-bit
        // keys (`mov edi,[rcx]`, most tables) and 16-bit keys
        // (`movzx edi, word ptr [rcx]`, e.g. iteminfo and buffinfo); the
        // trailing `mov rbx, cs:<registry>` we resolve shifts by the one-byte
        // difference. No current caller uses key16 (Super Run once did); it
        // stays for the u16-keyed tables the buff work will need.
        uintptr_t FindResolverPrologueAbove(uintptr_t lea, bool key16)
        {
            // Concrete prologue bytes of the resolver clone (kSig_TableResolverPrologue).
            static const uint8_t kPrologue32[] = {
                0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18,
                0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x8B, 0x39,
                0x48, 0x8B, 0x1D,
            };
            static const uint8_t kPrologue16[] = {
                0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18,
                0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x0F, 0xB7, 0x39,
                0x48, 0x8B, 0x1D,
            };
            static const uint8_t kPrologueShort[] = {   // Crimson Bridge: TU 2.04 resolver clone
                0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x08, 0x49, 0x89, 0x6B, 0x18, 0x49, 0x89, 0x73, 0x20,
                0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x8B, 0xFA, 0x48, 0x8B, 0x1D
            };
            const uint8_t* pro = key16 ? kPrologue16 : kPrologue32;
            const size_t   len = key16 ? sizeof(kPrologue16) : sizeof(kPrologue32);
            for (size_t back = 0x20; back <= kMax_LeaToPrologue; ++back)
            {
                const uintptr_t cand = lea - back;
                bool hit = true;
                __try
                {
                    for (size_t i = 0; i < len; ++i)
                        if (*reinterpret_cast<const uint8_t*>(cand + i) != pro[i]) { hit = false; break; }
                    if (!hit)
                    {
                        hit = true;
                        for (size_t i = 0; i < sizeof(kPrologueShort); ++i)
                            if (*reinterpret_cast<const uint8_t*>(cand + i) != kPrologueShort[i]) { hit = false; break; }
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER) { hit = false; }
                if (hit) return cand;
            }
            return 0;
        }

        struct TableScan { const char* tableName; bool key16; uintptr_t fn; };

        bool LeaIsResolverTableRef(uintptr_t match, void* ctx)
        {
            TableScan* scan = static_cast<TableScan*>(ctx);
            const uintptr_t target = mem::ResolveRipAt(match, 7);
            char buf[40];
            if (!ReadCString(target, buf, sizeof(buf))) return false;
            if (strcmp(buf, scan->tableName) != 0) return false;
            const uintptr_t fn = FindResolverPrologueAbove(match, scan->key16);
            if (!fn) return false; // right string, wrong function - keep scanning
            scan->fn = fn;
            return true;
        }

        bool ResolveTableResolver(const char* tableName, TableResolve_t* fnOut, uintptr_t* globalOut,
                                  bool key16 = false)
        {
            TableScan scan{ tableName, key16, 0 };
            mem::FindPatternIf(kSig_LeaR8Rip, &LeaIsResolverTableRef, &scan);
            if (!scan.fn) return false;
            *fnOut = reinterpret_cast<TableResolve_t>(scan.fn);
            *globalOut = 0;

            uintptr_t movOff = key16 ? kOff_ItemResolver_MovGlobal : kOff_TableResolver_MovGlobal;
            if (*reinterpret_cast<const uint8_t*>(scan.fn) == 0x4C) movOff = 0x1A;   // Crimson Bridge: TU 2.04 clone
            {   // never take anything but `mov rbx,[rip+registry]` as the registry global
                const uint8_t* mv_ = reinterpret_cast<const uint8_t*>(scan.fn + movOff);
                if (!(mv_[0] == 0x48 && mv_[1] == 0x8B && mv_[2] == 0x1D)) return false;
            }
            uintptr_t candGlobal = mem::ResolveRipAt(scan.fn + movOff, kLen_MovGlobalInstr);
            if (candGlobal >= kMinPointer)
            {
                *globalOut = candGlobal;
                return true;
            }

            // Dynamic scan forward from fn entry for any mov reg64, [rip+disp32]
            for (uintptr_t p = scan.fn; p + 7 <= scan.fn + 0x40; ++p)
            {
                const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
                if ((b[0] == 0x48 || b[0] == 0x4C) && b[1] == 0x8B &&
                    (b[2] == 0x05 || b[2] == 0x0D || b[2] == 0x15 || b[2] == 0x1D ||
                     b[2] == 0x25 || b[2] == 0x2D || b[2] == 0x35 || b[2] == 0x3D))
                {
                    uintptr_t g = mem::ResolveRipAt(p, 7);
                    if (g >= kMinPointer)
                    {
                        uintptr_t tbl = 0;
                        if (ReadPtr(g, &tbl) && tbl >= kMinPointer)
                        {
                            *globalOut = g;
                            return true;
                        }
                    }
                }
            }
            return *globalOut != 0;
        }
    }

    bool Teleport::Install()
    {
        if (!mem::InstallHook("teleport: movement-update", kSig_MoveUpdate, "",
                              &hkMoveUpdate, &oMoveUpdate, &g_moveUpdateTarget))
        {
            // 2026-12-12: another mod (MasterLooter, Regimented Kliff, DMM) put a jump at the start: hook on top of it
            // when the address is known for this game version and the rest of the function is unchanged (public_info.cpp).
            const uintptr_t p = ::wb::sig_gate_allows(kSig_MoveUpdate, "move_update") ? ::wb::move_update_under_foreign_jump() : 0;
            void* t = reinterpret_cast<void*>(p);
            MH_STATUS cs = p ? MH_CreateHook(t, reinterpret_cast<void*>(&hkMoveUpdate), reinterpret_cast<void**>(&oMoveUpdate)) : MH_ERROR_NOT_EXECUTABLE;
            if (cs == MH_ERROR_ALREADY_CREATED && oMoveUpdate) cs = MH_OK;
            if (cs == MH_OK) cs = MH_EnableHook(t);
            if (!p || cs != MH_OK)
            {
                if (p) LOG_ERR("teleport: movement-update hook on top of the other mod failed (%s).", MH_StatusToString(cs));
                LOG_ERR("teleport: movement-update signature NOT FOUND - position tracking disabled.");
                oMoveUpdate = nullptr;
                return false;
            }
            g_moveUpdateTarget = t;
            LOG_OK("teleport: movement-update hook installed on top of another mod's hook @ %p", t);
        }

        // Resolve the fast-travel trigger + the destination registry global.
        // Non-fatal if missing: position tracking still works, the fast-travel
        // menu just stays empty (logged).
        uintptr_t travel = mem::FindPattern(kSig_TravelToNode);
        if (!travel)
            travel = mem::FindPattern(kSig_TravelToNode_TU206);
        if (!travel)
            travel = mem::FindPattern(kSig_TravelToNode_TU201);
        if (!travel)
            travel = mem::FindPattern(kSig_TravelToNode_TU200);
        if (!travel)
            travel = mem::FindPattern(kSig_TravelToNode_Legacy);

        if (travel)
        {
            g_travelFn = reinterpret_cast<TravelFn>(travel);
        }
        else
        {
            LOG_ERR("teleport: fast-travel trigger signature NOT FOUND - fast-travel menu disabled.");
        }

        if (::wb::tbl_lazy()) { g_sceneResolver = &LazySceneRow; LazySceneFill(); }   // Crimson Bridge 3840: lazy scene table
        if (!g_sceneResolver && !ResolveTableResolver(kStr_GimmickSceneTable, &g_sceneResolver, &g_registryGlobal))
            LOG_ERR("teleport: scene-registry resolver NOT FOUND - fast-travel menu disabled.");
        else
            LOG_OK("teleport: scene resolver 0x%p registry 0x%p travel 0x%p.", reinterpret_cast<void*>(g_sceneResolver),
                   reinterpret_cast<void*>(g_registryGlobal), reinterpret_cast<void*>(g_travelFn));   // 3462: 1405555E0 / 1471BCC88 / 140721250

        // Named area boxes for waypoint labels (optional - degrades gracefully).
        if (!ResolveTableResolver(kStr_LevelNameTable, &g_lvlResolver, &g_lvlRegistryGlobal))
        {
            if (true /* Crimson Bridge: regioninfo is not a LevelName table */)
            {
                if (true /* Crimson Bridge: fieldinfo is not a LevelName table */)
                {
                    LOG_WARN("teleport: area-name resolver not found - waypoint names fall back to indices.");
                }
            }
        }

        // Locomotion sub-step driver (Super Run & horizontal drive velocity scaling).
        if (!mem::InstallHook("teleport: loco-stepper", kSig_LocoStepper, nullptr,
                              &hkLocoStep, &oLocoStep, &g_locoStepTarget))
        {
            mem::InstallHook("teleport: loco-stepper legacy", kSig_LocoStepper_Legacy, nullptr,
                             &hkLocoStep, &oLocoStep, &g_locoStepTarget);
        }


        // Map Marker Teleport subsystem (clean-room marker capture from crimsondesert-main).
        InitMarkerSubsystem();

        return true;
    }

    void Teleport::Remove()
    {
        RemoveMarkerHooks();
        g_markerReady = false;
        mem::RemoveHook(&g_locoStepTarget);
        mem::RemoveHook(&g_moveUpdateTarget);
        g_posValid.store(false, std::memory_order_relaxed);
    }

    bool Teleport::GetLastPosition(float* x, float* y, float* z)
    {
        if (!g_posValid.load(std::memory_order_relaxed)) return false;
        *x = g_posX.load(std::memory_order_relaxed);
        *y = g_posY.load(std::memory_order_relaxed);
        *z = g_posZ.load(std::memory_order_relaxed);
        return true;
    }

    bool Teleport::GetFlightEngaged()
    {
        return g_flightEngaged.load(std::memory_order_relaxed);
    }

    unsigned long Teleport::MoveHookThread() { return g_moveHookTid.load(std::memory_order_relaxed); }
    unsigned long long Teleport::MoveHookLastMs() { return g_moveHookLastMs.load(std::memory_order_relaxed); }


    uintptr_t Teleport::GetMoveOwner()
    {
        return g_playerMoveOwner.load(std::memory_order_acquire);
    }

    bool Teleport::CopyPositionToClipboard()
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (!GetLastPosition(&x, &y, &z)) return false;

        char text[96];
        const int len = snprintf(text, sizeof(text), "%.2f %.2f %.2f", x, y, z);
        if (len <= 0) return false;
        const size_t bytes = static_cast<size_t>(len) + 1; // include the terminator

        if (!OpenClipboard(nullptr)) return false;

        bool ok = false;
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (mem)
        {
            if (void* dst = GlobalLock(mem))
            {
                memcpy(dst, text, bytes);
                GlobalUnlock(mem);
                EmptyClipboard();
                ok = SetClipboardData(CF_TEXT, mem) != nullptr;
            }
            if (!ok) GlobalFree(mem); // ownership only transfers to the clipboard on success
        }
        CloseClipboard();
        return ok;
    }

    // --- Fast travel / map-gimmick catalog ---------------------------------
    bool Teleport::LoadCatalog()
    {
        if (g_catalogReady.load(std::memory_order_acquire)) return true;
        if (!g_registryGlobal || !g_sceneResolver) return false; // discovery failed
        // Ask the game thread to build it; ready on a later frame.
        g_catalogRequested.store(true, std::memory_order_release);
        return false;
    }

    bool Teleport::CatalogReady()
    {
        return g_catalogReady.load(std::memory_order_acquire);
    }

    size_t Teleport::CategoryCount()
    {
        if (!CatalogReady()) return 0;
        return g_categories.size();
    }

    bool Teleport::GetCategory(size_t cat, const char** name, size_t* nodeCount)
    {
        if (!CatalogReady() || cat >= g_categories.size()) return false;
        *name = g_categories[cat].name.c_str();
        *nodeCount = g_categories[cat].nodes.size();
        return true;
    }

    // The catalog is built whole in one eager pass (BuildCatalogGameThread),
    // so by the time it's ready every category's nodes already exist.
    bool Teleport::EnsureCategoryNodes(size_t cat)
    {
        return CatalogReady() && cat < g_categories.size();
    }

    size_t Teleport::NodeCount(size_t cat)
    {
        if (!CatalogReady() || cat >= g_categories.size()) return 0;
        return g_categories[cat].nodes.size();
    }

    bool Teleport::GetNode(size_t cat, size_t node, const char** label, float* x, float* y, float* z)
    {
        if (!CatalogReady() || cat >= g_categories.size()) return false;
        const TpCategory& c = g_categories[cat];
        if (node >= c.nodes.size()) return false;
        *label = c.nodes[node].label.c_str();
        *x = c.nodes[node].x;
        *y = c.nodes[node].y;
        *z = c.nodes[node].z;
        return true;
    }

    bool Teleport::TravelToNode(size_t cat, size_t node)
    {
        if (!g_travelFn || !CatalogReady() || cat >= g_categories.size()) return false;
        const TpCategory& c = g_categories[cat];
        if (node >= c.nodes.size()) return false;

        g_pendScene.store(c.nodes[node].sceneId, std::memory_order_relaxed);
        g_pendIndex.store(c.nodes[node].index, std::memory_order_relaxed);
        g_pendValid.store(true, std::memory_order_release);
        return true;
    }

    // --- Map Marker Teleport ------------------------------------------------
    bool Teleport::MarkerReady()
    {
        return g_markerReady || g_authoritativeHooksInstalled || (g_setDestMarkerTarget != nullptr) || (g_destMarkerController.load(std::memory_order_relaxed) != 0);
    }

    bool Teleport::HasMarker()
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        return GetMarkerPosition(&x, &y, &z);
    }

    bool Teleport::GetMarkerPosition(float* x, float* y, float* z)
    {
        Vec3 marker{};
        if (!FindActiveMarker(marker)) return false;

        // Apply the same origin offset that TeleportToMarker uses so the
        // coordinates shown in the menu exactly match the actual landing spot.
        Vec3 origin{};
        if (g_markerOriginAddress != 0 && mem::ReadVec3(g_markerOriginAddress, &origin.x) && FiniteCoordinate(origin))
        {
            marker.x -= origin.x;
            marker.z -= origin.z;
        }

        float my = marker.y;
        const auto& st = State::Get();
        if (st.markerFallbackHeight > 0.0f)
            my = st.markerFallbackHeight;
        else if (my == 0.0f || std::abs(my) < 1.0f)
            my = 800.0f;

        if (x) *x = marker.x;
        if (y) *y = my;
        if (z) *z = marker.z;
        return true;
    }

    void Teleport::ClearMarker()
    {
        const uintptr_t ctrl = g_destMarkerController.load(std::memory_order_acquire);
        if (ctrl >= kMinPointer)
        {
            Write8(ctrl + kOff_DestMarker_Active, 0);
            Write16(ctrl + 0x1ED, 0x300);
        }
        g_destMarkerHasCoords.store(false, std::memory_order_release);
        g_destMarkerController.store(0, std::memory_order_release);
        g_destMarkerXY.store(0, std::memory_order_release);
        g_destMarkerZ.store(0, std::memory_order_release);
        ClearActiveMarker();
    }

    bool Teleport::IsProtected()
    {
        const uint64_t deadline = g_markerProtectDeadline.load(std::memory_order_relaxed);
        return (deadline != 0 && GetTickCount64() < deadline);
    }

    void Teleport::ActivateProtection(uint64_t initialDurationMs)
    {
        const uint64_t now = GetTickCount64();
        g_protectionStartTime.store(now, std::memory_order_relaxed);
        g_markerProtectDeadline.store(now + initialDurationMs, std::memory_order_release);
        g_markerProtectFlag.store(1, std::memory_order_release);
    }

    Teleport::MarkerStatus Teleport::TeleportToMarker(float fallbackHeight)
    {
        if (!MarkerReady())
            return MarkerStatus::NotReady;

        const uintptr_t moveOwner = g_playerMoveOwner.load(std::memory_order_acquire);
        const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_acquire);
        if (moveOwner < kMinPointer && markerPlayer < kMinPointer)
            return MarkerStatus::NoPlayer;
        if (g_pendingMarkerTp.load(std::memory_order_acquire))
            return MarkerStatus::UnsafeContext;

        Vec3 marker{};
        if (!FindActiveMarker(marker))
            return MarkerStatus::NoMarker;

        LOG_OK("teleport: TeleportToMarker -> dest world=(%.2f, %.2f, %.2f)", marker.x, marker.y, marker.z);

        Vec3 origin{};
        if (g_markerOriginAddress != 0 && mem::ReadVec3(g_markerOriginAddress, &origin.x) && FiniteCoordinate(origin))
        {
            // Valid origin resolved
        }
        else
        {
            origin = { 0.0f, 0.0f, 0.0f };
        }

        const bool usesFallbackHeight = (marker.y == 0.0f || std::abs(marker.y) < 1.0f);
        float height = marker.y;
        const auto& st = State::Get();
        if (fallbackHeight > 0.0f)
        {
            height = fallbackHeight;
        }
        else if (st.markerFallbackHeight > 0.0f)
        {
            height = st.markerFallbackHeight;
        }
        else if (usesFallbackHeight)
        {
            const float curY = g_posY.load(std::memory_order_relaxed);
            if (curY > 200.0f && curY < 3000.0f)
                height = curY + 25.0f;
            else
                height = 850.0f;
        }
        else
        {
            height = marker.y - origin.y;
        }

        const Vec3 destination{
            marker.x - origin.x,
            height + kMarker_DestLift,
            marker.z - origin.z,
        };
        if (!FiniteCoordinate(destination))
            return MarkerStatus::InvalidCoordinates;

        LOG_OK("teleport: TeleportToMarker -> final destination (%.2f, %.2f, %.2f) [origin=(%.2f, %.2f, %.2f) height=%.2f lift=%.2f]",
            destination.x, destination.y, destination.z, origin.x, origin.y, origin.z, height, kMarker_DestLift);

        g_pendingDestX.store(destination.x, std::memory_order_relaxed);
        g_pendingDestY.store(destination.y, std::memory_order_relaxed);
        g_pendingDestZ.store(destination.z, std::memory_order_relaxed);
        g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
        g_pendingFromMapMarker.store(true, std::memory_order_relaxed);
        g_pendingMarkerNotify.store(true, std::memory_order_relaxed);
        g_markerResultReady.store(false, std::memory_order_relaxed);
        g_pendingMarkerTp.store(true, std::memory_order_release);
        LOG("teleport: map marker queued for (%.2f, %.2f, %.2f).",
            destination.x, destination.y, destination.z);
        return MarkerStatus::Queued;
    }

    bool Teleport::ConsumeMarkerResult(MarkerStatus* status)
    {
        if (!status || !g_markerResultReady.exchange(false, std::memory_order_acq_rel))
            return false;
        *status = g_markerResult.load(std::memory_order_relaxed);
        return true;
    }

    bool Teleport::TeleportToCoordinates(float x, float y, float z)
    {
        const uintptr_t moveOwner = g_playerMoveOwner.load(std::memory_order_acquire);
        const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_acquire);
        if (moveOwner < kMinPointer && markerPlayer < kMinPointer)
            return false;
        if (g_pendingMarkerTp.load(std::memory_order_acquire))
            return false;

        const Vec3 destination{ x, y, z };
        if (!FiniteCoordinate(destination))
            return false;

        g_pendingDestX.store(destination.x, std::memory_order_relaxed);
        g_pendingDestY.store(destination.y, std::memory_order_relaxed);
        g_pendingDestZ.store(destination.z, std::memory_order_relaxed);
        g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
        g_pendingFromMapMarker.store(false, std::memory_order_relaxed);
        g_pendingMarkerNotify.store(false, std::memory_order_relaxed);
        g_pendingMarkerTp.store(true, std::memory_order_release);

        return true;
    }
}

// Crimson Bridge (port_sources patch_world_origin): floating world origin for src/places.cpp
namespace trinity::game
{
    bool CbWorldOrigin(float* xyz)
    {
        const uintptr_t a = g_markerOriginAddress;
        if (a < kMinPointer || !xyz) return false;
        Vec3 v{};
        if (!mem::ReadVec3(a, &v.x) || !FiniteCoordinate(v)) return false;
        xyz[0] = v.x; xyz[1] = v.y; xyz[2] = v.z;
        return true;
    }
}

// Crimson Bridge (port_sources patch_marker_world): raw marker pin (world coords) for src/places.cpp
namespace trinity::game
{
    bool CbMarkerWorld(float* xyz)
    {
        if (!xyz) return false;
        Vec3 m{};
        if (!FindActiveMarker(m) || !FiniteCoordinate(m)) return false;
        xyz[0] = m.x; xyz[1] = m.y; xyz[2] = m.z;
        return true;
    }
}

// Crimson Bridge (port_sources patch_nexus): the game's own Abyss Nexus fast travel to ANY world coordinates (src/nexus.cpp).
// 0x721250 TravelToNode(flag 0) reads the node transform once (0x18070B0: +0x58 world xf composed with the +0x80 offset xf),
// then 0xBA4AD0 posts the loading UI and sends TrocTrReloadStageStartReq (0xC02) with that transform. GAME THREAD ONLY.
namespace trinity::game
{
    bool CbNexusReady(uintptr_t* registryGlobal)
    {
        LazySceneFill();
        if (registryGlobal) *registryGlobal = g_registryGlobal;
        return g_travelFn != nullptr && g_sceneResolver != nullptr && g_registryGlobal != 0;
    }

    // POD-only (SEH): info20 = node +0x58 world xf (scale3 quat4 pos3) + +0x80 offset xf, read BEFORE any write.
    static int CbNexusTravelRow(int scene, int node, uintptr_t row, const float* worldPos, const float* quat, float* info20)
    {
        float xf[20]; unsigned char saved[28];
        const uintptr_t kNodeXf_ = ::wb::heal_fo("LevelGimmickSceneObjectData", 0x58);   // _worldTransform (0x48 on 3840)
        __try { memcpy(xf, reinterpret_cast<const void*>(row + kNodeXf_), sizeof(xf)); memcpy(saved, reinterpret_cast<const void*>(row + kNodeXf_ + 0xC), sizeof(saved)); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -4; }
        for (int i = 0; i < 3; ++i) if (!(std::fabs(xf[i] - 1.0f) < 0.01f)) return -4;          // world scale (1,1,1)
        const float qn = xf[3] * xf[3] + xf[4] * xf[4] + xf[5] * xf[5] + xf[6] * xf[6];
        if (!(std::fabs(qn - 1.0f) < 0.02f)) return -4;                                          // unit quaternion
        for (int i = 7; i < 10; ++i) if (!(std::fabs(xf[i]) < 200000.0f)) return -4;           // finite position
        for (int i = 10; i < 13; ++i) if (!(std::fabs(xf[i] - 1.0f) < 0.01f)) return -4;        // offset scale (1,1,1)
        if (info20) for (int i = 0; i < 20; ++i) info20[i] = xf[i];
        int r = -5;
        if (!worldPos)
        {
            __try { r = g_travelFn(nullptr, scene, static_cast<unsigned int>(node), 0) ? 1 : 0; }
            __except (EXCEPTION_EXECUTE_HANDLER) { r = -5; }
            return r;
        }
        __try
        {
            __try
            {
                if (quat) memcpy(reinterpret_cast<void*>(row + kNodeXf_ + 0xC), quat, 16);
                memcpy(reinterpret_cast<void*>(row + kNodeXf_ + 0x1C), worldPos, 12);
                r = g_travelFn(nullptr, scene, static_cast<unsigned int>(node), 0) ? 1 : 0;   // flag 0 = node travel path
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { r = -5; }
        }
        __finally
        {
            memcpy(reinterpret_cast<void*>(row + kNodeXf_ + 0xC), saved, sizeof(saved));   // the row is borrowed for this one call only
        }
        return r;
    }

    // rc 1 sent, 0 game refused, -1 not resolved, -2 another teleport pending, -3 bad scene/node, -4 row layout, -5 exception
    int CbNexusTravel(int scene, int node, const float* worldPos, const float* quat, float* info20)
    {
        if (!g_travelFn || !g_sceneResolver) return -1;
        if (g_pendingMarkerTp.load(std::memory_order_acquire) || g_pendValid.load(std::memory_order_acquire)) return -2;
        if (scene < 0 || node < 0) return -3;
        const uintptr_t d = CallTableResolver(g_sceneResolver, static_cast<uint32_t>(scene));
        uint32_t nc = 0; uintptr_t na = 0;
        if (d < kMinPointer || !Read32(d + kOff_SceneDesc_NodeCount, &nc) || nc == 0 || nc > 100000 || static_cast<uint32_t>(node) >= nc)
        { LOG_WARN("nexus: scene %d node %d refused: desc %p count %u (count field +0x%llx)", scene, node, reinterpret_cast<void*>(d), nc,
                   static_cast<unsigned long long>(kOff_SceneDesc_NodeCount)); return -3; }
        if (!ReadPtr(d + kOff_SceneDesc_NodeArray, &na) || na < kMinPointer) return -3;
        const uintptr_t st_ = ::wb::scene_node_stride(na); if (!st_) return -4;   // node size measured (0xC0 on 3840)
        return CbNexusTravelRow(scene, node, na + st_ * static_cast<uintptr_t>(node), worldPos, quat, info20);
    }
}

