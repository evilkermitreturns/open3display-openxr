// SPDX-License-Identifier: MIT
// ============================================================================
// system.cpp — OpenXR system-level functions for Open3Display
//
// Handles: xrGetSystem, xrGetSystemProperties, xrEnumerateViewConfigurations,
//          xrGetViewConfigurationProperties, xrEnumerateViewConfigurationViews,
//          xrEnumerateEnvironmentBlendModes, xrGetD3D11GraphicsRequirementsKHR,
//          xrGetD3D12GraphicsRequirementsKHR, xrLocateViews,
//          xrConvertWin32PerformanceCounterToTimeKHR,
//          xrConvertTimeToWin32PerformanceCounterKHR,
//          xrResultToString, xrStructureTypeToString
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
#include <spdlog/spdlog.h>
#include <cmath>
#include <cstring>

namespace o3d_xr {

// ---- Constants ----
static constexpr uint32_t VIEW_COUNT = 2;  // Stereo = 2 views
static constexpr float    HALF_HORIZONTAL_FOV_RAD = 0.7853981633974483f; // 45 degrees
static constexpr float    IPD_METERS = 0.063f;  // 63mm average IPD
static constexpr float    HALF_IPD = IPD_METERS * 0.5f;  // 31.5mm per eye
static constexpr uint32_t GPU_MAX_TEXTURE_DIM = 4096;

// ============================================================================
// xrGetSystem
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrGetSystem(XrInstance instance, const XrSystemGetInfo* getInfo, XrSystemId* systemId) {
    if (!getInfo || !systemId) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;

    if (getInfo->type != XR_TYPE_SYSTEM_GET_INFO) return XR_ERROR_VALIDATION_FAILURE;

    // We only support HMD form factor (which we translate to monitor stereo)
    if (getInfo->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) {
        spdlog::warn("[O3D-XR] xrGetSystem: unsupported form factor {}", static_cast<int>(getInfo->formFactor));
        return XR_ERROR_FORM_FACTOR_UNSUPPORTED;
    }

    // Detect primary display physical resolution via DXGI (not DPI-scaled)
    uint32_t width = 0, height = 0;
    IDXGIFactory1* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
    if (SUCCEEDED(hr) && factory) {
        IDXGIAdapter1* adapter = nullptr;
        if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && adapter) {
            IDXGIOutput* output = nullptr;
            if (SUCCEEDED(adapter->EnumOutputs(0, &output)) && output) {
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc))) {
                    // DesktopCoordinates gives the physical pixel rect
                    width = static_cast<uint32_t>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
                    height = static_cast<uint32_t>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
                }
                output->Release();
            }
            adapter->Release();
        }
        factory->Release();
    }

    // Fallback to GetSystemMetrics if DXGI failed
    if (width == 0 || height == 0) {
        spdlog::warn("[O3D-XR] xrGetSystem: DXGI output enumeration failed, falling back to GetSystemMetrics");
        int sm_w = GetSystemMetrics(SM_CXSCREEN);
        int sm_h = GetSystemMetrics(SM_CYSCREEN);
        if (sm_w <= 0 || sm_h <= 0) {
            spdlog::error("[O3D-XR] xrGetSystem: failed to detect display resolution");
            return XR_ERROR_RUNTIME_FAILURE;
        }
        width = static_cast<uint32_t>(sm_w);
        height = static_cast<uint32_t>(sm_h);
    }

    state->display_width = width;
    state->display_height = height;
    state->system_valid = true;
    *systemId = RuntimeState::SYSTEM_ID;

    spdlog::info("[O3D-XR] xrGetSystem: system ready — display {}x{}", width, height);
    return XR_SUCCESS;
}

