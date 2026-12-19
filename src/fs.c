#include "agy_guard.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static UINT64 FileTimeToUint64(FILETIME ft)
{
    return ((UINT64)ft.dwHighDateTime << 32) | (UINT64)ft.dwLowDateTime;
}

static VOID PopulateStatsFileInfo(const AGY_FS *Fs, FSP_FSCTL_FILE_INFO *FileInfo)
{
    char tmp[1024];
    SIZE_T len = 0;
    AgyFormatStatsText(Fs, tmp, sizeof(tmp), &len);

    ZeroMemory(FileInfo, sizeof(*FileInfo));
    FileInfo->FileAttributes = FILE_ATTRIBUTE_READONLY;
    FileInfo->FileSize = len;
    FileInfo->AllocationSize = (len + 4095ULL) & ~4095ULL;
}

SECURITY_INFORMATION AgyGetSecurityInfoFlags(PSECURITY_DESCRIPTOR Sd)
{
    SECURITY_INFORMATION info = 0;
    if (!Sd || !IsValidSecurityDescriptor(Sd))
        return 0;

    PSID owner = NULL;
    BOOL defaulted = FALSE;
    if (GetSecurityDescriptorOwner(Sd, &owner, &defaulted) && owner != NULL)
        info |= OWNER_SECURITY_INFORMATION;

    PSID group = NULL;
    if (GetSecurityDescriptorGroup(Sd, &group, &defaulted) && group != NULL)
        info |= GROUP_SECURITY_INFORMATION;

    BOOL daclPresent = FALSE;
    PACL dacl = NULL;
    if (GetSecurityDescriptorDacl(Sd, &daclPresent, &dacl, &defaulted) && daclPresent) {
        info |= DACL_SECURITY_INFORMATION;
        SECURITY_DESCRIPTOR_CONTROL ctrl = 0;
        DWORD rev = 0;
        if (GetSecurityDescriptorControl(Sd, &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED))
            info |= PROTECTED_DACL_SECURITY_INFORMATION;
    }

    return info;
}

static VOID PopulateFileInfoFromByHandle(const BY_HANDLE_FILE_INFORMATION *bh,
                                         BOOL HasOverrideSize,
                                         UINT64 OverrideSize,
                                         FSP_FSCTL_FILE_INFO *FileInfo)
{
    ZeroMemory(FileInfo, sizeof(*FileInfo));
    FileInfo->FileAttributes = bh->dwFileAttributes;
    FileInfo->ReparseTag = 0;
    FileInfo->FileSize = ((UINT64)bh->nFileSizeHigh << 32) | (UINT64)bh->nFileSizeLow;
    if (HasOverrideSize)
        FileInfo->FileSize = OverrideSize;
    FileInfo->AllocationSize = (FileInfo->FileSize + 4095ULL) & ~4095ULL;
    FileInfo->CreationTime   = FileTimeToUint64(bh->ftCreationTime);
    FileInfo->LastAccessTime = FileTimeToUint64(bh->ftLastAccessTime);
    FileInfo->LastWriteTime  = FileTimeToUint64(bh->ftLastWriteTime);
    FileInfo->ChangeTime     = FileInfo->LastWriteTime;
    FileInfo->IndexNumber    = ((UINT64)bh->nFileIndexHigh << 32) | (UINT64)bh->nFileIndexLow;
    FileInfo->HardLinks      = 0;
}

static VOID ApplyNormalizedName(HANDLE Handle, PCWSTR RelPath, FSP_FSCTL_FILE_INFO *FileInfo)
{
    if (!FileInfo || !RelPath)
        return;

    FSP_FSCTL_OPEN_FILE_INFO *openInfo = FspFileSystemGetOpenFileInfo(FileInfo);
    if (!openInfo->NormalizedName || openInfo->NormalizedNameSize == 0)
        return;

    SIZE_T relLen = wcslen(RelPath);
    if (relLen == 0)
        return;

    if (relLen == 1 && RelPath[0] == L'\\') {
        if (openInfo->NormalizedNameSize >= sizeof(WCHAR)) {
            openInfo->NormalizedName[0] = L'\\';
            openInfo->NormalizedNameSize = sizeof(WCHAR);
        }
        return;
    }

    if (Handle == INVALID_HANDLE_VALUE || Handle == NULL) {
        SIZE_T bytes = relLen * sizeof(WCHAR);
        if (bytes <= openInfo->NormalizedNameSize) {
            wmemcpy(openInfo->NormalizedName, RelPath, relLen);
            openInfo->NormalizedNameSize = (UINT16)bytes;
        }
        return;
    }

    DWORD needed = GetFinalPathNameByHandleW(Handle, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_NONE);
    if (needed == 0 || needed < relLen)
        return;

    PWSTR finalPath = (PWSTR)malloc(((SIZE_T)needed + 1) * sizeof(WCHAR));
    if (!finalPath)
        return;

    DWORD got = GetFinalPathNameByHandleW(Handle, finalPath, needed + 1,
                                           FILE_NAME_NORMALIZED | VOLUME_NAME_NONE);
    if (got >= relLen && got <= needed) {
        PCWSTR tail = finalPath + (got - relLen);
        if (tail[0] == L'\\' && _wcsicmp(tail, RelPath) == 0) {
            SIZE_T bytes = relLen * sizeof(WCHAR);
            if (bytes <= openInfo->NormalizedNameSize) {
                wmemcpy(openInfo->NormalizedName, tail, relLen);
                openInfo->NormalizedNameSize = (UINT16)bytes;
            }
        }
    }
    free(finalPath);
}

NTSTATUS AgyGetFileInfoInternal(HANDLE Handle, const AGY_FILE_CONTEXT *Ctx,
                                FSP_FSCTL_FILE_INFO *FileInfo)
{
    if (Ctx && Ctx->IsStatsFile) {
        ZeroMemory(FileInfo, sizeof(*FileInfo));
        FileInfo->FileAttributes = FILE_ATTRIBUTE_READONLY;
        return STATUS_SUCCESS;
    }

    BY_HANDLE_FILE_INFORMATION bh;
    if (!GetFileInformationByHandle(Handle, &bh))
        return FspNtStatusFromWin32(GetLastError());

    BOOL hasOverride = FALSE;
    UINT64 overrideSize = 0;
    if (Ctx && Ctx->IsTaskLog && Ctx->LogState) {
        EnterCriticalSection(&Ctx->LogState->Lock);
        if (Ctx->LogState->PendingTruncate) {
            hasOverride = TRUE;
            overrideSize = Ctx->LogState->LogicalSize;
        }
        LeaveCriticalSection(&Ctx->LogState->Lock);
    }

    PopulateFileInfoFromByHandle(&bh, hasOverride, overrideSize, FileInfo);
    return STATUS_SUCCESS;
}

/*
 * Resolve existing path for read/open/stat:
 * For task-*.log when offload is enabled, prefer OffloadDir if it exists there,
 * otherwise fall back to BackingDir so pre-existing SSD logs remain readable.
 */
