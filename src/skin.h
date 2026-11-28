// Crimson Bridge - painted panel skin textures (skin.cpp). Host-side: lives with the DX12 overlay.
#pragma once
#include "imgui.h"

struct ID3D12Device;
struct ID3D12DescriptorHeap;
struct ID3D12GraphicsCommandList;

namespace wb {
// dx12_hook (host): the skin gets the SRV slots [firstSlot, endSlot) of the overlay heap (item icons keep the rest).
void skin_preload();   // decode the panel PNGs on a worker thread (call once the trainer is ready)
void skin_init(ID3D12Device* device, ID3D12DescriptorHeap* heap, unsigned inc, unsigned firstSlot, unsigned endSlot);
void skin_record_uploads(ID3D12GraphicsCommandList* list);   // before ImGui's draws, same command list
void skin_shutdown();
// Draw bin\skin\<name>.png. Spec: "row" (stretched), "row#3:20,4" (3-slice, caps keep aspect at the rect height),
// "frame#9:0,700,0,701@0.62" (9-slice, corners scaled by @). Reached through trinity::ui::DrawItemIcon("skin:<spec>"),
// so a hot-reloaded copy draws it through the host without a new host-table entry.
bool skin_draw(ImDrawList* dl, const char* spec, ImVec2 a, ImVec2 b, ImU32 tint);
}
