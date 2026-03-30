# Open3Display OpenXR Translation Layer

OpenXR runtime translation layer for [Open3Display](https://github.com/evilkermitreturns/open3d) — presents the stereoscopic display runtime as an OpenXR runtime.

**Status: SHELVED** — separate lifecycle from the core runtime. Will resume after runtime reaches 1.0.

## Contents

| File | Description |
|------|-------------|
| `runtime_entry.cpp` | OpenXR runtime entry point (`xrNegotiateLoaderRuntimeInterface`) |
| `instance.cpp` | `xrCreateInstance` / `xrDestroyInstance` |
| `system.cpp` | `xrGetSystem`, D3D11 graphics requirements |
| `session.cpp` | `xrCreateSession` — creates D3D11 device + DisplayRuntime |
| `frame.cpp` | `xrBeginFrame` / `xrEndFrame` — the bridge to Open3Display |
| `swapchain.cpp` | `xrCreateSwapchain` / acquire / wait / release |
| `spaces.cpp` | Reference space management |
| `actions_stub.cpp` | Action system stubs (not yet implemented) |
| `shared_state.h/cpp` | Shared runtime state across OpenXR functions |
| `output_window.h/cpp` | Output window management for stereo display |
| `function_table.h` | OpenXR function dispatch table |

## Building

Built from the main Open3Display monorepo:

```bash
cd open3d
cmake -B build -G "Visual Studio 18 2026" -A x64 -DOPEN3D_BUILD_OPENXR=ON
cmake --build build --config Release
```

## Relationship to Open3Display

This repository is a **distribution copy** of `src/openxr_layer/` from the [open3d](https://github.com/evilkermitreturns/open3d) development monorepo (following the Khronos OpenXR-SDK / OpenXR-SDK-Source pattern). Development happens in the monorepo; this repo is for browsing and reference.

## License

MIT — see [LICENSE](LICENSE).
