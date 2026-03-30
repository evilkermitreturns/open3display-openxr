// SPDX-License-Identifier: MIT
// ============================================================================
// runtime_entry.cpp — OpenXR runtime DLL entry point for Open3Display
//
// The OpenXR loader discovers this DLL via the JSON manifest + registry key.
// It calls xrNegotiateLoaderRuntimeInterface to get our xrGetInstanceProcAddr.
// From there, the loader resolves all other functions through the function table.
//
// This is the ONLY exported function. Everything else is internal.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <ShlObj.h>
#include <d3d11.h>

#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_PLATFORM_WIN32

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>
#include "function_table.h"
#include "shared_state.h"
#include <spdlog/spdlog.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <mutex>
#include <string>

namespace o3d_xr {

// Global function table — built once, looked up per xrGetInstanceProcAddr call
static std::unordered_map<std::string, PFN_xrVoidFunction> g_function_table;
static std::once_flag g_table_init_once;

// Functions that are valid with instance == XR_NULL_HANDLE
static bool is_null_instance_function(const char* name) {
    return strcmp(name, "xrEnumerateInstanceExtensionProperties") == 0 ||
           strcmp(name, "xrCreateInstance") == 0 ||
           strcmp(name, "xrEnumerateApiLayerProperties") == 0;
}

} // namespace o3d_xr

static void deferred_init();

// The core dispatch function. The loader calls this for every OpenXR function.
// When instance == XR_NULL_HANDLE, only pre-instance functions are returned.
static XRAPI_ATTR XrResult XRAPI_CALL o3d_xrGetInstanceProcAddr(
    XrInstance instance, const char* name, PFN_xrVoidFunction* function)
{
    deferred_init();

    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;

    // Thread-safe one-time init of the function table.
    std::call_once(o3d_xr::g_table_init_once, []() {
        o3d_xr::g_function_table = o3d_xr::build_function_table();
        // Also register ourselves
        o3d_xr::g_function_table["xrGetInstanceProcAddr"] =
            reinterpret_cast<PFN_xrVoidFunction>(o3d_xrGetInstanceProcAddr);
    });

    // Per OpenXR spec: when instance is XR_NULL_HANDLE, only return pointers for
    // xrEnumerateInstanceExtensionProperties, xrCreateInstance, xrEnumerateApiLayerProperties
    if (instance == XR_NULL_HANDLE) {
        // xrGetInstanceProcAddr itself is always valid
        if (strcmp(name, "xrGetInstanceProcAddr") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(o3d_xrGetInstanceProcAddr);
            return XR_SUCCESS;
        }
        if (!o3d_xr::is_null_instance_function(name)) {
            *function = nullptr;
            return XR_ERROR_HANDLE_INVALID;
        }
    }

    auto it = o3d_xr::g_function_table.find(name);
    if (it != o3d_xr::g_function_table.end()) {
        *function = it->second;
        return XR_SUCCESS;
    }

    spdlog::warn("[O3D-XR] Unsupported function requested: {}", name);
    *function = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

// ============================================================================
// Log path resolution
// Priority: OPEN3D_XR_LOG_PATH env > %LOCALAPPDATA%/Open3Display/o3d_xr.log > desktop fallback
// ============================================================================
static std::string resolve_log_path() {
    // 1. Check environment variable
    char env_buf[MAX_PATH];
    DWORD env_len = GetEnvironmentVariableA("OPEN3D_XR_LOG_PATH", env_buf, MAX_PATH);
    if (env_len > 0 && env_len < MAX_PATH) {
        return std::string(env_buf, env_len);
    }

    // 2. %LOCALAPPDATA%/Open3Display/o3d_xr.log
    char local_app[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app))) {
        std::string dir = std::string(local_app) + "\\Open3Display";
        CreateDirectoryA(dir.c_str(), nullptr);  // Create if needed, ignore if exists
        return dir + "\\o3d_xr.log";
    }

    // 3. Final fallback — desktop
    return "C:/Users/blaer/Desktop/o3d_xr.log";
}

static std::once_flag g_deferred_init_once;

static void deferred_init() {
    std::call_once(g_deferred_init_once, []() {
        // Set up file logging outside DllMain to avoid loader-lock pitfalls.
        try {
            std::string log_path = resolve_log_path();
            auto file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(log_path, true /*truncate*/);
            auto logger = std::make_shared<spdlog::logger>("o3d_xr", file_sink);
            logger->set_level(spdlog::level::info);
            logger->flush_on(spdlog::level::info);  // Flush every message for crash safety
            spdlog::set_default_logger(logger);
            spdlog::info("[O3D-XR] Deferred init complete - logging to {}", log_path);
        } catch (...) {
            // Continue without file logging if initialization fails.
        }
    });
}

// ============================================================================
// THE ONLY DLL EXPORT
// The OpenXR loader calls this to negotiate the API version and get our
// xrGetInstanceProcAddr. Everything else is resolved through that.
// ============================================================================
extern "C" __declspec(dllexport) XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(
    const XrNegotiateLoaderInfo* loaderInfo,
    XrNegotiateRuntimeRequest* runtimeRequest)
{
    deferred_init();

    if (!loaderInfo || !runtimeRequest) return XR_ERROR_VALIDATION_FAILURE;

    // Check the loader's version requirements
    if (loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        loaderInfo->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
        loaderInfo->structSize != sizeof(XrNegotiateLoaderInfo)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    // We support OpenXR 1.0
    if (loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_RUNTIME_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_RUNTIME_VERSION) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    // OpenXR API version 1.0.x
    if (XR_VERSION_MAJOR(loaderInfo->minApiVersion) > 1 ||
        XR_VERSION_MAJOR(loaderInfo->maxApiVersion) < 1) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    // Fill out our response
    runtimeRequest->structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
    runtimeRequest->structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
    runtimeRequest->structSize = sizeof(XrNegotiateRuntimeRequest);
    runtimeRequest->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    runtimeRequest->runtimeApiVersion = XR_MAKE_VERSION(1, 0, 0);
    runtimeRequest->getInstanceProcAddr = o3d_xrGetInstanceProcAddr;

    spdlog::info("[O3D-XR] Runtime negotiation successful — Open3Display OpenXR Runtime v1.0");
    return XR_SUCCESS;
}

// DLL entry point
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)hinstDLL;
    (void)fdwReason;
    (void)lpvReserved;
    return TRUE;
}
