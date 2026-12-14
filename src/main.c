#include "agy_guard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static VOID PrintUsage(VOID)
{
    fwprintf(stderr,
        L"Usage:\n"
        L"  agy-log-guard.exe -c <config.ini>\n"
        L"  agy-log-guard.exe -b <backing_dir> -m <mount_point> [-o <offload_dir>] [-d]\n"
        L"\n"
        L"Options:\n"
        L"  -c <path>   Path to config.ini (default: config.ini next to executable)\n"
        L"  -b <dir>    Real backing directory (e.g. brain.backing)\n"
        L"  -m <dir>    Mount point path (must not pre-exist; preempted dirs are auto-merged)\n"
        L"  -o <dir>    Optional offload directory (e.g. HDD path for task-*.log)\n"
        L"  -d          Enable WinFsp debug logging to stderr\n");
}

static VOID StripTrailingSlash(PWSTR Path)
{
    SIZE_T len = wcslen(Path);
    while (len > 3 && (Path[len - 1] == L'\\' || Path[len - 1] == L'/')) {
        Path[--len] = L'\0';
    }
}

/*
 * Recursively merge files from SrcDir into DstDir and remove SrcDir.
 * Used to recover safely when Antigravity starts before the service and
 * creates a regular directory at the mount point.
 */
static NTSTATUS MergeAndRemoveDirRecursive(PCWSTR SrcDir, PCWSTR DstDir)
{
    if (!CreateDirectoryW(DstDir, NULL)) {
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS)
            return FspNtStatusFromWin32(err);
    }

    WCHAR pattern[MAX_PATH];
    if (_snwprintf(pattern, MAX_PATH, L"%s\\*", SrcDir) <= 0)
        return STATUS_OBJECT_NAME_INVALID;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND)
            return FspNtStatusFromWin32(err);
    } else {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;

            WCHAR srcItem[MAX_PATH];
            WCHAR dstItem[MAX_PATH];
            if (_snwprintf(srcItem, MAX_PATH, L"%s\\%s", SrcDir, fd.cFileName) <= 0 ||
                _snwprintf(dstItem, MAX_PATH, L"%s\\%s", DstDir, fd.cFileName) <= 0) {
                FindClose(hFind);
                return STATUS_OBJECT_NAME_INVALID;
            }

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                NTSTATUS st = MergeAndRemoveDirRecursive(srcItem, dstItem);
                if (!NT_SUCCESS(st)) {
                    FindClose(hFind);
                    return st;
                }
            } else {
                if (!MoveFileExW(srcItem, dstItem, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                    DWORD err = GetLastError();
                    FindClose(hFind);
                    return FspNtStatusFromWin32(err);
                }
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    if (!RemoveDirectoryW(SrcDir))
        return FspNtStatusFromWin32(GetLastError());
    return STATUS_SUCCESS;
}

NTSTATUS AgyRecoverPreemptedMountPoint(PCWSTR MountPoint, PCWSTR BackingDir)
{
    DWORD attrs = GetFileAttributesW(MountPoint);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return STATUS_SUCCESS;
        return FspNtStatusFromWin32(err);
    }

    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        /* Stale reparse point from an unclean shutdown: remove the reparse directory itself */
        if (!RemoveDirectoryW(MountPoint))
            return FspNtStatusFromWin32(GetLastError());
        return STATUS_SUCCESS;
    }

    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return STATUS_NOT_A_DIRECTORY;
    }

    /* Regular directory preempted mount point: merge contents back into BackingDir */
    FspServiceLog(EVENTLOG_WARNING_TYPE,
                  L"Mount point '%s' already exists as a regular directory; merging contents into '%s'.",
                  MountPoint, BackingDir);
    return MergeAndRemoveDirRecursive(MountPoint, BackingDir);
}