static NTSTATUS ResolveExistingPathAlloc(const AGY_FS *Fs, PCWSTR RelPath, BOOL IsTaskLog,
                                         PWSTR *OutPath, BOOL *OutOnOffload)
{
    if (OutOnOffload)
        *OutOnOffload = FALSE;

    if (IsTaskLog && Fs->Config.HasOffload) {
        PWSTR offloadPath = NULL;
        NTSTATUS st = AgyBuildTargetPathAlloc(Fs, RelPath, TRUE, &offloadPath);
        if (NT_SUCCESS(st)) {
            if (GetFileAttributesW(offloadPath) != INVALID_FILE_ATTRIBUTES) {
                *OutPath = offloadPath;
                if (OutOnOffload)
                    *OutOnOffload = TRUE;
                return STATUS_SUCCESS;
            }
            free(offloadPath);
        }
    }
    return AgyBuildTargetPathAlloc(Fs, RelPath, FALSE, OutPath);
}

static NTSTATUS QueryFileSecurityHelper(PCWSTR FullPath,
                                        PSECURITY_DESCRIPTOR SecurityDescriptor,
                                        SIZE_T *PSecurityDescriptorSize)
{
    DWORD sdSize = (DWORD)*PSecurityDescriptorSize;
    SECURITY_INFORMATION info =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;

    if (!GetFileSecurityW(FullPath, info, SecurityDescriptor, sdSize, &sdSize)) {
        DWORD err = GetLastError();
        if (err == ERROR_INSUFFICIENT_BUFFER) {
            *PSecurityDescriptorSize = sdSize;
            return STATUS_BUFFER_OVERFLOW;
        }
        return FspNtStatusFromWin32(err);
    }
    *PSecurityDescriptorSize = sdSize;
    return STATUS_SUCCESS;
}

static NTSTATUS GetVolumeInfo(FSP_FILE_SYSTEM *FileSystem,
                              FSP_FSCTL_VOLUME_INFO *VolumeInfo)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    WCHAR rootPath[MAX_PATH];
    if (!GetVolumePathNameW(fs->Config.BackingDir, rootPath, MAX_PATH))
        return FspNtStatusFromWin32(GetLastError());

    ULARGE_INTEGER totalBytes, freeBytes;
    if (!GetDiskFreeSpaceExW(rootPath, NULL, &totalBytes, &freeBytes))
        return FspNtStatusFromWin32(GetLastError());

    ZeroMemory(VolumeInfo, sizeof(*VolumeInfo));
    VolumeInfo->TotalSize = totalBytes.QuadPart;
    VolumeInfo->FreeSize  = freeBytes.QuadPart;
    VolumeInfo->VolumeLabelLength = (UINT16)(wcslen(AGY_VOLUME_LABEL) * sizeof(WCHAR));
    wmemcpy(VolumeInfo->VolumeLabel, AGY_VOLUME_LABEL, wcslen(AGY_VOLUME_LABEL));
    return STATUS_SUCCESS;
}

static NTSTATUS GetSecurityByName(FSP_FILE_SYSTEM *FileSystem,
                                  PWSTR FileName, PUINT32 PFileAttributes,
                                  PSECURITY_DESCRIPTOR SecurityDescriptor,
                                  SIZE_T *PSecurityDescriptorSize)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    PWSTR fullPath = NULL;
    NTSTATUS st = STATUS_SUCCESS;

    if (AgyIsStatsFilePath(FileName)) {
        if (PFileAttributes)
            *PFileAttributes = FILE_ATTRIBUTE_READONLY;
        if (PSecurityDescriptorSize) {
            st = AgyEnsureExtendedPathAlloc(fs->Config.BackingDir, &fullPath);
            if (!NT_SUCCESS(st)) {
                *PSecurityDescriptorSize = 0;
                return STATUS_SUCCESS;
            }
            st = QueryFileSecurityHelper(fullPath, SecurityDescriptor, PSecurityDescriptorSize);
            free(fullPath);
            if (st == STATUS_BUFFER_OVERFLOW)
                return st;
            if (!NT_SUCCESS(st))
                *PSecurityDescriptorSize = 0;
        }
        return STATUS_SUCCESS;
    }

    BOOL isTaskLog = AgyIsTaskLogPath(FileName);
    st = ResolveExistingPathAlloc(fs, FileName, isTaskLog, &fullPath, NULL);
    if (!NT_SUCCESS(st))
        return st;

    DWORD attrs = GetFileAttributesW(fullPath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        st = FspNtStatusFromWin32(GetLastError());
        free(fullPath);
        return st;
    }

    if (PFileAttributes)
        *PFileAttributes = attrs;

    if (PSecurityDescriptorSize)
        st = QueryFileSecurityHelper(fullPath, SecurityDescriptor, PSecurityDescriptorSize);

    free(fullPath);
    return st;
}

typedef BOOLEAN (NTAPI *PFN_RtlDosPathNameToNtPathName_U)(
    PCWSTR DosFileName,
    PUNICODE_STRING NtFileName,
    PWSTR *FilePart,
    PVOID RelativeName);
typedef VOID (NTAPI *PFN_RtlFreeUnicodeString)(PUNICODE_STRING UnicodeString);
typedef NTSTATUS (NTAPI *PFN_NtCreateFile)(
    PHANDLE FileHandle,
    ACCESS_MASK DesiredAccess,
    POBJECT_ATTRIBUTES ObjectAttributes,
    PIO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize,
    ULONG FileAttributes,
    ULONG ShareAccess,
    ULONG CreateDisposition,
    ULONG CreateOptions,
    PVOID EaBuffer,
    ULONG EaLength);

static NTSTATUS CreateDirectoryWithBackupIntent(PCWSTR FullPath,
                                                ACCESS_MASK DesiredAccess,
                                                ULONG FileAttributes,
                                                ULONG CreateOptions,
                                                PSECURITY_DESCRIPTOR SecurityDescriptor,
                                                PHANDLE OutHandle)
{
    static PFN_RtlDosPathNameToNtPathName_U pRtlDosPathNameToNtPathName_U = NULL;
    static PFN_RtlFreeUnicodeString pRtlFreeUnicodeString = NULL;
    static PFN_NtCreateFile pNtCreateFile = NULL;
    static volatile LONG s_initState = 0;

    *OutHandle = INVALID_HANDLE_VALUE;
    if (InterlockedCompareExchange(&s_initState, 0, 0) != 1) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll)
            return STATUS_DLL_NOT_FOUND;
        PFN_RtlDosPathNameToNtPathName_U f1 =
            (PFN_RtlDosPathNameToNtPathName_U)(void *)GetProcAddress(ntdll, "RtlDosPathNameToNtPathName_U");
        PFN_RtlFreeUnicodeString f2 =
            (PFN_RtlFreeUnicodeString)(void *)GetProcAddress(ntdll, "RtlFreeUnicodeString");
        PFN_NtCreateFile f3 =
            (PFN_NtCreateFile)(void *)GetProcAddress(ntdll, "NtCreateFile");
        if (!f1 || !f2 || !f3)
            return STATUS_PROCEDURE_NOT_FOUND;
        pRtlDosPathNameToNtPathName_U = f1;
        pRtlFreeUnicodeString = f2;
        pNtCreateFile = f3;
        InterlockedExchange(&s_initState, 1);
    }

    UNICODE_STRING ntName;
    ZeroMemory(&ntName, sizeof(ntName));
    if (!pRtlDosPathNameToNtPathName_U(FullPath, &ntName, NULL, NULL))
        return STATUS_OBJECT_NAME_INVALID;

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &ntName, OBJ_CASE_INSENSITIVE, NULL, SecurityDescriptor);

    IO_STATUS_BLOCK iosb;
    ZeroMemory(&iosb, sizeof(iosb));

    ULONG ntOpts = FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT;
    if (CreateOptions & FILE_DELETE_ON_CLOSE)
        ntOpts |= FILE_DELETE_ON_CLOSE;

    ULONG attrs = FileAttributes | FILE_ATTRIBUTE_DIRECTORY;
    HANDLE h = INVALID_HANDLE_VALUE;
    NTSTATUS st = pNtCreateFile(
        &h,
        DesiredAccess,
        &oa,
        &iosb,
        NULL,
        attrs,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        FILE_CREATE,
        ntOpts,
        NULL,
        0);
    pRtlFreeUnicodeString(&ntName);

    if (!NT_SUCCESS(st))
        return st;

    *OutHandle = h;
    return STATUS_SUCCESS;
}

