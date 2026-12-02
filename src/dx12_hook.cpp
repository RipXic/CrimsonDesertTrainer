// Ported from Trinity (MIT License, Copyright (c) 2026 XeTrinityz; vTweak by ReXooGen/Lian).
// https://github.com/XeTrinityz/Trinity - see ref\trinity\LICENSE. Edited for Crimson Bridge by
// tools\port_sources.py: includes route through trinity_glue.h, teleport hotkey removed.
#include "dx12_hook.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <vector>

#include <MinHook.h>
#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>

#include "trinity/hooks/xinput_hook.h"
#include "hdr_composite_shader.h"
#include "trinity_glue.h"
#include "trinity/game/player.h"
#include "skin.h"
#include <atomic>
#include <string>
#include <cfloat>
#include <intrin.h>   // _ReturnAddress (hkExecuteCommandLists: who fed the queue)
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb_image_write.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

namespace trinity::hooks
{
    // --- Original function pointers -----------------------------------------
    using Present_t         = HRESULT (WINAPI*)(IDXGISwapChain3*, UINT, UINT);
    using ResizeBuffers_t   = HRESULT (WINAPI*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
    using ExecuteCmdLists_t = void    (WINAPI*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
    using SetColorSpace1_t  = HRESULT (WINAPI*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);

    static Present_t         oPresent             = nullptr;
    static ResizeBuffers_t   oResizeBuffers       = nullptr;
    static ExecuteCmdLists_t oExecuteCommandLists = nullptr;
    static SetColorSpace1_t  oSetColorSpace1      = nullptr;

    // --- Frame Generation (DLSS-G) support ----------------------------------
    // To draw over DLSS Frame Generation we must render on the swapchain the
    // GAME presents to - the writable, pre-interpolation one - NOT the native
    // swapchain Streamline pushes finished frames through (its buffers are
    // read-only to us => DXGI_ERROR_ACCESS_DENIED, device removed).
    //
    // The proven approach (OptiScaler / ReShade): WRAP, don't detour. We return a
    // WrappedIDXGISwapChain to the game that forwards every method to the real
    // (Streamline-proxy) swapchain but intercepts Present/Present1 to draw the
    // overlay first. The wrapper is handed out by a VirtualProtect vtable-slot
    // patch of the factory's CreateSwapChain*/CreateSwapChainForHwnd - NOT a
    // MinHook detour of the DXGI exports (that deadlocked startup and fought
    // Streamline's own interposer). See InstallSwapChainCreationPatch.
    using CSFH_t = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

    static CSFH_t oFactoryCreateSwapChainForHwnd = nullptr;

    // Set once a swapchain has been wrapped: the wrapper now does all overlay
    // drawing, so the native Present byte-hook must stop drawing (its buffers are
    // Streamline's read-only finished frames). Never cleared for the session.
    static bool g_wrapperActive = false;

    // Reentrancy guard for swapchain creation. When the game calls our patched
    // CreateSwapChainForHwnd, the real implementation (Streamline's interposer)
    // can itself create swapchains through the SAME class vtable slot we patched -
    // and it does exactly this every time Frame Generation is toggled, since SL is
    // spec-required to tear down and recreate the swapchain on an FG on/off. Only
    // the OUTERMOST call (the one the game made) may be wrapped; nested internal
    // ones are Streamline's own plumbing and must pass straight through, or we
    // recurse into the interposer mid-(re)creation and hang / remove the device.
    // This is the crash that appears "after a couple loads": the first swapchain
    // wraps cleanly, then an FG toggle re-enters us during SL's rebuild.
    static thread_local bool t_inSwapChainCreate = false;

    // The window our wrapped (main) swapchain belongs to. The engine and Streamline
    // can spin up auxiliary swapchains on other windows; we only ever want the one
    // the game renders the world into. Locked on the first successful wrap so later
    // auxiliary creations are ignored.
    static HWND g_wrappedHwnd = nullptr;

    // --- Rendering resources ------------------------------------------------
    struct FrameContext
    {
        ID3D12CommandAllocator*     commandAllocator = nullptr;
        ID3D12Resource*             renderTarget     = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle        = {};
        UINT64                      fenceValue       = 0; // GPU signal for this frame's overlay work
    };

    static ID3D12Device*              g_device      = nullptr;
    static ID3D12DescriptorHeap*      g_rtvHeap     = nullptr;
    static ID3D12DescriptorHeap*      g_srvHeap     = nullptr;
    static ID3D12GraphicsCommandList* g_commandList = nullptr;
    // SRV heap capacity: slot 0 ImGui font, slots 1-3 the fixed UI atlases,
    // the rest a session budget for lazily-loaded per-item icons (~64KB of
    // GPU memory each; see icons.cpp).
    //
    // Raised from 512 for Inventory -> Add Item: that browses the game's WHOLE
    // item catalog rather than just what you carry, so the number of distinct
    // icons a session can touch went from "a few hundred at most" to thousands.
    // Icons are loaded on demand and never evicted, so the old budget ran out
    // partway through browsing and every icon after it - including the ones in
    // the Editor - silently drew blank for the rest of the session.
    //
    // The heap itself is cheap (a descriptor is 32 bytes; this is ~128KB). The
    // real cost is one texture per icon actually looked at, so a session that
    // never opens Add Item pays nothing extra. If this is ever exhausted again
    // the answer is LRU eviction, not another bump.
    static constexpr UINT             kSrvHeapSlots = 4096;
    // The most-recent DIRECT queue confirmed to live on the swapchain's device
    // (i.e. the present queue). Published ONLY from hkExecuteCommandLists while
    // the queue argument is guaranteed alive, and AddRef'd - we never keep
    // un-refcounted queue pointers (the engine destroys temporary queues during
    // loading; a cached raw pointer is a use-after-free).
    static ID3D12CommandQueue*        g_presentQueue   = nullptr; // guarded by g_queueLock, AddRef'd
    static CRITICAL_SECTION           g_queueLock;
    static bool                       g_queueLockReady = false;
    // Set once we have the AUTHORITATIVE present queue - the one passed to
    // CreateSwapChainForHwnd, which for D3D12 IS the swapchain's present queue and
    // owns the back buffers. Once pinned, the ExecuteCommandLists heuristic must not
    // replace it: under Multi Frame Generation the busiest DIRECT queue there is
    // Streamline's present pacer, and submitting our overlay on the pacer queue is
    // rejected (ACCESS_DENIED -> device removed). This was the instant-crash cause.
    static bool                       g_presentQueuePinned = false;
    static ID3D12Fence*               g_fence          = nullptr;
    static HANDLE                     g_fenceEvent     = nullptr;
    static UINT64                     g_fenceValue     = 0;
    static std::vector<FrameContext>  g_frames;
    // Crimson Bridge: frame capture (CAPTURE.FRAME) - the finished back buffer, overlay included, read back to a PNG.
    // The ImGui mouse is parked off-screen for a few frames first so no hover / tooltip ends up in the picture.
    static std::atomic<int>           g_capWait{ -1 };      // frames left before the copy; -1 = no capture pending
    static ID3D12Resource*            g_capBuf = nullptr;
    static D3D12_PLACED_SUBRESOURCE_FOOTPRINT g_capFp{};
    static DXGI_FORMAT                g_capFmt = DXGI_FORMAT_UNKNOWN;
    static UINT64                     g_capFence = 0;
    static HANDLE                     g_capDone = nullptr;   // set once the copy is on the GPU (or failed)
    static bool                       g_capOk = false;
    static UINT                       g_bufferCount    = 0;
    // The swapchain our render targets currently describe. Compared by identity
    // each Present so we can rebuild when Streamline (DLSS Frame Generation)
    // silently swaps the native swapchain out from under us - see
    // ReconcileSwapChain. Raw pointer: used ONLY for the identity compare,
    // never dereferenced when stale.
    static IDXGISwapChain3*           g_swapChain      = nullptr;
    static HWND                       g_hwnd           = nullptr;
    // Full back-buffer signature our render targets currently describe. A video
    // settings change (resolution, HDR) resizes the buffers IN PLACE - same
    // swapchain pointer, often the same count - so pointer+count alone can't tell
    // us the buffers moved. Track width/height/format too and rebuild on any
    // change, or our RTVs keep pointing at freed buffers => ACCESS_DENIED.
    static UINT                       g_scWidth        = 0;
    static UINT                       g_scHeight       = 0;
    static DXGI_FORMAT                g_scFormat       = DXGI_FORMAT_UNKNOWN;
    static bool                       g_imguiReady     = false;
    static bool                       g_initFailed     = false;
    static bool                       g_renderDisabled = false;

    // --- HDR-aware overlay compositing ---------------------------------------
    // ImGui always renders into an SDR (R8G8B8A8_UNORM, plain sRGB-gamma
    // numeric) offscreen target - decoupled from whatever pixel format/color
    // space the real back buffer is actually in. A small composite pass then
    // re-encodes that image into the back buffer's ACTUAL color space (scRGB
    // linear or HDR10 PQ) and alpha-blends it in. Without this an HDR back
    // buffer reads our plain 0-1 UI colors as if they were scene-referred /
    // PQ-encoded values directly, and the menu comes out blown-out and
    // oversaturated - the bug this whole section exists to fix.
    static ID3D12Resource*             g_offscreenTex     = nullptr;
    static ID3D12DescriptorHeap*       g_offscreenRtvHeap = nullptr;
    static D3D12_CPU_DESCRIPTOR_HANDLE g_offscreenRtv     = {};
    static UINT                        g_offscreenW       = 0;
    static UINT                        g_offscreenH       = 0;

    // Fixed SRV heap slot for the offscreen texture, reserved right after the
    // ImGui font (slot 0). icons.cpp's fixed atlases + item-icon budget are
    // pushed one slot later to make room (see the IconsInit call below).
    static constexpr UINT kOffscreenSrvSlot = 1;

    static ID3D12RootSignature* g_compositeRootSig = nullptr;
    static ID3D12PipelineState* g_compositePSO     = nullptr;
    static DXGI_FORMAT          g_compositeFormat  = DXGI_FORMAT_UNKNOWN;

    // SDR reference white targeted inside the HDR range (ITU-R BT.2408's
    // recommended "graphics white" for HDR overlays/subtitles). Not the peak
    // brightness - just how bright plain white UI text reads next to the
    // game's own HDR highlights.
    static constexpr float kPaperWhiteNits = 203.0f;

    // The color space the REAL swap chain is currently presenting in. DXGI has
    // no "get current color space" query - the only way to know it is to watch
    // every IDXGISwapChain3::SetColorSpace1 call the engine makes (native path
    // hkSetColorSpace1, wrapped path WrappedIDXGISwapChain::SetColorSpace1).
    // Defaults to plain SDR so nothing changes for players without HDR enabled,
    // or before the engine has told us otherwise.
    static DXGI_COLOR_SPACE_TYPE g_colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

    // 0 = SDR passthrough (byte-identical to drawing straight on the back
    // buffer), 1 = scRGB linear, 2 = HDR10 / ST.2084 PQ. Any other color space
    // (e.g. wide-gamut SDR) falls back to passthrough rather than guessing.
    static UINT CompositeModeForColorSpace(DXGI_COLOR_SPACE_TYPE cs)
    {
        switch (cs)
        {
            case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:    return 1;
            case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return 2;
            default:                                         return 0;
        }
    }

    static void OnColorSpaceChanged(DXGI_COLOR_SPACE_TYPE cs)
    {
        if (cs == g_colorSpace) return;
        g_colorSpace = cs;
        const char* name = CompositeModeForColorSpace(cs) == 2 ? "HDR10 (PQ)"
                          : CompositeModeForColorSpace(cs) == 1 ? "scRGB (linear)"
                          : "SDR";
        LOG("Swapchain color space changed to %s (%d) - overlay compositing %s.",
            name, static_cast<int>(cs),
            CompositeModeForColorSpace(cs) != 0 ? "HDR-adjusted" : "unadjusted");
    }

    // ------------------------------------------------------------------------
    static void CleanupRenderTargets()
    {
        for (auto& f : g_frames)
        {
            if (f.renderTarget) { f.renderTarget->Release(); f.renderTarget = nullptr; }
        }
    }

    static bool CreateRenderTargets(IDXGISwapChain3* swapChain)
    {
        const UINT rtvSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE handle = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();

        // Crimson Bridge 1.0.8: only the RTV slots are set up here. The back buffers themselves are taken per frame in
        // DrawOverlay and released right after the submit. Holding them between frames kept the old swapchain alive when
        // the game / Streamline recreated it (Frame Generation toggle): DXGI then refused the new swapchain for the same
        // window and the game crashed on its null swapchain (Nexus report, CrimsonDesert.exe+0x42F04B6 =
        // GetCurrentBackBufferIndex after a failed recreate).
        (void)swapChain;
        for (UINT i = 0; i < g_bufferCount; ++i)
        {
            g_frames[i].renderTarget = nullptr;
            g_frames[i].rtvHandle    = handle;
            handle.ptr += rtvSize;
        }
        return true;
    }

    static void ReleaseOffscreenTarget()
    {
        if (g_offscreenTex)     { g_offscreenTex->Release();     g_offscreenTex     = nullptr; }
        if (g_offscreenRtvHeap) { g_offscreenRtvHeap->Release(); g_offscreenRtvHeap = nullptr; }
        g_offscreenW = 0;
        g_offscreenH = 0;
    }

    // (Re)creates the offscreen SDR target ImGui renders into, sized to match
    // the real back buffer. A no-op when the size hasn't changed. Requires
    // g_srvHeap to already exist (its SRV lands at the reserved fixed slot).
    static bool CreateOffscreenTarget(UINT width, UINT height)
    {
        if (g_offscreenTex && width == g_offscreenW && height == g_offscreenH)
            return true;

        ReleaseOffscreenTarget();
        if (width == 0 || height == 0)
            return false;

        D3D12_HEAP_PROPERTIES heapProps = {};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width            = width;
        desc.Height           = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels        = 1;
        desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Flags            = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE clear = {};
        clear.Format = desc.Format; // Color left {0,0,0,0} - matches the per-frame clear.

        // Explicit initial state, not COMMON - this is a fresh resource we own
        // outright, and DrawOverlay's first barrier transitions FROM this state.
        if (FAILED(g_device->CreateCommittedResource(
                &heapProps, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear,
                IID_PPV_ARGS(&g_offscreenTex))))
            return false;
        g_offscreenTex->SetName(L"TrinityOverlayOffscreen");

        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc = {};
        rtvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = 1;
        if (FAILED(g_device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&g_offscreenRtvHeap))))
        {
            ReleaseOffscreenTarget();
            return false;
        }
        g_offscreenRtv = g_offscreenRtvHeap->GetCPUDescriptorHandleForHeapStart();
        g_device->CreateRenderTargetView(g_offscreenTex, nullptr, g_offscreenRtv);

        const UINT inc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE srv = g_srvHeap->GetCPUDescriptorHandleForHeapStart();
        srv.ptr += static_cast<SIZE_T>(kOffscreenSrvSlot) * inc;
        g_device->CreateShaderResourceView(g_offscreenTex, nullptr, srv);

        g_offscreenW = width;
        g_offscreenH = height;
        return true;
    }