// ============================================================================
// xrGetSystemProperties
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrGetSystemProperties(XrInstance instance, XrSystemId systemId, XrSystemProperties* properties) {
    if (!properties) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RuntimeState::SYSTEM_ID || !state->system_valid) return XR_ERROR_SYSTEM_INVALID;

    properties->type = XR_TYPE_SYSTEM_PROPERTIES;
    // Preserve next pointer — caller may have chained extension structs
    properties->systemId = RuntimeState::SYSTEM_ID;
    properties->vendorId = 0x03D1;
    strncpy_s(properties->systemName, "Open3Display Monitor", XR_MAX_SYSTEM_NAME_SIZE - 1);

    // GPU max — allow games to render up to 4K per eye
    properties->graphicsProperties.maxSwapchainImageWidth = GPU_MAX_TEXTURE_DIM;
    properties->graphicsProperties.maxSwapchainImageHeight = GPU_MAX_TEXTURE_DIM;
    properties->graphicsProperties.maxLayerCount = 16;

    properties->trackingProperties.orientationTracking = XR_TRUE;
    properties->trackingProperties.positionTracking = XR_TRUE;

    spdlog::info("[O3D-XR] xrGetSystemProperties: '{}' max swapchain {}x{}, {} layers",
        properties->systemName,
        properties->graphicsProperties.maxSwapchainImageWidth,
        properties->graphicsProperties.maxSwapchainImageHeight,
        properties->graphicsProperties.maxLayerCount);
    return XR_SUCCESS;
}

// ============================================================================
// xrEnumerateViewConfigurations
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateViewConfigurations(
    XrInstance instance, XrSystemId systemId,
    uint32_t capacityInput, uint32_t* countOutput,
    XrViewConfigurationType* viewConfigurationTypes)
{
    if (!countOutput) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RuntimeState::SYSTEM_ID || !state->system_valid) return XR_ERROR_SYSTEM_INVALID;

    static constexpr uint32_t CONFIG_COUNT = 1;
    *countOutput = CONFIG_COUNT;

    if (capacityInput == 0) return XR_SUCCESS;
    if (capacityInput < CONFIG_COUNT) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!viewConfigurationTypes) return XR_ERROR_VALIDATION_FAILURE;

    viewConfigurationTypes[0] = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    return XR_SUCCESS;
}

// ============================================================================
// xrGetViewConfigurationProperties
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrGetViewConfigurationProperties(
    XrInstance instance, XrSystemId systemId,
    XrViewConfigurationType viewConfigurationType,
    XrViewConfigurationProperties* configurationProperties)
{
    if (!configurationProperties) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RuntimeState::SYSTEM_ID || !state->system_valid) return XR_ERROR_SYSTEM_INVALID;

    if (viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    }

    configurationProperties->type = XR_TYPE_VIEW_CONFIGURATION_PROPERTIES;
    configurationProperties->viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    configurationProperties->fovMutable = XR_TRUE;

    return XR_SUCCESS;
}

// ============================================================================
// xrEnumerateViewConfigurationViews
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateViewConfigurationViews(
    XrInstance instance, XrSystemId systemId,
    XrViewConfigurationType viewConfigurationType,
    uint32_t capacityInput, uint32_t* countOutput,
    XrViewConfigurationView* views)
{
    if (!countOutput) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RuntimeState::SYSTEM_ID || !state->system_valid) return XR_ERROR_SYSTEM_INVALID;

    if (viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    }

    *countOutput = VIEW_COUNT;
    if (capacityInput == 0) return XR_SUCCESS;
    if (capacityInput < VIEW_COUNT) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!views) return XR_ERROR_VALIDATION_FAILURE;

    // Recommended = half display width per eye (SBS layout), full height
    // Max = GPU max (games may super-sample)
    uint32_t rec_w = state->display_width / 2;
    uint32_t rec_h = state->display_height;

    for (uint32_t i = 0; i < VIEW_COUNT; i++) {
        views[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
        views[i].recommendedImageRectWidth = rec_w;
        views[i].maxImageRectWidth = GPU_MAX_TEXTURE_DIM;
        views[i].recommendedImageRectHeight = rec_h;
        views[i].maxImageRectHeight = GPU_MAX_TEXTURE_DIM;
        views[i].recommendedSwapchainSampleCount = 1;
        views[i].maxSwapchainSampleCount = 1;
    }

    return XR_SUCCESS;
}