static BOOL LoadConfigFromIni(PCWSTR IniPath, AGY_CONFIG *Cfg)
{
    if (GetFileAttributesW(IniPath) == INVALID_FILE_ATTRIBUTES)
        return FALSE;

    WCHAR rawBacking[MAX_PATH] = {0};
    WCHAR rawMount[MAX_PATH]   = {0};
    WCHAR rawOffload[MAX_PATH] = {0};

    GetPrivateProfileStringW(L"guard", L"backing_dir", L"", rawBacking, MAX_PATH, IniPath);
    GetPrivateProfileStringW(L"guard", L"mount_point", L"", rawMount, MAX_PATH, IniPath);
    GetPrivateProfileStringW(L"guard", L"offload_dir", L"", rawOffload, MAX_PATH, IniPath);

    if (rawBacking[0])
        ExpandEnvironmentStringsW(rawBacking, Cfg->BackingDir, MAX_PATH);
    if (rawMount[0])
        ExpandEnvironmentStringsW(rawMount, Cfg->MountPoint, MAX_PATH);
    if (rawOffload[0])
        ExpandEnvironmentStringsW(rawOffload, Cfg->OffloadDir, MAX_PATH);

    return TRUE;
}

static BOOL ParseArgsAndConfig(int argc, wchar_t **argv, AGY_CONFIG *Cfg)
{
    ZeroMemory(Cfg, sizeof(*Cfg));
    WCHAR iniPath[MAX_PATH] = {0};

    for (int i = 1; i < argc; i++) {
        if ((wcscmp(argv[i], L"-c") == 0 || wcscmp(argv[i], L"--config") == 0) && i + 1 < argc) {
            wcsncpy(iniPath, argv[++i], MAX_PATH - 1);
        } else if ((wcscmp(argv[i], L"-b") == 0 || wcscmp(argv[i], L"--backing") == 0) && i + 1 < argc) {
            ExpandEnvironmentStringsW(argv[++i], Cfg->BackingDir, MAX_PATH);
        } else if ((wcscmp(argv[i], L"-m") == 0 || wcscmp(argv[i], L"--mount") == 0) && i + 1 < argc) {
            ExpandEnvironmentStringsW(argv[++i], Cfg->MountPoint, MAX_PATH);
        } else if ((wcscmp(argv[i], L"-o") == 0 || wcscmp(argv[i], L"--offload") == 0) && i + 1 < argc) {
            ExpandEnvironmentStringsW(argv[++i], Cfg->OffloadDir, MAX_PATH);
        } else if (wcscmp(argv[i], L"-d") == 0 || wcscmp(argv[i], L"--debug") == 0) {
            Cfg->DebugLog = TRUE;
        } else if (wcscmp(argv[i], L"-h") == 0 || wcscmp(argv[i], L"--help") == 0) {
            PrintUsage();
            return FALSE;
        }
    }

    /* If backing/mount not supplied on CLI, load INI (explicit -c or config.ini next to exe) */
    if (iniPath[0] != L'\0') {
        if (!LoadConfigFromIni(iniPath, Cfg)) {
            FspServiceLog(EVENTLOG_ERROR_TYPE, L"Config file not found: %s", iniPath);
            return FALSE;
        }
    } else if (Cfg->BackingDir[0] == L'\0' || Cfg->MountPoint[0] == L'\0') {
        WCHAR exePath[MAX_PATH] = {0};
        if (GetModuleFileNameW(NULL, exePath, MAX_PATH) > 0) {
            PWSTR slash = wcsrchr(exePath, L'\\');
            if (slash) {
                wcscpy(slash + 1, L"config.ini");
                LoadConfigFromIni(exePath, Cfg);
            }
        }
    }

    StripTrailingSlash(Cfg->BackingDir);
    StripTrailingSlash(Cfg->MountPoint);
    StripTrailingSlash(Cfg->OffloadDir);
    Cfg->HasOffload = (Cfg->OffloadDir[0] != L'\0');

    if (Cfg->BackingDir[0] == L'\0' || Cfg->MountPoint[0] == L'\0') {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"Missing required backing_dir or mount_point.");
        PrintUsage();
        return FALSE;
    }

    return TRUE;
}

