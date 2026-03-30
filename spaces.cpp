// SPDX-License-Identifier: MIT
// ============================================================================
// spaces.cpp — OpenXR reference space and spatial tracking for Open3Display
//
// Handles: xrEnumerateReferenceSpaces, xrCreateReferenceSpace,
//          xrCreateActionSpace, xrDestroySpace, xrLocateSpace,
//          xrGetReferenceSpaceBoundsRect
//
// Monitor-based runtime: all spaces are at origin (fixed display, no room-scale).
// Supports VIEW, LOCAL, LOCAL_FLOOR, and STAGE reference spaces.
// Pose offsets from xrCreateReferenceSpace are stored and applied in xrLocateSpace.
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

// Supported reference space types
static constexpr XrReferenceSpaceType g_supported_spaces[] = {
    XR_REFERENCE_SPACE_TYPE_VIEW,
    XR_REFERENCE_SPACE_TYPE_LOCAL,
    XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR,
    XR_REFERENCE_SPACE_TYPE_STAGE,
};
static constexpr uint32_t g_supported_space_count = sizeof(g_supported_spaces) / sizeof(g_supported_spaces[0]);

// ---- Quaternion math helpers ----

// Multiply two quaternions: result = a * b
static XrQuaternionf quat_multiply(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
}

// Conjugate (inverse for unit quaternions)
static XrQuaternionf quat_conjugate(const XrQuaternionf& q) {
    return { -q.x, -q.y, -q.z, q.w };
}

// Rotate a vector by a quaternion
static XrVector3f quat_rotate(const XrQuaternionf& q, const XrVector3f& v) {
    XrQuaternionf vq = { v.x, v.y, v.z, 0.0f };
    XrQuaternionf result = quat_multiply(quat_multiply(q, vq), quat_conjugate(q));
    return { result.x, result.y, result.z };
}

// Compose two poses: result = outer * inner
// result.orientation = outer.orientation * inner.orientation
// result.position = outer.position + rotate(outer.orientation, inner.position)
static XrPosef pose_compose(const XrPosef& outer, const XrPosef& inner) {
    XrPosef result;
    result.orientation = quat_multiply(outer.orientation, inner.orientation);
    XrVector3f rotated = quat_rotate(outer.orientation, inner.position);
    result.position = {
        outer.position.x + rotated.x,
        outer.position.y + rotated.y,
        outer.position.z + rotated.z,
    };
    return result;
}

// Invert a pose: result such that compose(pose, result) = identity
static XrPosef pose_invert(const XrPosef& pose) {
    XrPosef result;
    result.orientation = quat_conjugate(pose.orientation);
    XrVector3f neg_pos = { -pose.position.x, -pose.position.y, -pose.position.z };
    XrVector3f rotated = quat_rotate(result.orientation, neg_pos);
    result.position = rotated;
    return result;
}