static NTSTATUS Create(FSP_FILE_SYSTEM *FileSystem,
                       PWSTR FileName, UINT32 CreateOptions, UINT32 GrantedAccess,
                       UINT32 FileAttributes, PSECURITY_DESCRIPTOR SecurityDescriptor,
                       UINT64 AllocationSize,
                       PVOID *PFileContext, FSP_FSCTL_FILE_INFO *FileInfo)
{
    (void)AllocationSize;
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;

    if (AgyIsStatsFilePath(FileName))
        return STATUS_ACCESS_DENIED;

    BOOL isDir = (CreateOptions & FILE_DIRECTORY_FILE) != 0;
    BOOL isTaskLog = (!isDir) && AgyIsTaskLogPath(FileName);
    BOOL useOffload = isTaskLog && fs->Config.HasOffload;

    PWSTR fullPath = NULL;
    NTSTATUS st = AgyBuildTargetPathAlloc(fs, FileName, useOffload, &fullPath);
    if (!NT_SUCCESS(st))
        return st;

    if (useOffload) {
        st = AgyEnsureParentDirs(fs, FileName, fullPath);
        if (!NT_SUCCESS(st)) {
            free(fullPath);
            return st;
        }
    }

    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (CreateOptions & FILE_DELETE_ON_CLOSE)
        flags |= FILE_FLAG_DELETE_ON_CLOSE;

    if (isDir) {
        /*
         * CreateDirectoryW does not set FILE_OPEN_FOR_BACKUP_INTENT, so NTFS ignores
         * SeRestorePrivilege and returns ERROR_INVALID_OWNER when LocalSystem passes
         * a user-owned SecurityDescriptor. Use NtCreateFile directly to atomically
         * create the directory with FILE_OPEN_FOR_BACKUP_INTENT and SecurityDescriptor.
         */
        DWORD dirAccess = GrantedAccess | FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY | DELETE | READ_CONTROL;
        HANDLE h = INVALID_HANDLE_VALUE;
        st = CreateDirectoryWithBackupIntent(fullPath, dirAccess, FileAttributes,
                                             CreateOptions, SecurityDescriptor, &h);
        if (!NT_SUCCESS(st)) {
            free(fullPath);
            return st;
        }

        AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)calloc(1, sizeof(AGY_FILE_CONTEXT));
        if (!ctx) {
            CloseHandle(h);
            RemoveDirectoryW(fullPath);
            free(fullPath);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ctx->RelPath = AgyDupWideStr(FileName);
        if (!ctx->RelPath) {
            free(ctx);
            CloseHandle(h);
            RemoveDirectoryW(fullPath);
            free(fullPath);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ctx->Handle = h;
        ctx->IsDirectory = TRUE;
        ctx->IsTasksDir = AgyIsTasksDirPath(FileName);
        ctx->OpenedAccess = dirAccess;
        ctx->OpenedFlags = flags;
        *PFileContext = ctx;
        st = AgyGetFileInfoInternal(h, ctx, FileInfo);
        if (NT_SUCCESS(st))
            ApplyNormalizedName(h, FileName, FileInfo);
        free(fullPath);
        return st;
    }

    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = SecurityDescriptor;
    sa.bInheritHandle = FALSE;

    /* Regular file: FILE_FLAG_BACKUP_SEMANTICS enables SeRestorePrivilege for sa.lpSecurityDescriptor */
    DWORD desiredAccess = GrantedAccess | READ_CONTROL;
    if (isTaskLog)
        desiredAccess |= GENERIC_READ | GENERIC_WRITE;

    DWORD usedAccess = desiredAccess;
    HANDLE h = CreateFileW(fullPath,
                           usedAccess,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           SecurityDescriptor ? &sa : NULL,
                           CREATE_NEW,
                           (FileAttributes & ~FILE_ATTRIBUTE_DIRECTORY) | flags,
                           NULL);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && usedAccess != GrantedAccess) {
        usedAccess = GrantedAccess | READ_CONTROL;
        if (usedAccess != desiredAccess) {
            h = CreateFileW(fullPath,
                            usedAccess,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            SecurityDescriptor ? &sa : NULL,
                            CREATE_NEW,
                            (FileAttributes & ~FILE_ATTRIBUTE_DIRECTORY) | flags,
                            NULL);
        }
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && usedAccess != GrantedAccess) {
            usedAccess = GrantedAccess;
            h = CreateFileW(fullPath,
                            usedAccess,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            SecurityDescriptor ? &sa : NULL,
                            CREATE_NEW,
                            (FileAttributes & ~FILE_ATTRIBUTE_DIRECTORY) | flags,
                            NULL);
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        st = FspNtStatusFromWin32(GetLastError());
        free(fullPath);
        return st;
    }

    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)calloc(1, sizeof(AGY_FILE_CONTEXT));
    if (!ctx) {
        CloseHandle(h);
        DeleteFileW(fullPath);
        free(fullPath);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->RelPath = AgyDupWideStr(FileName);
    if (!ctx->RelPath) {
        free(ctx);
        CloseHandle(h);
        DeleteFileW(fullPath);
        free(fullPath);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (isTaskLog) {
        st = AgyLogStateAcquire(fs, FileName, h, &ctx->LogState);
        if (!NT_SUCCESS(st)) {
            free(ctx->RelPath);
            free(ctx);
            CloseHandle(h);
            DeleteFileW(fullPath);
            free(fullPath);
            return st;
        }
    }

    ctx->Handle = h;
    ctx->IsDirectory = FALSE;
    ctx->IsTaskLog = isTaskLog;
    ctx->OnOffload = useOffload;
    ctx->CanRead = (usedAccess & (GENERIC_READ | FILE_READ_DATA)) != 0;
    ctx->OpenedAccess = usedAccess;
    ctx->OpenedFlags = flags;
    *PFileContext = ctx;
    st = AgyGetFileInfoInternal(h, ctx, FileInfo);
    if (NT_SUCCESS(st))
        ApplyNormalizedName(h, FileName, FileInfo);
    free(fullPath);
    return st;
}

static NTSTATUS Open(FSP_FILE_SYSTEM *FileSystem,
                     PWSTR FileName, UINT32 CreateOptions, UINT32 GrantedAccess,
                     PVOID *PFileContext, FSP_FSCTL_FILE_INFO *FileInfo)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;

    if (AgyIsStatsFilePath(FileName)) {
        AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)calloc(1, sizeof(AGY_FILE_CONTEXT));
        if (!ctx)
            return STATUS_INSUFFICIENT_RESOURCES;
        ctx->RelPath = AgyDupWideStr(FileName);
        if (!ctx->RelPath) {
            free(ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ctx->Handle = INVALID_HANDLE_VALUE;
        ctx->IsStatsFile = TRUE;
        PopulateStatsFileInfo(fs, FileInfo);
        ApplyNormalizedName(INVALID_HANDLE_VALUE, AGY_STATS_VIRTUAL_PATH, FileInfo);
        *PFileContext = ctx;
        return STATUS_SUCCESS;
    }

    BOOL isTaskLog = AgyIsTaskLogPath(FileName);
    PWSTR fullPath = NULL;
    BOOL onOffload = FALSE;
    NTSTATUS st = ResolveExistingPathAlloc(fs, FileName, isTaskLog, &fullPath, &onOffload);
    if (!NT_SUCCESS(st))
        return st;

    DWORD attrs = GetFileAttributesW(fullPath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        st = FspNtStatusFromWin32(GetLastError());
        free(fullPath);
        return st;
    }

    BOOL isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (CreateOptions & FILE_DELETE_ON_CLOSE)
        flags |= FILE_FLAG_DELETE_ON_CLOSE;

    DWORD desiredAccess = GrantedAccess | READ_CONTROL;
    if (!isDir && (GrantedAccess & (FILE_WRITE_DATA | GENERIC_WRITE | FILE_APPEND_DATA))) {
        desiredAccess |= FILE_WRITE_ATTRIBUTES;
        if (isTaskLog)
            desiredAccess |= GENERIC_READ | FILE_WRITE_DATA;
    }

    DWORD usedAccess = desiredAccess;
    HANDLE h = CreateFileW(fullPath, usedAccess,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, flags, NULL);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && usedAccess != GrantedAccess) {
        DWORD midAccess = GrantedAccess | READ_CONTROL;
        if (midAccess != desiredAccess) {
            usedAccess = midAccess;
            h = CreateFileW(fullPath, usedAccess,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, flags, NULL);
        }
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && usedAccess != GrantedAccess) {
            usedAccess = GrantedAccess;
            h = CreateFileW(fullPath, usedAccess,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, flags, NULL);
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        st = FspNtStatusFromWin32(GetLastError());
        free(fullPath);
        return st;
    }

    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)calloc(1, sizeof(AGY_FILE_CONTEXT));
    if (!ctx) {
        CloseHandle(h);
        free(fullPath);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->RelPath = AgyDupWideStr(FileName);
    if (!ctx->RelPath) {
        free(ctx);
        CloseHandle(h);
        free(fullPath);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->Handle = h;
    ctx->IsDirectory = isDir;
    ctx->IsTaskLog = (!isDir) && isTaskLog;
    ctx->IsTasksDir = isDir && AgyIsTasksDirPath(FileName);
    ctx->OnOffload = onOffload;
    ctx->CanRead = (usedAccess & (GENERIC_READ | FILE_READ_DATA)) != 0;
    ctx->OpenedAccess = usedAccess;
    ctx->OpenedFlags = flags;

    if (ctx->IsTaskLog) {
        st = AgyLogStateAcquire(fs, FileName, h, &ctx->LogState);
        if (!NT_SUCCESS(st)) {
            free(ctx->RelPath);
            free(ctx);
            CloseHandle(h);
            free(fullPath);
            return st;
        }
    }

    *PFileContext = ctx;
    st = AgyGetFileInfoInternal(h, ctx, FileInfo);
    if (NT_SUCCESS(st))
        ApplyNormalizedName(h, FileName, FileInfo);
    free(fullPath);
    return st;
}

static NTSTATUS Overwrite(FSP_FILE_SYSTEM *FileSystem,
                          PVOID FileContext, UINT32 FileAttributes,
                          BOOLEAN ReplaceFileAttributes, UINT64 AllocationSize,
                          FSP_FSCTL_FILE_INFO *FileInfo)
{
    (void)AllocationSize;
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;

    if (ctx->IsStatsFile)
        return STATUS_ACCESS_DENIED;

    if (ctx->IsTaskLog) {
        NTSTATUS st = AgyLogBeginOverwrite(fs, ctx, FileAttributes, ReplaceFileAttributes);
        if (!NT_SUCCESS(st))
            return st;
        return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
    }

    /* Normal non-log file: standard truncate */
    FILE_ALLOCATION_INFO allocInfo;
    allocInfo.AllocationSize.QuadPart = 0;
    if (!SetFileInformationByHandle(ctx->Handle, FileAllocationInfo,
                                    &allocInfo, sizeof(allocInfo)))
        return FspNtStatusFromWin32(GetLastError());

    if (FileAttributes != 0) {
        FILE_BASIC_INFO basicInfo;
        ZeroMemory(&basicInfo, sizeof(basicInfo));
        if (!ReplaceFileAttributes) {
            BY_HANDLE_FILE_INFORMATION cur;
            if (!GetFileInformationByHandle(ctx->Handle, &cur))
                return FspNtStatusFromWin32(GetLastError());
            FileAttributes |= cur.dwFileAttributes;
        }
        basicInfo.FileAttributes = FileAttributes;
        if (!SetFileInformationByHandle(ctx->Handle, FileBasicInfo, &basicInfo, sizeof(basicInfo)))
            return FspNtStatusFromWin32(GetLastError());
    }

    return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
}

static VOID Cleanup(FSP_FILE_SYSTEM *FileSystem,
                    PVOID FileContext, PWSTR FileName, ULONG Flags)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;

    if (!ctx || ctx->IsStatsFile)
        return;

    if (ctx->IsTaskLog) {
        NTSTATUS st = AgyLogCommitPendingTruncate(fs, ctx, TRUE);
        if (!NT_SUCCESS(st)) {
            FspServiceLog(EVENTLOG_ERROR_TYPE,
                          L"Failed to commit pending truncate for '%s' in Cleanup (status=0x%08X)",
                          ctx->RelPath ? ctx->RelPath : L"(unknown)", (unsigned)st);
        }
    }

    if (Flags & FspCleanupDelete) {
        FILE_DISPOSITION_INFO disp;
        disp.DeleteFile = TRUE;
        if (!SetFileInformationByHandle(ctx->Handle, FileDispositionInfo, &disp, sizeof(disp))) {
            FspServiceLog(EVENTLOG_WARNING_TYPE,
                          L"Failed to mark '%s' for delete in Cleanup (err=%lu)",
                          ctx->RelPath ? ctx->RelPath : L"(unknown)", GetLastError());
        }

        if (ctx->IsDirectory && fs->Config.HasOffload && FileName) {
            PWSTR offloadPath = NULL;
            if (NT_SUCCESS(AgyBuildTargetPathAlloc(fs, FileName, TRUE, &offloadPath))) {
                if (GetFileAttributesW(offloadPath) != INVALID_FILE_ATTRIBUTES) {
                    if (!RemoveDirectoryW(offloadPath)) {
                        DWORD err = GetLastError();
                        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                            FspServiceLog(EVENTLOG_WARNING_TYPE,
                                          L"Could not remove mirrored offload directory '%s' (err=%lu)",
                                          offloadPath, err);
                        }
                    }
                }
                free(offloadPath);
            }
        }
    }
}

