# OpenXR Translation Layer — Testing Log

## Test 1: First attempt
- **Result:** Game crashed immediately (solitaire fill effect)
- **Cause:** DLL not loading (relative path in JSON manifest)
- **Fix:** Absolute path in manifest

## Test 2: After absolute path fix
- **Result:** UEVR error -51 (XR_ERROR_EXTENSION_NOT_PRESENT)
- **Cause:** Missing D3D12 extension (different game used D3D12)
- **Fix:** Added D3D12 extension + requirements

## Test 3: With Octopath Traveler (D3D11 game)
- **Result:** 3300+ frames rendered! Window flashed. Then crash (FMallocBinned2)
- **Cause:** on_present() corrupts game's D3D11 immediate context pipeline state
- **Fix:** Disabled on_present temporarily

## Test 4: on_present disabled
- **Result:** Game runs fine, no crash. White window appeared briefly then closed.
- **Cause:** Window created on wrong thread (message pump doesn't work cross-thread)
- **Fix:** Lazy window creation on render thread

## Test 5: Lazy window init
- **Result:** Exception in VR::on_initialize()
- **Cause:** Null pointer deref — logging sess->runtime->get_current_backend_id() but runtime is nullptr (lazy init)
- **Fix:** Removed nullptr call in log

## Test 6: After nullptr fix
- **Result:** Window opens, game runs, SBS texture creation fails (E_INVALIDARG 0x80070057)
- **Cause:** SRGB format (91) can't be used as SRV directly
- **Fix:** srgb_to_unorm format conversion

## Test 7: After SRGB fix
- **Result:** Window opens (white), game runs, compositor runs, but fatal error on close
- **Diagnosis:** SBS texture created successfully. Compositor frames rendered. But output is white.
- **Remaining issues:**
  1. White window — compositor renders but content doesn't appear on screen
  2. Fatal error on game close — FMallocBinned2 memory corruption

## Test 8: Deferred context compositing
- **Result:** Window opens (white), game runs, deferred commands execute successfully
- **Log confirms:** FinishCommandList + ExecuteCommandList(TRUE) succeeds
- **Still white, still crashes on close**

## Test 9: Compositing disabled (isolation test)
- **Result:** Game runs fine, no crash, white window persists and stays open
- **Confirms:** The crash is caused by GPU compositing, not by window creation or session init
- **Window stays open** when we pump messages on render thread

## Test 10: Separate D3D11 device architecture
- **Result:** Game flickers (solitaire effect), white window opens
- **Diagnosis from log:** SBS texture created (7680x2160), compositor ran, shared textures opened
- **Root cause of flicker:** `sess->d3d11_context->Flush()` in frame.cpp — still touches game's context
- **Root cause of white window:** OpenSharedResource called every frame (expensive, may fail)
- **Key finding:** imageRect from UEVR is garbage (-2147483648) — using proxy dims correctly

## Key Research Findings
- **D3D11 immediate context cannot be shared** between game and compositor (XRGameBridge only supports D3D12 for this reason)
- **Deferred context + ExecuteCommandList(TRUE)** still corrupts UE4's FMallocBinned2 allocator
- **Separate device is the correct approach** (SteamVR/Oculus model) but must NEVER touch game's context
- **Shared textures** via D3D11_RESOURCE_MISC_SHARED allow cross-device reading without touching game context

## Current State (Test 10)
- Architecture: separate D3D11 device ✓ shared textures ✓
- Remaining bugs: Flush() on game context, per-frame OpenSharedResource
- Fix: cache shared refs at swapchain creation, remove ALL game context calls from xrEndFrame

## Test 11: Cached shared refs + zero game context calls
- **Result:** Fatal error on injection. Still crashes.
- **SBS texture created**, shared refs cached, zero Flush() calls
- **The separate device architecture doesn't fix the crash**

## Root Cause Analysis (3-agent research team)

### The REAL cause: CRT heap isolation
- UE4 overrides `operator new`/`delete` at link time via `REPLACEMENT_OPERATOR_NEW_AND_DELETE`
- Our DLL defaults to `/MD` (shared CRT) — every C++ allocation in our DLL potentially conflicts
- D3D11 COM resource creation is SAFE (goes through COM/driver, not C++ heap)
- The crash is from C++ heap allocations (std::vector, spdlog, STL containers) crossing module boundaries
- `/MT` (static CRT) gives our DLL its own heap, isolating from UE4

### Industry validation
| Project | CRT | D3D11 Work? | UE4 Crashes? |
|---------|-----|-------------|--------------|
| UEVR | /MT static | Yes, extensive | Fixed with /MT + GMalloc for UE arrays |
| ReShade | /MT static | Yes, extensive | No issues |
| Our DLL | /MD dynamic (DEFAULT) | Yes | CRASHES |

### Critical findings
1. **UEVR uses /MT** — aggressively, triple-enforced in CMakeLists.txt
2. **ReShade uses /MT** — with explicit comment about static CRT requirements
3. **D3D11 resource creation on game's device is safe** — UEVR proves this at scale
4. **DisableThreadLibraryCalls() breaks static CRT** — ReShade warns against it. We call it.
5. **Separate device might be unnecessary** — the crash is from C++ heap, not D3D11 context
6. **spdlog, std::vector, std::string** in our DLL are the likely allocation culprits

## Test 12: /MT static CRT
- **Result:** Fatal error still. /MT alone doesn't fix it.
- **/MT is still correct** (industry standard) but not the crash cause

## Test 13: Present() disabled, compositing enabled
- **Result:** 28,500+ frames, NO CRASH. Game stable. White window (no Present = no flip).
- **BREAKTHROUGH:** Crash isolated to IDXGISwapChain::Present() specifically.
- UEVR hooks Present via vtable pointer swap. Our swap chain's Present triggers UEVR's hook.

## Test 14: Present1 instead of Present
- **Result:** BLACK window (content reaching screen!), crash after ~2400 frames
- Present1 partially bypasses UEVR but still crashes eventually

## Test 15: Independent DXGI factory (CreateDXGIFactory2)
- **Result:** Fatal error. Factory didn't help — DXGI shares vtables across factories.

## Test 16: Resolution matching (1280x720)
- **Result:** No crash during gameplay! White window (Present disabled). Crash on close only.
- Swapchain now 2560x720 (game packs both eyes). SBS 2560x720. Output 1274x703.
- Dimensions finally correct. Game ran stably.

## Current State
**WHAT WORKS:**
- OpenXR pipeline: instance, session, swapchains, frame loop — all working
- Compositing: submit_frame=Success, compositor draws to backbuffer every frame
- Stability: 28,500+ frames without crash when Present disabled
- Resolution: 1280x720 per eye, matching game window

**THE ONE REMAINING PROBLEM:**
- Present() crashes because UEVR hooks it via vtable
- Without Present, content never reaches the screen (white window)
- Independent factory didn't help (vtables shared)
- Present1 partially works but still crashes

## Test 17: Save real Present vtable pointer, call directly
- **Result:** Fatal error. Pointer saved (0x7ffcd009f5c0) but UEVR hooks before our lazy init fires.
- Our lazy init runs on first xrEndFrame — by then UEVR's hook_monitor has already swapped the vtable.

**OPTIONS NOT YET TRIED:**
1. ~~Save vtable pointer before UEVR hooks~~ — FAILED, UEVR hooks first
2. **GDI bypass (NEXT):** Skip swap chain entirely. Render to GDI-compatible texture, BitBlt to window. Zero DXGI Present = zero hook.
3. DirectComposition — DWM-based presentation
4. Out-of-process viewer
5. Save pointer during DllMain (earlier than lazy init) — might beat UEVR's hook
