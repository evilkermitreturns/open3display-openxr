// SPDX-License-Identifier: MIT
// ============================================================================
// swapchain.cpp — Proxy swapchains for Open3Display OpenXR runtime
//
// Creates real D3D11 textures that games render into. Triple-buffered with
// strict acquire/wait/release state machine per the OpenXR spec.
//
// State machine: Free → Acquired → Waited → Released → Free
// Released means the app is done rendering; xrEndFrame reads from
// last_released_index, then marks it Free.
//
// FIFO acquire queue: xrAcquire pushes index, xrWait pops front.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11.h>

#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_PLATFORM_WIN32

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "shared_state.h"
#include <spdlog/spdlog.h>
#include <new>

namespace o3d_xr {

static constexpr uint32_t SWAPCHAIN_IMAGE_COUNT = 3;  // Triple buffered

// ---- Supported formats ----
// SRGB formats first — UEVR and most OpenXR apps prefer them.
static const int64_t g_supported_formats[] = {
    DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
    DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
    DXGI_FORMAT_B8G8R8A8_UNORM,
    DXGI_FORMAT_R8G8B8A8_UNORM,
    DXGI_FORMAT_R16G16B16A16_FLOAT,
    DXGI_FORMAT_R10G10B10A2_UNORM,
    DXGI_FORMAT_D32_FLOAT,
    DXGI_FORMAT_D16_UNORM,
    DXGI_FORMAT_D24_UNORM_S8_UINT,
    DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
};
static constexpr uint32_t g_format_count = sizeof(g_supported_formats) / sizeof(g_supported_formats[0]);

static bool is_depth_format(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_D32_FLOAT ||
           fmt == DXGI_FORMAT_D16_UNORM ||
           fmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
           fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

static bool is_supported_format(int64_t fmt) {
    for (uint32_t i = 0; i < g_format_count; i++) {
        if (g_supported_formats[i] == fmt) return true;
    }
    return false;
}

// ---- xrEnumerateSwapchainFormats ----
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateSwapchainFormats(XrSession session,
    uint32_t formatCapacityInput, uint32_t* formatCountOutput, int64_t* formats)
{
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle) return XR_ERROR_HANDLE_INVALID;
    if (!formatCountOutput) return XR_ERROR_VALIDATION_FAILURE;

    *formatCountOutput = g_format_count;
    if (formatCapacityInput == 0) return XR_SUCCESS;
    if (formatCapacityInput < g_format_count) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!formats) return XR_ERROR_VALIDATION_FAILURE;

    memcpy(formats, g_supported_formats, g_format_count * sizeof(int64_t));
    return XR_SUCCESS;
}