static VOID Close(FSP_FILE_SYSTEM *FileSystem, PVOID FileContext)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    if (!ctx)
        return;

    if (ctx->IsTaskLog) {
        NTSTATUS st = AgyLogCommitPendingTruncate(fs, ctx, TRUE);
        if (!NT_SUCCESS(st)) {
            FspServiceLog(EVENTLOG_ERROR_TYPE,
                          L"Failed to commit pending truncate for '%s' in Close (status=0x%08X)",
                          ctx->RelPath ? ctx->RelPath : L"(unknown)", (unsigned)st);
        }
        AgyLogStateRelease(fs, ctx->LogState);
        ctx->LogState = NULL;
    }
    if (ctx->DirBuffer)
        FspFileSystemDeleteDirectoryBuffer(&ctx->DirBuffer);
    if (ctx->Handle != INVALID_HANDLE_VALUE && ctx->Handle != NULL)
        CloseHandle(ctx->Handle);
    free(ctx->RelPath);
    free(ctx);
}

static NTSTATUS Read(FSP_FILE_SYSTEM *FileSystem,
                     PVOID FileContext, PVOID Buffer, UINT64 Offset, ULONG Length,
                     PULONG PBytesTransferred)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    *PBytesTransferred = 0;

    if (ctx->IsStatsFile) {
        char text[1024];
        SIZE_T len = 0;
        AgyFormatStatsText(fs, text, sizeof(text), &len);
        if (Offset >= len)
            return STATUS_END_OF_FILE;
        SIZE_T avail = len - (SIZE_T)Offset;
        ULONG toCopy = (Length < avail) ? Length : (ULONG)avail;
        memcpy(Buffer, text + Offset, toCopy);
        *PBytesTransferred = toCopy;
        return STATUS_SUCCESS;
    }

    if (ctx->IsTaskLog && ctx->LogState) {
        AGY_LOG_STATE *st = ctx->LogState;
        EnterCriticalSection(&st->Lock);
        if (st->PendingTruncate) {
            if (Offset >= st->LogicalSize) {
                LeaveCriticalSection(&st->Lock);
                return STATUS_END_OF_FILE;
            }
            UINT64 avail = st->LogicalSize - Offset;
            if ((UINT64)Length > avail)
                Length = (ULONG)avail;
        }

        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof(ov));
        ov.Offset = (DWORD)(Offset & 0xFFFFFFFFULL);
        ov.OffsetHigh = (DWORD)(Offset >> 32);

        DWORD bytesRead = 0;
        if (!ReadFile(ctx->Handle, Buffer, Length, &bytesRead, &ov)) {
            DWORD err = GetLastError();
            LeaveCriticalSection(&st->Lock);
            if (err == ERROR_HANDLE_EOF)
                return STATUS_END_OF_FILE;
            return FspNtStatusFromWin32(err);
        }
        LeaveCriticalSection(&st->Lock);
        if (bytesRead == 0 && Length > 0)
            return STATUS_END_OF_FILE;
        *PBytesTransferred = bytesRead;
        return STATUS_SUCCESS;
    }

    OVERLAPPED ov;
    ZeroMemory(&ov, sizeof(ov));
    ov.Offset = (DWORD)(Offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = (DWORD)(Offset >> 32);

    DWORD bytesRead = 0;
    if (!ReadFile(ctx->Handle, Buffer, Length, &bytesRead, &ov)) {
        DWORD err = GetLastError();
        if (err == ERROR_HANDLE_EOF)
            return STATUS_END_OF_FILE;
        return FspNtStatusFromWin32(err);
    }
    if (bytesRead == 0 && Length > 0)
        return STATUS_END_OF_FILE;

    *PBytesTransferred = bytesRead;
    return STATUS_SUCCESS;
}