// ============================================================================
// xrEnumerateEnvironmentBlendModes
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateEnvironmentBlendModes(
    XrInstance instance, XrSystemId systemId,
    XrViewConfigurationType viewConfigurationType,
    uint32_t capacityInput, uint32_t* countOutput,
    XrEnvironmentBlendMode* environmentBlendModes)
{
    if (!countOutput) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RuntimeState::SYSTEM_ID || !state->system_valid) return XR_ERROR_SYSTEM_INVALID;

    if (viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    }

    static constexpr uint32_t MODE_COUNT = 1;
    *countOutput = MODE_COUNT;

    if (capacityInput == 0) return XR_SUCCESS;
    if (capacityInput < MODE_COUNT) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!environmentBlendModes) return XR_ERROR_VALIDATION_FAILURE;

    environmentBlendModes[0] = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    return XR_SUCCESS;
}

// ============================================================================
// xrGetD3D11GraphicsRequirementsKHR
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrGetD3D11GraphicsRequirementsKHR(
    XrInstance instance, XrSystemId systemId,
    XrGraphicsRequirementsD3D11KHR* graphicsRequirements)
{
    if (!graphicsRequirements) return XR_ERROR_VALIDATION_FAILURE;
    if (graphicsRequirements->type != XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RuntimeState::SYSTEM_ID || !state->system_valid) return XR_ERROR_SYSTEM_INVALID;

    // Get the default adapter LUID via DXGI
    IDXGIFactory1* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) {
        spdlog::error("[O3D-XR] xrGetD3D11GraphicsRequirementsKHR: CreateDXGIFactory1 failed (0x{:08X})", static_cast<unsigned>(hr));
        return XR_ERROR_RUNTIME_FAILURE;
    }

    IDXGIAdapter1* adapter = nullptr;
    hr = factory->EnumAdapters1(0, &adapter);
    if (FAILED(hr) || !adapter) {
        factory->Release();
        spdlog::error("[O3D-XR] xrGetD3D11GraphicsRequirementsKHR: EnumAdapters1 failed (0x{:08X})", static_cast<unsigned>(hr));
        return XR_ERROR_RUNTIME_FAILURE;
    }

    DXGI_ADAPTER_DESC1 desc{};
    hr = adapter->GetDesc1(&desc);
    adapter->Release();
    factory->Release();

    if (FAILED(hr)) {
        spdlog::error("[O3D-XR] xrGetD3D11GraphicsRequirementsKHR: GetDesc1 failed (0x{:08X})", static_cast<unsigned>(hr));
        return XR_ERROR_RUNTIME_FAILURE;
    }

    graphicsRequirements->type = XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR;
    graphicsRequirements->next = nullptr;
    graphicsRequirements->adapterLuid = desc.AdapterLuid;
    graphicsRequirements->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;

    state->graphics_requirements_called = true;

    spdlog::info("[O3D-XR] xrGetD3D11GraphicsRequirementsKHR: adapter LUID {:08X}:{:08X}, min FL 11.0",
        desc.AdapterLuid.HighPart, desc.AdapterLuid.LowPart);
    return XR_SUCCESS;
}

// ============================================================================
// xrGetD3D12GraphicsRequirementsKHR
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrGetD3D12GraphicsRequirementsKHR(
    XrInstance instance, XrSystemId systemId,
    XrGraphicsRequirementsD3D12KHR* graphicsRequirements)
{
    if (!graphicsRequirements) return XR_ERROR_VALIDATION_FAILURE;
    if (graphicsRequirements->type != XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR) return XR_ERROR_VALIDATION_FAILURE;

    auto* state = get_state();
    if (!state || instance != state->instance_handle) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RuntimeState::SYSTEM_ID || !state->system_valid) return XR_ERROR_SYSTEM_INVALID;

    graphicsRequirements->type = XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR;
    graphicsRequirements->next = nullptr;
    graphicsRequirements->minFeatureLevel = D3D_FEATURE_LEVEL_12_0;

    // Get default adapter LUID
    IDXGIFactory1* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
    if (SUCCEEDED(hr) && factory) {
        IDXGIAdapter1* adapter = nullptr;
        if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && adapter) {
            DXGI_ADAPTER_DESC1 desc;
            adapter->GetDesc1(&desc);
            graphicsRequirements->adapterLuid = desc.AdapterLuid;
            adapter->Release();
        }
        factory->Release();
    }

    // Don't set graphics_requirements_called — D3D12 sessions are not supported.
    // The D3D11 version must be called to satisfy the gate in xrCreateSession.
    spdlog::info("[O3D-XR] xrGetD3D12GraphicsRequirementsKHR called (D3D12 sessions not supported)");
    return XR_SUCCESS;
}