// ---- xrCreateSwapchain ----
XRAPI_ATTR XrResult XRAPI_CALL xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* createInfo, XrSwapchain* swapchain) {
    auto* state = get_state();
    if (!state || !state->session || session != state->session->handle) return XR_ERROR_HANDLE_INVALID;
    if (!createInfo || !swapchain) return XR_ERROR_VALIDATION_FAILURE;
    if (createInfo->type != XR_TYPE_SWAPCHAIN_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;

    // Validate format against supported list
    if (!is_supported_format(createInfo->format)) {
        spdlog::error("[O3D-XR] Unsupported swapchain format: {}", (int)createInfo->format);
        return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    }

    auto* sess = state->session;
    if (!sess->d3d11_device) return XR_ERROR_RUNTIME_FAILURE;

    auto* proxy = new(std::nothrow) ProxySwapchain();
    if (!proxy) {
        spdlog::error("[O3D-XR] Failed to allocate swapchain proxy");
        return XR_ERROR_OUT_OF_MEMORY;
    }
    proxy->width = createInfo->width;
    proxy->height = createInfo->height;
    proxy->format = static_cast<DXGI_FORMAT>(createInfo->format);
    proxy->is_depth = is_depth_format(proxy->format);
    proxy->is_static = (createInfo->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) != 0;
    proxy->images.resize(SWAPCHAIN_IMAGE_COUNT);

    // Create real D3D11 textures
    D3D11_TEXTURE2D_DESC td{};
    td.Width = createInfo->width;
    td.Height = createInfo->height;
    td.MipLevels = createInfo->mipCount > 0 ? createInfo->mipCount : 1;
    td.ArraySize = createInfo->arraySize > 0 ? createInfo->arraySize : 1;
    td.Format = proxy->format;
    td.SampleDesc.Count = createInfo->sampleCount > 0 ? createInfo->sampleCount : 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;

    // Map OpenXR usageFlags to D3D11 bind flags
    UINT bindFlags = 0;
    if (proxy->is_depth) {
        bindFlags = D3D11_BIND_DEPTH_STENCIL;
    } else {
        // Always need these for compositor to work
        bindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        // Add extra binds based on OpenXR usage hints
        if (createInfo->usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT)
            bindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    }
    td.BindFlags = bindFlags;

    if (!proxy->is_depth) {
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    }

    for (uint32_t i = 0; i < SWAPCHAIN_IMAGE_COUNT; i++) {
        auto& img = proxy->images[i];

        HRESULT hr = sess->d3d11_device->CreateTexture2D(&td, nullptr, &img.texture);
        if (FAILED(hr) || !img.texture) {
            spdlog::error("[O3D-XR] Failed to create swapchain texture {}: 0x{:08X}", i, (unsigned)hr);
            proxy->destroy();
            delete proxy;
            return XR_ERROR_RUNTIME_FAILURE;
        }

        if (!proxy->is_depth) {
            // Create SRV for compositor to read from
            D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = proxy->format;
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = td.MipLevels;
            hr = sess->d3d11_device->CreateShaderResourceView(img.texture, &srv, &img.srv);
            if (FAILED(hr)) {
                spdlog::warn("[O3D-XR] Failed to create SRV for swapchain image {}", i);
            }

            // Create RTV for the game to render into
            hr = sess->d3d11_device->CreateRenderTargetView(img.texture, nullptr, &img.rtv);
            if (FAILED(hr)) {
                spdlog::warn("[O3D-XR] Failed to create RTV for swapchain image {}", i);
            }

            // Open this texture on OUR device via shared handle (for cross-device reading)
            if (sess->our_device) {
                IDXGIResource* dxgi_res = nullptr;
                img.texture->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&dxgi_res));
                if (dxgi_res) {
                    HANDLE shared_handle = nullptr;
                    dxgi_res->GetSharedHandle(&shared_handle);
                    dxgi_res->Release();
                    if (shared_handle) {
                        hr = sess->our_device->OpenSharedResource(shared_handle,
                            __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&img.shared_ref));
                        if (FAILED(hr) || !img.shared_ref) {
                            spdlog::warn("[O3D-XR] Failed to open shared ref for image {}: 0x{:08X}", i, (unsigned)hr);
                        }
                    }
                }
            }
        }

        img.state = ImageState::Free;
    }

    XrSwapchain handle = reinterpret_cast<XrSwapchain>(alloc_handle());
    state->swapchains[handle] = proxy;
    *swapchain = handle;

    spdlog::info("[O3D-XR] Swapchain created: {}x{} format={} {}{} ({} images)",
        createInfo->width, createInfo->height, (int)createInfo->format,
        proxy->is_depth ? "depth" : "color",
        proxy->is_static ? " STATIC" : "",
        SWAPCHAIN_IMAGE_COUNT);
    return XR_SUCCESS;
}

// ---- xrDestroySwapchain ----
XRAPI_ATTR XrResult XRAPI_CALL xrDestroySwapchain(XrSwapchain swapchain) {
    auto* state = get_state();
    if (!state) return XR_ERROR_HANDLE_INVALID;

    auto it = state->swapchains.find(swapchain);
    if (it == state->swapchains.end()) return XR_ERROR_HANDLE_INVALID;

    it->second->destroy();
    delete it->second;
    state->swapchains.erase(it);

    spdlog::info("[O3D-XR] Swapchain destroyed");
    return XR_SUCCESS;
}