static NTSTATUS Write(FSP_FILE_SYSTEM *FileSystem,
                      PVOID FileContext, PVOID Buffer, UINT64 Offset, ULONG Length,
                      BOOLEAN WriteToEndOfFile, BOOLEAN ConstrainedIo,
                      PULONG PBytesTransferred, FSP_FSCTL_FILE_INFO *FileInfo)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    *PBytesTransferred = 0;

    if (ctx->IsStatsFile)
        return STATUS_ACCESS_DENIED;

    if (ctx->IsTaskLog) {
        UINT64 logicalSize = 0;
        NTSTATUS st = AgyLogWrite(fs, ctx, Buffer, Offset, Length,
                                  WriteToEndOfFile, ConstrainedIo,
                                  PBytesTransferred, &logicalSize);
        if (!NT_SUCCESS(st))
            return st;
        return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
    }

    UINT64 actualOffset = Offset;
    if (WriteToEndOfFile) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(ctx->Handle, &sz))
            return FspNtStatusFromWin32(GetLastError());
        actualOffset = (UINT64)sz.QuadPart;
    }

    if (ConstrainedIo) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(ctx->Handle, &sz))
            return FspNtStatusFromWin32(GetLastError());
        UINT64 curSize = (UINT64)sz.QuadPart;
        if (actualOffset >= curSize)
            return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
        if (actualOffset + Length > curSize)
            Length = (ULONG)(curSize - actualOffset);
    }

    OVERLAPPED ov;
    ZeroMemory(&ov, sizeof(ov));
    ov.Offset = (DWORD)(actualOffset & 0xFFFFFFFFULL);
    ov.OffsetHigh = (DWORD)(actualOffset >> 32);
    DWORD written = 0;
    if (!WriteFile(ctx->Handle, Buffer, Length, &written, &ov))
        return FspNtStatusFromWin32(GetLastError());
    *PBytesTransferred = written;

    return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
}

static NTSTATUS Flush(FSP_FILE_SYSTEM *FileSystem,
                      PVOID FileContext, FSP_FSCTL_FILE_INFO *FileInfo)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    if (!ctx)
        return STATUS_SUCCESS;
    if (ctx->IsStatsFile) {
        PopulateStatsFileInfo(fs, FileInfo);
        return STATUS_SUCCESS;
    }

    if (ctx->IsTaskLog) {
        NTSTATUS st = AgyLogCommitPendingTruncate(fs, ctx, TRUE);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (!FlushFileBuffers(ctx->Handle)) {
        DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED)
            return FspNtStatusFromWin32(err);
    }
    return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
}

static NTSTATUS GetFileInfo(FSP_FILE_SYSTEM *FileSystem,
                            PVOID FileContext, FSP_FSCTL_FILE_INFO *FileInfo)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;

    if (ctx->IsStatsFile) {
        PopulateStatsFileInfo(fs, FileInfo);
        return STATUS_SUCCESS;
    }
    return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
}

static NTSTATUS SetBasicInfo(FSP_FILE_SYSTEM *FileSystem,
                             PVOID FileContext, UINT32 FileAttributes,
                             UINT64 CreationTime, UINT64 LastAccessTime,
                             UINT64 LastWriteTime, UINT64 ChangeTime,
                             FSP_FSCTL_FILE_INFO *FileInfo)
{
    (void)FileSystem;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    if (ctx->IsStatsFile)
        return STATUS_ACCESS_DENIED;

    FILE_BASIC_INFO basicInfo;
    ZeroMemory(&basicInfo, sizeof(basicInfo));
    if (FileAttributes == INVALID_FILE_ATTRIBUTES)
        FileAttributes = 0;
    else if (FileAttributes == 0)
        FileAttributes = FILE_ATTRIBUTE_NORMAL;

    basicInfo.FileAttributes = FileAttributes;
    basicInfo.CreationTime.QuadPart   = (LONGLONG)CreationTime;
    basicInfo.LastAccessTime.QuadPart = (LONGLONG)LastAccessTime;
    basicInfo.LastWriteTime.QuadPart  = (LONGLONG)LastWriteTime;
    basicInfo.ChangeTime.QuadPart     = (LONGLONG)ChangeTime;

    if (!SetFileInformationByHandle(ctx->Handle, FileBasicInfo, &basicInfo, sizeof(basicInfo)))
        return FspNtStatusFromWin32(GetLastError());

    return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
}

