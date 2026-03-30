// SPDX-License-Identifier: MIT
// ============================================================================
// frame.cpp — Frame lifecycle + bridge to Open3Display
//
// xrWaitFrame: block to vsync timing, return predicted display time
// xrBeginFrame: mark frame started (spec-compliant state machine)
// xrEndFrame: THE BRIDGE — extract stereo textures from OpenXR layers,
//             compose into SBS, call DisplayRuntime::submit_frame() +
//             on_present(), present to output window via GDI bypass
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11.h>

#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_PLATFORM_WIN32

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "shared_state.h"
#include "output_window.h"
#include "display_runtime.h"
#include "devices/d3d11_device.h"
#include "stereo_frame.h"
#include <spdlog/spdlog.h>
#include <new>

namespace o3d_xr {

// ---- Lazy init: create output window + runtime on first frame ----
// Must be called from the render thread (same thread as xrEndFrame)
static bool ensure_output_initialized(Session* sess, RuntimeState* state) {
    if (sess->runtime) return true;  // Already initialized

    spdlog::info("[O3D-XR] Lazy init: creating output window + runtime on render thread");

    // Create output window on THIS thread (render thread) so message pump works
    // Use OUR device (not game's) — our swap chain, our context, no interference
    auto* output = new(std::nothrow) OutputWindow();
    if (!output) {
        spdlog::error("[O3D-XR] Failed to allocate output window");
        return false;
    }
    // Match game's window resolution for SBS output (1280x720 game → 1280x720 output)
    if (!output->create(sess->our_device, 1280, 720)) {
        spdlog::error("[O3D-XR] Failed to create output window");
        delete output;
        return false;
    }
    sess->output_hwnd = output->hwnd;
    sess->output_window = output;

    // Wrap OUR device (not game's!) — completely independent context, no state corruption
    sess->gfx_device = new(std::nothrow) stereo::D3D11GraphicsDevice(sess->our_device, sess->our_context);
    if (!sess->gfx_device) {
        spdlog::error("[O3D-XR] Failed to allocate graphics device wrapper");
        output->destroy();
        delete output;
        sess->output_window = nullptr;
        sess->output_hwnd = nullptr;
        return false;
    }

    // GDI bypass: set the GDI-compatible texture as the render target (no swap chain)
    // This completely avoids UEVR's IDXGISwapChain::Present vtable hook
    sess->gfx_device->set_external_render_target(output->gdi_texture);

    // Initialize Open3Display runtime
    sess->runtime = new(std::nothrow) stereo::DisplayRuntime();
    if (!sess->runtime) {
        spdlog::error("[O3D-XR] Failed to allocate runtime");
        delete sess->gfx_device; sess->gfx_device = nullptr;
        output->destroy(); delete output;
        sess->output_window = nullptr;
        sess->output_hwnd = nullptr;
        return false;
    }
    stereo::RuntimeConfig config;
    config.screen_width_mm = 600.0f;
    config.viewing_distance_mm = 650.0f;
    sess->runtime->set_config(config);

    auto init_result = sess->runtime->init(sess->gfx_device);
    if (init_result != O3D_SUCCESS) {
        spdlog::error("[O3D-XR] Runtime init failed: {}", stereo::result_name(init_result));
        delete sess->runtime; sess->runtime = nullptr;
        delete sess->gfx_device; sess->gfx_device = nullptr;
        output->destroy(); delete output;
        sess->output_window = nullptr;
        sess->output_hwnd = nullptr;  // Clear dangling HWND (CodeRabbit finding)
        return false;
    }

    spdlog::info("[O3D-XR] Output initialized: {}x{}, backend={}",
        output->width, output->height, sess->runtime->get_current_backend_id());
    return true;
}

// ---- SBS intermediate texture management ----

// Map SRGB formats to their UNORM base for texture creation
static DXGI_FORMAT srgb_to_unorm(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        default: return fmt;
    }
}

