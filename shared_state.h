// SPDX-License-Identifier: MIT
#pragma once
// ============================================================================
// shared_state.h — Global runtime state for Open3Display OpenXR runtime
//
// Single-instance runtime. All state lives here, accessed by all modules.
// Thread safety: OpenXR spec says most functions are externally synchronized
// by the application (one thread per handle). We add locks where needed.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_PLATFORM_WIN32

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <unordered_map>
#include <string>
#include <queue>
#include <deque>
#include <mutex>
#include <vector>
#include <atomic>
#include <cstdint>

// Forward declare Open3Display types
namespace stereo {
    class DisplayRuntime;
    class D3D11GraphicsDevice;
}

namespace o3d_xr {

// ---- Handle generation ----
uint64_t alloc_handle();

// ---- Swapchain proxy ----
// State machine: Free → Acquired → Waited → Released → Free
// Released means the app is done rendering but the runtime hasn't read it yet.
// xrEndFrame reads from the Released image, then marks it Free.
enum class ImageState { Free, Acquired, Waited, Released };

struct ProxySwapchainImage {
    ID3D11Texture2D* texture = nullptr;       // On game's device (game/UEVR renders here)
    ID3D11ShaderResourceView* srv = nullptr;  // On game's device
    ID3D11RenderTargetView* rtv = nullptr;    // On game's device
    ID3D11Texture2D* shared_ref = nullptr;    // Same texture opened on OUR device
    ImageState state = ImageState::Free;
};

struct ProxySwapchain {
    std::vector<ProxySwapchainImage> images;
    std::deque<uint32_t> acquire_queue;       // FIFO: order of acquired indices for wait
    uint32_t last_released_index = 0;         // The image xrEndFrame should read
    bool has_released = false;                // Whether any image has been released this frame

    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    bool is_depth = false;
    bool is_static = false;                   // XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT
    bool static_acquired = false;             // Static swapchain already acquired once
    uint32_t acquired_count = 0;

    void destroy();
};

// ---- Space tracking ----
struct SpaceInfo {
    XrReferenceSpaceType type = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XrPosef pose_offset = {{0, 0, 0, 1}, {0, 0, 0}};  // poseInReferenceSpace from creation
};

// ---- Session state ----
struct Session {
    XrSession handle = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_IDLE;
    bool session_running = false;             // True between xrBeginSession and xrEndSession

    // Frame state machine (spec-compliant)
    bool frame_waited = false;                // xrWaitFrame called, waiting for xrBeginFrame
    bool frame_begun = false;                 // xrBeginFrame called, waiting for xrEndFrame
    int64_t predicted_display_time = 0;
    int64_t frame_count = 0;

    // Frame pacing
    int64_t last_predicted_time = 0;          // For monotonic predictedDisplayTime
    int64_t last_waitframe_return_ns = 0;     // For blocking xrWaitFrame

    // Graphics — game's device (for proxy swapchains the game renders to)
    ID3D11Device* d3d11_device = nullptr;
    ID3D11DeviceContext* d3d11_context = nullptr;        // Game's immediate context

    // Graphics — OUR device (for compositing, output window)
    // Separate device on same adapter. Never touches game's context.
    ID3D11Device* our_device = nullptr;
    ID3D11DeviceContext* our_context = nullptr;

    stereo::D3D11GraphicsDevice* gfx_device = nullptr;
    stereo::DisplayRuntime* runtime = nullptr;

    // Output (GDI bypass — no swap chain, no DXGI Present)
    HWND output_hwnd = nullptr;
    void* output_window = nullptr;  // OutputWindow* — stored as void* to avoid header dependency

    // SBS intermediate texture (on OUR device)
    ID3D11Texture2D* sbs_texture = nullptr;
    ID3D11ShaderResourceView* sbs_srv = nullptr;
    uint32_t sbs_width = 0;
    uint32_t sbs_height = 0;
    DXGI_FORMAT sbs_format = DXGI_FORMAT_R8G8B8A8_UNORM;  // Track format for reuse check
};

// ---- Global runtime state ----
struct RuntimeState {
    // Instance
    bool instance_valid = false;
    XrInstance instance_handle = XR_NULL_HANDLE;

    // Path system
    std::unordered_map<std::string, XrPath> path_to_id;
    std::unordered_map<XrPath, std::string> id_to_path;
    uint64_t next_path_id = 1;

    // System
    bool system_valid = false;
    static constexpr XrSystemId SYSTEM_ID = 1;
    bool graphics_requirements_called = false;

    // Display info (detected at startup)
    uint32_t display_width = 0;
    uint32_t display_height = 0;
    float display_refresh_hz = 60.0f;

    // Session (only one allowed)
    Session* session = nullptr;

    // Swapchains
    std::unordered_map<XrSwapchain, ProxySwapchain*> swapchains;

    // Spaces — now with pose offset tracking
    std::unordered_map<XrSpace, SpaceInfo> spaces;

    // Event queue
    std::mutex event_mutex;
    std::queue<XrEventDataBuffer> event_queue;

    // Handle counter
    std::atomic<uint64_t> next_handle{0x1000};
};

// The single global state — initialized by xrCreateInstance, destroyed by xrDestroyInstance
RuntimeState* get_state();
void set_state(RuntimeState* state);

// ---- Session state machine (matches OpenXR SDK reference runtime pattern) ----
// Atomically sets session state AND pushes the state-changed event.
// All session state transitions MUST go through this function.
void switch_session_state(Session* sess, XrSession handle, XrSessionState new_state);

// Human-readable session state name for logging
const char* session_state_name(XrSessionState state);

// ---- Type-safe handle conversion (matches OpenXR SDK pattern) ----
template<typename HandleType, typename ImplType>
inline ImplType* handle_cast(HandleType handle) {
    return reinterpret_cast<ImplType*>(handle);
}

template<typename HandleType, typename ImplType>
inline HandleType to_handle(ImplType* ptr) {
    return reinterpret_cast<HandleType>(ptr);
}

// Event helpers
void push_session_state_event(XrSession session, XrSessionState new_state);

} // namespace o3d_xr
