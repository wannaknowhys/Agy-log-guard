@echo off
setlocal EnableExtensions EnableDelayedExpansion

rem ============================================================
rem Agy-log-guard System Service Installer
rem Copies binary to %ProgramFiles%\Agy-log-guard, writes config.ini,
rem renames brain to brain.backing, and registers auto-start service.
rem ============================================================

set "SERVICE_NAME=AgyLogGuard"
set "INSTALL_DIR=%ProgramFiles%\Agy-log-guard"
set "SCRIPT_DIR=%~dp0"
if "%SCRIPT_DIR:~-1%"=="\" set "SCRIPT_DIR=%SCRIPT_DIR:~0,-1%"
set "NO_PAUSE=0"
if /I "%~1"=="--no-pause" set "NO_PAUSE=1"

rem 1. Require Administrator privileges
net session >nul 2>&1
if errorlevel 1 (
    echo [install] ERROR: Administrator privileges are required.
    echo           Please right-click install.bat and select "Run as administrator".
    set "EXIT_CODE=1"
    goto :finish
)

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

rem 5. Prompt for target brain path (defaults to current %USERPROFILE%)
set "DEFAULT_BRAIN=%USERPROFILE%\.gemini\antigravity\brain"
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

rem 6. Stop existing service if upgrading
sc query "%SERVICE_NAME%" >nul 2>&1
if not errorlevel 1 (
    echo [install] Stopping existing %SERVICE_NAME% service...
    sc stop "%SERVICE_NAME%" >nul 2>&1
    timeout /t 2 /nobreak >nul
    sc delete "%SERVICE_NAME%" >nul 2>&1
    timeout /t 1 /nobreak >nul
)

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
    echo [install] ERROR: Service failed to start. Check Windows Event Viewer (Application log).
    set "EXIT_CODE=1"
    goto :finish
)

timeout /t 2 /nobreak >nul
if exist "!MOUNT_POINT!\.agy_log_guard_stats.txt" (
    echo.
    echo [install] SUCCESS! Mount verified. Live stats:
    type "!MOUNT_POINT!\.agy_log_guard_stats.txt"
) else (
    echo [install] WARNING: Service started, but stats file was not immediately visible at "!MOUNT_POINT!\.agy_log_guard_stats.txt".
)
set "EXIT_CODE=0"

:finish
echo.
if "%NO_PAUSE%"=="0" pause
exit /b %EXIT_CODE%