// ============================================================================
// Pose math helpers (for IPD + space offset)
// ============================================================================
static XrVector3f multiply_orientation(const XrQuaternionf& q, const XrVector3f& v) {
    // Rotate vector v by quaternion q
    float qx = q.x, qy = q.y, qz = q.z, qw = q.w;
    float vx = v.x, vy = v.y, vz = v.z;

    // q * v * q^-1 (optimized)
    float tx = 2.0f * (qy * vz - qz * vy);
    float ty = 2.0f * (qz * vx - qx * vz);
    float tz = 2.0f * (qx * vy - qy * vx);

    return {
        vx + qw * tx + (qy * tz - qz * ty),
        vy + qw * ty + (qz * tx - qx * tz),
        vz + qw * tz + (qx * ty - qy * tx)
    };
}

static XrQuaternionf multiply_quat(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

static XrPosef multiply_pose(const XrPosef& outer, const XrPosef& inner) {
    // Result = outer * inner (apply outer's transform to inner)
    XrVector3f rotated_pos = multiply_orientation(outer.orientation, inner.position);
    return {
        multiply_quat(outer.orientation, inner.orientation),
        {
            outer.position.x + rotated_pos.x,
            outer.position.y + rotated_pos.y,
            outer.position.z + rotated_pos.z
        }
    };
}

// ============================================================================
// xrLocateViews
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrLocateViews(
    XrSession session, const XrViewLocateInfo* viewLocateInfo,
    XrViewState* viewState, uint32_t viewCapacityInput,
    uint32_t* viewCountOutput, XrView* views)
{
    if (!viewLocateInfo || !viewState || !viewCountOutput) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->session) return XR_ERROR_HANDLE_INVALID;
    if (state->session->handle != session) return XR_ERROR_HANDLE_INVALID;

    if (viewLocateInfo->type != XR_TYPE_VIEW_LOCATE_INFO) return XR_ERROR_VALIDATION_FAILURE;

    if (viewLocateInfo->viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    }

    *viewCountOutput = VIEW_COUNT;

    if (viewCapacityInput == 0) return XR_SUCCESS;
    if (viewCapacityInput < VIEW_COUNT) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!views) return XR_ERROR_VALIDATION_FAILURE;

    // Report valid position + orientation
    viewState->type = XR_TYPE_VIEW_STATE;
    viewState->viewStateFlags =
        XR_VIEW_STATE_POSITION_VALID_BIT |
        XR_VIEW_STATE_ORIENTATION_VALID_BIT |
        XR_VIEW_STATE_POSITION_TRACKED_BIT |
        XR_VIEW_STATE_ORIENTATION_TRACKED_BIT;

    // Compute vertical FOV from aspect ratio
    // aspect = (display_width/2) / display_height
    float eye_width = static_cast<float>(state->display_width) * 0.5f;
    float eye_height = static_cast<float>(state->display_height);
    float aspect = (eye_height > 0.0f) ? (eye_width / eye_height) : 1.0f;
    // vertical half-angle = atan(tan(horizontal_half_angle) / aspect)
    float half_vertical = std::atan(std::tan(HALF_HORIZONTAL_FOV_RAD) / aspect);

    // Look up space pose offset
    XrPosef space_offset = {{0, 0, 0, 1}, {0, 0, 0}};  // Identity
    auto it = state->spaces.find(viewLocateInfo->space);
    if (it != state->spaces.end()) {
        space_offset = it->second.pose_offset;
    }

    // Eye positions: left = -31.5mm, right = +31.5mm along X
    const float eye_offsets[VIEW_COUNT] = { -HALF_IPD, +HALF_IPD };

    for (uint32_t i = 0; i < VIEW_COUNT; i++) {
        views[i].type = XR_TYPE_VIEW;
        // Preserve next pointer

        // Base eye pose: IPD offset along X, identity orientation
        XrPosef eye_pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {eye_offsets[i], 0.0f, 0.0f}};

        // Apply space offset (multiply: space_offset * eye_pose)
        views[i].pose = multiply_pose(space_offset, eye_pose);

        // Symmetric FOV
        views[i].fov.angleLeft = -HALF_HORIZONTAL_FOV_RAD;
        views[i].fov.angleRight = HALF_HORIZONTAL_FOV_RAD;
        views[i].fov.angleUp = half_vertical;
        views[i].fov.angleDown = -half_vertical;
    }

    return XR_SUCCESS;
}