    // Builds the composite pass's PSO for the given back-buffer format (cheap:
    // no textures, no font atlas - just a tiny fullscreen-triangle pipeline) and
    // caches it. Rebuilds only when the format actually changes (HDR toggle,
    // which reallocates the swap chain with a different back-buffer format).
    // The root signature never depends on format, so it's created once and reused.
    static bool CreateCompositePipeline(DXGI_FORMAT rtvFormat)
    {
        if (!g_compositeRootSig)
        {
            D3D12_DESCRIPTOR_RANGE srvRange = {};
            srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors                     = 1;
            srvRange.BaseShaderRegister                 = 0;
            srvRange.OffsetInDescriptorsFromTableStart  = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_ROOT_PARAMETER params[2] = {};
            params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.ShaderRegister = 0;
            params[0].Constants.Num32BitValues  = 4; // uint mode; float paperWhiteNits; float2 pad;
            params[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_PIXEL;

            params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges  = 1;
            params[1].DescriptorTable.pDescriptorRanges    = &srvRange;
            params[1].ShaderVisibility                     = D3D12_SHADER_VISIBILITY_PIXEL;

            D3D12_STATIC_SAMPLER_DESC sampler = {};
            sampler.Filter           = D3D12_FILTER_MIN_MAG_MIP_POINT;
            sampler.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.ComparisonFunc   = D3D12_COMPARISON_FUNC_ALWAYS;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
            rsDesc.NumParameters     = 2;
            rsDesc.pParameters       = params;
            rsDesc.NumStaticSamplers = 1;
            rsDesc.pStaticSamplers   = &sampler;

            ID3DBlob* sig = nullptr;
            ID3DBlob* err = nullptr;
            const HRESULT serialized = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
            if (err) err->Release();
            if (FAILED(serialized))
                return false;

            const HRESULT created = g_device->CreateRootSignature(
                0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_compositeRootSig));
            sig->Release();
            if (FAILED(created))
                return false;
        }

        if (g_compositePSO) { g_compositePSO->Release(); g_compositePSO = nullptr; }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
        pso.pRootSignature = g_compositeRootSig;
        pso.VS = { g_hdrCompositeVS, sizeof(g_hdrCompositeVS) };
        pso.PS = { g_hdrCompositePS, sizeof(g_hdrCompositePS) };
        // Same blend equation ImGui itself uses - straight (non-premultiplied)
        // alpha, so compositing the offscreen sprite reproduces exactly what
        // drawing ImGui directly onto the back buffer would have (mode 0).
        pso.BlendState.RenderTarget[0].BlendEnable    = TRUE;
        pso.BlendState.RenderTarget[0].SrcBlend       = D3D12_BLEND_SRC_ALPHA;
        pso.BlendState.RenderTarget[0].DestBlend      = D3D12_BLEND_INV_SRC_ALPHA;
        pso.BlendState.RenderTarget[0].BlendOp        = D3D12_BLEND_OP_ADD;
        pso.BlendState.RenderTarget[0].SrcBlendAlpha  = D3D12_BLEND_ONE;
        pso.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        pso.BlendState.RenderTarget[0].BlendOpAlpha   = D3D12_BLEND_OP_ADD;
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.SampleMask                      = 0xFFFFFFFFu;
        pso.RasterizerState.FillMode        = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode        = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.DepthStencilState.DepthEnable   = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets      = 1;
        pso.RTVFormats[0]         = rtvFormat;
        pso.SampleDesc.Count      = 1;

        return SUCCEEDED(g_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&g_compositePSO)));
    }

    static bool EnsureCompositePipeline(DXGI_FORMAT rtvFormat)
    {
        if (g_compositePSO && rtvFormat == g_compositeFormat)
            return true;
        if (!CreateCompositePipeline(rtvFormat))
            return false;
        g_compositeFormat = rtvFormat;
        return true;
    }

    // Block until our last overlay submit has retired so it is safe to release
    // the resources it referenced. Cheap when nothing is in flight.
    static void WaitForOverlayIdle()
    {
        if (g_fence && g_fenceValue && g_fenceEvent &&
            g_fence->GetCompletedValue() < g_fenceValue)
        {
            g_fence->SetEventOnCompletion(g_fenceValue, g_fenceEvent);
            WaitForSingleObject(g_fenceEvent, 1000);
        }
    }

    // Rebuild the RTV heap and per-frame command allocators for a new back-buffer
    // count. The caller must have flushed our overlay work first (WaitForOverlayIdle)
    // and must call CreateRenderTargets afterwards to repopulate the views.
    static bool ResizeFrameResources(UINT newCount)
    {
        CleanupRenderTargets();
        for (auto& f : g_frames)
            if (f.commandAllocator) { f.commandAllocator->Release(); f.commandAllocator = nullptr; }
        if (g_rtvHeap) { g_rtvHeap->Release(); g_rtvHeap = nullptr; }

        g_bufferCount = newCount;
        g_frames.clear();
        g_frames.resize(newCount);

        D3D12_DESCRIPTOR_HEAP_DESC d = {};
        d.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        d.NumDescriptors = newCount;
        d.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(g_device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&g_rtvHeap))))
        {
            LOG_ERR("ResizeFrameResources: RTV heap (%u) creation failed.", newCount);
            return false;
        }

        for (UINT i = 0; i < newCount; ++i)
        {
            if (FAILED(g_device->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                    IID_PPV_ARGS(&g_frames[i].commandAllocator))))
            {
                LOG_ERR("ResizeFrameResources: command allocator %u creation failed.", i);
                return false;
            }
        }
        return true;
    }

    // Keep our render targets pinned to whatever swapchain the game is actually
    // presenting. Streamline's DLSS Frame Generation destroys and recreates the
    // native swapchain when FG is toggled - a new pointer, and usually a larger
    // back-buffer count - WITHOUT routing through ResizeBuffers. Left unhandled,
    // our cached RTVs point at freed buffers and GetCurrentBackBufferIndex() can
    // run past g_frames => device removed. Detect a change by the full back-buffer
    // signature (identity, count, size, format) and rebuild in place. Returns false
    // (skip this frame) if the rebuild fails.
    static bool ReconcileSwapChain(IDXGISwapChain3* swapChain)
    {
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (FAILED(swapChain->GetDesc(&desc)))
            return false;

        const UINT        newW   = desc.BufferDesc.Width;
        const UINT        newH   = desc.BufferDesc.Height;
        const DXGI_FORMAT newFmt = desc.BufferDesc.Format;

        // Compare the FULL back-buffer signature, not just pointer + count. A video
        // settings change (resolution, HDR on/off) reallocates the buffers in place
        // with the same swapchain and often the same count - detecting only
        // pointer/count leaves us drawing into freed buffers (ACCESS_DENIED). This
        // is what crashed on entering / applying game settings.
        if (swapChain == g_swapChain && desc.BufferCount == g_bufferCount &&
            newW == g_scWidth && newH == g_scHeight && newFmt == g_scFormat)
            return true; // unchanged - the common path

        // A different D3D device would invalidate our heaps/fence entirely; that
        // never happens for a DLSS-G toggle (Streamline reuses the device), so
        // rather than attempt a full teardown here we just skip the frame.
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&dev))))
        {
            const bool sameDevice = (dev == g_device);
            dev->Release();
            if (!sameDevice)
            {
                static bool s_warned = false;
                if (!s_warned) { s_warned = true; LOG_ERR("Swapchain device changed - overlay paused this frame."); }
                return false;
            }
        }

        // Our last submit referenced the old buffers/allocators - retire it first.
        WaitForOverlayIdle();

        if (desc.BufferCount != g_bufferCount)
        {
            if (!ResizeFrameResources(desc.BufferCount))
                return false;
        }
        else
        {
            CleanupRenderTargets(); // same count, fresh buffers
        }

        g_hwnd      = desc.OutputWindow;
        g_swapChain = swapChain;
        g_scWidth   = newW;
        g_scHeight  = newH;
        g_scFormat  = newFmt;

        if (!CreateRenderTargets(swapChain))
        {
            LOG_ERR("ReconcileSwapChain: render target rebuild failed.");
            return false;
        }

        // ImGui's own DX12 backend is baked for a FIXED SDR format (see
        // InitImGui) and never needs rebuilding here - only the offscreen
        // target it draws into has to track the back buffer's size.
        if (!CreateOffscreenTarget(g_scWidth, g_scHeight))
        {
            LOG_ERR("ReconcileSwapChain: offscreen target rebuild failed.");
            return false;
        }

        LOG("Swapchain reconciled (%ux%u, %u buffers, fmt %d) - in-place reconfigure.",
            g_scWidth, g_scHeight, g_bufferCount, static_cast<int>(g_scFormat));
        return true;
    }

    static bool InitImGui(IDXGISwapChain3* swapChain)
    {
        // We only get here in the process that actually presents - open the
        // console now and flush the buffered startup logs into it, and claim
        // Trinity.ini so the launcher's copy of the ASI can never save over us.
        Logger::EnableConsole(State::Get().showConsole, State::Get().fileLogging);
        Settings::ClaimOwnership();

        if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&g_device))))
        {
            LOG_ERR("InitImGui: swapChain->GetDevice failed.");
            return false;
        }

        DXGI_SWAP_CHAIN_DESC desc = {};
        swapChain->GetDesc(&desc);
        g_hwnd        = desc.OutputWindow;
        g_bufferCount = desc.BufferCount;
        g_scWidth     = desc.BufferDesc.Width;
        g_scHeight    = desc.BufferDesc.Height;
        g_scFormat    = desc.BufferDesc.Format;
        g_frames.clear();
        g_frames.resize(g_bufferCount);

        // NOTE: no queue selection here. Queues seen before init may already be
        // destroyed (the engine creates temporary devices/queues during loading),
        // so touching them is a use-after-free. The present queue is captured
        // live in hkExecuteCommandLists once g_device is known; DrawOverlay
        // simply skips frames until that has happened (typically 1 frame).

        // Shader-visible SRV heap: slot 0 is the ImGui font atlas, slots 1+
        // our own icon-atlas textures, then the per-item icon budget.
        {
            D3D12_DESCRIPTOR_HEAP_DESC d = {};
            d.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            d.NumDescriptors = kSrvHeapSlots;
            d.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(g_device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&g_srvHeap))))
            {
                LOG_ERR("InitImGui: SRV heap creation failed.");
                return false;
            }
        }

        // RTV heap, one descriptor per back buffer.
        {
            D3D12_DESCRIPTOR_HEAP_DESC d = {};
            d.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            d.NumDescriptors = g_bufferCount;
            d.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            if (FAILED(g_device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&g_rtvHeap))))
            {
                LOG_ERR("InitImGui: RTV heap creation failed.");
                return false;
            }
        }

        // One command allocator per frame + a single command list.
        for (UINT i = 0; i < g_bufferCount; ++i)
        {
            if (FAILED(g_device->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                    IID_PPV_ARGS(&g_frames[i].commandAllocator))))
            {
                LOG_ERR("InitImGui: command allocator %u creation failed.", i);
                return false;
            }
        }

        if (FAILED(g_device->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                g_frames[0].commandAllocator, nullptr,
                IID_PPV_ARGS(&g_commandList))))
        {
            LOG_ERR("InitImGui: command list creation failed.");
            return false;
        }
        g_commandList->Close();
        // Name it so DRED (DumpDred) can tell a fault in OUR overlay submit apart
        // from a Streamline / engine command list.
        g_commandList->SetName(L"TrinityOverlayCmdList");

        // Fence so we never reset an allocator the GPU is still using.
        if (FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))))
        {
            LOG_ERR("InitImGui: fence creation failed.");
            return false;
        }
        g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!g_fenceEvent)
        {
            LOG_ERR("InitImGui: fence event creation failed.");
            return false;
        }

        if (!CreateRenderTargets(swapChain))
        {
            LOG_ERR("InitImGui: render target creation failed.");
            return false;
        }

        if (!CreateOffscreenTarget(g_scWidth, g_scHeight))
        {
            LOG_ERR("InitImGui: offscreen target creation failed.");
            return false;
        }

        // ImGui.
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr; // don't litter the game folder

        ui::InitStyle((static_cast<float>(desc.BufferDesc.Height) / 1080.0f) * State::Get().menuScale);

        ImGui_ImplWin32_Init(g_hwnd);
        // Always a fixed SDR format, independent of the real back buffer's
        // format/color space - see the "HDR-aware overlay compositing" comment
        // above. The composite pass (EnsureCompositePipeline) is what actually
        // targets g_scFormat.
        ImGui_ImplDX12_Init(
            g_device, g_bufferCount, DXGI_FORMAT_R8G8B8A8_UNORM, g_srvHeap,
            g_srvHeap->GetCPUDescriptorHandleForHeapStart(),
            g_srvHeap->GetGPUDescriptorHandleForHeapStart());

        // Load the game's UI icon atlases into the SRV heap (slots 2+; slot 0 is
        // the ImGui font, slot 1 is reserved for the HDR composite offscreen
        // SRV - see kOffscreenSrvSlot). Best effort: if the paks can't be read
        // the menu just falls back to text.
        {
            const UINT inc = g_device->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            ui::IconsInit(g_device, g_srvHeap, inc, 2, kSrvHeapSlots - 96);
            ::wb::skin_init(g_device, g_srvHeap, inc, kSrvHeapSlots - 96, kSrvHeapSlots);   // Crimson Bridge: panel skin
        }

        input::Init(g_hwnd);

        g_swapChain = swapChain; // baseline for ReconcileSwapChain

        LOG_OK("Overlay ready - %ux%u, %u back buffers.",
               desc.BufferDesc.Width, desc.BufferDesc.Height, g_bufferCount);
        return true;
    }

    // --- Hooks --------------------------------------------------------------
    // Adopt q as the queue we submit overlay work on. authoritative=true is for the
    // queue passed to CreateSwapChainForHwnd - for D3D12 that first argument IS the
    // swapchain's present queue, the one that owns the back buffers - which we pin so
    // the ExecuteCommandLists heuristic can never later swap in Streamline's MFG
    // present-pacer queue (submitting there is rejected -> device removed).
    static void PublishPresentQueue(ID3D12CommandQueue* q, bool authoritative)
    {
        if (!q || !g_queueLockReady) return;
        EnterCriticalSection(&g_queueLock);
        if (authoritative || !g_presentQueuePinned)
        {
            if (q != g_presentQueue)
            {
                if (authoritative && g_presentQueuePinned)
                    LOG("Present queue re-pinned on swapchain recreation (%p, prio %d).", static_cast<void*>(q), q->GetDesc().Priority);
                q->AddRef();
                if (g_presentQueue) g_presentQueue->Release();
                g_presentQueue = q;
            }
            if (authoritative && !g_presentQueuePinned)
            {
                g_presentQueuePinned = true;
                const D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
                LOG("Present queue pinned from swapchain creation - owns the back buffers (%p, prio %d).", static_cast<void*>(q), qd.Priority);
            }
        }
        LeaveCriticalSection(&g_queueLock);
    }

    // 1.0.13 (Discord, MysticBacon, DLSS-G): when another mod hides the swapchain creation from us (here
    // PywelNatureSounds.asi patched CreateSwapChainForHwnd first), the queue is never pinned and the heuristic below
    // runs for the whole session. Its "most recent DIRECT queue" then flips onto Streamline's frame-pacing queue (its
    // ExecuteCommandLists come from sl.dlss_g.dll); our overlay submit there is rejected (0x887A002B) and the device is
    // removed a few minutes in. Queues fed from a frame-generation module are never candidates.
    static thread_local int t_inPresent = 0;   // >0 while this thread is inside a real Present (ours forwards it)

    static bool IsFrameGenModule(void* pc)
    {
        static SRWLOCK s_lock = SRWLOCK_INIT;
        static struct { void* base; bool fg; } s_cache[32];
        static int s_n = 0;
        void* base = nullptr;
        if (!RtlPcToFileHeader(pc, &base) || !base) return false;
        AcquireSRWLockShared(&s_lock);
        for (int i = 0; i < s_n; ++i)
            if (s_cache[i].base == base) { const bool fg = s_cache[i].fg; ReleaseSRWLockShared(&s_lock); return fg; }
        ReleaseSRWLockShared(&s_lock);
        char path[MAX_PATH] = {};
        GetModuleFileNameA(static_cast<HMODULE>(base), path, MAX_PATH);
        const char* name = strrchr(path, '\\'); name = name ? name + 1 : path;
        char low[MAX_PATH] = {};
        for (size_t i = 0; name[i] && i + 1 < sizeof low; ++i) low[i] = static_cast<char>(tolower(static_cast<unsigned char>(name[i])));
        // 1.0.14: every Streamline module (sl.interposer / sl.common / sl.dlss_g) - its submits flipped the guess onto
        // the pacing queue (MysticBacon). With Streamline the overlay now waits for the swapchain scan below
        // (TryPinFromSwapChain), which finds the real present queue without guessing.
        const bool ffx = strstr(low, "fidelityfx") || strncmp(low, "ffx", 3) == 0;
        const bool fg = strncmp(low, "sl.", 3) == 0 || strstr(low, "nvngx_dlssg") || strstr(low, "xess_fg") ||
                        (ffx && (strstr(low, "frame") || strstr(low, "_fi")));   // amd_fidelityfx_framegeneration_dx12.dll
        AcquireSRWLockExclusive(&s_lock);
        if (s_n < 32) s_cache[s_n++] = { base, fg };
        ReleaseSRWLockExclusive(&s_lock);
        if (fg) LOG("Present queue: skipping queues fed by %s (frame generation, not the game's present queue).", name);
        return fg;
    }

    // Measured on a test PC with FSR Frame Generation and the pin switched off (dev no_queue_pin.flag), 2026-12-01:
    // two DIRECT queues alternate every frame - the game's own (fed by CrimsonDesert.exe, priority NORMAL) and the
    // frame-generation presentation queue (fed by dxgi.dll / gameoverlayrenderer64.dll from INSIDE Present, priority
    // HIGH). "Most recent" flipped between them and the first overlay draw on the second removed the device
    // (0x887A002B, then CrimsonDesert.exe+0x35838A2 - the exact end of MysticBacon's log). So: submits made during a
    // Present call never count, and once the game's own module has fed a queue only queues it feeds are taken.
    static bool IsGameModule(void* pc)
    {
        static void* s_exe = GetModuleHandleA(nullptr);
        void* base = nullptr;
        return RtlPcToFileHeader(pc, &base) && base == s_exe;
    }
    static std::atomic<bool> g_exeFedSeen{ false };
    // Ground truth from the same PC with the pin on: the pinned (creation) queue is the one DIRECT queue fed BOTH by the
    // game and by the frame-generation module outside Present (FSR FG submits its work on the game's present queue);
    // the game's other DIRECT queues are fed by the game only, the FG presentation queue only from inside Present.
    // So with frame generation: a queue fed by both is pinned; until one is, the overlay does not draw (no panel beats
    // a removed device). Without frame generation the game-fed heuristic stays as it was.
    // Second measurement (pin on, every re-pin logged): when frame generation turns on, the game recreates the
    // swapchain and the creation pin moves to a HIGH-priority queue - the real swapchain's own queue, the one dxgi.dll,
    // the Steam overlay and the Discord overlay feed from INSIDE Present. With the pin off, a queue fed by the game
    // and by FSR FG (the game's render queue) still removed the device. So the reliable source is Present itself: a
    // DIRECT queue that is fed while a real Present runs (by anything but us) is the swapchain's queue - the same
    // queue every other overlay draws on. With frame generation seen and no such queue yet, the overlay waits.
    static std::atomic<bool> g_fgSeen{ false };
    static bool g_pinnedFromPresent = false;   // the pin came from a submit inside Present, not from creation
    static bool g_pinnedFromScan = false;      // the pin came from the swapchain object (TryPinFromSwapChain)
    static void PublishPresentQueue(ID3D12CommandQueue* q, bool authoritative);
    static bool IsOwnModule(void* pc)
    {
        static void* s_me = [] { HMODULE m = nullptr; GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(&IsGameModule), &m); return static_cast<void*>(m); }();
        void* base = nullptr;
        return RtlPcToFileHeader(pc, &base) && base == s_me;
    }

    // 1.0.14 (Discord, MysticBacon, 1.0.13 log, DLSS-G): with Streamline the game's submits arrive from sl.interposer.dll
    // and the pacing ones from sl.common.dll (never from sl.dlss_g.dll), so neither "game-fed" nor "frame generation"
    // matched and the guess flipped between two queues until the device was removed. Ground truth instead: the
    // swapchain object keeps the queue it presents on (the one passed at creation). Every DIRECT queue we see is
    // remembered (pointer only, for matching); the swapchain's memory is scanned for one of them.
    static void* g_seenQueues[16] = {};
    static std::atomic<int> g_seenQueueCount{ 0 };
    static void RememberQueue(ID3D12CommandQueue* q)
    {
        const int n = g_seenQueueCount.load(std::memory_order_acquire);
        for (int i = 0; i < n; ++i) if (g_seenQueues[i] == q) return;
        static SRWLOCK s_l = SRWLOCK_INIT;
        AcquireSRWLockExclusive(&s_l);
        const int m = g_seenQueueCount.load(std::memory_order_relaxed);
        bool have = false; for (int i = 0; i < m; ++i) if (g_seenQueues[i] == q) { have = true; break; }
        if (!have && m < 16) { g_seenQueues[m] = q; g_seenQueueCount.store(m + 1, std::memory_order_release); }
        ReleaseSRWLockExclusive(&s_l);
    }
    // Offset (bytes) of the queue pointer inside the swapchain object, or -1. Reads under SEH only.
    static int ScanSwapChainForQueue(const void* sc, void** found)
    {
        *found = nullptr;
        const int n = g_seenQueueCount.load(std::memory_order_acquire);
        if (!sc || n == 0) return -1;
        int off = -1;
        __try
        {
            const uintptr_t* p = static_cast<const uintptr_t*>(sc);
            for (int i = 0; i < 0x1000 / 8 && off < 0; ++i)
            {
                const uintptr_t v = p[i];
                if (v < 0x10000) continue;
                for (int k = 0; k < n; ++k)
                    if (v == reinterpret_cast<uintptr_t>(g_seenQueues[k])) { off = i * 8; *found = g_seenQueues[k]; break; }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
        return off;
    }

    static void WINAPI hkExecuteCommandLists(
        ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists)
    {
        if (queue && g_seenQueueCount.load(std::memory_order_relaxed) < 16)
            RememberQueue(queue);
        // Fallback queue discovery ONLY until the authoritative present queue is
        // pinned from swapchain creation. Once pinned, never touch it here - under
        // MFG the busiest DIRECT queue is Streamline's pacer, not ours.
        void* const caller = _ReturnAddress();
        // a queue found inside Present (not from creation) may move when the swapchain is recreated (FG toggled)
        const bool mayRepin = g_pinnedFromPresent && t_inPresent > 0 && queue != g_presentQueue;
        bool candidate = (!g_presentQueuePinned || mayRepin) && g_queueLockReady && g_device && queue &&
                         queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (candidate && t_inPresent > 0)
        {
            candidate = false;
            if (!IsOwnModule(caller))
            {
                ID3D12Device* d = nullptr;
                if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d))))
                {
                    if (d == g_device)
                    {
                        void* mb = nullptr; char path[MAX_PATH] = "?";
                        if (RtlPcToFileHeader(caller, &mb) && mb) GetModuleFileNameA(static_cast<HMODULE>(mb), path, MAX_PATH);
                        const char* nm = strrchr(path, '\\');
                        LOG("Present queue found: %p is fed by %s inside Present - the swapchain's own queue.", static_cast<void*>(queue), nm ? nm + 1 : path);
                        if (g_pinnedFromPresent)   // the queue moved: allow the authoritative replace below
                        {
                            EnterCriticalSection(&g_queueLock); g_presentQueuePinned = false; LeaveCriticalSection(&g_queueLock);
                        }
                        PublishPresentQueue(queue, true);
                        g_pinnedFromPresent = true;
                        g_pinnedFromScan = false;
                    }
                    d->Release();
                }
            }
        }
        else if (candidate)
        {
            const bool fromFg = IsFrameGenModule(caller);
            if (fromFg) { g_fgSeen.store(true, std::memory_order_release); candidate = false; }
            else if (IsGameModule(caller)) g_exeFedSeen.store(true, std::memory_order_relaxed);
            else if (g_exeFedSeen.load(std::memory_order_relaxed)) candidate = false;   // another module's queue
        }
        if (candidate)
        {
            EnterCriticalSection(&g_queueLock);
            if (queue != g_presentQueue)
            {
                ID3D12Device* d = nullptr;
                if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d))))
                {
                    if (d == g_device)
                    {
                        // New most-recent DIRECT queue on our device: take a ref,
                        // drop the ref on the previous one.
                        queue->AddRef();
                        if (g_presentQueue)
                            g_presentQueue->Release();
                        g_presentQueue = queue;

                        static int s_logged = 0;
                        if (s_logged < 24)
                        {
                            ++s_logged;
                            void* base = nullptr; char path[MAX_PATH] = "?";
                            if (RtlPcToFileHeader(_ReturnAddress(), &base) && base) GetModuleFileNameA(static_cast<HMODULE>(base), path, MAX_PATH);
                            const char* nm = strrchr(path, '\\');
                            const D3D12_COMMAND_QUEUE_DESC qd = queue->GetDesc();
                            LOG("Present queue captured (heuristic - creation queue not yet seen): %p from %s (prio %d, flags %u, lists %u).",
                                static_cast<void*>(queue), nm ? nm + 1 : path, qd.Priority, static_cast<unsigned>(qd.Flags), numLists);
                        }
                    }
                    d->Release();
                }
            }
            LeaveCriticalSection(&g_queueLock);
        }

        oExecuteCommandLists(queue, numLists, lists);
    }

    // Pin the queue the swapchain object itself holds (see ScanSwapChainForQueue). Runs while nothing is pinned, and again
    // for a new swapchain when the last pin came from a scan. Dev builds also check it against a creation pin (log only).
    static void TryPinFromSwapChain(IDXGISwapChain3* swapChain)
    {
        static const void* s_scanned = nullptr;   // swapchain the current scan pin belongs to
        static int s_tick = 0;
        const bool pinned = g_presentQueuePinned;
        const bool rescan = pinned && g_pinnedFromScan && swapChain != s_scanned;
        if (pinned && !rescan) return;
        if ((++s_tick % 30) != 1) return;   // twice a second at 60 fps is plenty
        void* found = nullptr;
        const int off = ScanSwapChainForQueue(swapChain, &found);
        if (off < 0 || !found) return;
        auto* q = static_cast<ID3D12CommandQueue*>(found);   // alive: the swapchain holds a reference
        if (q->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
        ID3D12Device* d = nullptr;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&d))) || !d) return;
        const bool same = d == g_device; d->Release();
        if (!same) return;
        if (rescan) { EnterCriticalSection(&g_queueLock); g_presentQueuePinned = false; LeaveCriticalSection(&g_queueLock); }
        LOG("Present queue pinned from the swapchain object (%p at +0x%X, prio %d).", found, off, q->GetDesc().Priority);
        PublishPresentQueue(q, true);
        g_pinnedFromScan = true;
        g_pinnedFromPresent = false;
        s_scanned = swapChain;
    }

    // Records + submits the overlay. Kept as its own function so hkPresent can
    // wrap the call in __try/__except without object-unwinding conflicts.
    static void DrawOverlay(IDXGISwapChain3* swapChain)
    {
        // Pin our render targets to the live swapchain before touching them.
        // A DLSS Frame Generation toggle silently swaps it; if the rebuild
        // fails, sit this frame out rather than draw into freed buffers.
        if (!ReconcileSwapChain(swapChain))
            return;

        if (!EnsureCompositePipeline(g_scFormat))
            return;

        // Hold our own ref on the present queue for the duration of this frame
        // so a concurrent republish can't pull it out from under us. Not
        // captured yet? Skip - it arrives within a frame via
        // hkExecuteCommandLists.
        // Frame generation is active but the present queue was never pinned (creation hidden by another mod and no
        // queue fed by both the game and frame generation yet): every other queue removes the device - do not draw.
        if (g_fgSeen.load(std::memory_order_acquire) && !g_presentQueuePinned)
        {
            static bool s_told = false;
            if (!s_told) { s_told = true; LOG_WARN("Overlay waits: frame generation is on and the game's present queue is not known yet (another mod hid the swapchain creation)."); }
            return;
        }
        ID3D12CommandQueue* submitQueue = nullptr;
        EnterCriticalSection(&g_queueLock);
        if (g_presentQueue)
        {
            submitQueue = g_presentQueue;
            submitQueue->AddRef();
        }
        LeaveCriticalSection(&g_queueLock);
        if (!submitQueue)
            return;

        if (ui::g_needFontRebuild)
        {
            // Wait for all in-flight frames to finish on the GPU before destroying the old font texture
            for (auto& f : g_frames)
            {
                if (f.fenceValue != 0 && g_fence->GetCompletedValue() < f.fenceValue)
                {
                    g_fence->SetEventOnCompletion(f.fenceValue, g_fenceEvent);
                    WaitForSingleObject(g_fenceEvent, INFINITE);
                }
            }
            ImGui_ImplDX12_InvalidateDeviceObjects();
            ui::InitStyle((static_cast<float>(g_scHeight) / 1080.0f) * State::Get().menuScale);
            ImGui_ImplDX12_CreateDeviceObjects();
            ui::g_needFontRebuild = false;
        }

        ImGui_ImplDX12_NewFrame();
        ImGui_ImplWin32_NewFrame();
        if (g_capWait.load() >= 0) ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);   // capture: no hover / tooltip
        ImGui::NewFrame();

        gui::Render();

        ImGui::Render();

        const UINT idx = swapChain->GetCurrentBackBufferIndex();
        if (idx >= g_frames.size())
        {
            // Live index outran our (just-reconciled) frame array - never index
            // out of bounds. Should not happen after ReconcileSwapChain, but a
            // freed device is worse than a dropped overlay frame.
            submitQueue->Release();
            return;
        }
        FrameContext& frame = g_frames[idx];
        // This frame's back buffer, held only until the submit below (see CreateRenderTargets).
        ID3D12Resource* backBuffer = nullptr;
        if (FAILED(swapChain->GetBuffer(idx, IID_PPV_ARGS(&backBuffer))) || !backBuffer)
        {
            submitQueue->Release();
            return;
        }
        g_device->CreateRenderTargetView(backBuffer, nullptr, frame.rtvHandle);
        frame.renderTarget = backBuffer;

        if (frame.fenceValue != 0 && g_fence->GetCompletedValue() < frame.fenceValue)
        {
            g_fence->SetEventOnCompletion(frame.fenceValue, g_fenceEvent);
            WaitForSingleObject(g_fenceEvent, 1000);
        }

        frame.commandAllocator->Reset();
        g_commandList->Reset(frame.commandAllocator, nullptr);

        // --- Pass 1: ImGui draws into the offscreen SDR target -------------
        D3D12_RESOURCE_BARRIER offscreenBarrier = {};
        offscreenBarrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        offscreenBarrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        offscreenBarrier.Transition.pResource   = g_offscreenTex;
        offscreenBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        offscreenBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        offscreenBarrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        g_commandList->ResourceBarrier(1, &offscreenBarrier);

        const float transparent[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        g_commandList->OMSetRenderTargets(1, &g_offscreenRtv, FALSE, nullptr);
        g_commandList->ClearRenderTargetView(g_offscreenRtv, transparent, 0, nullptr);
        g_commandList->SetDescriptorHeaps(1, &g_srvHeap);

        // Record any pending icon-texture uploads ahead of the ImGui draws
        // (same list, in order) so a texture requested while building this
        // frame's draw data - the startup atlases on frame one, lazily loaded
        // item icons any time after - is safe to sample this same frame.
        ui::IconsRecordUploads(g_commandList);
        ::wb::skin_record_uploads(g_commandList);   // Crimson Bridge: panel skin

        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_commandList);

        offscreenBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        offscreenBarrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        g_commandList->ResourceBarrier(1, &offscreenBarrier);

        // --- Pass 2: composite the offscreen image onto the real back buffer,
        // re-encoding for its actual color space (see CreateCompositePipeline).
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource   = frame.renderTarget;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        g_commandList->ResourceBarrier(1, &barrier);
        g_commandList->OMSetRenderTargets(1, &frame.rtvHandle, FALSE, nullptr);

        const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>(g_scWidth), static_cast<float>(g_scHeight), 0.0f, 1.0f };
        const D3D12_RECT     scissor  = { 0, 0, static_cast<LONG>(g_scWidth), static_cast<LONG>(g_scHeight) };
        g_commandList->RSSetViewports(1, &viewport);
        g_commandList->RSSetScissorRects(1, &scissor);

        g_commandList->SetGraphicsRootSignature(g_compositeRootSig);
        g_commandList->SetPipelineState(g_compositePSO);
        g_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const struct { UINT mode; float paperWhiteNits; float pad[2]; } params =
            { CompositeModeForColorSpace(g_colorSpace), kPaperWhiteNits, { 0.0f, 0.0f } };
        g_commandList->SetGraphicsRoot32BitConstants(0, 4, &params, 0);

        D3D12_GPU_DESCRIPTOR_HANDLE offscreenSrvGpu = g_srvHeap->GetGPUDescriptorHandleForHeapStart();
        offscreenSrvGpu.ptr += static_cast<UINT64>(kOffscreenSrvSlot) *
            g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_commandList->SetGraphicsRootDescriptorTable(1, offscreenSrvGpu);

        g_commandList->DrawInstanced(3, 1, 0, 0);

        bool capNow = false;
        if (g_capWait.load() == 0)
        {
            const D3D12_RESOURCE_DESC rd = frame.renderTarget->GetDesc();
            UINT64 total = 0;
            g_device->GetCopyableFootprints(&rd, 0, 1, 0, &g_capFp, nullptr, nullptr, &total);
            if (g_capBuf) { g_capBuf->Release(); g_capBuf = nullptr; }
            D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC bd = {}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_capBuf))))
            {
                g_capFmt = rd.Format;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                g_commandList->ResourceBarrier(1, &barrier);
                D3D12_TEXTURE_COPY_LOCATION src = {}; src.pResource = frame.renderTarget; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION dst = {}; dst.pResource = g_capBuf; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = g_capFp;
                g_commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                capNow = true;
            }
            else
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        else
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        g_commandList->ResourceBarrier(1, &barrier);

        if (FAILED(g_commandList->Close()))
        {
            frame.renderTarget = nullptr; backBuffer->Release();
            submitQueue->Release();
            return;
        }

        ID3D12CommandList* toExec[] = { g_commandList };
        submitQueue->ExecuteCommandLists(1, toExec);
        submitQueue->Signal(g_fence, ++g_fenceValue);
        frame.fenceValue = g_fenceValue;
        frame.renderTarget = nullptr; backBuffer->Release();   // the swapchain owns it; we keep no reference
        {   // capture bookkeeping: count down the warm-up frames, hand the copy over to the waiting caller
            const int w = g_capWait.load();
            if (w > 0) g_capWait.store(w - 1);
            else if (w == 0) { g_capFence = g_fenceValue; g_capOk = capNow; g_capWait.store(-1); if (g_capDone) SetEvent(g_capDone); }
        }
        submitQueue->Release();
    }

    // Init-if-needed and draw the overlay into swapChain's current back buffer.
    // Returns whether a frame was actually submitted (for the post-present device
    // check). isGameFacing is false for native presents while a wrapper owns the
    // drawing - those are Streamline's read-only finished frames, left untouched.
    // CAPTURE.FRAME: waits for the next overlay frame, reads its back buffer back and writes a PNG (8-bit formats only).
    bool CaptureFrame(const char* path, unsigned timeoutMs, std::string& err)
    {
        if (!g_imguiReady) { err = "overlay not running"; return false; }
        if (!g_capDone) g_capDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ResetEvent(g_capDone);
        int expect = -1;
        if (!g_capWait.compare_exchange_strong(expect, 8)) { err = "a capture is already running"; return false; }
        if (WaitForSingleObject(g_capDone, timeoutMs) != WAIT_OBJECT_0) { g_capWait.store(-1); err = "no frame was drawn (is the game minimised?)"; return false; }
        if (!g_capOk || !g_capBuf) { err = "could not copy the frame"; return false; }
        if (g_fence->GetCompletedValue() < g_capFence) { HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr); g_fence->SetEventOnCompletion(g_capFence, e); WaitForSingleObject(e, 2000); CloseHandle(e); }
        const UINT w = g_capFp.Footprint.Width, h = g_capFp.Footprint.Height, pitch = g_capFp.Footprint.RowPitch;
        const DXGI_FORMAT f = g_capFmt;
        const bool rgba = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        const bool bgra = f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8X8_UNORM;
        const bool r10 = f == DXGI_FORMAT_R10G10B10A2_UNORM;
        if (!rgba && !bgra && !r10) { err = "back buffer format " + std::to_string((int)f) + " is not supported (HDR?)"; return false; }
        void* mapped = nullptr; D3D12_RANGE rr = { 0, (SIZE_T)pitch * h };
        if (FAILED(g_capBuf->Map(0, &rr, &mapped))) { err = "map failed"; return false; }
        std::vector<unsigned char> px((size_t)w * h * 3);
        for (UINT y = 0; y < h; ++y) {
            const unsigned char* row = (const unsigned char*)mapped + (size_t)y * pitch;
            unsigned char* o = &px[(size_t)y * w * 3];
            for (UINT x = 0; x < w; ++x, o += 3) {
                if (r10) { UINT32 v; memcpy(&v, row + x * 4, 4); o[0] = (unsigned char)(((v) & 1023) >> 2); o[1] = (unsigned char)(((v >> 10) & 1023) >> 2); o[2] = (unsigned char)(((v >> 20) & 1023) >> 2); }
                else if (bgra) { o[0] = row[x * 4 + 2]; o[1] = row[x * 4 + 1]; o[2] = row[x * 4 + 0]; }
                else { o[0] = row[x * 4 + 0]; o[1] = row[x * 4 + 1]; o[2] = row[x * 4 + 2]; }
            }
        }
        D3D12_RANGE none = { 0, 0 }; g_capBuf->Unmap(0, &none);
        if (!stbi_write_png(path, (int)w, (int)h, 3, px.data(), (int)w * 3)) { err = "could not write the PNG"; return false; }
        return true;
    }

    static bool RenderOverlay(IDXGISwapChain3* swapChain, bool isGameFacing)
    {
        if (!isGameFacing)
            return false;

        if (!g_imguiReady && !g_initFailed)
        {
            // Init needs only the swapchain (device comes from it). The present
            // queue is captured separately by hkExecuteCommandLists.
            if (InitImGui(swapChain))
                g_imguiReady = true;
            else
            {
                g_initFailed = true;
                LOG_ERR("Overlay init failed - Trinity is disabled for this session.");
            }
        }

        if (!g_imguiReady || g_renderDisabled)
            return false;

        // Keep character and mount stamina locked full on every frame, even when standing completely motionless
        game::Player::RefreshSelf();

        // Hook the game's XInput module once it has loaded (no-op thereafter) so
        // controller input is blocked from the game while the menu is up.
        hooks::EnsureXInputHooks();

        State& st = State::Get();
        if (ui::PollMenuToggle())
            st.menuOpen = !st.menuOpen;

        __try { TryPinFromSwapChain(swapChain); } __except (EXCEPTION_EXECUTE_HANDLER) {}   // every frame, also with nothing to draw

        if (!gui::WantsDraw())
        {
            ImGui::GetIO().MouseDrawCursor = false;
            return false;
        }

        bool drew = false;
        __try
        {
            DrawOverlay(swapChain);
            drew = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            LOG_ERR("Overlay crashed (exception 0x%08X) - overlay disabled, game continues.",
                    GetExceptionCode());
            g_renderDisabled = true;
        }
        return drew;
    }

    // On a device removal, dump DRED (Device Removed Extended Data): the GPU
    // breadcrumb trail (which queue/command list was mid-execution) and the page
    // fault (the faulting virtual address + the resource that owned it, if named).
    // This is what turns an opaque ACCESS_DENIED under DLSS-G Frame Generation into
    // "OUR command list faulted writing back buffer X" vs "a Streamline-owned
    // resource" - the difference decides the real fix. Requires DRED to have been
    // armed before device creation (EnableDredIfAvailable, from InstallDX12Hooks).
    static void DumpDred()
    {
        if (!g_device) return;

        ID3D12DeviceRemovedExtendedData* dred = nullptr;
        if (FAILED(g_device->QueryInterface(IID_PPV_ARGS(&dred))) || !dred)
        {
            LOG_ERR("DRED: interface unavailable on this device - fault cause not captured.");
            return;
        }

        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc = {};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&bc)) && bc.pHeadAutoBreadcrumbNode)
        {
            int n = 0;
            for (const D3D12_AUTO_BREADCRUMB_NODE* node = bc.pHeadAutoBreadcrumbNode;
                 node && n < 8; node = node->pNext, ++n)
            {
                const UINT last = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
                LOG_ERR("DRED breadcrumb[%d]: queue='%s' list='%s' completed %u/%u ops",
                        n,
                        node->pCommandQueueDebugNameA ? node->pCommandQueueDebugNameA : "?",
                        node->pCommandListDebugNameA  ? node->pCommandListDebugNameA  : "?",
                        last, node->BreadcrumbCount);
            }
        }
        else
        {
            // No GPU breadcrumbs => the removal was NOT a GPU-side command failure.
            // Points at a DXGI/driver-level rejection (e.g. writing a read-only
            // shared back buffer during an FG swapchain reconfigure), not our submit.
            LOG_ERR("DRED: no GPU breadcrumbs - removal was not a GPU command fault.");
        }

        D3D12_DRED_PAGE_FAULT_OUTPUT pf = {};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf)) && pf.PageFaultVA)
        {
            LOG_ERR("DRED page fault VA=0x%llx", static_cast<unsigned long long>(pf.PageFaultVA));
            for (const D3D12_DRED_ALLOCATION_NODE* a = pf.pHeadExistingAllocationNode; a; a = a->pNext)
                LOG_ERR("  live alloc at fault: '%s'", a->ObjectNameA ? a->ObjectNameA : "?");
            for (const D3D12_DRED_ALLOCATION_NODE* a = pf.pHeadRecentFreedAllocationNode; a; a = a->pNext)
                LOG_ERR("  recently-freed alloc: '%s'", a->ObjectNameA ? a->ObjectNameA : "?");
        }
        else
        {
            LOG_ERR("DRED: no page fault recorded - not a bad-address access.");
        }

        dred->Release();
    }

    // Fail safe: if our overlay work removed the device, stop rendering instead
    // of spamming a dead GPU.
    static void PostPresentDeviceCheck(bool drew)
    {
        if (drew && g_device)
        {
            const HRESULT removed = g_device->GetDeviceRemovedReason();
            if (removed != S_OK)
            {
                LOG_ERR("Device removed (0x%08X) after overlay submit - overlay disabled.", removed);
                DumpDred();
                g_renderDisabled = true;
            }
        }
    }

    // Shared ResizeBuffers handling: retire our work + drop views, let the real
    // resize happen (caller), then rebuild from the post-resize truth.
    static void PreResizeCleanup()
    {
        if (!g_imguiReady) return;
        WaitForOverlayIdle();
        CleanupRenderTargets();
    }
    static void PostResizeRebuild(IDXGISwapChain3* swapChain)
    {
        if (!g_imguiReady) return;
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (SUCCEEDED(swapChain->GetDesc(&desc)))
        {
            if (desc.BufferCount != g_bufferCount)
                ResizeFrameResources(desc.BufferCount);
            g_hwnd      = desc.OutputWindow;
            g_swapChain = swapChain;
            g_scWidth   = desc.BufferDesc.Width;
            g_scHeight  = desc.BufferDesc.Height;
            g_scFormat  = desc.BufferDesc.Format;
        }
        CreateRenderTargets(swapChain);
        // Must follow the g_scWidth/g_scHeight update above (and precede the
        // next ReconcileSwapChain, which would otherwise see the new signature
        // as "unchanged" and never resize the offscreen target to match).
        CreateOffscreenTarget(g_scWidth, g_scHeight);
    }

    // Native-swapchain Present/ResizeBuffers byte-detours (from the dummy vtable).
    // These are the drawing path ONLY when no wrapper is active (wrapping failed,
    // or a legacy no-proxy path). Once a wrapper owns drawing they forward
    // untouched - under DLSS-G the native present is Streamline's read-only frame.
    static HRESULT WINAPI hkPresent(IDXGISwapChain3* swapChain, UINT syncInterval, UINT flags)
    {
        const bool drew = RenderOverlay(swapChain, !g_wrapperActive);
        ++t_inPresent;
        const HRESULT hr = oPresent(swapChain, syncInterval, flags);
        --t_inPresent;
        PostPresentDeviceCheck(drew);
        return hr;
    }

    static HRESULT WINAPI hkResizeBuffers(
        IDXGISwapChain3* swapChain, UINT bufferCount,
        UINT width, UINT height, DXGI_FORMAT format, UINT flags)
    {
        if (!g_imguiReady || g_wrapperActive)
            return oResizeBuffers(swapChain, bufferCount, width, height, format, flags);
        PreResizeCleanup();
        const HRESULT hr = oResizeBuffers(swapChain, bufferCount, width, height, format, flags);
        PostResizeRebuild(swapChain);
        return hr;
    }

    // Only reachable when wrapping failed (see g_wrapperActive) - the wrapper's
    // own SetColorSpace1 override covers the normal case.
    static HRESULT WINAPI hkSetColorSpace1(IDXGISwapChain3* swapChain, DXGI_COLOR_SPACE_TYPE colorSpace)
    {
        const HRESULT hr = oSetColorSpace1(swapChain, colorSpace);
        if (SUCCEEDED(hr)) OnColorSpaceChanged(colorSpace);
        return hr;
    }

    // Log which module an address lives in - tells us from a live test whether the
    // factory we patched is the DLSS-G proxy (sl.*/nvngx*) or native (dxgi.dll).
    static void LogHookedModule(const char* what, void* addr)
    {
        HMODULE m = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &m);
        char path[MAX_PATH] = "?";
        if (m) GetModuleFileNameA(m, path, MAX_PATH);
        const char* base = strrchr(path, '\\');
        LOG("%s @ %p in %s", what, addr, base ? base + 1 : path);
    }

    // --- COM wrapper: draw the overlay before Streamline interpolates --------
    // Forwards every IDXGISwapChain4 method to the real (Streamline-proxy)
    // swapchain, intercepting Present/Present1 to draw the overlay into the
    // writable game-facing back buffer first, and ResizeBuffers* to rebuild RTVs.
    class WrappedIDXGISwapChain final : public IDXGISwapChain4
    {
    public:
        explicit WrappedIDXGISwapChain(IDXGISwapChain4* inner) : m_inner(inner) {}

        // IUnknown ----------------------------------------------------------
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
        {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown)               ||
                riid == __uuidof(IDXGIObject)            ||
                riid == __uuidof(IDXGIDeviceSubObject)   ||
                riid == __uuidof(IDXGISwapChain)         ||
                riid == __uuidof(IDXGISwapChain1)        ||
                riid == __uuidof(IDXGISwapChain2)        ||
                riid == __uuidof(IDXGISwapChain3)        ||
                riid == __uuidof(IDXGISwapChain4))
            {
                AddRef();
                *ppv = static_cast<IDXGISwapChain4*>(this);
                return S_OK;
            }
            return m_inner->QueryInterface(riid, ppv);
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_ref); }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG r = InterlockedDecrement(&m_ref);
            if (r == 0)
            {
                // The game is done with this swapchain (FG toggle / settings change): let our last overlay submit
                // retire, and make the next present rebuild against the new one (1.0.8).
                if (g_imguiReady) { WaitForOverlayIdle(); if (g_swapChain == m_inner) g_swapChain = nullptr; }
                m_inner->Release(); delete this;
            }
            return r;
        }

        // IDXGIObject -------------------------------------------------------
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override { return m_inner->SetPrivateData(n, s, d); }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* p) override { return m_inner->SetPrivateDataInterface(n, p); }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override { return m_inner->GetPrivateData(n, s, d); }
        HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** pp) override { return m_inner->GetParent(riid, pp); }

        // IDXGIDeviceSubObject ---------------------------------------------
        HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** pp) override { return m_inner->GetDevice(riid, pp); }

        // IDXGISwapChain ----------------------------------------------------
        HRESULT STDMETHODCALLTYPE Present(UINT syncInterval, UINT flags) override
        {
            const bool drew = RenderOverlay(m_inner, true);
            ++t_inPresent;
            const HRESULT hr = m_inner->Present(syncInterval, flags);
            --t_inPresent;
            PostPresentDeviceCheck(drew);
            return hr;
        }
        HRESULT STDMETHODCALLTYPE GetBuffer(UINT i, REFIID riid, void** pp) override { return m_inner->GetBuffer(i, riid, pp); }
        HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fs, IDXGIOutput* t) override { return m_inner->SetFullscreenState(fs, t); }
        HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fs, IDXGIOutput** t) override { return m_inner->GetFullscreenState(fs, t); }
        HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override { return m_inner->GetDesc(d); }
        HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT bc, UINT w, UINT h, DXGI_FORMAT f, UINT fl) override
        {
            PreResizeCleanup();
            const HRESULT hr = m_inner->ResizeBuffers(bc, w, h, f, fl);
            PostResizeRebuild(m_inner);
            return hr;
        }
        HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* p) override { return m_inner->ResizeTarget(p); }
        HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** pp) override { return m_inner->GetContainingOutput(pp); }
        HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* p) override { return m_inner->GetFrameStatistics(p); }
        HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* p) override { return m_inner->GetLastPresentCount(p); }

        // IDXGISwapChain1 ---------------------------------------------------
        HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* p) override { return m_inner->GetDesc1(p); }
        HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* p) override { return m_inner->GetFullscreenDesc(p); }
        HRESULT STDMETHODCALLTYPE GetHwnd(HWND* p) override { return m_inner->GetHwnd(p); }
        HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void** pp) override { return m_inner->GetCoreWindow(riid, pp); }
        HRESULT STDMETHODCALLTYPE Present1(UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* pp) override
        {
            const bool drew = RenderOverlay(m_inner, true);
            ++t_inPresent;
            const HRESULT hr = m_inner->Present1(syncInterval, flags, pp);
            --t_inPresent;
            PostPresentDeviceCheck(drew);
            return hr;
        }
        BOOL    STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return m_inner->IsTemporaryMonoSupported(); }
        HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** pp) override { return m_inner->GetRestrictToOutput(pp); }
        HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* p) override { return m_inner->SetBackgroundColor(p); }
        HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* p) override { return m_inner->GetBackgroundColor(p); }
        HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION r) override { return m_inner->SetRotation(r); }
        HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* p) override { return m_inner->GetRotation(p); }

        // IDXGISwapChain2 ---------------------------------------------------
        HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override { return m_inner->SetSourceSize(w, h); }
        HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* w, UINT* h) override { return m_inner->GetSourceSize(w, h); }
        HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT m) override { return m_inner->SetMaximumFrameLatency(m); }
        HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* m) override { return m_inner->GetMaximumFrameLatency(m); }
        HANDLE  STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return m_inner->GetFrameLatencyWaitableObject(); }
        HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* p) override { return m_inner->SetMatrixTransform(p); }
        HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* p) override { return m_inner->GetMatrixTransform(p); }

        // IDXGISwapChain3 ---------------------------------------------------
        UINT    STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return m_inner->GetCurrentBackBufferIndex(); }
        HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE c, UINT* s) override { return m_inner->CheckColorSpaceSupport(c, s); }
        HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE c) override
        {
            const HRESULT hr = m_inner->SetColorSpace1(c);
            if (SUCCEEDED(hr)) OnColorSpaceChanged(c);
            return hr;
        }
        HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT bc, UINT w, UINT h, DXGI_FORMAT f, UINT fl, const UINT* nodeMask, IUnknown* const* pQueues) override
        {
            PreResizeCleanup();
            const HRESULT hr = m_inner->ResizeBuffers1(bc, w, h, f, fl, nodeMask, pQueues);
            PostResizeRebuild(m_inner);
            return hr;
        }

        // IDXGISwapChain4 ---------------------------------------------------
        HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE t, UINT s, void* d) override { return m_inner->SetHDRMetaData(t, s, d); }

    private:
        IDXGISwapChain4* m_inner;
        LONG             m_ref = 1;
    };

    // Replace *pp (the real swapchain the game just created) with a wrapper that
    // owns it, so every Present routes through us first. hwnd is the window the
    // swapchain was created for - used to ignore auxiliary windows.
    static void WrapSwapChain(IDXGISwapChain1** pp, HWND hwnd)
    {
        if (!pp || !*pp) return;

        // Skip tiny probe/overlay swapchains (matches OptiScaler) - never wrap our
        // own or a capability-probe surface.
        DXGI_SWAP_CHAIN_DESC1 d1 = {};
        if (SUCCEEDED((*pp)->GetDesc1(&d1)) && (d1.Width < 100 || d1.Height < 100))
            return;

        // Once we have locked onto the game's main window, ignore swapchains on any
        // other window: those are auxiliary surfaces (the engine/Streamline create
        // them) and wrapping them buys nothing while risking a fight with SL's own
        // bookkeeping.
        if (g_wrappedHwnd && hwnd && hwnd != g_wrappedHwnd)
            return;

        IDXGISwapChain4* inner = nullptr;
        if (FAILED((*pp)->QueryInterface(IID_PPV_ARGS(&inner))) || !inner)
            return; // need full IDXGISwapChain4 to wrap safely; else leave native

        // Transfer the caller's ref to the wrapper: QI added a ref (inner), drop
        // the raw ref, hand back the wrapper (ref=1) which owns inner.
        (*pp)->Release();
        auto* wrapper = new WrappedIDXGISwapChain(inner);
        *pp = static_cast<IDXGISwapChain1*>(wrapper);

        if (hwnd) g_wrappedHwnd = hwnd;

        // Log the layer on EVERY wrap - the pre-FG chain and the FG-active re-wrap
        // can be different objects. inner->Present in sl.*/nvngx/amd*/xess = a FG
        // proxy (correct, pre-interpolation, writable). dxgi.dll = native chain.
        // BufferCount jumping (e.g. to 6) + Flags reveal when MFG has taken over.
        void** innerVt = *reinterpret_cast<void***>(inner);
        LogHookedModule("Wrapped swapchain Present", innerVt[8]);

        if (!g_wrapperActive)
        {
            g_wrapperActive = true;
            LOG_OK("Swapchain wrapped - overlay composites before Frame Generation (%ux%u, %u buffers, flags 0x%X).",
                   d1.Width, d1.Height, d1.BufferCount, d1.Flags);
        }
        else
        {
            // A later recreation (FG toggle, resolution/settings change): expected.
            LOG("Swapchain re-wrapped after recreation (%ux%u, %u buffers, flags 0x%X).",
                d1.Width, d1.Height, d1.BufferCount, d1.Flags);
        }
    }

    // Our replacement for the factory's CreateSwapChainForHwnd vtable slot. Calls
    // the real slot (saved), then wraps the result. Not a MinHook detour - see
    // InstallSwapChainCreationPatch.
    static HRESULT STDMETHODCALLTYPE hkFactoryCreateSwapChainForHwnd(
        IDXGIFactory2* self, IUnknown* device, HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fsDesc,
        IDXGIOutput* restrictOut, IDXGISwapChain1** ppSwapChain)
    {
        // Only the outermost (game-issued) creation is wrapped. If we are already
        // inside a creation on this thread, this is Streamline recreating the chain
        // through the same patched slot during an FG toggle - let it complete
        // untouched, otherwise we recurse into the interposer mid-rebuild.
        const bool nested = t_inSwapChainCreate;
        t_inSwapChainCreate = true;
        const HRESULT hr = oFactoryCreateSwapChainForHwnd(self, device, hwnd, desc, fsDesc, restrictOut, ppSwapChain);
        if (!nested)
        {
            t_inSwapChainCreate = false;
            if (SUCCEEDED(hr))
            {
                // For D3D12 the first argument is the swapchain's present command
                // queue - the queue that owns the back buffers. Pin it as the queue
                // we submit overlay work on, so we never submit on Streamline's MFG
                // pacer queue (which is rejected). Re-pins on each recreation too.
                ID3D12CommandQueue* pq = nullptr;
                if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&pq))) && pq)
                {
                    g_pinnedFromPresent = false;   // creation is the authority from now on
                    g_pinnedFromScan = false;
                    PublishPresentQueue(pq, true);
                    pq->Release();
                }
                WrapSwapChain(ppSwapChain, hwnd);
            }
        }
        return hr;
    }

    // VirtualProtect-patch one vtable slot. Reentrancy-safe (no MinHook, no thread
    // suspend), so it is safe to leave installed while the game runs.
    static bool PatchVtableSlot(void** vtable, int index, void* newFn, void** origOut)
    {
        DWORD old = 0;
        if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old))
            return false;
        *origOut = vtable[index];
        vtable[index] = newFn;
        VirtualProtect(&vtable[index], sizeof(void*), old, &old);
        return true;
    }

    // Patch the factory CLASS's CreateSwapChainForHwnd slot (slot 15) so every
    // swapchain the game creates comes back wrapped. We read the vtable from a
    // dummy factory of the same class the game will use (a Streamline proxy factory
    // when FG is present, since we go through the same DXGI entry points). No
    // export detour, no reentrant MinHook -> cannot deadlock startup or fight
    // Streamline's interposer. The patched vtable lives in the DLL and persists
    // after the dummy factory is released.
    static void InstallSwapChainCreationPatch()
    {
        IDXGIFactory2* factory = nullptr;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || !factory)
        {
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory)
            {
                LOG_ERR("FG: no factory to patch - overlay-over-FrameGen disabled.");
                return;
            }
        }

        void** vt = *reinterpret_cast<void***>(factory);
        LogHookedModule("Factory CreateSwapChainForHwnd (patching)", vt[15]);
        if (PatchVtableSlot(vt, 15, reinterpret_cast<void*>(&hkFactoryCreateSwapChainForHwnd),
                            reinterpret_cast<void**>(&oFactoryCreateSwapChainForHwnd)))
            LOG("FG: CreateSwapChainForHwnd patched - new swapchains will be wrapped.");
        else
            LOG_ERR("FG: VirtualProtect of CreateSwapChainForHwnd slot failed.");

        factory->Release();
    }

    // Arm DRED so a later device removal is diagnosable. MUST run before the game
    // creates its D3D12 device - we do, because the ASI loader (winmm.dll) injects
    // us at process start, well ahead of the engine's renderer init. Global process
    // setting: applies to the device the game subsequently creates. Cheap; the
    // breadcrumb ring adds negligible overhead. See DumpDred.
    static void EnableDredIfAvailable()
    {
        ID3D12DeviceRemovedExtendedDataSettings* dred = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred))) && dred)
        {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->Release();
            LOG("DRED armed - a device removal will report GPU breadcrumbs + page faults.");
        }
        else
        {
            LOG("DRED unavailable on this system - device-removed causes stay opaque.");
        }
    }

    // --- Bootstrap: dummy device to locate the vtable slots -----------------
    static bool GetVTableAddresses(void*& presentAddr, void*& resizeAddr, void*& execAddr, void*& colorSpaceAddr)
    {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc   = DefWindowProcW;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"TrinityDummyWnd";
        RegisterClassExW(&wc);

        HWND hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                  0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd)
        {
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return false;
        }

        bool ok = false;
        ID3D12Device*              device  = nullptr;
        ID3D12CommandQueue*        queue   = nullptr;
        ID3D12CommandAllocator*    alloc   = nullptr;
        ID3D12GraphicsCommandList* list    = nullptr;
        IDXGIFactory4*             factory = nullptr;
        IDXGISwapChain1*           swap1   = nullptr;
        IDXGISwapChain3*           swap3   = nullptr;

        do
        {
            if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
                break;

            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))))
                break;

            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))))
                break;
            if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list))))
                break;

            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
                break;

            DXGI_SWAP_CHAIN_DESC1 scd = {};
            scd.BufferCount      = 2;
            scd.Width            = 100;
            scd.Height           = 100;
            scd.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
            scd.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.SampleDesc.Count = 1;
            scd.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            scd.AlphaMode        = DXGI_ALPHA_MODE_UNSPECIFIED;

            if (FAILED(factory->CreateSwapChainForHwnd(queue, hwnd, &scd, nullptr, nullptr, &swap1)))
                break;
            if (FAILED(swap1->QueryInterface(IID_PPV_ARGS(&swap3))))
                break;

            // vtable[8]  IDXGISwapChain::Present
            // vtable[13] IDXGISwapChain::ResizeBuffers
            // vtable[38] IDXGISwapChain3::SetColorSpace1
            void** swapVtbl = *reinterpret_cast<void***>(swap3);
            presentAddr    = swapVtbl[8];
            resizeAddr     = swapVtbl[13];
            colorSpaceAddr = swapVtbl[38];

            // vtable[10] ID3D12CommandQueue::ExecuteCommandLists
            void** queueVtbl = *reinterpret_cast<void***>(queue);
            execAddr = queueVtbl[10];

            ok = true;
        } while (false);

        if (swap3)   swap3->Release();
        if (swap1)   swap1->Release();
        if (factory) factory->Release();
        if (list)    list->Release();
        if (alloc)   alloc->Release();
        if (queue)   queue->Release();
        if (device)  device->Release();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return ok;
    }

    bool InstallDX12Hooks()
    {
        void* presentAddr    = nullptr;
        void* resizeAddr     = nullptr;
        void* execAddr       = nullptr;
        void* colorSpaceAddr = nullptr;

        if (!GetVTableAddresses(presentAddr, resizeAddr, execAddr, colorSpaceAddr))
        {
            LOG_ERR("Failed to resolve DX12 vtable addresses.");
            return false;
        }

        // Must be ready before the ExecuteCommandLists hook can fire.
        InitializeCriticalSection(&g_queueLock);
        g_queueLockReady = true;

        if (MH_CreateHook(presentAddr, &hkPresent, reinterpret_cast<void**>(&oPresent)) != MH_OK ||
            MH_CreateHook(resizeAddr,  &hkResizeBuffers, reinterpret_cast<void**>(&oResizeBuffers)) != MH_OK ||
            MH_CreateHook(execAddr,    &hkExecuteCommandLists, reinterpret_cast<void**>(&oExecuteCommandLists)) != MH_OK ||
            MH_CreateHook(colorSpaceAddr, &hkSetColorSpace1, reinterpret_cast<void**>(&oSetColorSpace1)) != MH_OK)
        {
            LOG_ERR("MH_CreateHook failed.");
            return false;
        }

        if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK)
        {
            LOG_ERR("MH_EnableHook failed.");
            return false;
        }

        // DLSS-G / Frame Generation: patch the factory's CreateSwapChainForHwnd
        // slot so the game's swapchain comes back wrapped, letting the overlay
        // draw into the writable game-facing buffer before Streamline interpolates.
        // Done AFTER the dummy swapchain above is gone so it is never wrapped.
        // Best-effort: if it fails the native present hook still draws (non-FG).
        InstallSwapChainCreationPatch();

        char exePath[MAX_PATH]{};
        GetModuleFileNameA(nullptr, exePath, MAX_PATH);
        const char* exeName = strrchr(exePath, '\\');
        exeName = exeName ? exeName + 1 : exePath;
        LOG("DX12 hooks installed (%s, pid %lu).", exeName, GetCurrentProcessId());
        return true;
    }

    void RemoveDX12Hooks()
    {
        MH_DisableHook(MH_ALL_HOOKS);
        input::Shutdown();
        hooks::RemoveXInputHooks();

        if (g_imguiReady)
        {
            ui::IconsShutdown();
            ::wb::skin_shutdown();
            ImGui_ImplDX12_Shutdown();
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext();
            g_imguiReady = false;
        }

        CleanupRenderTargets();
        for (auto& f : g_frames)
            if (f.commandAllocator) { f.commandAllocator->Release(); f.commandAllocator = nullptr; }
        g_frames.clear();
        g_swapChain   = nullptr;
        g_bufferCount = 0;
        g_scWidth     = 0;
        g_scHeight    = 0;
        g_scFormat    = DXGI_FORMAT_UNKNOWN;

        ReleaseOffscreenTarget();
        if (g_compositePSO)     { g_compositePSO->Release();     g_compositePSO     = nullptr; }
        if (g_compositeRootSig) { g_compositeRootSig->Release(); g_compositeRootSig = nullptr; }
        g_compositeFormat = DXGI_FORMAT_UNKNOWN;
        g_colorSpace      = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

        if (g_queueLockReady)
        {
            EnterCriticalSection(&g_queueLock);
            if (g_presentQueue) { g_presentQueue->Release(); g_presentQueue = nullptr; }
            g_presentQueuePinned = false;
            LeaveCriticalSection(&g_queueLock);
            g_queueLockReady = false;
            DeleteCriticalSection(&g_queueLock);
        }

        if (g_fenceEvent)  { CloseHandle(g_fenceEvent); g_fenceEvent = nullptr; }
        if (g_fence)       { g_fence->Release();       g_fence = nullptr; }
        if (g_commandList) { g_commandList->Release(); g_commandList = nullptr; }
        if (g_srvHeap)     { g_srvHeap->Release();     g_srvHeap = nullptr; }
        if (g_rtvHeap)     { g_rtvHeap->Release();     g_rtvHeap = nullptr; }
        if (g_device)      { g_device->Release();      g_device = nullptr; }
    }
}
