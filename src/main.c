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
        L"  -c <path>      Path to config.ini (default: config.ini next to executable)\n"
        L"  -b <dir>       Real backing directory (e.g. brain.backing)\n"
        L"  -m <dir>       Mount point path (must not pre-exist; preempted dirs are auto-merged)\n"
        L"  -o <dir>       Optional offload directory (e.g. HDD path for task-*.log)\n"
        L"  --mountmgr     Require Windows Mount Manager registration (needed for GetFinalPathNameByHandleW)\n"
        L"  --no-mountmgr  Disable Windows Mount Manager registration\n"
        L"  -d             Enable WinFsp debug logging to stderr\n");
}

static VOID FreeConfig(AGY_CONFIG *Cfg)
{
    free(Cfg->BackingDir);
    free(Cfg->MountPoint);
    free(Cfg->OffloadDir);
    ZeroMemory(Cfg, sizeof(*Cfg));
}

static VOID DestroyFs(AGY_FS *Fs)
{
    if (!Fs)
        return;
    if (Fs->FileSystem) {
        FspFileSystemStopDispatcher(Fs->FileSystem);
        FspFileSystemDelete(Fs->FileSystem);
        Fs->FileSystem = NULL;
    }
    /* Release any leaked log state entries defensively */
    EnterCriticalSection(&Fs->LogTableLock);
    AGY_LOG_STATE *cur = Fs->LogTableHead;
    Fs->LogTableHead = NULL;
    LeaveCriticalSection(&Fs->LogTableLock);
    while (cur) {
        AGY_LOG_STATE *next = cur->Next;
        DeleteCriticalSection(&cur->Lock);
        free(cur->RelPath);
        free(cur);
        cur = next;
    }
    DeleteCriticalSection(&Fs->LogTableLock);
    FreeConfig(&Fs->Config);
    free(Fs);
}

static BOOL EnablePrivilege(PCWSTR PrivilegeName)
{
    HANDLE hToken = NULL;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken))
        return FALSE;

    LUID luid;
    if (!LookupPrivilegeValueW(NULL, PrivilegeName, &luid)) {
        CloseHandle(hToken);
        return FALSE;
    }

    TOKEN_PRIVILEGES tp;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    SetLastError(ERROR_SUCCESS);
    BOOL ok = AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), NULL, NULL);
    DWORD err = GetLastError();
    CloseHandle(hToken);
    return ok && err == ERROR_SUCCESS;
}

static PWSTR ExpandEnvAlloc(PCWSTR Raw)
{
    if (!Raw || Raw[0] == L'\0')
        return AgyDupWideStr(L"");

    DWORD needed = ExpandEnvironmentStringsW(Raw, NULL, 0);
    if (needed == 0)
        return AgyDupWideStr(Raw);

    PWSTR out = (PWSTR)malloc((SIZE_T)needed * sizeof(WCHAR));
    if (!out)
        return NULL;

    DWORD got = ExpandEnvironmentStringsW(Raw, out, needed);
    if (got == 0 || got > needed) {
        free(out);
        return NULL;
    }
    return out;
}

