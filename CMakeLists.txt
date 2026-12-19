cmake_minimum_required(VERSION 3.20)
project(AgyLogGuard VERSION 0.2.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT WIN32)
    message(FATAL_ERROR "Agy-log-guard targets Windows (WinFsp) only.")
endif()

# Locate WinFsp SDK (env var WINFSP_ROOT -> registry -> standard ProgramFiles(x86) path)
if(DEFINED ENV{WINFSP_ROOT} AND EXISTS "$ENV{WINFSP_ROOT}/inc/winfsp/winfsp.h")
    set(WINFSP_ROOT "$ENV{WINFSP_ROOT}")
else()
    get_filename_component(
        WINFSP_REG_DIR
        "[HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\WinFsp;InstallDir]"
        ABSOLUTE
    )
    if(EXISTS "${WINFSP_REG_DIR}/inc/winfsp/winfsp.h")
        set(WINFSP_ROOT "${WINFSP_REG_DIR}")
    elseif(EXISTS "$ENV{ProgramFiles\(x86\)}/WinFsp/inc/winfsp/winfsp.h")
        set(WINFSP_ROOT "$ENV{ProgramFiles\(x86\)}/WinFsp")
    elseif(EXISTS "$ENV{ProgramFiles}/WinFsp/inc/winfsp/winfsp.h")
        set(WINFSP_ROOT "$ENV{ProgramFiles}/WinFsp")
    else()
        message(FATAL_ERROR "WinFsp SDK not found. Install WinFsp (with Developer files) or set WINFSP_ROOT.")
    endif()
endif()

message(STATUS "Using WinFsp SDK: ${WINFSP_ROOT}")

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64")
        set(WINFSP_LIB "${WINFSP_ROOT}/lib/winfsp-a64.lib")
        set(WINFSP_DLL "winfsp-a64.dll")
    else()
        set(WINFSP_LIB "${WINFSP_ROOT}/lib/winfsp-x64.lib")
        set(WINFSP_DLL "winfsp-x64.dll")
    endif()
else()
    set(WINFSP_LIB "${WINFSP_ROOT}/lib/winfsp-x86.lib")
    set(WINFSP_DLL "winfsp-x86.dll")
endif()

add_executable(agy-log-guard
    src/main.c
    src/fs.c
    src/diff_log.c
)

target_include_directories(agy-log-guard PRIVATE
    "${WINFSP_ROOT}/inc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(agy-log-guard PRIVATE
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    target_compile_options(agy-log-guard PRIVATE /W4 /utf-8)
    # Delay-load winfsp DLL so FspLoad() resolves it from WinFsp install dir at runtime
    target_link_libraries(agy-log-guard PRIVATE "${WINFSP_LIB}" delayimp advapi32)
    target_link_options(agy-log-guard PRIVATE "/DELAYLOAD:${WINFSP_DLL}")
else()
    target_compile_options(agy-log-guard PRIVATE -Wall -Wextra)
    target_link_libraries(agy-log-guard PRIVATE "${WINFSP_LIB}" advapi32)
endif()
