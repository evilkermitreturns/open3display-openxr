// SPDX-License-Identifier: MIT
// ============================================================================
// instance.cpp — OpenXR instance management for Open3Display
//
// Handles: xrCreateInstance, xrDestroyInstance, xrGetInstanceProperties,
//          xrEnumerateInstanceExtensionProperties, xrPollEvent,
//          xrStringToPath, xrPathToString, xrResultToString,
//          xrStructureTypeToString, xrEnumerateApiLayerProperties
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
#include <cstring>
#include <new>

namespace o3d_xr {

// Forward declare xrDestroySession (implemented in session.cpp)
XRAPI_ATTR XrResult XRAPI_CALL xrDestroySession(XrSession session);

// Supported extensions — D3D11 only, no D3D12 (we don't implement D3D12 sessions)
static const struct { const char* name; uint32_t version; } g_extensions[] = {
    { "XR_KHR_D3D11_enable", 9 },
    { "XR_KHR_win32_convert_performance_counter_time", 1 },
    { "XR_KHR_composition_layer_depth", 6 },
};
static constexpr uint32_t g_extension_count = sizeof(g_extensions) / sizeof(g_extensions[0]);

// ---- xrEnumerateApiLayerProperties ----
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateApiLayerProperties(uint32_t capacityInput,
    uint32_t* countOutput, XrApiLayerProperties* properties)
{
    (void)capacityInput;
    (void)properties;
    if (!countOutput) return XR_ERROR_VALIDATION_FAILURE;

    // No layers supported
    *countOutput = 0;
    return XR_SUCCESS;
}

// ---- xrEnumerateInstanceExtensionProperties ----
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateInstanceExtensionProperties(
    const char* layerName, uint32_t capacityInput,
    uint32_t* countOutput, XrExtensionProperties* properties)
{
    (void)layerName;
    if (!countOutput) return XR_ERROR_VALIDATION_FAILURE;

    *countOutput = g_extension_count;
    if (capacityInput == 0) return XR_SUCCESS;
    if (capacityInput < g_extension_count) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!properties) return XR_ERROR_VALIDATION_FAILURE;

    for (uint32_t i = 0; i < g_extension_count; i++) {
        properties[i].type = XR_TYPE_EXTENSION_PROPERTIES;
        properties[i].next = nullptr;
        strncpy_s(properties[i].extensionName, g_extensions[i].name, XR_MAX_EXTENSION_NAME_SIZE - 1);
        properties[i].extensionVersion = g_extensions[i].version;
    }
    return XR_SUCCESS;
}

