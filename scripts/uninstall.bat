@echo off
setlocal EnableExtensions EnableDelayedExpansion

rem ============================================================
rem Agy-log-guard System Service Uninstaller
rem Auto-elevates via PowerShell UAC, stops/removes service,
rem removes stale WinFsp reparse point if present, optionally
rem merges offloaded logs back, restores brain.backing to brain,
rem and removes installed files.
rem ============================================================

set "SERVICE_NAME=AgyLogGuard"
set "INSTALL_DIR=%ProgramFiles%\Agy-log-guard"
set "CONFIG_INI=%INSTALL_DIR%\config.ini"
set "NO_PAUSE=0"
if /I "%~1"=="--no-pause" set "NO_PAUSE=1"

rem 1. Self-elevate via PowerShell UAC if not running as Administrator
net session >nul 2>&1
if errorlevel 1 goto :do_uac
goto :is_admin

:do_uac
echo [uninstall] Requesting Administrator privileges via UAC...
set "_AGY_SELF=%~f0"
set "_AGY_NOPAUSE="
if "%NO_PAUSE%"=="1" set "_AGY_NOPAUSE= --no-pause"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$q=[char]34; $c='/c ' + $q + $q + $env:_AGY_SELF + $q + $env:_AGY_NOPAUSE + $q; Start-Process -FilePath 'cmd.exe' -ArgumentList $c -Verb RunAs"
if errorlevel 1 (
    echo [uninstall] ERROR: UAC elevation was cancelled or failed.
    if "%NO_PAUSE%"=="0" pause
    exit /b 1
)
exit /b 0

:is_admin

tasklist /FI "IMAGENAME eq Antigravity.exe" 2>nul | find /I "Antigravity.exe" >nul
if not errorlevel 1 (
    echo [uninstall] ERROR: Antigravity.exe is running. Close it first and re-run.
    set "EXIT_CODE=1"
    goto :finish
)
tasklist /FI "IMAGENAME eq language_server.exe" 2>nul | find /I "language_server.exe" >nul
if not errorlevel 1 (
    echo [uninstall] ERROR: language_server.exe is running. Close it first and re-run.
    set "EXIT_CODE=1"
    goto :finish
)

set "BACKING_DIR="
set "MOUNT_POINT="
set "OFFLOAD_DIR="

if exist "%CONFIG_INI%" (
    for /f "usebackq tokens=1,* delims==" %%A in ("%CONFIG_INI%") do (
        if /I "%%A"=="backing_dir" set "BACKING_DIR=%%B"
        if /I "%%A"=="mount_point" set "MOUNT_POINT=%%B"
        if /I "%%A"=="offload_dir" set "OFFLOAD_DIR=%%B"
    )
)

rem 2. Stop and delete Windows service, waiting until STOPPED
sc query "%SERVICE_NAME%" >nul 2>&1
if errorlevel 1 goto :svc_done
echo [uninstall] Stopping %SERVICE_NAME%...
sc stop "%SERVICE_NAME%" >nul 2>&1
for /L %%W in (1,1,15) do (
    sc query "%SERVICE_NAME%" | find "STOPPED" >nul 2>&1
    if not errorlevel 1 goto :svc_stopped
    ping -n 2 127.0.0.1 >nul
)
:svc_stopped
echo [uninstall] Deleting %SERVICE_NAME%...
sc delete "%SERVICE_NAME%" >nul 2>&1
ping -n 2 127.0.0.1 >nul
:svc_done

rem 3. Optionally merge offloaded task-*.log back into backing_dir
if defined OFFLOAD_DIR if exist "!OFFLOAD_DIR!" if defined BACKING_DIR if exist "!BACKING_DIR!" (
    set /p "MERGE_ANS=Merge offloaded task-*.log from !OFFLOAD_DIR! back into !BACKING_DIR!? [y/N]: "
    if /I "!MERGE_ANS!"=="y" (
        echo [uninstall] Merging offloaded logs...
        robocopy "!OFFLOAD_DIR!" "!BACKING_DIR!" /E /XO /NFL /NDL /NJH /NJS >nul
        if errorlevel 8 (
            echo [uninstall] WARNING: robocopy reported an error while merging offloaded logs.
        )
    )
)

rem 4. Remove stale reparse point if service exited uncleanly, then restore backing_dir
if defined BACKING_DIR if defined MOUNT_POINT (
    if exist "!BACKING_DIR!" (
        if exist "!MOUNT_POINT!" (
            set "_AGY_MP=!MOUNT_POINT!"
            powershell -NoProfile -Command "$i=Get-Item -LiteralPath $env:_AGY_MP -Force -ErrorAction Stop; if ($i.Attributes -band [IO.FileAttributes]::ReparsePoint) { exit 0 } else { exit 2 }" >nul 2>&1
            if "!ERRORLEVEL!"=="0" (
                echo [uninstall] Removing stale reparse point "!MOUNT_POINT!"...
                rmdir "!MOUNT_POINT!"
                if errorlevel 1 (
                    echo [uninstall] WARNING: Could not remove stale reparse point "!MOUNT_POINT!".
                )
            ) else (
                echo [uninstall] WARNING: "!MOUNT_POINT!" exists as a regular directory; skipping automatic removal.
            )
        )

        if not exist "!MOUNT_POINT!" (
            echo [uninstall] Restoring "!BACKING_DIR!" to "!MOUNT_POINT!"...
            for %%I in ("!MOUNT_POINT!") do set "MOUNT_NAME=%%~nxI"
            ren "!BACKING_DIR!" "!MOUNT_NAME!"
            if errorlevel 1 (
                echo [uninstall] WARNING: Could not rename "!BACKING_DIR!" back to "!MOUNT_POINT!".
            )
        ) else (
            echo [uninstall] WARNING: "!MOUNT_POINT!" still exists; skipping automatic rename of "!BACKING_DIR!".
        )
    )
)

rem 5. Remove installed files (except self if running from %INSTALL_DIR%)
if exist "%INSTALL_DIR%\agy-log-guard.exe" del /f /q "%INSTALL_DIR%\agy-log-guard.exe"
if exist "%INSTALL_DIR%\config.ini" del /f /q "%INSTALL_DIR%\config.ini"

echo [uninstall] Done. You may remove "%INSTALL_DIR%" if any script file remains.
set "EXIT_CODE=0"

:finish
echo.
if "%EXIT_CODE%"=="0" (
    echo ================= UNINSTALL SUCCEEDED =================
) else (
    echo ================= UNINSTALL FAILED - code %EXIT_CODE% =================
)
if "%NO_PAUSE%"=="0" pause
exit /b %EXIT_CODE%
