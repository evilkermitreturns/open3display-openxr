// SPDX-License-Identifier: MIT
#pragma once
// ============================================================================
// output_window.h — Output display window for Open3Display OpenXR runtime
//
// GDI bypass: renders to a GDI-compatible D3D11 texture and uses BitBlt to
// display on screen. No DXGI swap chain — completely avoids UEVR's Present
// hook which overwrites the IDXGISwapChain vtable at the class level.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdint>

namespace o3d_xr {

struct OutputWindow {
    HWND hwnd = nullptr;
    ID3D11Texture2D* gdi_texture = nullptr;  // GDI-compatible render target
    uint32_t width = 0;
    uint32_t height = 0;

    // Create window + GDI-compatible texture on the given device
    bool create(ID3D11Device* device, uint32_t w, uint32_t h);

    // Present via GDI BitBlt (no DXGI Present, no vtable hook)
    void present_gdi(ID3D11DeviceContext* ctx);

    // Destroy window and textures
    void destroy();

    // Message pump — call from frame loop to keep window responsive
    void pump_messages();

    // Is the window still alive?
    bool is_alive() const;
};

} // namespace o3d_xr
