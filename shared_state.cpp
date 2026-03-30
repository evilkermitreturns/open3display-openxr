// SPDX-License-Identifier: MIT
// ============================================================================
// shared_state.cpp — Global runtime state implementation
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

namespace o3d_xr {

static RuntimeState* g_state = nullptr;

RuntimeState* get_state() { return g_state; }
void set_state(RuntimeState* state) { g_state = state; }

uint64_t alloc_handle() {
    if (!g_state) return 0;
    return g_state->next_handle.fetch_add(1, std::memory_order_relaxed);
}

void ProxySwapchain::destroy() {
    for (auto& img : images) {
        if (img.shared_ref) { img.shared_ref->Release(); img.shared_ref = nullptr; }
        if (img.rtv) { img.rtv->Release(); img.rtv = nullptr; }
        if (img.srv) { img.srv->Release(); img.srv = nullptr; }
        if (img.texture) { img.texture->Release(); img.texture = nullptr; }
    }
    images.clear();
}

const char* session_state_name(XrSessionState state) {
    switch (state) {
        case XR_SESSION_STATE_UNKNOWN:      return "UNKNOWN";
        case XR_SESSION_STATE_IDLE:         return "IDLE";
        case XR_SESSION_STATE_READY:        return "READY";
        case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
        case XR_SESSION_STATE_VISIBLE:      return "VISIBLE";
        case XR_SESSION_STATE_FOCUSED:      return "FOCUSED";
        case XR_SESSION_STATE_STOPPING:     return "STOPPING";
        case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
        case XR_SESSION_STATE_EXITING:      return "EXITING";
        default:                            return "INVALID";
    }
}

void switch_session_state(Session* sess, XrSession handle, XrSessionState new_state) {
    if (!sess) return;
    XrSessionState old_state = sess->state;
    sess->state = new_state;
    push_session_state_event(handle, new_state);
    spdlog::info("[O3D-XR] Session state: {} -> {}", session_state_name(old_state), session_state_name(new_state));
}

void push_session_state_event(XrSession session, XrSessionState new_state) {
    if (!g_state) return;

    XrEventDataSessionStateChanged evt{};
    evt.type = XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED;
    evt.next = nullptr;
    evt.session = session;
    evt.state = new_state;
    // Use current QPC time converted to nanoseconds
    LARGE_INTEGER qpc, freq;
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    evt.time = (qpc.QuadPart / freq.QuadPart) * 1000000000LL +
               (qpc.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart;

    XrEventDataBuffer buf{};
    static_assert(sizeof(evt) <= sizeof(buf), "Event too large for buffer");
    memcpy(&buf, &evt, sizeof(evt));

    std::lock_guard<std::mutex> lock(g_state->event_mutex);
    g_state->event_queue.push(buf);
}

} // namespace o3d_xr
