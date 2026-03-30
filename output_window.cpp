// SPDX-License-Identifier: MIT
// ============================================================================
// output_window.cpp — GDI bypass output window for Open3Display OpenXR runtime
//
// Replaces DXGI swap chain with GDI-compatible D3D11 texture + BitBlt.
// UEVR hooks IDXGISwapChain::Present via vtable[8] pointer swap at the
// class level (all instances share one vtable in dxgi.dll). By eliminating
// the swap chain entirely, there is no vtable for UEVR to hook.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include "output_window.h"
#include <spdlog/spdlog.h>

namespace o3d_xr {

static bool s_window_alive = true;

static LRESULT CALLBACK OutputWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY) {
        s_window_alive = false;
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        s_window_alive = false;
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool OutputWindow::create(ID3D11Device* device, uint32_t w, uint32_t h) {
    if (!device || w == 0 || h == 0) return false;

    width = w;
    height = h;
    s_window_alive = true;

    // Register window class
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = OutputWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"O3D_XR_Output";
    RegisterClassExW(&wc);

    // Windowed with title bar so it shows on taskbar and can be dragged
    hwnd = CreateWindowExW(0, L"O3D_XR_Output",
        L"Open3Display \u2014 OpenXR Output",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, static_cast<int>(w) + 16, static_cast<int>(h) + 39,
        nullptr, nullptr, wc.hInstance, nullptr);

    if (!hwnd) {
        spdlog::error("[O3D-XR] Failed to create output window");
        return false;
    }
    ShowWindow(hwnd, SW_SHOWDEFAULT);

    // Get actual client area size
    RECT client;
    GetClientRect(hwnd, &client);
    uint32_t client_w = client.right - client.left;
    uint32_t client_h = client.bottom - client.top;
    if (client_w == 0) client_w = 1280;
    if (client_h == 0) client_h = 720;
    width = client_w;
    height = client_h;

    // Create GDI-compatible render target texture — NO swap chain
    // This completely avoids UEVR's IDXGISwapChain vtable hook
    D3D11_TEXTURE2D_DESC gdi_desc{};
    gdi_desc.Width = client_w;
    gdi_desc.Height = client_h;
    gdi_desc.MipLevels = 1;
    gdi_desc.ArraySize = 1;
    gdi_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;  // MUST be BGRA for GDI compatibility
    gdi_desc.SampleDesc = {1, 0};
    gdi_desc.Usage = D3D11_USAGE_DEFAULT;
    gdi_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    gdi_desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;

    HRESULT hr = device->CreateTexture2D(&gdi_desc, nullptr, &gdi_texture);
    if (FAILED(hr) || !gdi_texture) {
        spdlog::error("[O3D-XR] Failed to create GDI-compatible texture: 0x{:08X}", (unsigned)hr);
        DestroyWindow(hwnd);
        hwnd = nullptr;
        return false;
    }

    spdlog::info("[O3D-XR] Output window created: {}x{} (GDI bypass — no swap chain)", client_w, client_h);
    return true;
}

void OutputWindow::present_gdi(ID3D11DeviceContext* ctx) {
    if (!gdi_texture || !hwnd || !ctx) return;

    // Flush GPU commands to ensure compositor output is complete
    ctx->Flush();

    // Get IDXGISurface1 for GDI access
    IDXGISurface1* surface = nullptr;
    HRESULT hr = gdi_texture->QueryInterface(__uuidof(IDXGISurface1), reinterpret_cast<void**>(&surface));
    if (FAILED(hr) || !surface) {
        static int log_count = 0;
        if (log_count++ < 5) spdlog::error("[O3D-XR] GDI: QueryInterface IDXGISurface1 failed: 0x{:08X}", (unsigned)hr);
        return;
    }

    // Get DC from the D3D11 texture (locks surface for GDI access)
    // FALSE = don't discard — preserves the D3D11-rendered content
    HDC src_dc = nullptr;
    hr = surface->GetDC(FALSE, &src_dc);
    if (FAILED(hr) || !src_dc) {
        static int log_count = 0;
        if (log_count++ < 5) spdlog::error("[O3D-XR] GDI: GetDC failed: 0x{:08X}", (unsigned)hr);
        surface->Release();
        return;
    }

    // BitBlt to window — goes through win32k.sys, completely bypasses DXGI
    HDC dst_dc = GetDC(hwnd);
    BOOL blt_ok = BitBlt(dst_dc, 0, 0, static_cast<int>(width), static_cast<int>(height),
           src_dc, 0, 0, SRCCOPY);
    ReleaseDC(hwnd, dst_dc);

    static int log_count = 0;
    if (log_count++ < 5) {
        spdlog::info("[O3D-XR] GDI present: GetDC OK, BitBlt={}, {}x{}", blt_ok ? "OK" : "FAIL", width, height);
    }

    // Release DXGI surface DC (MUST happen before any D3D11 rendering to this texture)
    surface->ReleaseDC(nullptr);
    surface->Release();
}

void OutputWindow::destroy() {
    if (gdi_texture) {
        gdi_texture->Release();
        gdi_texture = nullptr;
    }
    if (hwnd) {
        DestroyWindow(hwnd);
        hwnd = nullptr;
    }
    s_window_alive = false;
    spdlog::info("[O3D-XR] Output window destroyed");
}

void OutputWindow::pump_messages() {
    MSG msg;
    while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

bool OutputWindow::is_alive() const {
    return s_window_alive && hwnd != nullptr;
}

} // namespace o3d_xr
