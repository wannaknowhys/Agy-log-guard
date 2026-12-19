@echo off
setlocal EnableExtensions EnableDelayedExpansion

rem ============================================================
rem Agy-log-guard System Service Installer
rem Auto-elevates via PowerShell UAC, copies binary to
rem %ProgramFiles%\Agy-log-guard, writes config.ini, renames
rem brain to brain.backing, and registers auto-start service.
rem ============================================================

set "SERVICE_NAME=AgyLogGuard"
set "INSTALL_DIR=%ProgramFiles%\Agy-log-guard"
set "SCRIPT_DIR=%~dp0"
if "%SCRIPT_DIR:~-1%"=="\" set "SCRIPT_DIR=%SCRIPT_DIR:~0,-1%"
set "NO_PAUSE=0"
set "TARGET_UPROF=%USERPROFILE%"

:parse_args
if "%~1"=="" goto :args_done
if /I "%~1"=="--no-pause" (
    set "NO_PAUSE=1"
    shift
    goto :parse_args
)
if /I "%~1"=="--user-profile" (
    if not "%~2"=="" (
        set "TARGET_UPROF=%~2"
        shift
    )
    shift
    goto :parse_args
)
shift
goto :parse_args
:args_done

rem 1. Self-elevate via PowerShell UAC if not running as Administrator
net session >nul 2>&1
if errorlevel 1 goto :do_uac
goto :is_admin

:do_uac
echo [install] Requesting Administrator privileges via UAC...
set "_AGY_SELF=%~f0"
set "_AGY_UPROF=%TARGET_UPROF%"
set "_AGY_NOPAUSE="
if "%NO_PAUSE%"=="1" set "_AGY_NOPAUSE= --no-pause"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$q=[char]34; $c='/c ' + $q + $q + $env:_AGY_SELF + $q + ' --user-profile ' + $q + $env:_AGY_UPROF + $q + $env:_AGY_NOPAUSE + $q; Start-Process -FilePath 'cmd.exe' -ArgumentList $c -Verb RunAs"
if errorlevel 1 (
    echo [install] ERROR: UAC elevation was cancelled or failed.
    if "%NO_PAUSE%"=="0" pause
    exit /b 1
)
exit /b 0

:is_admin

rem 2. Locate built agy-log-guard.exe
set "SRC_EXE="
if exist "%SCRIPT_DIR%\..\build\agy-log-guard.exe" set "SRC_EXE=%SCRIPT_DIR%\..\build\agy-log-guard.exe"
if not defined SRC_EXE if exist "%SCRIPT_DIR%\agy-log-guard.exe" set "SRC_EXE=%SCRIPT_DIR%\agy-log-guard.exe"
if not defined SRC_EXE (
    echo [install] ERROR: agy-log-guard.exe not found. Run build.bat first.
    set "EXIT_CODE=1"
    goto :finish
)

rem 3. Verify WinFsp is installed
set "WINFSP_DLL=%ProgramFiles(x86)%\WinFsp\bin\winfsp-x64.dll"
if not exist "%WINFSP_DLL%" if not exist "%ProgramFiles%\WinFsp\bin\winfsp-x64.dll" (
    echo [install] ERROR: WinFsp does not appear to be installed.
    echo           Install WinFsp from https://winfsp.dev/ before running install.bat.
    set "EXIT_CODE=1"
    goto :finish
)

rem 4. Refuse to proceed if Antigravity or language_server is running
tasklist /FI "IMAGENAME eq Antigravity.exe" 2>nul | find /I "Antigravity.exe" >nul
if not errorlevel 1 (
    echo [install] ERROR: Antigravity.exe is currently running. Close it first and re-run.
    set "EXIT_CODE=1"
    goto :finish
)
tasklist /FI "IMAGENAME eq language_server.exe" 2>nul | find /I "language_server.exe" >nul
if not errorlevel 1 (
    echo [install] ERROR: language_server.exe is currently running. Close it first and re-run.
    set "EXIT_CODE=1"
    goto :finish
)

