// SPDX-License-Identifier: MIT
// ============================================================================
// session.cpp — OpenXR session lifecycle for Open3Display
//
// Handles: xrCreateSession, xrDestroySession, xrBeginSession, xrEndSession,
//          xrRequestExitSession
//
// Session creation receives the game's D3D11 device, creates our output
// window + swap chain, wraps the device in D3D11GraphicsDevice, and
// initializes the Open3Display runtime.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>

#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_PLATFORM_WIN32

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "shared_state.h"
#include "output_window.h"
#include "display_runtime.h"
#include "devices/d3d11_device.h"
#include "devices/d3d12_device.h"
#include <spdlog/spdlog.h>
#include <cstring>
#include <new>

namespace o3d_xr {

// ---- xrCreateSession ----
XRAPI_ATTR XrResult XRAPI_CALL xrCreateSession(XrInstance instance, const XrSessionCreateInfo* createInfo, XrSession* session) {
    auto* state = get_state();
    if (!state || instance != state->instance_handle) return XR_ERROR_HANDLE_INVALID;
    if (!createInfo || !session) return XR_ERROR_VALIDATION_FAILURE;
    if (createInfo->type != XR_TYPE_SESSION_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;
    if (createInfo->createFlags != 0) return XR_ERROR_VALIDATION_FAILURE;
    if (createInfo->systemId != RuntimeState::SYSTEM_ID) return XR_ERROR_SYSTEM_INVALID;

    // Only one session allowed
    if (state->session) {
        spdlog::error("[O3D-XR] Session already exists");
        return XR_ERROR_LIMIT_REACHED;
    }

    // Prefer caller to invoke xrGetD3D11GraphicsRequirementsKHR first.
    // For compatibility with apps that skip it, warn and continue.
    if (!state->graphics_requirements_called) {
        spdlog::warn("[O3D-XR] xrGetD3D11GraphicsRequirementsKHR not called before xrCreateSession; continuing for compatibility");
    }

    // Walk next chain — look for D3D11 binding, reject D3D12
    const XrGraphicsBindingD3D11KHR* d3d11_binding = nullptr;
    const XrBaseInStructure* next = reinterpret_cast<const XrBaseInStructure*>(createInfo->next);
    int chain_depth = 0;
    while (next && chain_depth < 32) {
        chain_depth++;
        if (next->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
            d3d11_binding = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(next);
            break;
        }
        if (next->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {
            spdlog::error("[O3D-XR] D3D12 graphics binding not supported — Open3Display requires D3D11");
            return XR_ERROR_GRAPHICS_DEVICE_INVALID;
        }
        next = next->next;
    }

    if (!d3d11_binding || !d3d11_binding->device) {
        spdlog::error("[O3D-XR] No D3D11 graphics binding in xrCreateSession");
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }

    spdlog::info("[O3D-XR] Creating session with D3D11 device");

    // Create session state
    auto* sess = new(std::nothrow) Session();
    if (!sess) {
        spdlog::error("[O3D-XR] Failed to allocate session state");
        return XR_ERROR_OUT_OF_MEMORY;
    }
    sess->handle = reinterpret_cast<XrSession>(alloc_handle());
    sess->d3d11_device = d3d11_binding->device;

    // Get immediate context from the game's device
    d3d11_binding->device->GetImmediateContext(&sess->d3d11_context);
    if (!sess->d3d11_context) {
        spdlog::error("[O3D-XR] Failed to get D3D11 immediate context");
        delete sess;
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }

    // Create our OWN D3D11 device on the same adapter for safe compositing
    // This device is completely independent from the game's — no shared context, no state corruption
    IDXGIDevice* dxgi_dev = nullptr;
    d3d11_binding->device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev));
    IDXGIAdapter* adapter = nullptr;
    if (dxgi_dev) { dxgi_dev->GetAdapter(&adapter); dxgi_dev->Release(); }

    if (!adapter) {
        spdlog::error("[O3D-XR] Failed to get game's DXGI adapter");
        sess->d3d11_context->Release();
        delete sess;
        return XR_ERROR_RUNTIME_FAILURE;
    }

    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, &feature_level, 1, D3D11_SDK_VERSION,
        &sess->our_device, nullptr, &sess->our_context);
    adapter->Release();

    if (FAILED(hr) || !sess->our_device || !sess->our_context) {
        spdlog::error("[O3D-XR] Failed to create compositor D3D11 device: 0x{:08X}", (unsigned)hr);
        sess->d3d11_context->Release();
        delete sess;
        return XR_ERROR_RUNTIME_FAILURE;
    }
    spdlog::info("[O3D-XR] Compositor device created (separate from game)");

    // Output window is created LAZILY on first xrEndFrame (must be on the render thread
    // for message pump to work — Windows requires pump on the creating thread)
    // sess->output_window, output_hwnd set later in frame.cpp