static NTSTATUS SvcStart(FSP_SERVICE *Service, ULONG argc, PWSTR *argv)
{
    AGY_FS *fs = (AGY_FS *)calloc(1, sizeof(AGY_FS));
    if (!fs)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (!ParseArgsAndConfig((int)argc, argv, &fs->Config)) {
        free(fs);
        return STATUS_INVALID_PARAMETER;
    }

    /* Validate BackingDir exists */
    DWORD backAttrs = GetFileAttributesW(fs->Config.BackingDir);
    if (backAttrs == INVALID_FILE_ATTRIBUTES || !(backAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"Backing directory does not exist: %s", fs->Config.BackingDir);
        free(fs);
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    /* Ensure OffloadDir exists if configured */
    if (fs->Config.HasOffload) {
        if (GetFileAttributesW(fs->Config.OffloadDir) == INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(fs->Config.OffloadDir, NULL)) {
                DWORD err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS) {
                    FspServiceLog(EVENTLOG_ERROR_TYPE, L"Cannot create offload directory: %s (err=%lu)",
                                  fs->Config.OffloadDir, err);
                    free(fs);
                    return FspNtStatusFromWin32(err);
                }
            }
        }
    }

    /* Recover if mount point was preempted by a regular directory */
    NTSTATUS st = AgyRecoverPreemptedMountPoint(fs->Config.MountPoint, fs->Config.BackingDir);
    if (!NT_SUCCESS(st)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"Failed to prepare mount point '%s' (status=0x%08X)",
                      fs->Config.MountPoint, (unsigned)st);
        free(fs);
        return st;
    }

    FSP_FSCTL_VOLUME_PARAMS volumeParams;
    ZeroMemory(&volumeParams, sizeof(volumeParams));
    volumeParams.SectorSize = 4096;
    volumeParams.SectorsPerAllocationUnit = 1;
    volumeParams.MaxComponentLength = 255;
    volumeParams.VolumeCreationTime = 0;
    volumeParams.VolumeSerialNumber = 0x41475947; /* "AGYG" */
    volumeParams.FileInfoTimeout = 1000;
    volumeParams.CaseSensitiveSearch = 0;
    volumeParams.CasePreservedNames = 1;
    volumeParams.UnicodeOnDisk = 1;
    volumeParams.PersistentAcls = 1;
    volumeParams.PostCleanupWhenModifiedOnly = 1;
    volumeParams.PassQueryDirectoryPattern = 1;
    volumeParams.FlushAndPurgeOnCleanup = 1;
    volumeParams.UmFileContextIsUserContext2 = 1;
    wcscpy(volumeParams.FileSystemName, L"AgyLogGuard");

    st = FspFileSystemCreate(L"" FSP_FSCTL_DISK_DEVICE_NAME,
                             &volumeParams, &AgyFsInterface, &fs->FileSystem);
    if (!NT_SUCCESS(st)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"FspFileSystemCreate failed (status=0x%08X)", (unsigned)st);
        free(fs);
        return st;
    }

    fs->FileSystem->UserContext = fs;
    if (fs->Config.DebugLog)
        FspFileSystemSetDebugLog(fs->FileSystem, (UINT32)-1);

    st = FspFileSystemSetMountPoint(fs->FileSystem, fs->Config.MountPoint);
    if (!NT_SUCCESS(st)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"FspFileSystemSetMountPoint('%s') failed (status=0x%08X)",
                      fs->Config.MountPoint, (unsigned)st);
        FspFileSystemDelete(fs->FileSystem);
        free(fs);
        return st;
    }

    st = FspFileSystemStartDispatcher(fs->FileSystem, 0);
    if (!NT_SUCCESS(st)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"FspFileSystemStartDispatcher failed (status=0x%08X)", (unsigned)st);
        FspFileSystemDelete(fs->FileSystem);
        free(fs);
        return st;
    }

    Service->UserContext = fs;
    FspServiceLog(EVENTLOG_INFORMATION_TYPE,
                  L"AgyLogGuard mounted '%s' -> backing='%s' offload='%s'",
                  fs->Config.MountPoint,
                  fs->Config.BackingDir,
                  fs->Config.HasOffload ? fs->Config.OffloadDir : L"(none)");
    return STATUS_SUCCESS;
}

static NTSTATUS SvcStop(FSP_SERVICE *Service)
{
    AGY_FS *fs = (AGY_FS *)Service->UserContext;
    if (fs) {
        if (fs->FileSystem) {
            FspFileSystemStopDispatcher(fs->FileSystem);
            FspFileSystemDelete(fs->FileSystem);
        }
        free(fs);
        Service->UserContext = NULL;
    }
    return STATUS_SUCCESS;
}

int wmain(int argc, wchar_t **argv)
{
    if (!NT_SUCCESS(FspLoad(NULL))) {
        fwprintf(stderr, L"ERROR: Failed to load WinFsp DLL. Ensure WinFsp is installed.\n");
        return 1;
    }
    (void)argc;
    (void)argv;
    return (int)FspServiceRun(AGY_SERVICE_NAME, SvcStart, SvcStop, NULL);
}