// Ensure the SBS intermediate texture exists and matches the required size
static bool ensure_sbs_texture(Session* sess, uint32_t eye_width, uint32_t eye_height, DXGI_FORMAT format) {
    uint32_t sbs_w = eye_width * 2;
    uint32_t sbs_h = eye_height;

    // Reuse if size AND format match (format change at same resolution needs new texture)
    if (sess->sbs_texture && sess->sbs_width == sbs_w && sess->sbs_height == sbs_h
        && sess->sbs_format == srgb_to_unorm(format)) {
        return true;
    }

    // Release old
    if (sess->sbs_srv) { sess->sbs_srv->Release(); sess->sbs_srv = nullptr; }
    if (sess->sbs_texture) { sess->sbs_texture->Release(); sess->sbs_texture = nullptr; }

    DXGI_FORMAT sbs_fmt = srgb_to_unorm(format);
    spdlog::info("[O3D-XR] Creating SBS texture: {}x{} fmt={}", sbs_w, sbs_h, (int)sbs_fmt);

    // Create SBS on OUR device
    D3D11_TEXTURE2D_DESC td{};
    td.Width = sbs_w;
    td.Height = sbs_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = sbs_fmt;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = sess->our_device->CreateTexture2D(&td, nullptr, &sess->sbs_texture);
    if (FAILED(hr) || !sess->sbs_texture) {
        spdlog::error("[O3D-XR] Failed to create SBS texture: 0x{:08X}", (unsigned)hr);
        return false;
    }

    // Create SRV on OUR device
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = sbs_fmt;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    hr = sess->our_device->CreateShaderResourceView(sess->sbs_texture, &srv, &sess->sbs_srv);
    if (FAILED(hr)) {
        spdlog::warn("[O3D-XR] Failed to create SBS SRV: 0x{:08X}", (unsigned)hr);
    }

    sess->sbs_width = sbs_w;
    sess->sbs_height = sbs_h;
    sess->sbs_format = srgb_to_unorm(format);

    spdlog::info("[O3D-XR] SBS texture created: {}x{} on our device", sbs_w, sbs_h);
    return true;
}

// ---- Helper: get current time in nanoseconds ----
static int64_t now_ns() {
    LARGE_INTEGER qpc, freq;
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    // Use overflow-safe divide-first conversion (display_timing.h).
    // The multiply-first approach overflows int64 after ~29 days of uptime.
    return stereo::qpc_to_nanoseconds(qpc.QuadPart, freq.QuadPart);
}

// ---- xrWaitFrame ----
XRAPI_ATTR XrResult XRAPI_CALL xrWaitFrame(XrSession session, const XrFrameWaitInfo* frameWaitInfo, XrFrameState* frameState) {
    (void)frameWaitInfo;
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle) return XR_ERROR_HANDLE_INVALID;
    if (!frameState) return XR_ERROR_VALIDATION_FAILURE;

    auto* sess = state->session;

    // Pump output window messages to keep it alive
    if (sess->output_window) {
        static_cast<OutputWindow*>(sess->output_window)->pump_messages();
    }

    // Frame interval from display refresh rate
    float hz = state->display_refresh_hz > 0.0f ? state->display_refresh_hz : 60.0f;
    int64_t frame_interval_ns = static_cast<int64_t>(1000000000.0 / hz);

    // Block if previous frame not yet begun (app called WaitFrame twice without BeginFrame)
    if (sess->frame_waited && !sess->frame_begun) {
        // Spin-wait briefly — the app should call BeginFrame soon
        int spin = 0;
        while (sess->frame_waited && !sess->frame_begun && spin < 100) {
            Sleep(1);
            spin++;
        }
    }

    // Block until at least one frame interval has passed since last WaitFrame return
    if (sess->last_waitframe_return_ns > 0) {
        int64_t elapsed = now_ns() - sess->last_waitframe_return_ns;
        if (elapsed < frame_interval_ns) {
            int64_t remaining_ms = (frame_interval_ns - elapsed) / 1000000LL;
            if (remaining_ms > 0) {
                Sleep(static_cast<DWORD>(remaining_ms));
            }
        }
    }

    int64_t current_time = now_ns();
    sess->last_waitframe_return_ns = current_time;

    // Compute predicted display time — must be monotonically increasing
    int64_t predicted = current_time + frame_interval_ns;
    if (predicted <= sess->last_predicted_time) {
        predicted = sess->last_predicted_time + 1000000LL;  // +1ms minimum advance
    }
    sess->last_predicted_time = predicted;

    frameState->type = XR_TYPE_FRAME_STATE;
    frameState->next = nullptr;
    frameState->predictedDisplayTime = predicted;
    frameState->predictedDisplayPeriod = frame_interval_ns;
    frameState->shouldRender = (sess->state == XR_SESSION_STATE_VISIBLE ||
                                sess->state == XR_SESSION_STATE_FOCUSED) ? XR_TRUE : XR_FALSE;

    sess->predicted_display_time = predicted;
    sess->frame_waited = true;

    return XR_SUCCESS;
}