rem 5. Prompt for target brain path (defaults to invoking user's profile)
set "DEFAULT_BRAIN=%TARGET_UPROF%\.gemini\antigravity\brain"
echo.
echo Detected Antigravity brain path:
echo   !DEFAULT_BRAIN!
set /p "MOUNT_POINT=Press Enter to accept, or enter custom brain path: "
if "!MOUNT_POINT!"=="" set "MOUNT_POINT=!DEFAULT_BRAIN!"
set "MOUNT_POINT=!MOUNT_POINT:"=!"
if "!MOUNT_POINT:~-1!"=="\" set "MOUNT_POINT=!MOUNT_POINT:~0,-1!"

set "BACKING_DIR=!MOUNT_POINT!.backing"

echo.
echo Optional Offload Directory (e.g., an HDD path like F:\agy-offload):
echo   - Leave blank and press Enter for Mode A (in-place prefix-diff append on SSD).
echo   - Enter a folder path for Mode B (prefix-diff + offload task-*.log to HDD with merged view).
set /p "OFFLOAD_DIR=Offload directory [Enter to skip]: "
if defined OFFLOAD_DIR (
    set "OFFLOAD_DIR=!OFFLOAD_DIR:"=!"
    if "!OFFLOAD_DIR:~-1!"=="\" set "OFFLOAD_DIR=!OFFLOAD_DIR:~0,-1!"
)

rem 6. Stop existing service if upgrading and wait until STOPPED
sc query "%SERVICE_NAME%" >nul 2>&1
if errorlevel 1 goto :upgrade_done
echo [install] Stopping existing %SERVICE_NAME% service...
sc stop "%SERVICE_NAME%" >nul 2>&1
for /L %%W in (1,1,15) do (
    sc query "%SERVICE_NAME%" | find "STOPPED" >nul 2>&1
    if not errorlevel 1 goto :upgrade_stopped
    ping -n 2 127.0.0.1 >nul
)
:upgrade_stopped
sc delete "%SERVICE_NAME%" >nul 2>&1
ping -n 2 127.0.0.1 >nul
:upgrade_done

rem 7. Prepare brain -> brain.backing safely
if not exist "!BACKING_DIR!" (
    if exist "!MOUNT_POINT!" (
        echo [install] Renaming "!MOUNT_POINT!" to "!BACKING_DIR!"...
        for %%I in ("!BACKING_DIR!") do set "BACKING_NAME=%%~nxI"
        ren "!MOUNT_POINT!" "!BACKING_NAME!"
        if errorlevel 1 (
            echo [install] ERROR: Failed to rename "!MOUNT_POINT!". Check open handles.
            set "EXIT_CODE=1"
            goto :finish
        )
    ) else (
        echo [install] Creating backing directory "!BACKING_DIR!"...
        mkdir "!BACKING_DIR!"
        if errorlevel 1 (
            set "EXIT_CODE=1"
            goto :finish
        )
    )
) else (
    echo [install] Existing backing directory detected: "!BACKING_DIR!"
)

if defined OFFLOAD_DIR (
    if not exist "!OFFLOAD_DIR!" (
        echo [install] Creating offload directory "!OFFLOAD_DIR!"...
        mkdir "!OFFLOAD_DIR!"
        if errorlevel 1 (
            set "EXIT_CODE=1"
            goto :finish
        )
    )
)

rem 8. Copy files to %ProgramFiles%\Agy-log-guard and write config.ini
if not exist "%INSTALL_DIR%" mkdir "%INSTALL_DIR%"
copy /y "%SRC_EXE%" "%INSTALL_DIR%\agy-log-guard.exe" >nul
if errorlevel 1 (
    echo [install] ERROR: Failed to copy agy-log-guard.exe to "%INSTALL_DIR%".
    set "EXIT_CODE=1"
    goto :finish
)
if exist "%SCRIPT_DIR%\uninstall.bat" (
    copy /y "%SCRIPT_DIR%\uninstall.bat" "%INSTALL_DIR%\uninstall.bat" >nul
)

(
    echo [guard]
    echo backing_dir=!BACKING_DIR!
    echo mount_point=!MOUNT_POINT!
    echo offload_dir=!OFFLOAD_DIR!
) > "%INSTALL_DIR%\config.ini"

echo [install] Wrote "%INSTALL_DIR%\config.ini"

rem 9. Register Windows Service (auto-start at boot, auto-restart on failure)
echo [install] Registering Windows service %SERVICE_NAME%...
sc create "%SERVICE_NAME%" binPath= "\"%INSTALL_DIR%\agy-log-guard.exe\" -c \"%INSTALL_DIR%\config.ini\"" start= auto depend= WinFsp.Launcher DisplayName= "Agy-log-guard (Antigravity SSD Write Guard)" >nul
if errorlevel 1 (
    echo [install] ERROR: sc create failed.
    set "EXIT_CODE=1"
    goto :finish
)
sc description "%SERVICE_NAME%" "WinFsp passthrough filter that turns Antigravity task-*.log full-file rewrites into prefix-diff appends with optional HDD offload." >nul
sc failure "%SERVICE_NAME%" reset= 86400 actions= restart/5000/restart/5000/restart/5000 >nul

echo [install] Starting service %SERVICE_NAME%...
sc start "%SERVICE_NAME%" >nul
if errorlevel 1 (
    echo [install] ERROR: Service failed to start. Check Windows Event Viewer - Application log.
    set "EXIT_CODE=1"
    goto :finish
)

set "MOUNT_OK=0"
for /L %%W in (1,1,10) do (
    type "!MOUNT_POINT!\.agy_log_guard_stats.txt" >nul 2>&1
    if not errorlevel 1 (
        set "MOUNT_OK=1"
        goto :mount_verified
    )
    ping -n 2 127.0.0.1 >nul
)

:mount_verified
if "!MOUNT_OK!"=="1" (
    echo.
    echo [install] SUCCESS! Mount verified. Live stats:
    type "!MOUNT_POINT!\.agy_log_guard_stats.txt"
) else (
    echo [install] WARNING: Service started, but stats file was not immediately readable at "!MOUNT_POINT!\.agy_log_guard_stats.txt".
)
set "EXIT_CODE=0"

:finish
echo.
if "%EXIT_CODE%"=="0" (
    echo ================= INSTALLATION SUCCEEDED =================
) else (
    echo ================= INSTALLATION FAILED - code %EXIT_CODE% =================
)
if "%NO_PAUSE%"=="0" pause
exit /b %EXIT_CODE%