static PWSTR ReadIniStringAlloc(PCWSTR IniPath, PCWSTR Section, PCWSTR Key)
{
    DWORD cap = 512;
    for (;;) {
        PWSTR buf = (PWSTR)malloc((SIZE_T)cap * sizeof(WCHAR));
        if (!buf)
            return NULL;
        DWORD got = GetPrivateProfileStringW(Section, Key, L"", buf, cap, IniPath);
        if (got < cap - 1 || cap >= AGY_MAX_PATH_LEN)
            return buf;
        free(buf);
        cap *= 2;
        if (cap > AGY_MAX_PATH_LEN)
            cap = AGY_MAX_PATH_LEN;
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

    PWSTR pattern = NULL;
    NTSTATUS st = AgyJoinPathAlloc(SrcDir, L"*", &pattern);
    if (!NT_SUCCESS(st))
        return st;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pattern, &fd);
    free(pattern);
    if (hFind == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND)
            return FspNtStatusFromWin32(err);
    } else {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;

            PWSTR srcItem = NULL;
            PWSTR dstItem = NULL;
            st = AgyJoinPathAlloc(SrcDir, fd.cFileName, &srcItem);
            if (!NT_SUCCESS(st)) {
                FindClose(hFind);
                return st;
            }
            st = AgyJoinPathAlloc(DstDir, fd.cFileName, &dstItem);
            if (!NT_SUCCESS(st)) {
                free(srcItem);
                FindClose(hFind);
                return st;
            }

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                st = MergeAndRemoveDirRecursive(srcItem, dstItem);
                free(srcItem);
                free(dstItem);
                if (!NT_SUCCESS(st)) {
                    FindClose(hFind);
                    return st;
                }
            } else {
                BOOL moved = MoveFileExW(srcItem, dstItem,
                                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
                DWORD err = moved ? ERROR_SUCCESS : GetLastError();
                free(srcItem);
                free(dstItem);
                if (!moved) {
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
    PWSTR extMount = NULL;
    PWSTR extBacking = NULL;
    NTSTATUS st = AgyEnsureExtendedPathAlloc(MountPoint, &extMount);
    if (!NT_SUCCESS(st))
        return st;
    st = AgyEnsureExtendedPathAlloc(BackingDir, &extBacking);
    if (!NT_SUCCESS(st)) {
        free(extMount);
        return st;
    }

    DWORD attrs = GetFileAttributesW(extMount);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(extMount);
        free(extBacking);
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return STATUS_SUCCESS;
        return FspNtStatusFromWin32(err);
    }

    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        /* Stale reparse point from an unclean shutdown: remove the reparse directory itself */
        if (!RemoveDirectoryW(extMount))
            st = FspNtStatusFromWin32(GetLastError());
        else
            st = STATUS_SUCCESS;
        free(extMount);
        free(extBacking);
        return st;
    }

    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        free(extMount);
        free(extBacking);
        return STATUS_NOT_A_DIRECTORY;
    }

    FspServiceLog(EVENTLOG_WARNING_TYPE,
                  L"Mount point '%s' already exists as a regular directory; merging contents into '%s'.",
                  MountPoint, BackingDir);
    st = MergeAndRemoveDirRecursive(extMount, extBacking);
    free(extMount);
    free(extBacking);
    return st;
}

static BOOL LoadConfigFromIni(PCWSTR IniPath, AGY_CONFIG *Cfg)
{
    PWSTR extIni = NULL;
    if (!NT_SUCCESS(AgyEnsureExtendedPathAlloc(IniPath, &extIni)))
        return FALSE;
    if (GetFileAttributesW(extIni) == INVALID_FILE_ATTRIBUTES) {
        free(extIni);
        return FALSE;
    }

    PWSTR rawBacking  = ReadIniStringAlloc(extIni, L"guard", L"backing_dir");
    PWSTR rawMount    = ReadIniStringAlloc(extIni, L"guard", L"mount_point");
    PWSTR rawOffload  = ReadIniStringAlloc(extIni, L"guard", L"offload_dir");
    PWSTR rawMountMgr = ReadIniStringAlloc(extIni, L"guard", L"mountmgr");
    free(extIni);

    if (rawBacking && rawBacking[0]) {
        free(Cfg->BackingDir);
        Cfg->BackingDir = ExpandEnvAlloc(rawBacking);
    }
    if (rawMount && rawMount[0]) {
        free(Cfg->MountPoint);
        Cfg->MountPoint = ExpandEnvAlloc(rawMount);
    }
    if (rawOffload && rawOffload[0]) {
        free(Cfg->OffloadDir);
        Cfg->OffloadDir = ExpandEnvAlloc(rawOffload);
    }
    if (rawMountMgr && rawMountMgr[0]) {
        if (_wcsicmp(rawMountMgr, L"1") == 0 || _wcsicmp(rawMountMgr, L"true") == 0 ||
            _wcsicmp(rawMountMgr, L"yes") == 0)
            Cfg->MountMgrMode = 1;
        else if (_wcsicmp(rawMountMgr, L"0") == 0 || _wcsicmp(rawMountMgr, L"false") == 0 ||
                 _wcsicmp(rawMountMgr, L"no") == 0)
            Cfg->MountMgrMode = 0;
        else
            Cfg->MountMgrMode = -1;
    }

    free(rawBacking);
    free(rawMount);
    free(rawOffload);
    free(rawMountMgr);
    return TRUE;
}