static NTSTATUS SetFileSize(FSP_FILE_SYSTEM *FileSystem,
                            PVOID FileContext, UINT64 NewSize,
                            BOOLEAN SetAllocationSize,
                            FSP_FSCTL_FILE_INFO *FileInfo)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    if (ctx->IsStatsFile)
        return STATUS_ACCESS_DENIED;

    if (ctx->IsTaskLog) {
        NTSTATUS st = AgyLogSetFileSize(fs, ctx, NewSize, SetAllocationSize);
        if (!NT_SUCCESS(st))
            return st;
        return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
    }

    if (SetAllocationSize) {
        FILE_ALLOCATION_INFO allocInfo;
        allocInfo.AllocationSize.QuadPart = (LONGLONG)NewSize;
        if (!SetFileInformationByHandle(ctx->Handle, FileAllocationInfo,
                                        &allocInfo, sizeof(allocInfo)))
            return FspNtStatusFromWin32(GetLastError());
    } else {
        FILE_END_OF_FILE_INFO eofInfo;
        eofInfo.EndOfFile.QuadPart = (LONGLONG)NewSize;
        if (!SetFileInformationByHandle(ctx->Handle, FileEndOfFileInfo,
                                        &eofInfo, sizeof(eofInfo)))
            return FspNtStatusFromWin32(GetLastError());
    }

    return AgyGetFileInfoInternal(ctx->Handle, ctx, FileInfo);
}

static NTSTATUS CheckDirEmpty(PCWSTR DirPath)
{
    PWSTR pattern = NULL;
    NTSTATUS st = AgyJoinPathAlloc(DirPath, L"*", &pattern);
    if (!NT_SUCCESS(st))
        return st;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pattern, &fd);
    free(pattern);
    if (hFind == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return STATUS_SUCCESS;
        return FspNtStatusFromWin32(err);
    }

    st = STATUS_SUCCESS;
    do {
        if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
            st = STATUS_DIRECTORY_NOT_EMPTY;
            break;
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
    return st;
}

static NTSTATUS CanDelete(FSP_FILE_SYSTEM *FileSystem,
                          PVOID FileContext, PWSTR FileName)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    if (ctx->IsStatsFile)
        return STATUS_ACCESS_DENIED;

    if (ctx->IsDirectory && fs->Config.HasOffload && FileName) {
        PWSTR offloadPath = NULL;
        NTSTATUS st = AgyBuildTargetPathAlloc(fs, FileName, TRUE, &offloadPath);
        if (NT_SUCCESS(st)) {
            if (GetFileAttributesW(offloadPath) != INVALID_FILE_ATTRIBUTES) {
                st = CheckDirEmpty(offloadPath);
                if (!NT_SUCCESS(st)) {
                    free(offloadPath);
                    return st;
                }
            }
            free(offloadPath);
        }
    }

    FILE_DISPOSITION_INFO disp;
    disp.DeleteFile = TRUE;
    if (!SetFileInformationByHandle(ctx->Handle, FileDispositionInfo, &disp, sizeof(disp)))
        return FspNtStatusFromWin32(GetLastError());

    /* Reset disposition until Cleanup confirms FspCleanupDelete */
    disp.DeleteFile = FALSE;
    if (!SetFileInformationByHandle(ctx->Handle, FileDispositionInfo, &disp, sizeof(disp))) {
        FspServiceLog(EVENTLOG_ERROR_TYPE,
                      L"Failed to reset delete disposition for '%s' (err=%lu)",
                      ctx->RelPath ? ctx->RelPath : L"(unknown)", GetLastError());
    }
    return STATUS_SUCCESS;
}

static NTSTATUS Rename(FSP_FILE_SYSTEM *FileSystem,
                       PVOID FileContext, PWSTR FileName, PWSTR NewFileName,
                       BOOLEAN ReplaceIfExists)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;

    if (AgyIsStatsFilePath(FileName) || AgyIsStatsFilePath(NewFileName))
        return STATUS_ACCESS_DENIED;

    BOOL isDir = (ctx && ctx->IsDirectory);
    BOOL srcIsLog = (!isDir) && AgyIsTaskLogPath(FileName);
    BOOL dstIsLog = (!isDir) && AgyIsTaskLogPath(NewFileName);
    BOOL dstOnOffload = dstIsLog && fs->Config.HasOffload;
    BOOL srcOnOffload = FALSE;

    PWSTR srcPath = NULL;
    PWSTR dstPath = NULL;
    NTSTATUS st = ResolveExistingPathAlloc(fs, FileName, srcIsLog, &srcPath, &srcOnOffload);
    if (!NT_SUCCESS(st))
        return st;
    st = AgyBuildTargetPathAlloc(fs, NewFileName, dstOnOffload, &dstPath);
    if (!NT_SUCCESS(st)) {
        free(srcPath);
        return st;
    }

    if (dstOnOffload) {
        st = AgyEnsureParentDirs(fs, NewFileName, dstPath);
        if (!NT_SUCCESS(st)) {
            free(srcPath);
            free(dstPath);
            return st;
        }
    }

    DWORD flags = MOVEFILE_COPY_ALLOWED;
    if (ReplaceIfExists)
        flags |= MOVEFILE_REPLACE_EXISTING;

    if (isDir && fs->Config.HasOffload) {
        PWSTR offloadSrc = NULL;
        PWSTR offloadDst = NULL;
        BOOL hasOffloadSrc = FALSE;

        st = AgyBuildTargetPathAlloc(fs, FileName, TRUE, &offloadSrc);
        if (!NT_SUCCESS(st)) {
            free(srcPath);
            free(dstPath);
            return st;
        }
        if (GetFileAttributesW(offloadSrc) != INVALID_FILE_ATTRIBUTES) {
            hasOffloadSrc = TRUE;
            st = AgyBuildTargetPathAlloc(fs, NewFileName, TRUE, &offloadDst);
            if (!NT_SUCCESS(st)) {
                free(offloadSrc);
                free(srcPath);
                free(dstPath);
                return st;
            }
            st = AgyEnsureParentDirs(fs, NewFileName, offloadDst);
            if (!NT_SUCCESS(st)) {
                free(offloadDst);
                free(offloadSrc);
                free(srcPath);
                free(dstPath);
                return st;
            }
        }

        BOOL movedBacking = MoveFileExW(srcPath, dstPath, flags);
        if (!movedBacking) {
            st = FspNtStatusFromWin32(GetLastError());
            free(offloadDst);
            free(offloadSrc);
            free(srcPath);
            free(dstPath);
            return st;
        }

        if (hasOffloadSrc && !MoveFileExW(offloadSrc, offloadDst, flags)) {
            DWORD err = GetLastError();
            /* Roll back backing move to keep both trees aligned */
            MoveFileExW(dstPath, srcPath, MOVEFILE_COPY_ALLOWED);
            free(offloadDst);
            free(offloadSrc);
            free(srcPath);
            free(dstPath);
            return FspNtStatusFromWin32(err);
        }

        free(offloadDst);
        free(offloadSrc);
        if (ctx) {
            PWSTR newRel = AgyDupWideStr(NewFileName);
            if (newRel) {
                free(ctx->RelPath);
                ctx->RelPath = newRel;
                ctx->IsTasksDir = AgyIsTasksDirPath(NewFileName);
            }
        }
        free(srcPath);
        free(dstPath);
        return STATUS_SUCCESS;
    }

    /* Commit pending truncate before moving across files or roots */
    if (ctx && ctx->IsTaskLog) {
        st = AgyLogCommitPendingTruncate(fs, ctx, TRUE);
        if (!NT_SUCCESS(st)) {
            free(srcPath);
            free(dstPath);
            return st;
        }
    }

    BOOL crossRoot = (srcOnOffload != dstOnOffload);
    if (crossRoot && ctx && ctx->Handle != INVALID_HANDLE_VALUE && ctx->Handle != NULL) {
        CloseHandle(ctx->Handle);
        ctx->Handle = INVALID_HANDLE_VALUE;
    }

    if (!MoveFileExW(srcPath, dstPath, flags)) {
        st = FspNtStatusFromWin32(GetLastError());
        if (crossRoot && ctx) {
            ctx->Handle = CreateFileW(srcPath, ctx->OpenedAccess,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      NULL, OPEN_EXISTING, ctx->OpenedFlags, NULL);
        }
        free(srcPath);
        free(dstPath);
        return st;
    }

    if (ctx) {
        if (crossRoot) {
            DWORD reopenAccess = ctx->OpenedAccess;
            if (dstIsLog && (reopenAccess & (FILE_WRITE_DATA | GENERIC_WRITE | FILE_APPEND_DATA)))
                reopenAccess |= GENERIC_READ | FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES;
            HANDLE hNew = CreateFileW(dstPath, reopenAccess,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      NULL, OPEN_EXISTING, ctx->OpenedFlags, NULL);
            if (hNew == INVALID_HANDLE_VALUE && reopenAccess != ctx->OpenedAccess) {
                reopenAccess = ctx->OpenedAccess;
                hNew = CreateFileW(dstPath, reopenAccess,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING, ctx->OpenedFlags, NULL);
            }
            ctx->Handle = hNew;
            ctx->OpenedAccess = reopenAccess;
            ctx->CanRead = (reopenAccess & (GENERIC_READ | FILE_READ_DATA)) != 0;
        }

        PWSTR newRel = AgyDupWideStr(NewFileName);
        if (newRel) {
            free(ctx->RelPath);
            ctx->RelPath = newRel;
        }
        ctx->OnOffload = dstOnOffload;

        if (srcIsLog && dstIsLog) {
            AgyLogStateRename(fs, FileName, NewFileName);
        } else if (srcIsLog && !dstIsLog) {
            AgyLogStateRelease(fs, ctx->LogState);
            ctx->LogState = NULL;
            ctx->IsTaskLog = FALSE;
        } else if (!srcIsLog && dstIsLog) {
            ctx->IsTaskLog = TRUE;
            if (ctx->Handle != INVALID_HANDLE_VALUE)
                AgyLogStateAcquire(fs, NewFileName, ctx->Handle, &ctx->LogState);
        }
    }

    free(srcPath);
    free(dstPath);
    return STATUS_SUCCESS;
}