// ---- OpenXR functions ----

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateReferenceSpaces(
    XrSession session, uint32_t spaceCapacityInput,
    uint32_t* spaceCountOutput, XrReferenceSpaceType* spaces)
{
    if (!spaceCountOutput) return XR_ERROR_VALIDATION_FAILURE;

    auto* state = get_state();
    if (!state || !state->session) return XR_ERROR_SESSION_LOST;
    if (session != state->session->handle) return XR_ERROR_HANDLE_INVALID;

    *spaceCountOutput = g_supported_space_count;
    if (spaceCapacityInput == 0) return XR_SUCCESS;
    if (spaceCapacityInput < g_supported_space_count) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!spaces) return XR_ERROR_VALIDATION_FAILURE;

    for (uint32_t i = 0; i < g_supported_space_count; i++) {
        spaces[i] = g_supported_spaces[i];
    }

    spdlog::debug("[O3D-XR] xrEnumerateReferenceSpaces — returning {} spaces", g_supported_space_count);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateReferenceSpace(
    XrSession session, const XrReferenceSpaceCreateInfo* createInfo,
    XrSpace* space)
{
    if (!createInfo || !space) return XR_ERROR_VALIDATION_FAILURE;
    if (createInfo->type != XR_TYPE_REFERENCE_SPACE_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;

    auto* state = get_state();
    if (!state || !state->session) return XR_ERROR_SESSION_LOST;
    if (session != state->session->handle) return XR_ERROR_HANDLE_INVALID;

    // Validate reference space type
    bool supported = false;
    for (uint32_t i = 0; i < g_supported_space_count; i++) {
        if (createInfo->referenceSpaceType == g_supported_spaces[i]) {
            supported = true;
            break;
        }
    }
    if (!supported) {
        spdlog::warn("[O3D-XR] xrCreateReferenceSpace — unsupported type: {}", static_cast<int>(createInfo->referenceSpaceType));
        return XR_ERROR_REFERENCE_SPACE_UNSUPPORTED;
    }

    uint64_t handle_val = alloc_handle();
    XrSpace handle = reinterpret_cast<XrSpace>(handle_val);

    SpaceInfo info;
    info.type = createInfo->referenceSpaceType;
    info.pose_offset = createInfo->poseInReferenceSpace;
    state->spaces[handle] = info;
    *space = handle;

    spdlog::debug("[O3D-XR] xrCreateReferenceSpace — type {} → handle 0x{:X}",
        static_cast<int>(createInfo->referenceSpaceType), handle_val);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateActionSpace(
    XrSession session, const XrActionSpaceCreateInfo* createInfo,
    XrSpace* space)
{
    if (!createInfo || !space) return XR_ERROR_VALIDATION_FAILURE;
    if (createInfo->type != XR_TYPE_ACTION_SPACE_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;

    auto* state = get_state();
    if (!state || !state->session) return XR_ERROR_SESSION_LOST;
    if (session != state->session->handle) return XR_ERROR_HANDLE_INVALID;

    uint64_t handle_val = alloc_handle();
    XrSpace handle = reinterpret_cast<XrSpace>(handle_val);

    // Action spaces stored as LOCAL with the provided pose offset
    SpaceInfo info;
    info.type = XR_REFERENCE_SPACE_TYPE_LOCAL;
    info.pose_offset = createInfo->poseInActionSpace;
    state->spaces[handle] = info;
    *space = handle;

    spdlog::debug("[O3D-XR] xrCreateActionSpace → handle 0x{:X}", handle_val);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroySpace(XrSpace space) {
    if (!space) return XR_ERROR_HANDLE_INVALID;

    auto* state = get_state();
    if (!state) return XR_ERROR_HANDLE_INVALID;

    auto it = state->spaces.find(space);
    if (it == state->spaces.end()) {
        spdlog::warn("[O3D-XR] xrDestroySpace — invalid handle 0x{:X}", reinterpret_cast<uint64_t>(space));
        return XR_ERROR_HANDLE_INVALID;
    }

    state->spaces.erase(it);
    spdlog::debug("[O3D-XR] xrDestroySpace — handle 0x{:X}", reinterpret_cast<uint64_t>(space));
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrLocateSpace(
    XrSpace space, XrSpace baseSpace, XrTime time,
    XrSpaceLocation* location)
{
    (void)time;

    if (!location) return XR_ERROR_VALIDATION_FAILURE;
    if (!space || !baseSpace) return XR_ERROR_HANDLE_INVALID;

    auto* state = get_state();
    if (!state) return XR_ERROR_HANDLE_INVALID;

    auto it_space = state->spaces.find(space);
    auto it_base = state->spaces.find(baseSpace);
    if (it_space == state->spaces.end()) return XR_ERROR_HANDLE_INVALID;
    if (it_base == state->spaces.end()) return XR_ERROR_HANDLE_INVALID;

    const SpaceInfo& space_info = it_space->second;
    const SpaceInfo& base_info = it_base->second;

    // Monitor runtime: all reference space origins are at the same location (identity).
    // The only difference between spaces is the poseInReferenceSpace offset from creation.
    //
    // To locate space A relative to baseSpace B:
    //   world_pose_A = origin * offset_A  (= offset_A since origin is identity)
    //   world_pose_B = origin * offset_B  (= offset_B)
    //   result = inverse(world_pose_B) * world_pose_A
    XrPosef result = pose_compose(pose_invert(base_info.pose_offset), space_info.pose_offset);

    location->type = XR_TYPE_SPACE_LOCATION;
    location->locationFlags =
        XR_SPACE_LOCATION_POSITION_VALID_BIT |
        XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
        XR_SPACE_LOCATION_POSITION_TRACKED_BIT |
        XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    location->pose = result;

    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetReferenceSpaceBoundsRect(
    XrSession session, XrReferenceSpaceType referenceSpaceType,
    XrExtent2Df* bounds)
{
    if (!bounds) return XR_ERROR_VALIDATION_FAILURE;

    auto* state = get_state();
    if (!state || !state->session) return XR_ERROR_SESSION_LOST;
    if (session != state->session->handle) return XR_ERROR_HANDLE_INVALID;

    if (referenceSpaceType == XR_REFERENCE_SPACE_TYPE_STAGE) {
        // STAGE has a bounded play area — return a reasonable default
        bounds->width = 2.0f;
        bounds->height = 2.0f;
        return XR_SUCCESS;
    }

    // All other spaces have no bounds
    bounds->width = 0.0f;
    bounds->height = 0.0f;
    return XR_SPACE_BOUNDS_UNAVAILABLE;
}

} // namespace o3d_xr