// ---- xrCreateInstance ----
XRAPI_ATTR XrResult XRAPI_CALL xrCreateInstance(const XrInstanceCreateInfo* createInfo, XrInstance* instance) {
    if (!createInfo || !instance) return XR_ERROR_VALIDATION_FAILURE;
    if (createInfo->type != XR_TYPE_INSTANCE_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;

    // Only one instance allowed
    if (get_state()) {
        spdlog::error("[O3D-XR] xrCreateInstance called but instance already exists");
        return XR_ERROR_LIMIT_REACHED;
    }

    spdlog::info("[O3D-XR] xrCreateInstance — app='{}' appVer={} engine='{}' engineVer={} apiVer={}.{}.{}",
        createInfo->applicationInfo.applicationName,
        createInfo->applicationInfo.applicationVersion,
        createInfo->applicationInfo.engineName,
        createInfo->applicationInfo.engineVersion,
        XR_VERSION_MAJOR(createInfo->applicationInfo.apiVersion),
        XR_VERSION_MINOR(createInfo->applicationInfo.apiVersion),
        XR_VERSION_PATCH(createInfo->applicationInfo.apiVersion));

    // Validate API version (we support 1.0.x)
    if (XR_VERSION_MAJOR(createInfo->applicationInfo.apiVersion) != 1) {
        spdlog::error("[O3D-XR] Unsupported API version {}.{}.{}",
            XR_VERSION_MAJOR(createInfo->applicationInfo.apiVersion),
            XR_VERSION_MINOR(createInfo->applicationInfo.apiVersion),
            XR_VERSION_PATCH(createInfo->applicationInfo.apiVersion));
        return XR_ERROR_API_VERSION_UNSUPPORTED;
    }

    // Validate requested extensions
    for (uint32_t i = 0; i < createInfo->enabledExtensionCount; i++) {
        bool found = false;
        for (uint32_t j = 0; j < g_extension_count; j++) {
            if (strcmp(createInfo->enabledExtensionNames[i], g_extensions[j].name) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            spdlog::error("[O3D-XR] Unsupported extension: {}", createInfo->enabledExtensionNames[i]);
            return XR_ERROR_EXTENSION_NOT_PRESENT;
        }
    }

    // Create global state
    auto* state = new(std::nothrow) RuntimeState();
    if (!state) {
        spdlog::error("[O3D-XR] Failed to allocate runtime state");
        return XR_ERROR_OUT_OF_MEMORY;
    }
    state->instance_valid = true;
    state->instance_handle = reinterpret_cast<XrInstance>(state);
    set_state(state);

    *instance = state->instance_handle;
    spdlog::info("[O3D-XR] Instance created successfully");
    return XR_SUCCESS;
}

// ---- xrDestroyInstance ----
XRAPI_ATTR XrResult XRAPI_CALL xrDestroyInstance(XrInstance instance) {
    auto* state = get_state();
    if (!state || instance != state->instance_handle) return XR_ERROR_HANDLE_INVALID;

    // Destroy session if still active (calls full session cleanup in session.cpp)
    if (state->session) {
        spdlog::warn("[O3D-XR] Destroying instance with active session — cleaning up");
        o3d_xr::xrDestroySession(state->session->handle);
    }

    // Destroy all swapchains
    for (auto& [handle, proxy] : state->swapchains) {
        proxy->destroy();
        delete proxy;
    }
    state->swapchains.clear();

    // Clear spaces
    state->spaces.clear();

    // Clear path maps
    state->path_to_id.clear();
    state->id_to_path.clear();

    // Clear event queue
    {
        std::lock_guard<std::mutex> lock(state->event_mutex);
        while (!state->event_queue.empty())
            state->event_queue.pop();
    }

    spdlog::info("[O3D-XR] Instance destroyed");
    set_state(nullptr);
    delete state;
    return XR_SUCCESS;
}

// ---- xrGetInstanceProperties ----
XRAPI_ATTR XrResult XRAPI_CALL xrGetInstanceProperties(XrInstance instance, XrInstanceProperties* properties) {
    auto* state = get_state();
    if (!state || instance != state->instance_handle) return XR_ERROR_HANDLE_INVALID;
    if (!properties) return XR_ERROR_VALIDATION_FAILURE;

    properties->type = XR_TYPE_INSTANCE_PROPERTIES;
    properties->next = nullptr;
    properties->runtimeVersion = XR_MAKE_VERSION(0, 9, 0);
    strncpy_s(properties->runtimeName, "Open3Display", XR_MAX_RUNTIME_NAME_SIZE - 1);
    return XR_SUCCESS;
}

// ---- xrPollEvent ----
XRAPI_ATTR XrResult XRAPI_CALL xrPollEvent(XrInstance instance, XrEventDataBuffer* eventData) {
    auto* state = get_state();
    if (!state || instance != state->instance_handle) return XR_ERROR_HANDLE_INVALID;
    if (!eventData) return XR_ERROR_VALIDATION_FAILURE;

    std::lock_guard<std::mutex> lock(state->event_mutex);
    if (state->event_queue.empty()) return XR_EVENT_UNAVAILABLE;

    *eventData = state->event_queue.front();
    state->event_queue.pop();
    return XR_SUCCESS;
}

// ---- Path format validation (OpenXR spec 2.10) ----
static bool is_valid_path_format(const char* path) {
    if (!path || path[0] == '\0') return false;

    // Must start with '/'
    if (path[0] != '/') return false;

    size_t len = 0;
    bool prev_slash = false;
    for (const char* p = path; *p; ++p) {
        ++len;
        if (len > XR_MAX_PATH_LENGTH) return false;

        char c = *p;
        // Only lowercase a-z, 0-9, '-', '_', '.', '/'
        bool valid = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                     c == '-' || c == '_' || c == '.' || c == '/';
        if (!valid) return false;

        // No adjacent '//'
        if (c == '/' && prev_slash) return false;
        prev_slash = (c == '/');
    }

    // Must not end with '/' (unless it's just "/")
    if (len > 1 && path[len - 1] == '/') return false;

    return true;
}

// ---- xrStringToPath ----
XRAPI_ATTR XrResult XRAPI_CALL xrStringToPath(XrInstance instance, const char* pathString, XrPath* path) {
    auto* state = get_state();
    if (!state || instance != state->instance_handle) return XR_ERROR_HANDLE_INVALID;
    if (!pathString || !path) return XR_ERROR_VALIDATION_FAILURE;

    if (!is_valid_path_format(pathString)) return XR_ERROR_PATH_FORMAT_INVALID;

    // Check for existing path
    auto it = state->path_to_id.find(pathString);
    if (it != state->path_to_id.end()) {
        *path = it->second;
        return XR_SUCCESS;
    }

    // Create new path
    XrPath new_path = static_cast<XrPath>(state->next_path_id++);
    state->path_to_id[pathString] = new_path;
    state->id_to_path[new_path] = pathString;
    *path = new_path;
    return XR_SUCCESS;
}

// ---- xrPathToString ----
XRAPI_ATTR XrResult XRAPI_CALL xrPathToString(XrInstance instance, XrPath path,
    uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer)
{
    auto* state = get_state();
    if (!state || instance != state->instance_handle) return XR_ERROR_HANDLE_INVALID;
    if (!bufferCountOutput) return XR_ERROR_VALIDATION_FAILURE;
    if (path == XR_NULL_PATH) return XR_ERROR_PATH_INVALID;

    auto it = state->id_to_path.find(path);
    if (it == state->id_to_path.end()) return XR_ERROR_PATH_INVALID;

    uint32_t required = static_cast<uint32_t>(it->second.size() + 1);
    *bufferCountOutput = required;
    if (bufferCapacityInput == 0) return XR_SUCCESS;
    if (!buffer) return XR_ERROR_VALIDATION_FAILURE;  // Null buffer with non-zero capacity
    if (bufferCapacityInput < required) return XR_ERROR_SIZE_INSUFFICIENT;

    strncpy_s(buffer, bufferCapacityInput, it->second.c_str(), required);
    return XR_SUCCESS;
}

// xrResultToString and xrStructureTypeToString are in system.cpp (expanded with all codes)

} // namespace o3d_xr