// ============================================================================
// xrConvertWin32PerformanceCounterToTimeKHR
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrConvertWin32PerformanceCounterToTimeKHR(
    XrInstance instance, const LARGE_INTEGER* performanceCounter, XrTime* time)
{
    if (!performanceCounter || !time) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;

    LARGE_INTEGER freq;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart == 0) {
        spdlog::error("[O3D-XR] xrConvertWin32PerformanceCounterToTimeKHR: QueryPerformanceFrequency failed");
        return XR_ERROR_RUNTIME_FAILURE;
    }

    // Convert QPC ticks to nanoseconds: (ticks * 1,000,000,000) / frequency
    // Use 128-bit math to avoid overflow: split into seconds + remainder
    int64_t ticks = performanceCounter->QuadPart;
    int64_t seconds = ticks / freq.QuadPart;
    int64_t remainder = ticks % freq.QuadPart;

    *time = seconds * 1000000000LL + (remainder * 1000000000LL) / freq.QuadPart;
    return XR_SUCCESS;
}

// ============================================================================
// xrConvertTimeToWin32PerformanceCounterKHR
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrConvertTimeToWin32PerformanceCounterKHR(
    XrInstance instance, XrTime time, LARGE_INTEGER* performanceCounter)
{
    if (!performanceCounter) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;

    LARGE_INTEGER freq;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart == 0) {
        spdlog::error("[O3D-XR] xrConvertTimeToWin32PerformanceCounterKHR: QueryPerformanceFrequency failed");
        return XR_ERROR_RUNTIME_FAILURE;
    }

    // Convert nanoseconds to QPC ticks: (ns * frequency) / 1,000,000,000
    // Split to avoid overflow
    int64_t ns = time;
    int64_t seconds = ns / 1000000000LL;
    int64_t remainder = ns % 1000000000LL;

    performanceCounter->QuadPart = seconds * freq.QuadPart + (remainder * freq.QuadPart) / 1000000000LL;
    return XR_SUCCESS;
}