static BOOL ParseArgsAndConfig(int argc, wchar_t **argv, AGY_CONFIG *Cfg)
{
    ZeroMemory(Cfg, sizeof(*Cfg));
    Cfg->MountMgrMode = -1;
    PWSTR iniPath = NULL;

    for (int i = 1; i < argc; i++) {
        if ((wcscmp(argv[i], L"-c") == 0 || wcscmp(argv[i], L"--config") == 0) && i + 1 < argc) {
            free(iniPath);
            iniPath = AgyDupWideStr(argv[++i]);
        } else if ((wcscmp(argv[i], L"-b") == 0 || wcscmp(argv[i], L"--backing") == 0) && i + 1 < argc) {
            free(Cfg->BackingDir);
            Cfg->BackingDir = ExpandEnvAlloc(argv[++i]);
        } else if ((wcscmp(argv[i], L"-m") == 0 || wcscmp(argv[i], L"--mount") == 0) && i + 1 < argc) {
            free(Cfg->MountPoint);
            Cfg->MountPoint = ExpandEnvAlloc(argv[++i]);
        } else if ((wcscmp(argv[i], L"-o") == 0 || wcscmp(argv[i], L"--offload") == 0) && i + 1 < argc) {
            free(Cfg->OffloadDir);
            Cfg->OffloadDir = ExpandEnvAlloc(argv[++i]);
        } else if (wcscmp(argv[i], L"--mountmgr") == 0) {
            Cfg->MountMgrMode = 1;
        } else if (wcscmp(argv[i], L"--no-mountmgr") == 0) {
            Cfg->MountMgrMode = 0;
        } else if (wcscmp(argv[i], L"-d") == 0 || wcscmp(argv[i], L"--debug") == 0) {
            Cfg->DebugLog = TRUE;
        } else if (wcscmp(argv[i], L"-h") == 0 || wcscmp(argv[i], L"--help") == 0) {
            PrintUsage();
            free(iniPath);
            return FALSE;
        }
    }

    if (iniPath && iniPath[0] != L'\0') {
        if (!LoadConfigFromIni(iniPath, Cfg)) {
            FspServiceLog(EVENTLOG_ERROR_TYPE, L"Config file not found: %s", iniPath);
            free(iniPath);
            return FALSE;
        }
    } else if (!Cfg->BackingDir || Cfg->BackingDir[0] == L'\0' ||
               !Cfg->MountPoint || Cfg->MountPoint[0] == L'\0') {
        DWORD cap = 512;
        PWSTR exePath = NULL;
        DWORD got = 0;
        while (cap <= AGY_MAX_PATH_LEN) {
            exePath = (PWSTR)malloc((SIZE_T)cap * sizeof(WCHAR));
            if (!exePath)
                break;
            got = GetModuleFileNameW(NULL, exePath, cap);
            if (got > 0 && got < cap)
                break;
            free(exePath);
            exePath = NULL;
            if (got == 0)
                break;
            cap *= 2;
        }
        if (exePath) {
            PWSTR slash = wcsrchr(exePath, L'\\');
            if (slash) {
                *slash = L'\0';
                PWSTR defaultIni = NULL;
                if (NT_SUCCESS(AgyJoinPathAlloc(exePath, L"config.ini", &defaultIni))) {
                    LoadConfigFromIni(defaultIni, Cfg);
                    free(defaultIni);
                }
            }
            free(exePath);
        }
    }
    free(iniPath);

    if (!Cfg->OffloadDir)
        Cfg->OffloadDir = AgyDupWideStr(L"");
    if (!Cfg->BackingDir || !Cfg->MountPoint || !Cfg->OffloadDir) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"Out of memory or missing configuration.");
        return FALSE;
    }

    /*
     * Normalize an explicit \\.\ prefix so preempted-directory recovery always
     * operates on the plain Win32 path while remembering that MountMgr is required.
     */
    if (wcsncmp(Cfg->MountPoint, L"\\\\.\\", 4) == 0) {
        PWSTR stripped = AgyDupWideStr(Cfg->MountPoint + 4);
        if (!stripped)
            return FALSE;
        free(Cfg->MountPoint);
        Cfg->MountPoint = stripped;
        Cfg->MountMgrMode = 1;
    }

    AgyStripTrailingSlash(Cfg->BackingDir);
    AgyStripTrailingSlash(Cfg->MountPoint);
    AgyStripTrailingSlash(Cfg->OffloadDir);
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
    InitializeCriticalSection(&fs->LogTableLock);

    if (!ParseArgsAndConfig((int)argc, argv, &fs->Config)) {
        DestroyFs(fs);
        return STATUS_INVALID_PARAMETER;
    }

    /* Enable backup/restore privileges so LocalSystem can faithfully pass through ACLs and owners */
    fs->HasBackupPrivilege = EnablePrivilege(SE_BACKUP_NAME);
    fs->HasRestorePrivilege = EnablePrivilege(SE_RESTORE_NAME);
    if (!fs->HasBackupPrivilege || !fs->HasRestorePrivilege) {
        FspServiceLog(EVENTLOG_WARNING_TYPE,
                      L"Privileges not fully enabled (SeBackupPrivilege=%d, SeRestorePrivilege=%d). "
                      L"Cross-user owner assignment requires SeRestorePrivilege.",
                      fs->HasBackupPrivilege ? 1 : 0,
                      fs->HasRestorePrivilege ? 1 : 0);
    }

    PWSTR extBacking = NULL;
    NTSTATUS st = AgyEnsureExtendedPathAlloc(fs->Config.BackingDir, &extBacking);
    if (!NT_SUCCESS(st)) {
        DestroyFs(fs);
        return st;
    }
    DWORD backAttrs = GetFileAttributesW(extBacking);
    free(extBacking);
    if (backAttrs == INVALID_FILE_ATTRIBUTES || !(backAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"Backing directory does not exist: %s", fs->Config.BackingDir);
        DestroyFs(fs);
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    if (fs->Config.HasOffload) {
        PWSTR extOffload = NULL;
        st = AgyEnsureExtendedPathAlloc(fs->Config.OffloadDir, &extOffload);
        if (!NT_SUCCESS(st)) {
            DestroyFs(fs);
            return st;
        }
        if (GetFileAttributesW(extOffload) == INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(extOffload, NULL)) {
                DWORD err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS) {
                    FspServiceLog(EVENTLOG_ERROR_TYPE, L"Cannot create offload directory: %s (err=%lu)",
                                  fs->Config.OffloadDir, err);
                    free(extOffload);
                    DestroyFs(fs);
                    return FspNtStatusFromWin32(err);
                }
            }
        }
        free(extOffload);
    }

    st = AgyRecoverPreemptedMountPoint(fs->Config.MountPoint, fs->Config.BackingDir);
    if (!NT_SUCCESS(st)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"Failed to prepare mount point '%s' (status=0x%08X)",
                      fs->Config.MountPoint, (unsigned)st);
        DestroyFs(fs);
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
    volumeParams.PassQueryDirectoryPattern = 0;
    volumeParams.FlushAndPurgeOnCleanup = 1;
    volumeParams.UmFileContextIsUserContext2 = 1;
    wcscpy(volumeParams.FileSystemName, L"AgyLogGuard");

    st = FspFileSystemCreate(L"" FSP_FSCTL_DISK_DEVICE_NAME,
                             &volumeParams, &AgyFsInterface, &fs->FileSystem);
    if (!NT_SUCCESS(st)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"FspFileSystemCreate failed (status=0x%08X)", (unsigned)st);
        DestroyFs(fs);
        return st;
    }

    fs->FileSystem->UserContext = fs;
    if (fs->Config.DebugLog)
        FspFileSystemSetDebugLog(fs->FileSystem, (UINT32)-1);

    /*
     * Register via Windows Mount Manager (\\.\<mount_point>) so APIs like
     * GetFinalPathNameByHandleW(..., VOLUME_NAME_DOS | VOLUME_NAME_GUID),
     * os.path.realpath(), and Path.resolve() succeed without ERROR_UNRECOGNIZED_VOLUME.
     * In auto mode outside SCM (e.g. non-elevated dev tests), fall back with a warning
     * if Mount Manager rejects with STATUS_ACCESS_DENIED.
     */
    BOOL isScmService = (Service->StatusHandle != NULL);
    BOOL tryMountMgr = (fs->Config.MountMgrMode != 0);
    fs->UsingMountMgr = FALSE;

    if (tryMountMgr) {
        PCWSTR baseMp = fs->Config.MountPoint;
        if (wcsncmp(baseMp, L"\\\\?\\", 4) == 0)
            baseMp += 4;
        SIZE_T mmLen = 4 + wcslen(baseMp) + 1;
        PWSTR mmMount = (PWSTR)malloc(mmLen * sizeof(WCHAR));
        if (!mmMount) {
            DestroyFs(fs);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        wcscpy(mmMount, L"\\\\.\\");
        wcscat(mmMount, baseMp);

        st = FspFileSystemSetMountPoint(fs->FileSystem, mmMount);
        if (NT_SUCCESS(st)) {
            fs->UsingMountMgr = TRUE;
        } else if (st == STATUS_ACCESS_DENIED && fs->Config.MountMgrMode == -1 && !isScmService) {
            FspServiceLog(EVENTLOG_WARNING_TYPE,
                          L"Mount Manager registration denied for '%s' (non-elevated console mode); "
                          L"falling back to non-MountMgr mount (GetFinalPathNameByHandleW may return error 1005).",
                          fs->Config.MountPoint);
            st = FspFileSystemSetMountPoint(fs->FileSystem, fs->Config.MountPoint);
        }
        free(mmMount);
    } else {
        st = FspFileSystemSetMountPoint(fs->FileSystem, fs->Config.MountPoint);
    }

    if (!NT_SUCCESS(st)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"FspFileSystemSetMountPoint('%s', mountmgr=%d) failed (status=0x%08X)",
                      fs->Config.MountPoint, tryMountMgr ? 1 : 0, (unsigned)st);
        DestroyFs(fs);
        return st;
    }

    st = FspFileSystemStartDispatcher(fs->FileSystem, 0);
    if (!NT_SUCCESS(st)) {
        FspServiceLog(EVENTLOG_ERROR_TYPE, L"FspFileSystemStartDispatcher failed (status=0x%08X)", (unsigned)st);
        DestroyFs(fs);
        return st;
    }

    Service->UserContext = fs;
    FspServiceLog(EVENTLOG_INFORMATION_TYPE,
                  L"AgyLogGuard mounted '%s' -> backing='%s' offload='%s' (backup=%d, restore=%d, mountmgr=%d)",
                  fs->Config.MountPoint,
                  fs->Config.BackingDir,
                  fs->Config.HasOffload ? fs->Config.OffloadDir : L"(none)",
                  fs->HasBackupPrivilege ? 1 : 0,
                  fs->HasRestorePrivilege ? 1 : 0,
                  fs->UsingMountMgr ? 1 : 0);
    return STATUS_SUCCESS;
}

static NTSTATUS SvcStop(FSP_SERVICE *Service)
{
    AGY_FS *fs = (AGY_FS *)Service->UserContext;
    if (fs) {
        DestroyFs(fs);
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