// ---- xrBeginFrame ----
XRAPI_ATTR XrResult XRAPI_CALL xrBeginFrame(XrSession session, const XrFrameBeginInfo* frameBeginInfo) {
    (void)frameBeginInfo;
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle) return XR_ERROR_HANDLE_INVALID;

    auto* sess = state->session;

    // Spec: xrBeginFrame without prior xrWaitFrame is an error
    if (!sess->frame_waited) {
        return XR_ERROR_CALL_ORDER_INVALID;
    }

    // Spec: if frame already begun (double BeginFrame without EndFrame), the previous
    // frame is discarded. The new frame replaces it — normal Wait/Begin/End continues.
    XrResult result = XR_SUCCESS;
    if (sess->frame_begun) {
        result = static_cast<XrResult>(1);  // XR_FRAME_DISCARDED
        spdlog::info("[O3D-XR] xrBeginFrame: previous frame discarded");
    }

    sess->frame_waited = false;
    sess->frame_begun = true;
    return result;
}

// ---- xrEndFrame — THE BRIDGE ----
XRAPI_ATTR XrResult XRAPI_CALL xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle) return XR_ERROR_HANDLE_INVALID;
    if (!frameEndInfo) return XR_ERROR_VALIDATION_FAILURE;

    auto* sess = state->session;

    // Spec: xrEndFrame without xrBeginFrame is an error
    if (!sess->frame_begun) {
        return XR_ERROR_CALL_ORDER_INVALID;
    }

    // Validate blend mode — we only support opaque
    if (frameEndInfo->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) {
        spdlog::warn("[O3D-XR] xrEndFrame: unsupported blend mode {}", (int)frameEndInfo->environmentBlendMode);
        sess->frame_begun = false;
        return XR_ERROR_ENVIRONMENT_BLEND_MODE_UNSUPPORTED;
    }

    sess->frame_begun = false;
    sess->frame_count++;

    // Zero layers is valid (game says "nothing to show" e.g. during loading)
    if (frameEndInfo->layerCount == 0 || !frameEndInfo->layers) {
        return XR_SUCCESS;
    }

    // Lazy init output window + runtime on first frame (must be on render thread)
    if (!ensure_output_initialized(sess, state)) {
        return XR_SUCCESS;  // Can't composite yet, skip silently
    }

    // Pump output window messages
    if (sess->output_window) {
        static_cast<OutputWindow*>(sess->output_window)->pump_messages();
    }

    // Find the projection layer (the main stereo content)
    const XrCompositionLayerProjection* projection = nullptr;
    for (uint32_t i = 0; i < frameEndInfo->layerCount; i++) {
        if (!frameEndInfo->layers[i]) continue;
        if (frameEndInfo->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            projection = reinterpret_cast<const XrCompositionLayerProjection*>(frameEndInfo->layers[i]);
            break;
        }
    }

    if (!projection || projection->viewCount < 2) {
        if (sess->frame_count <= 3) {
            spdlog::info("[O3D-XR] Frame {} — no projection layer ({} layers, viewCount={})",
                sess->frame_count, frameEndInfo->layerCount,
                projection ? projection->viewCount : 0);
        }
        return XR_SUCCESS;
    }

    // Extract left and right eye textures from the projection layer
    const auto& left_view = projection->views[0];
    const auto& right_view = projection->views[1];

    // Look up the proxy swapchains
    auto left_it = state->swapchains.find(left_view.subImage.swapchain);
    auto right_it = state->swapchains.find(right_view.subImage.swapchain);
    if (left_it == state->swapchains.end() || right_it == state->swapchains.end()) {
        spdlog::warn("[O3D-XR] Projection layer references unknown swapchain");
        return XR_ERROR_HANDLE_INVALID;
    }

    auto* left_proxy = left_it->second;
    auto* right_proxy = right_it->second;

    // Eye dimensions: derive from proxy (imageRect is unreliable — UEVR leaves it as INT32_MIN)
    bool packed_stereo = (left_view.subImage.swapchain == right_view.subImage.swapchain);
    uint32_t eye_w = packed_stereo ? left_proxy->width / 2 : left_proxy->width;
    uint32_t eye_h = left_proxy->height;

    // Copy offsets: use imageRect only if valid (positive), otherwise derive from packed layout
    int32_t left_offset_x = 0, left_offset_y = 0;
    int32_t right_offset_x = packed_stereo ? static_cast<int32_t>(eye_w) : 0;
    int32_t right_offset_y = 0;

    if (left_view.subImage.imageRect.extent.width > 0 &&
        left_view.subImage.imageRect.extent.height > 0) {
        left_offset_x = left_view.subImage.imageRect.offset.x;
        left_offset_y = left_view.subImage.imageRect.offset.y;
        eye_w = static_cast<uint32_t>(left_view.subImage.imageRect.extent.width);
        eye_h = static_cast<uint32_t>(left_view.subImage.imageRect.extent.height);
        // Recalculate right offset if right imageRect is also valid
        if (right_view.subImage.imageRect.extent.width > 0) {
            right_offset_x = right_view.subImage.imageRect.offset.x;
            right_offset_y = right_view.subImage.imageRect.offset.y;
        }
    }

    if (sess->frame_count <= 3) {
        spdlog::info("[O3D-XR] Eye: {}x{} L_off=({},{}) R_off=({},{}) {} proxy={}x{}",
            eye_w, eye_h, left_offset_x, left_offset_y, right_offset_x, right_offset_y,
            packed_stereo ? "PACKED" : "SEPARATE", left_proxy->width, left_proxy->height);
    }

    // Ensure SBS intermediate texture exists
    if (!ensure_sbs_texture(sess, eye_w, eye_h, left_proxy->format)) {
        return XR_SUCCESS;  // Skip frame, not fatal
    }

    // Check that images were actually released this frame (not reading uninitialized default)
    if (!left_proxy->has_released || !right_proxy->has_released) {
        if (sess->frame_count <= 5) {
            spdlog::info("[O3D-XR] Frame {} — no released images yet (left={} right={}), skipping",
                sess->frame_count, left_proxy->has_released, right_proxy->has_released);
        }
        return XR_SUCCESS;
    }

    // Get the last released image index — this is what the app finished rendering to
    uint32_t li = left_proxy->last_released_index;
    uint32_t ri = right_proxy->last_released_index;

    // Validate the indices are in range
    if (li >= left_proxy->images.size() || ri >= right_proxy->images.size()) {
        spdlog::warn("[O3D-XR] Released index out of range (left={}/{} right={}/{})",
            li, left_proxy->images.size(), ri, right_proxy->images.size());
        return XR_SUCCESS;
    }

    // ===== TEST 1: Clear proxy textures on game's device to known colors =====
    // If output shows RED(left)/BLUE(right): full pipeline works, UEVR content is the issue
    // If output is BLACK: shared texture cross-device copy (B) is broken
    // Diagnostic-only path: keep disabled so app-rendered eye textures are preserved.
    static constexpr bool TEST1_CLEAR_PROXY = false;
    if (TEST1_CLEAR_PROXY) {
        ID3D11Texture2D* game_left = left_proxy->images[li].texture;
        ID3D11Texture2D* game_right = (left_proxy == right_proxy) ? game_left : right_proxy->images[ri].texture;

        if (game_left) {
            ID3D11RenderTargetView* rtv = nullptr;
            if (SUCCEEDED(sess->d3d11_device->CreateRenderTargetView(game_left, nullptr, &rtv)) && rtv) {
                float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
                sess->d3d11_context->ClearRenderTargetView(rtv, red);
                rtv->Release();
            }
        }
        if (game_right && game_right != game_left) {
            ID3D11RenderTargetView* rtv = nullptr;
            if (SUCCEEDED(sess->d3d11_device->CreateRenderTargetView(game_right, nullptr, &rtv)) && rtv) {
                float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
                sess->d3d11_context->ClearRenderTargetView(rtv, blue);
                rtv->Release();
            }
        }
        sess->d3d11_context->Flush();
        if (sess->frame_count <= 3) {
            spdlog::info("[O3D-TEST1] Cleared proxy L[{}]=RED R[{}]=BLUE on game device", li, ri);
        }
    }
    // ===== END TEST 1 =====

    ID3D11Texture2D* our_left = left_proxy->images[li].shared_ref;
    ID3D11Texture2D* our_right = right_proxy->images[ri].shared_ref;

    if (!our_left || !our_right) {
        if (sess->frame_count <= 3) {
            spdlog::warn("[O3D-XR] No shared texture refs (left={} right={})",
                our_left ? "ok" : "null", our_right ? "ok" : "null");
        }
        return XR_SUCCESS;
    }

    // Flush + sync game's device before reading shared textures
    sess->d3d11_context->Flush();
    {
        ID3D11Query* sync_query = nullptr;
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_EVENT;
        sess->d3d11_device->CreateQuery(&qd, &sync_query);
        if (sync_query) {
            sess->d3d11_context->End(sync_query);
            BOOL done = FALSE;
            int spin_count = 0;
            while (sess->d3d11_context->GetData(sync_query, &done, sizeof(done), 0) == S_FALSE) {
                if (++spin_count > 10000) break;  // ~10ms timeout, avoid infinite hang on GPU TDR
                SwitchToThread();  // Yield to other threads instead of burning CPU
            }
            sync_query->Release();
        }
    }

    // Copy eye textures to SBS — clamp negative offsets to 0
    // (OpenXR imageRect offsets are signed int32_t, D3D11_BOX fields are UINT)
    D3D11_BOX left_box{};
    left_box.left   = static_cast<UINT>(left_offset_x > 0 ? left_offset_x : 0);
    left_box.top    = static_cast<UINT>(left_offset_y > 0 ? left_offset_y : 0);
    left_box.right  = left_box.left + eye_w;
    left_box.bottom = left_box.top + eye_h;
    left_box.back   = 1;

    D3D11_BOX right_box{};
    right_box.left   = static_cast<UINT>(right_offset_x > 0 ? right_offset_x : 0);
    right_box.top    = static_cast<UINT>(right_offset_y > 0 ? right_offset_y : 0);
    right_box.right  = right_box.left + eye_w;
    right_box.bottom = right_box.top + eye_h;
    right_box.back   = 1;

    sess->our_context->CopySubresourceRegion(
        sess->sbs_texture, 0, 0, 0, 0,
        our_left, 0, &left_box);

    sess->our_context->CopySubresourceRegion(
        sess->sbs_texture, 0, eye_w, 0, 0,
        our_right, 0, &right_box);

    // Mark the images as Free now that we've read them (Released → Free)
    if (left_proxy->images[li].state == ImageState::Released) {
        left_proxy->images[li].state = ImageState::Free;
    }
    if (right_proxy->images[ri].state == ImageState::Released) {
        right_proxy->images[ri].state = ImageState::Free;
    }

    if (sess->frame_count <= 3) {
        spdlog::info("[O3D-XR] Copy: left=({},{})-({}x{}) right=({},{})-({}x{}) idx=L{}R{}",
            left_box.left, left_box.top, eye_w, eye_h,
            right_box.left, right_box.top, eye_w, eye_h, li, ri);
    }

    stereo::EyeRegion left_region = {sizeof(stereo::EyeRegion), 0, 0, eye_w, eye_h};
    stereo::EyeRegion right_region = {sizeof(stereo::EyeRegion), eye_w, 0, eye_w, eye_h};

    auto result = sess->runtime->submit_frame(
        static_cast<void*>(sess->sbs_texture), left_region, right_region);

    // Composite to output backbuffer
    auto present_result = sess->runtime->on_present();

    if (sess->frame_count <= 3) {
        spdlog::info("[O3D-XR] Frame {} — submit={} present={}", sess->frame_count,
            stereo::result_name(result), stereo::result_name(present_result));
    }

    // GDI bypass: BitBlt to window instead of DXGI Present
    static_cast<OutputWindow*>(sess->output_window)->present_gdi(sess->our_context);

    // Periodic log
    if (sess->frame_count <= 3) {
        spdlog::info("[O3D-XR] Frame {} — {}x{} per eye, SBS {}x{}",
            sess->frame_count, eye_w, eye_h, eye_w * 2, eye_h);
    } else if (sess->frame_count % 300 == 0) {
        spdlog::info("[O3D-XR] Frame {} running", sess->frame_count);
    }

    return XR_SUCCESS;
}

} // namespace o3d_xr