// ============================================================================
// xrResultToString — All standard OpenXR 1.0 result codes
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrResultToString(XrInstance instance, XrResult value, char buffer[XR_MAX_RESULT_STRING_SIZE]) {
    if (!buffer) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;

    const char* str = nullptr;
    switch (value) {
    // Success codes
    case XR_SUCCESS:                        str = "XR_SUCCESS"; break;
    case XR_TIMEOUT_EXPIRED:                str = "XR_TIMEOUT_EXPIRED"; break;
    case XR_SESSION_LOSS_PENDING:           str = "XR_SESSION_LOSS_PENDING"; break;
    case XR_EVENT_UNAVAILABLE:              str = "XR_EVENT_UNAVAILABLE"; break;
    case XR_SPACE_BOUNDS_UNAVAILABLE:       str = "XR_SPACE_BOUNDS_UNAVAILABLE"; break;
    case XR_SESSION_NOT_FOCUSED:            str = "XR_SESSION_NOT_FOCUSED"; break;
    case XR_FRAME_DISCARDED:                str = "XR_FRAME_DISCARDED"; break;

    // Error codes
    case XR_ERROR_VALIDATION_FAILURE:                    str = "XR_ERROR_VALIDATION_FAILURE"; break;
    case XR_ERROR_RUNTIME_FAILURE:                       str = "XR_ERROR_RUNTIME_FAILURE"; break;
    case XR_ERROR_OUT_OF_MEMORY:                         str = "XR_ERROR_OUT_OF_MEMORY"; break;
    case XR_ERROR_API_VERSION_UNSUPPORTED:               str = "XR_ERROR_API_VERSION_UNSUPPORTED"; break;
    case XR_ERROR_INITIALIZATION_FAILED:                 str = "XR_ERROR_INITIALIZATION_FAILED"; break;
    case XR_ERROR_FUNCTION_UNSUPPORTED:                  str = "XR_ERROR_FUNCTION_UNSUPPORTED"; break;
    case XR_ERROR_FEATURE_UNSUPPORTED:                   str = "XR_ERROR_FEATURE_UNSUPPORTED"; break;
    case XR_ERROR_EXTENSION_NOT_PRESENT:                 str = "XR_ERROR_EXTENSION_NOT_PRESENT"; break;
    case XR_ERROR_LIMIT_REACHED:                         str = "XR_ERROR_LIMIT_REACHED"; break;
    case XR_ERROR_SIZE_INSUFFICIENT:                     str = "XR_ERROR_SIZE_INSUFFICIENT"; break;
    case XR_ERROR_HANDLE_INVALID:                        str = "XR_ERROR_HANDLE_INVALID"; break;
    case XR_ERROR_INSTANCE_LOST:                         str = "XR_ERROR_INSTANCE_LOST"; break;
    case XR_ERROR_SESSION_RUNNING:                       str = "XR_ERROR_SESSION_RUNNING"; break;
    case XR_ERROR_SESSION_NOT_RUNNING:                   str = "XR_ERROR_SESSION_NOT_RUNNING"; break;
    case XR_ERROR_SESSION_LOST:                          str = "XR_ERROR_SESSION_LOST"; break;
    case XR_ERROR_SYSTEM_INVALID:                        str = "XR_ERROR_SYSTEM_INVALID"; break;
    case XR_ERROR_PATH_INVALID:                          str = "XR_ERROR_PATH_INVALID"; break;
    case XR_ERROR_PATH_COUNT_EXCEEDED:                   str = "XR_ERROR_PATH_COUNT_EXCEEDED"; break;
    case XR_ERROR_PATH_FORMAT_INVALID:                   str = "XR_ERROR_PATH_FORMAT_INVALID"; break;
    case XR_ERROR_PATH_UNSUPPORTED:                      str = "XR_ERROR_PATH_UNSUPPORTED"; break;
    case XR_ERROR_LAYER_INVALID:                         str = "XR_ERROR_LAYER_INVALID"; break;
    case XR_ERROR_LAYER_LIMIT_EXCEEDED:                  str = "XR_ERROR_LAYER_LIMIT_EXCEEDED"; break;
    case XR_ERROR_SWAPCHAIN_RECT_INVALID:                str = "XR_ERROR_SWAPCHAIN_RECT_INVALID"; break;
    case XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED:          str = "XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED"; break;
    case XR_ERROR_ACTION_TYPE_MISMATCH:                  str = "XR_ERROR_ACTION_TYPE_MISMATCH"; break;
    case XR_ERROR_SESSION_NOT_READY:                     str = "XR_ERROR_SESSION_NOT_READY"; break;
    case XR_ERROR_SESSION_NOT_STOPPING:                  str = "XR_ERROR_SESSION_NOT_STOPPING"; break;
    case XR_ERROR_TIME_INVALID:                          str = "XR_ERROR_TIME_INVALID"; break;
    case XR_ERROR_REFERENCE_SPACE_UNSUPPORTED:           str = "XR_ERROR_REFERENCE_SPACE_UNSUPPORTED"; break;
    case XR_ERROR_FILE_ACCESS_ERROR:                     str = "XR_ERROR_FILE_ACCESS_ERROR"; break;
    case XR_ERROR_FILE_CONTENTS_INVALID:                 str = "XR_ERROR_FILE_CONTENTS_INVALID"; break;
    case XR_ERROR_FORM_FACTOR_UNSUPPORTED:               str = "XR_ERROR_FORM_FACTOR_UNSUPPORTED"; break;
    case XR_ERROR_FORM_FACTOR_UNAVAILABLE:               str = "XR_ERROR_FORM_FACTOR_UNAVAILABLE"; break;
    case XR_ERROR_API_LAYER_NOT_PRESENT:                 str = "XR_ERROR_API_LAYER_NOT_PRESENT"; break;
    case XR_ERROR_CALL_ORDER_INVALID:                    str = "XR_ERROR_CALL_ORDER_INVALID"; break;
    case XR_ERROR_GRAPHICS_DEVICE_INVALID:               str = "XR_ERROR_GRAPHICS_DEVICE_INVALID"; break;
    case XR_ERROR_POSE_INVALID:                          str = "XR_ERROR_POSE_INVALID"; break;
    case XR_ERROR_INDEX_OUT_OF_RANGE:                    str = "XR_ERROR_INDEX_OUT_OF_RANGE"; break;
    case XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED:   str = "XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED"; break;
    case XR_ERROR_ENVIRONMENT_BLEND_MODE_UNSUPPORTED:    str = "XR_ERROR_ENVIRONMENT_BLEND_MODE_UNSUPPORTED"; break;
    case XR_ERROR_NAME_DUPLICATED:                       str = "XR_ERROR_NAME_DUPLICATED"; break;
    case XR_ERROR_NAME_INVALID:                          str = "XR_ERROR_NAME_INVALID"; break;
    case XR_ERROR_ACTIONSET_NOT_ATTACHED:                str = "XR_ERROR_ACTIONSET_NOT_ATTACHED"; break;
    case XR_ERROR_ACTIONSETS_ALREADY_ATTACHED:           str = "XR_ERROR_ACTIONSETS_ALREADY_ATTACHED"; break;
    case XR_ERROR_LOCALIZED_NAME_DUPLICATED:             str = "XR_ERROR_LOCALIZED_NAME_DUPLICATED"; break;
    case XR_ERROR_LOCALIZED_NAME_INVALID:                str = "XR_ERROR_LOCALIZED_NAME_INVALID"; break;
    case XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING:    str = "XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING"; break;
    case XR_ERROR_RUNTIME_UNAVAILABLE:                   str = "XR_ERROR_RUNTIME_UNAVAILABLE"; break;

    default:
        snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, "XR_UNKNOWN_RESULT_%d", static_cast<int>(value));
        return XR_SUCCESS;
    }

    strncpy_s(buffer, XR_MAX_RESULT_STRING_SIZE, str, XR_MAX_RESULT_STRING_SIZE - 1);
    return XR_SUCCESS;
}