    // Store device info — runtime init happens lazily with window creation
    sess->runtime = nullptr;
    sess->gfx_device = nullptr;

    // Store session — runtime init happens lazily on first frame
    state->session = sess;
    *session = sess->handle;

    // Session state machine: IDLE → READY (OpenXR SDK reference runtime pattern)
    switch_session_state(sess, sess->handle, XR_SESSION_STATE_IDLE);
    switch_session_state(sess, sess->handle, XR_SESSION_STATE_READY);

    spdlog::info("[O3D-XR] Session created (runtime init deferred to first frame)");
    return XR_SUCCESS;
}

// ---- xrDestroySession ----
XRAPI_ATTR XrResult XRAPI_CALL xrDestroySession(XrSession session) {
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle)
        return XR_ERROR_HANDLE_INVALID;

    auto* sess = state->session;

    // Shutdown Open3Display runtime
    if (sess->runtime) {
        sess->runtime->shutdown();
        delete sess->runtime;
        sess->runtime = nullptr;
    }
    if (sess->gfx_device) {
        delete sess->gfx_device;
        sess->gfx_device = nullptr;
    }

    // Release SBS intermediate texture
    if (sess->sbs_srv) { sess->sbs_srv->Release(); sess->sbs_srv = nullptr; }
    if (sess->sbs_texture) { sess->sbs_texture->Release(); sess->sbs_texture = nullptr; }

    // Destroy output window
    if (sess->output_window) {
        static_cast<OutputWindow*>(sess->output_window)->destroy();
        delete static_cast<OutputWindow*>(sess->output_window);
        sess->output_window = nullptr;
    }

    // Release our compositor device resources
    if (sess->our_context) { sess->our_context->Release(); sess->our_context = nullptr; }
    if (sess->our_device) { sess->our_device->Release(); sess->our_device = nullptr; }

    // Release game's context reference
    if (sess->d3d11_context) { sess->d3d11_context->Release(); sess->d3d11_context = nullptr; }

    state->session = nullptr;
    delete sess;

    spdlog::info("[O3D-XR] Session destroyed");
    return XR_SUCCESS;
}

// ---- xrBeginSession ----
XRAPI_ATTR XrResult XRAPI_CALL xrBeginSession(XrSession session, const XrSessionBeginInfo* beginInfo) {
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle)
        return XR_ERROR_HANDLE_INVALID;
    if (!beginInfo) return XR_ERROR_VALIDATION_FAILURE;

    auto* sess = state->session;

    if (sess->session_running) {
        spdlog::error("[O3D-XR] xrBeginSession called but session is already running");
        return XR_ERROR_SESSION_RUNNING;
    }

    if (sess->state != XR_SESSION_STATE_READY) {
        spdlog::error("[O3D-XR] xrBeginSession called in state {} (expected READY)", (int)sess->state);
        return XR_ERROR_SESSION_NOT_READY;
    }

    sess->session_running = true;

    // Reset frame state for clean lifecycle
    sess->frame_waited = false;
    sess->frame_begun = false;
    sess->frame_count = 0;
    sess->last_predicted_time = 0;
    sess->last_waitframe_return_ns = 0;

    // Session state machine: SYNCHRONIZED → VISIBLE → FOCUSED
    // Monitor is always visible and focused — rapid transition
    switch_session_state(sess, session, XR_SESSION_STATE_SYNCHRONIZED);
    switch_session_state(sess, session, XR_SESSION_STATE_VISIBLE);
    switch_session_state(sess, session, XR_SESSION_STATE_FOCUSED);

    spdlog::info("[O3D-XR] Session begun — view config: {}",
        (int)beginInfo->primaryViewConfigurationType);
    return XR_SUCCESS;
}

// ---- xrEndSession ----
XRAPI_ATTR XrResult XRAPI_CALL xrEndSession(XrSession session) {
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle)
        return XR_ERROR_HANDLE_INVALID;

    auto* sess = state->session;

    if (sess->state != XR_SESSION_STATE_STOPPING) {
        spdlog::error("[O3D-XR] xrEndSession called in state {} (expected STOPPING)", (int)sess->state);
        return XR_ERROR_SESSION_NOT_STOPPING;
    }

    sess->session_running = false;

    switch_session_state(sess, session, XR_SESSION_STATE_IDLE);

    spdlog::info("[O3D-XR] Session ended");
    return XR_SUCCESS;
}

// ---- xrRequestExitSession ----
XRAPI_ATTR XrResult XRAPI_CALL xrRequestExitSession(XrSession session) {
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle)
        return XR_ERROR_HANDLE_INVALID;

    auto* sess = state->session;

    switch_session_state(sess, session, XR_SESSION_STATE_STOPPING);

    spdlog::info("[O3D-XR] Exit requested");
    return XR_SUCCESS;
}

} // namespace o3d_xr
