REM SPDX-License-Identifier: MIT

@echo off
:: ============================================================================
:: Set Open3Display as the active OpenXR runtime
:: Must run as Administrator (writes to HKLM)
:: ============================================================================

set "MANIFEST_PATH=%~dp0..\..\build\Release\open3display_openxr.json"

:: Resolve to absolute path
for %%i in ("%MANIFEST_PATH%") do set "MANIFEST_PATH=%%~fi"

echo.
echo  Open3Display — OpenXR Runtime Registration
echo  ============================================
echo.
echo  Manifest: %MANIFEST_PATH%
echo.

if not exist "%MANIFEST_PATH%" (
    echo  ERROR: Manifest not found at %MANIFEST_PATH%
    echo  Build the project first: cmake --build build --config Release
    echo.
    pause
    exit /b 1
)

:: Set as active OpenXR runtime
reg add "HKLM\SOFTWARE\Khronos\OpenXR\1" /v ActiveRuntime /t REG_SZ /d "%MANIFEST_PATH%" /f

if %errorlevel% equ 0 (
    echo  SUCCESS: Open3Display set as active OpenXR runtime
    echo.
    echo  To restore SteamVR as runtime, run: restore_steamvr.bat
    echo  Or set a different runtime in SteamVR Settings ^> OpenXR
) else (
    echo  FAILED: Could not write registry key
    echo  Try running as Administrator
)

echo.
pause