// ---- xrEnumerateSwapchainImages ----
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateSwapchainImages(XrSwapchain swapchain,
    uint32_t imageCapacityInput, uint32_t* imageCountOutput,
    XrSwapchainImageBaseHeader* images)
{
    auto* state = get_state();
    if (!state) return XR_ERROR_HANDLE_INVALID;
    if (!imageCountOutput) return XR_ERROR_VALIDATION_FAILURE;

    auto it = state->swapchains.find(swapchain);
    if (it == state->swapchains.end()) return XR_ERROR_HANDLE_INVALID;

    auto* proxy = it->second;
    uint32_t count = static_cast<uint32_t>(proxy->images.size());
    *imageCountOutput = count;

    if (imageCapacityInput == 0) return XR_SUCCESS;
    if (imageCapacityInput < count) return XR_ERROR_SIZE_INSUFFICIENT;

    // Fill D3D11 swapchain images
    auto* d3d11_images = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
    for (uint32_t i = 0; i < count; i++) {
        d3d11_images[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR;
        d3d11_images[i].next = nullptr;
        d3d11_images[i].texture = proxy->images[i].texture;
    }
    return XR_SUCCESS;
}

// ---- xrAcquireSwapchainImage ----
// Acquires the next free image and pushes it onto the FIFO acquire_queue.
// xrWait will pop from the front — ensuring FIFO order.
XRAPI_ATTR XrResult XRAPI_CALL xrAcquireSwapchainImage(XrSwapchain swapchain,
    const XrSwapchainImageAcquireInfo* acquireInfo, uint32_t* index)
{
    (void)acquireInfo;
    auto* state = get_state();
    if (!state || !index) return XR_ERROR_VALIDATION_FAILURE;

    auto it = state->swapchains.find(swapchain);
    if (it == state->swapchains.end()) return XR_ERROR_HANDLE_INVALID;

    auto* proxy = it->second;

    // Static swapchains: only one acquire allowed ever
    if (proxy->is_static && proxy->static_acquired) {
        spdlog::warn("[O3D-XR] xrAcquire: static swapchain already acquired");
        return XR_ERROR_CALL_ORDER_INVALID;
    }

    // Find next free image (round-robin starting after last released)
    uint32_t count = static_cast<uint32_t>(proxy->images.size());
    for (uint32_t attempt = 0; attempt < count; attempt++) {
        // Start scanning after last_released_index to avoid re-acquiring the
        // image xrEndFrame might still be reading
        uint32_t idx = (proxy->last_released_index + 1 + attempt) % count;
        if (proxy->images[idx].state == ImageState::Free) {
            proxy->images[idx].state = ImageState::Acquired;
            proxy->acquire_queue.push_back(idx);
            proxy->acquired_count++;
            if (proxy->is_static) proxy->static_acquired = true;
            *index = idx;

            static int acq_log = 0;
            if (acq_log++ < 10) {
                spdlog::info("[O3D-XR] xrAcquire: idx={} queue_depth={}", idx, proxy->acquire_queue.size());
            }
            return XR_SUCCESS;
        }
    }

    spdlog::warn("[O3D-XR] No free swapchain images available");
    return XR_ERROR_CALL_ORDER_INVALID;
}

// ---- xrWaitSwapchainImage ----
// Pops the FIFO front from acquire_queue — the oldest acquired image.
// Per OpenXR spec, images are always "ready" in our runtime (no GPU fence
// to wait on), so timeout always succeeds.
XRAPI_ATTR XrResult XRAPI_CALL xrWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo) {
    auto* state = get_state();
    if (!state) return XR_ERROR_HANDLE_INVALID;

    auto it = state->swapchains.find(swapchain);
    if (it == state->swapchains.end()) return XR_ERROR_HANDLE_INVALID;

    auto* proxy = it->second;

    if (proxy->acquire_queue.empty()) {
        spdlog::warn("[O3D-XR] xrWait: no acquired images in queue");
        return XR_ERROR_CALL_ORDER_INVALID;
    }

    // Pop FIFO front — the oldest acquired image
    uint32_t idx = proxy->acquire_queue.front();
    proxy->acquire_queue.pop_front();

    if (proxy->images[idx].state != ImageState::Acquired) {
        spdlog::error("[O3D-XR] xrWait: image {} in queue but state={} (expected Acquired)",
            idx, (int)proxy->images[idx].state);
        return XR_ERROR_RUNTIME_FAILURE;
    }

    // Respect timeout semantics (images are always "ready" in our runtime)
    // XR_NO_DURATION (0) = immediate check, XR_INFINITE_DURATION = block forever
    // Since our images are always ready, all timeouts succeed.
    // If we later add GPU fences, we'd check timeout here.
    (void)waitInfo;  // timeout always satisfied

    proxy->images[idx].state = ImageState::Waited;

    static int wait_log = 0;
    if (wait_log++ < 10) {
        spdlog::info("[O3D-XR] xrWait: idx={} remaining_in_queue={}", idx, proxy->acquire_queue.size());
    }
    return XR_SUCCESS;
}

// ---- xrReleaseSwapchainImage ----
// Marks the waited image as Released (NOT Free). xrEndFrame reads from
// last_released_index and transitions Released → Free.
XRAPI_ATTR XrResult XRAPI_CALL xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* releaseInfo) {
    (void)releaseInfo;
    auto* state = get_state();
    if (!state) return XR_ERROR_HANDLE_INVALID;

    auto it = state->swapchains.find(swapchain);
    if (it == state->swapchains.end()) return XR_ERROR_HANDLE_INVALID;

    auto* proxy = it->second;

    // Find the waited image and mark it Released
    for (uint32_t i = 0; i < proxy->images.size(); i++) {
        if (proxy->images[i].state == ImageState::Waited) {
            proxy->images[i].state = ImageState::Released;
            proxy->last_released_index = i;
            proxy->has_released = true;
            if (proxy->acquired_count > 0) proxy->acquired_count--;

            static int rel_log = 0;
            if (rel_log++ < 10) {
                spdlog::info("[O3D-XR] xrRelease: idx={} last_released={}", i, proxy->last_released_index);
            }
            return XR_SUCCESS;
        }
    }

    spdlog::warn("[O3D-XR] xrReleaseSwapchainImage with no waited image");
    return XR_ERROR_CALL_ORDER_INVALID;
}

} // namespace o3d_xr
