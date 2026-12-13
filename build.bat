@echo off
setlocal EnableExtensions EnableDelayedExpansion

set "ROOT_DIR=%~dp0"
if "%ROOT_DIR:~-1%"=="\" set "ROOT_DIR=%ROOT_DIR:~0,-1%"
set "BUILD_DIR=%ROOT_DIR%\build"
set "BUILD_TYPE=Release"

if /I "%~1"=="debug" set "BUILD_TYPE=Debug"
if /I "%~1"=="clean" (
    if exist "%BUILD_DIR%" rmdir /s /q "%BUILD_DIR%"
    echo Cleaned "%BUILD_DIR%".
    exit /b 0
)

rem Prefer MSVC environment via vswhere if cl.exe is not already active
where cl.exe >nul 2>&1
if errorlevel 1 (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if exist "!VSWHERE!" (
        for /f "usebackq tokens=*" %%I in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
            set "VS_PATH=%%I"
        )
        if defined VS_PATH if exist "!VS_PATH!\VC\Auxiliary\Build\vcvars64.bat" (
            echo [build] Initializing MSVC x64 environment from "!VS_PATH!"...
            call "!VS_PATH!\VC\Auxiliary\Build\vcvars64.bat" >nul
            if errorlevel 1 (
                echo [build] ERROR: Failed to initialize vcvars64.bat.
                exit /b 1
            )
            rem Add VS-bundled CMake and Ninja to PATH if not already present
            if exist "!VS_PATH!\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" (
                set "PATH=!VS_PATH!\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;!PATH!"
            )
            if exist "!VS_PATH!\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe" (
                set "PATH=!VS_PATH!\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;!PATH!"
            )
        )
    )
)

where cmake.exe >nul 2>&1
if errorlevel 1 (
    echo [build] ERROR: cmake.exe not found in PATH or Visual Studio.
    exit /b 1
)

where ninja.exe >nul 2>&1
if errorlevel 1 (
    echo [build] ERROR: ninja.exe not found in PATH or Visual Studio.
    exit /b 1
)

echo [build] Configuring with Ninja (%BUILD_TYPE%)...
cmake -S "%ROOT_DIR%" -B "%BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=%BUILD_TYPE%
if errorlevel 1 exit /b 1

echo [build] Building agy-log-guard...
cmake --build "%BUILD_DIR%" --config %BUILD_TYPE%
if errorlevel 1 exit /b 1

echo [build] Success: "%BUILD_DIR%\agy-log-guard.exe"
exit /b 0
