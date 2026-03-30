// SPDX-License-Identifier: MIT
// ============================================================================
// actions_stub.cpp — OpenXR action system stubs for Open3Display
//
// Games create action sets and actions during init — these MUST return
// XR_SUCCESS or the game won't start. We have no VR controllers, so all
// state queries return inactive/default values. Haptic feedback is silently
// ignored.
//
// Functions: xrCreateActionSet, xrDestroyActionSet, xrCreateAction,
//   xrDestroyAction, xrSuggestInteractionProfileBindings,
//   xrAttachSessionActionSets, xrGetCurrentInteractionProfile,
//   xrSyncActions, xrGetActionStateBoolean, xrGetActionStateFloat,
//   xrGetActionStateVector2f, xrGetActionStatePose,
//   xrEnumerateBoundSourcesForAction, xrGetInputSourceLocalizedName,
//   xrApplyHapticFeedback, xrStopHapticFeedback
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

// ---- Action set / action lifecycle ----

XRAPI_ATTR XrResult XRAPI_CALL xrCreateActionSet(XrInstance instance, const XrActionSetCreateInfo* createInfo, XrActionSet* actionSet) {
    if (!createInfo || !actionSet) return XR_ERROR_VALIDATION_FAILURE;

    auto* state = get_state();
    if (!state || !state->instance_valid) return XR_ERROR_HANDLE_INVALID;

    *actionSet = reinterpret_cast<XrActionSet>(alloc_handle());
    spdlog::debug("[O3D-XR] xrCreateActionSet: '{}'", createInfo->actionSetName);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroyActionSet(XrActionSet actionSet) {
    (void)actionSet;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateAction(XrActionSet actionSet, const XrActionCreateInfo* createInfo, XrAction* action) {
    if (!createInfo || !action) return XR_ERROR_VALIDATION_FAILURE;
    if (!actionSet) return XR_ERROR_HANDLE_INVALID;

    *action = reinterpret_cast<XrAction>(alloc_handle());
    spdlog::debug("[O3D-XR] xrCreateAction: '{}'", createInfo->actionName);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroyAction(XrAction action) {
    (void)action;
    return XR_SUCCESS;
}

// ---- Binding / attachment (no-ops) ----

XRAPI_ATTR XrResult XRAPI_CALL xrSuggestInteractionProfileBindings(XrInstance instance, const XrInteractionProfileSuggestedBinding* suggestedBindings) {
    (void)instance; (void)suggestedBindings;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo* attachInfo) {
    (void)session; (void)attachInfo;
    return XR_SUCCESS;
}

// ---- Interaction profile ----

XRAPI_ATTR XrResult XRAPI_CALL xrGetCurrentInteractionProfile(XrSession session, XrPath topLevelUserPath, XrInteractionProfileState* interactionProfile) {
    (void)session; (void)topLevelUserPath;
    if (!interactionProfile) return XR_ERROR_VALIDATION_FAILURE;

    interactionProfile->type = XR_TYPE_INTERACTION_PROFILE_STATE;
    interactionProfile->interactionProfile = XR_NULL_PATH;
    return XR_SUCCESS;
}

// ---- Sync ----

XRAPI_ATTR XrResult XRAPI_CALL xrSyncActions(XrSession session, const XrActionsSyncInfo* syncInfo) {
    (void)session; (void)syncInfo;
    return XR_SUCCESS;
}

// ---- State queries (all inactive) ----

XRAPI_ATTR XrResult XRAPI_CALL xrGetActionStateBoolean(XrSession session, const XrActionStateGetInfo* getInfo, XrActionStateBoolean* state) {
    (void)session; (void)getInfo;
    if (!state) return XR_ERROR_VALIDATION_FAILURE;

    state->type = XR_TYPE_ACTION_STATE_BOOLEAN;
    state->currentState = XR_FALSE;
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;
    state->isActive = XR_FALSE;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetActionStateFloat(XrSession session, const XrActionStateGetInfo* getInfo, XrActionStateFloat* state) {
    (void)session; (void)getInfo;
    if (!state) return XR_ERROR_VALIDATION_FAILURE;

    state->type = XR_TYPE_ACTION_STATE_FLOAT;
    state->currentState = 0.0f;
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;
    state->isActive = XR_FALSE;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetActionStateVector2f(XrSession session, const XrActionStateGetInfo* getInfo, XrActionStateVector2f* state) {
    (void)session; (void)getInfo;
    if (!state) return XR_ERROR_VALIDATION_FAILURE;

    state->type = XR_TYPE_ACTION_STATE_VECTOR2F;
    state->currentState = {0.0f, 0.0f};
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;
    state->isActive = XR_FALSE;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetActionStatePose(XrSession session, const XrActionStateGetInfo* getInfo, XrActionStatePose* state) {
    (void)session; (void)getInfo;
    if (!state) return XR_ERROR_VALIDATION_FAILURE;

    state->type = XR_TYPE_ACTION_STATE_POSE;
    state->isActive = XR_FALSE;
    return XR_SUCCESS;
}

// ---- Source enumeration ----

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateBoundSourcesForAction(XrSession session, const XrBoundSourcesForActionEnumerateInfo* enumerateInfo,
    uint32_t sourceCapacityInput, uint32_t* sourceCountOutput, XrPath* sources)
{
    (void)session; (void)enumerateInfo; (void)sourceCapacityInput; (void)sources;
    if (!sourceCountOutput) return XR_ERROR_VALIDATION_FAILURE;

    *sourceCountOutput = 0;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetInputSourceLocalizedName(XrSession session, const XrInputSourceLocalizedNameGetInfo* getInfo,
    uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer)
{
    (void)session; (void)getInfo;
    if (!bufferCountOutput) return XR_ERROR_VALIDATION_FAILURE;

    // Return empty string (just null terminator)
    *bufferCountOutput = 1;
    if (bufferCapacityInput >= 1 && buffer) {
        buffer[0] = '\0';
    }
    return XR_SUCCESS;
}

// ---- Haptics (silently ignored — no hardware) ----

XRAPI_ATTR XrResult XRAPI_CALL xrApplyHapticFeedback(XrSession session, const XrHapticActionInfo* hapticActionInfo, const XrHapticBaseHeader* hapticFeedback) {
    (void)session; (void)hapticActionInfo; (void)hapticFeedback;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrStopHapticFeedback(XrSession session, const XrHapticActionInfo* hapticActionInfo) {
    (void)session; (void)hapticActionInfo;
    return XR_SUCCESS;
}

} // namespace o3d_xr
