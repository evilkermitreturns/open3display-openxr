REM SPDX-License-Identifier: MIT

@echo off
:: ============================================================================
:: Restore SteamVR as the active OpenXR runtime
:: Must run as Administrator
:: ============================================================================

set "STEAMVR_MANIFEST=C:\Program Files (x86)\Steam\steamapps\common\SteamVR\steamxr_win64.json"

echo.
echo  Restoring SteamVR as OpenXR Runtime
echo  ====================================
echo.

if not exist "%STEAMVR_MANIFEST%" (
    echo  WARNING: SteamVR manifest not found at default path
    echo  Looking for alternatives...

    :: Try common Steam locations
    if exist "D:\SteamLibrary\steamapps\common\SteamVR\steamxr_win64.json" (
        set "STEAMVR_MANIFEST=D:\SteamLibrary\steamapps\common\SteamVR\steamxr_win64.json"
    ) else if exist "E:\SteamLibrary\steamapps\common\SteamVR\steamxr_win64.json" (
        set "STEAMVR_MANIFEST=E:\SteamLibrary\steamapps\common\SteamVR\steamxr_win64.json"
    ) else (
        echo  Could not find SteamVR. Removing ActiveRuntime key instead.
        reg delete "HKLM\SOFTWARE\Khronos\OpenXR\1" /v ActiveRuntime /f
        echo  Done. OpenXR will use the system default.
        pause
        exit /b 0
    )
)

reg add "HKLM\SOFTWARE\Khronos\OpenXR\1" /v ActiveRuntime /t REG_SZ /d "%STEAMVR_MANIFEST%" /f

if %errorlevel% equ 0 (
    echo  SUCCESS: SteamVR restored as active OpenXR runtime
) else (
    echo  FAILED: Try running as Administrator
)

echo.
pause