// ============================================================================
// xrStructureTypeToString — Common XR_TYPE values
// ============================================================================
XRAPI_ATTR XrResult XRAPI_CALL xrStructureTypeToString(XrInstance instance, XrStructureType value, char buffer[XR_MAX_STRUCTURE_NAME_SIZE]) {
    if (!buffer) return XR_ERROR_VALIDATION_FAILURE;

    RuntimeState* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;
    if (state->instance_handle != instance) return XR_ERROR_HANDLE_INVALID;

    const char* str = nullptr;
    switch (value) {
    case XR_TYPE_UNKNOWN:                              str = "XR_TYPE_UNKNOWN"; break;
    case XR_TYPE_API_LAYER_PROPERTIES:                 str = "XR_TYPE_API_LAYER_PROPERTIES"; break;
    case XR_TYPE_EXTENSION_PROPERTIES:                 str = "XR_TYPE_EXTENSION_PROPERTIES"; break;
    case XR_TYPE_INSTANCE_CREATE_INFO:                 str = "XR_TYPE_INSTANCE_CREATE_INFO"; break;
    case XR_TYPE_SYSTEM_GET_INFO:                      str = "XR_TYPE_SYSTEM_GET_INFO"; break;
    case XR_TYPE_SYSTEM_PROPERTIES:                    str = "XR_TYPE_SYSTEM_PROPERTIES"; break;
    case XR_TYPE_VIEW_LOCATE_INFO:                     str = "XR_TYPE_VIEW_LOCATE_INFO"; break;
    case XR_TYPE_VIEW:                                 str = "XR_TYPE_VIEW"; break;
    case XR_TYPE_SESSION_CREATE_INFO:                  str = "XR_TYPE_SESSION_CREATE_INFO"; break;
    case XR_TYPE_SWAPCHAIN_CREATE_INFO:                str = "XR_TYPE_SWAPCHAIN_CREATE_INFO"; break;
    case XR_TYPE_SESSION_BEGIN_INFO:                   str = "XR_TYPE_SESSION_BEGIN_INFO"; break;
    case XR_TYPE_VIEW_STATE:                           str = "XR_TYPE_VIEW_STATE"; break;
    case XR_TYPE_FRAME_END_INFO:                       str = "XR_TYPE_FRAME_END_INFO"; break;
    case XR_TYPE_HAPTIC_VIBRATION:                     str = "XR_TYPE_HAPTIC_VIBRATION"; break;
    case XR_TYPE_EVENT_DATA_BUFFER:                    str = "XR_TYPE_EVENT_DATA_BUFFER"; break;
    case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED:     str = "XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED"; break;
    case XR_TYPE_ACTION_STATE_BOOLEAN:                 str = "XR_TYPE_ACTION_STATE_BOOLEAN"; break;
    case XR_TYPE_ACTION_STATE_FLOAT:                   str = "XR_TYPE_ACTION_STATE_FLOAT"; break;
    case XR_TYPE_ACTION_STATE_POSE:                    str = "XR_TYPE_ACTION_STATE_POSE"; break;
    case XR_TYPE_ACTION_SET_CREATE_INFO:               str = "XR_TYPE_ACTION_SET_CREATE_INFO"; break;
    case XR_TYPE_ACTION_CREATE_INFO:                   str = "XR_TYPE_ACTION_CREATE_INFO"; break;
    case XR_TYPE_INSTANCE_PROPERTIES:                  str = "XR_TYPE_INSTANCE_PROPERTIES"; break;
    case XR_TYPE_FRAME_WAIT_INFO:                      str = "XR_TYPE_FRAME_WAIT_INFO"; break;
    case XR_TYPE_COMPOSITION_LAYER_PROJECTION:         str = "XR_TYPE_COMPOSITION_LAYER_PROJECTION"; break;
    case XR_TYPE_REFERENCE_SPACE_CREATE_INFO:          str = "XR_TYPE_REFERENCE_SPACE_CREATE_INFO"; break;
    case XR_TYPE_ACTION_SPACE_CREATE_INFO:             str = "XR_TYPE_ACTION_SPACE_CREATE_INFO"; break;
    case XR_TYPE_VIEW_CONFIGURATION_VIEW:              str = "XR_TYPE_VIEW_CONFIGURATION_VIEW"; break;
    case XR_TYPE_SPACE_LOCATION:                       str = "XR_TYPE_SPACE_LOCATION"; break;
    case XR_TYPE_FRAME_STATE:                          str = "XR_TYPE_FRAME_STATE"; break;
    case XR_TYPE_VIEW_CONFIGURATION_PROPERTIES:        str = "XR_TYPE_VIEW_CONFIGURATION_PROPERTIES"; break;
    case XR_TYPE_FRAME_BEGIN_INFO:                     str = "XR_TYPE_FRAME_BEGIN_INFO"; break;
    case XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW:    str = "XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW"; break;
    case XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING: str = "XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING"; break;
    case XR_TYPE_INTERACTION_PROFILE_STATE:            str = "XR_TYPE_INTERACTION_PROFILE_STATE"; break;
    case XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO:         str = "XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO"; break;
    case XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO:            str = "XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO"; break;
    case XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO:         str = "XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO"; break;
    case XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO:      str = "XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO"; break;
    case XR_TYPE_ACTIONS_SYNC_INFO:                    str = "XR_TYPE_ACTIONS_SYNC_INFO"; break;
    case XR_TYPE_GRAPHICS_BINDING_D3D11_KHR:           str = "XR_TYPE_GRAPHICS_BINDING_D3D11_KHR"; break;
    case XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR:            str = "XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR"; break;
    case XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR:      str = "XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR"; break;
    case XR_TYPE_GRAPHICS_BINDING_D3D12_KHR:           str = "XR_TYPE_GRAPHICS_BINDING_D3D12_KHR"; break;
    case XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR:            str = "XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR"; break;
    case XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR:      str = "XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR"; break;

    default:
        snprintf(buffer, XR_MAX_STRUCTURE_NAME_SIZE, "XR_TYPE_UNKNOWN_%d", static_cast<int>(value));
        return XR_SUCCESS;
    }

    strncpy_s(buffer, XR_MAX_STRUCTURE_NAME_SIZE, str, XR_MAX_STRUCTURE_NAME_SIZE - 1);
    return XR_SUCCESS;
}

} // namespace o3d_xr