static NTSTATUS GetSecurity(FSP_FILE_SYSTEM *FileSystem,
                            PVOID FileContext,
                            PSECURITY_DESCRIPTOR SecurityDescriptor,
                            SIZE_T *PSecurityDescriptorSize)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;

    if (ctx->IsStatsFile) {
        PWSTR fullPath = NULL;
        NTSTATUS st = AgyEnsureExtendedPathAlloc(fs->Config.BackingDir, &fullPath);
        if (!NT_SUCCESS(st))
            return st;
        st = QueryFileSecurityHelper(fullPath, SecurityDescriptor, PSecurityDescriptorSize);
        free(fullPath);
        return st;
    }

    DWORD sdSize = (DWORD)*PSecurityDescriptorSize;
    SECURITY_INFORMATION info =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    if (!GetKernelObjectSecurity(ctx->Handle, info, SecurityDescriptor, sdSize, &sdSize)) {
        DWORD err = GetLastError();
        if (err == ERROR_INSUFFICIENT_BUFFER) {
            *PSecurityDescriptorSize = sdSize;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (err == ERROR_ACCESS_DENIED && ctx->RelPath) {
            /* Fallback to path-based query when handle lacked READ_CONTROL */
            PWSTR fullPath = NULL;
            NTSTATUS st = ResolveExistingPathAlloc(fs, ctx->RelPath, ctx->IsTaskLog, &fullPath, NULL);
            if (!NT_SUCCESS(st))
                return st;
            st = QueryFileSecurityHelper(fullPath, SecurityDescriptor, PSecurityDescriptorSize);
            free(fullPath);
            return st;
        }
        return FspNtStatusFromWin32(err);
    }
    *PSecurityDescriptorSize = sdSize;
    return STATUS_SUCCESS;
}

static NTSTATUS SetSecurity(FSP_FILE_SYSTEM *FileSystem,
                            PVOID FileContext,
                            SECURITY_INFORMATION SecurityInformation,
                            PSECURITY_DESCRIPTOR ModificationDescriptor)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    if (ctx->IsStatsFile)
        return STATUS_ACCESS_DENIED;

    if (!SetKernelObjectSecurity(ctx->Handle, SecurityInformation, ModificationDescriptor)) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED && ctx->RelPath) {
            PWSTR fullPath = NULL;
            NTSTATUS st = ResolveExistingPathAlloc(fs, ctx->RelPath, ctx->IsTaskLog, &fullPath, NULL);
            if (!NT_SUCCESS(st))
                return st;
            DWORD access = READ_CONTROL;
            if (SecurityInformation & (DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION))
                access |= WRITE_DAC;
            if (SecurityInformation & (OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION))
                access |= WRITE_OWNER;
            HANDLE hSec = CreateFileW(fullPath, access,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
            free(fullPath);
            if (hSec == INVALID_HANDLE_VALUE)
                return FspNtStatusFromWin32(GetLastError());
            st = STATUS_SUCCESS;
            if (!SetKernelObjectSecurity(hSec, SecurityInformation, ModificationDescriptor))
                st = FspNtStatusFromWin32(GetLastError());
            CloseHandle(hSec);
            return st;
        }
        return FspNtStatusFromWin32(err);
    }
    return STATUS_SUCCESS;
}

/* Simple dynamic array of seen filenames for deduplicating merged tasks/ listings */
typedef struct _NAME_SET {
    PWSTR *Items;
    SIZE_T Count;
    SIZE_T Cap;
} NAME_SET;

static BOOL NameSetContains(const NAME_SET *set, PCWSTR name)
{
    for (SIZE_T i = 0; i < set->Count; i++) {
        if (_wcsicmp(set->Items[i], name) == 0)
            return TRUE;
    }
    return FALSE;
}

static NTSTATUS NameSetAdd(NAME_SET *set, PCWSTR name)
{
    if (set->Count == set->Cap) {
        SIZE_T newCap = set->Cap ? set->Cap * 2 : 64;
        PWSTR *p = (PWSTR *)realloc(set->Items, newCap * sizeof(PWSTR));
        if (!p)
            return STATUS_INSUFFICIENT_RESOURCES;
        set->Items = p;
        set->Cap = newCap;
    }
    PWSTR copy = AgyDupWideStr(name);
    if (!copy)
        return STATUS_INSUFFICIENT_RESOURCES;
    set->Items[set->Count++] = copy;
    return STATUS_SUCCESS;
}

static VOID NameSetFree(NAME_SET *set)
{
    for (SIZE_T i = 0; i < set->Count; i++)
        free(set->Items[i]);
    free(set->Items);
    set->Items = NULL;
    set->Count = set->Cap = 0;
}

static NTSTATUS FillFromPhysicalDir(AGY_FS *Fs, PCWSTR DirRelPath, PCWSTR DirPath,
                                    PVOID *PDirBuffer, NAME_SET *Seen,
                                    BOOL SkipDots)
{
    PWSTR searchPath = NULL;
    NTSTATUS st = AgyJoinPathAlloc(DirPath, L"*", &searchPath);
    if (!NT_SUCCESS(st))
        return st;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(searchPath, &fd);
    free(searchPath);
    if (hFind == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return STATUS_SUCCESS;
        return FspNtStatusFromWin32(err);
    }

    union {
        FSP_FSCTL_DIR_INFO V;
        BYTE B[sizeof(FSP_FSCTL_DIR_INFO) + MAX_PATH * sizeof(WCHAR)];
    } dirInfoBuf;

    NTSTATUS status = STATUS_SUCCESS;
    do {
        if (SkipDots && (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0))
            continue;
        if (Seen && NameSetContains(Seen, fd.cFileName))
            continue;

        SIZE_T nameLen = wcslen(fd.cFileName);
        ZeroMemory(&dirInfoBuf.V, sizeof(dirInfoBuf.V));
        dirInfoBuf.V.Size = (UINT16)(sizeof(FSP_FSCTL_DIR_INFO) + nameLen * sizeof(WCHAR));
        dirInfoBuf.V.FileInfo.FileAttributes = fd.dwFileAttributes;
        dirInfoBuf.V.FileInfo.FileSize = ((UINT64)fd.nFileSizeHigh << 32) | (UINT64)fd.nFileSizeLow;

        /* Reflect active PendingTruncate logical size inside merged directory listings */
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && DirRelPath) {
            SIZE_T dirLen = wcslen(DirRelPath);
            SIZE_T childTotal = dirLen + 1 + nameLen + 1;
            PWSTR childRel = (PWSTR)malloc(childTotal * sizeof(WCHAR));
            if (childRel) {
                wmemcpy(childRel, DirRelPath, dirLen);
                SIZE_T pos = dirLen;
                if (pos == 0 || childRel[pos - 1] != L'\\')
                    childRel[pos++] = L'\\';
                wmemcpy(childRel + pos, fd.cFileName, nameLen);
                childRel[pos + nameLen] = L'\0';
                if (AgyIsTaskLogPath(childRel)) {
                    UINT64 logicalSize = 0;
                    if (AgyLogStateGetPendingSize(Fs, childRel, &logicalSize))
                        dirInfoBuf.V.FileInfo.FileSize = logicalSize;
                }
                free(childRel);
            }
        }

        dirInfoBuf.V.FileInfo.AllocationSize = (dirInfoBuf.V.FileInfo.FileSize + 4095ULL) & ~4095ULL;
        dirInfoBuf.V.FileInfo.CreationTime   = FileTimeToUint64(fd.ftCreationTime);
        dirInfoBuf.V.FileInfo.LastAccessTime = FileTimeToUint64(fd.ftLastAccessTime);
        dirInfoBuf.V.FileInfo.LastWriteTime  = FileTimeToUint64(fd.ftLastWriteTime);
        dirInfoBuf.V.FileInfo.ChangeTime     = dirInfoBuf.V.FileInfo.LastWriteTime;
        wmemcpy(dirInfoBuf.V.FileNameBuf, fd.cFileName, nameLen);

        if (!FspFileSystemFillDirectoryBuffer(PDirBuffer, &dirInfoBuf.V, &status))
            break;

        if (Seen) {
            NTSTATUS addSt = NameSetAdd(Seen, fd.cFileName);
            if (!NT_SUCCESS(addSt)) {
                status = addSt;
                break;
            }
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
    return status;
}

static NTSTATUS ReadDirectory(FSP_FILE_SYSTEM *FileSystem,
                              PVOID FileContext, PWSTR Pattern, PWSTR Marker,
                              PVOID Buffer, ULONG BufferLength,
                              PULONG PBytesTransferred)
{
    (void)Pattern; /* PassQueryDirectoryPattern=0: FSD performs NT wildcard filtering */
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    NTSTATUS status = STATUS_SUCCESS;

    if (FspFileSystemAcquireDirectoryBuffer(&ctx->DirBuffer, Marker == NULL, &status)) {
        PWSTR backingPath = NULL;
        status = AgyBuildTargetPathAlloc(fs, ctx->RelPath, FALSE, &backingPath);

        if (NT_SUCCESS(status)) {
            if (ctx->IsTasksDir && fs->Config.HasOffload) {
                /* Merged view: enumerate OffloadDir first (authoritative for new task-*.log), then BackingDir */
                NAME_SET seen = {0};
                PWSTR offloadPath = NULL;
                if (NT_SUCCESS(AgyBuildTargetPathAlloc(fs, ctx->RelPath, TRUE, &offloadPath))) {
                    status = FillFromPhysicalDir(fs, ctx->RelPath, offloadPath, &ctx->DirBuffer, &seen, TRUE);
                    free(offloadPath);
                }
                if (NT_SUCCESS(status)) {
                    status = FillFromPhysicalDir(fs, ctx->RelPath, backingPath, &ctx->DirBuffer, &seen, FALSE);
                }
                NameSetFree(&seen);
            } else {
                status = FillFromPhysicalDir(fs, ctx->RelPath, backingPath, &ctx->DirBuffer, NULL, FALSE);
            }
            free(backingPath);
        }
        FspFileSystemReleaseDirectoryBuffer(&ctx->DirBuffer);
    }

    if (!NT_SUCCESS(status))
        return status;

    FspFileSystemReadDirectoryBuffer(&ctx->DirBuffer, Marker, Buffer, BufferLength, PBytesTransferred);
    return STATUS_SUCCESS;
}

static VOID DispatcherStopped(FSP_FILE_SYSTEM *FileSystem, BOOLEAN Normally)
{
    FspFileSystemStopServiceIfNecessary(FileSystem, Normally);
}

FSP_FILE_SYSTEM_INTERFACE AgyFsInterface = {
    .GetVolumeInfo     = GetVolumeInfo,
    .GetSecurityByName = GetSecurityByName,
    .Create            = Create,
    .Open              = Open,
    .Overwrite         = Overwrite,
    .Cleanup           = Cleanup,
    .Close             = Close,
    .Read              = Read,
    .Write             = Write,
    .Flush             = Flush,
    .GetFileInfo       = GetFileInfo,
    .SetBasicInfo      = SetBasicInfo,
    .SetFileSize       = SetFileSize,
    .CanDelete         = CanDelete,
    .Rename            = Rename,
    .GetSecurity       = GetSecurity,
    .SetSecurity       = SetSecurity,
    .ReadDirectory     = ReadDirectory,
    .DispatcherStopped = DispatcherStopped,
};
