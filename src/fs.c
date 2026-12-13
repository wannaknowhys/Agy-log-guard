#include "agy_guard.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static PWSTR DupWideStr(PCWSTR s)
{
    if (!s)
        return NULL;
    SIZE_T n = wcslen(s) + 1;
    PWSTR out = (PWSTR)malloc(n * sizeof(WCHAR));
    if (out)
        wmemcpy(out, s, n);
    return out;
}

static UINT64 FileTimeToUint64(FILETIME ft)
{
    return ((UINT64)ft.dwHighDateTime << 32) | (UINT64)ft.dwLowDateTime;
}

static VOID PopulateFileInfoFromByHandle(const BY_HANDLE_FILE_INFORMATION *bh,
                                         const AGY_FILE_CONTEXT *Ctx,
                                         FSP_FSCTL_FILE_INFO *FileInfo)
{
    ZeroMemory(FileInfo, sizeof(*FileInfo));
    FileInfo->FileAttributes = bh->dwFileAttributes;
    FileInfo->ReparseTag = 0;
    FileInfo->FileSize = ((UINT64)bh->nFileSizeHigh << 32) | (UINT64)bh->nFileSizeLow;
    if (Ctx && Ctx->IsTaskLog && Ctx->PendingTruncate) {
        FileInfo->FileSize = Ctx->LogicalSize;
    }
    FileInfo->AllocationSize = (FileInfo->FileSize + 4095ULL) & ~4095ULL;
    FileInfo->CreationTime   = FileTimeToUint64(bh->ftCreationTime);
    FileInfo->LastAccessTime = FileTimeToUint64(bh->ftLastAccessTime);
    FileInfo->LastWriteTime  = FileTimeToUint64(bh->ftLastWriteTime);
    FileInfo->ChangeTime     = FileInfo->LastWriteTime;
    FileInfo->IndexNumber    = ((UINT64)bh->nFileIndexHigh << 32) | (UINT64)bh->nFileIndexLow;
    FileInfo->HardLinks      = 0;
}

NTSTATUS AgyGetFileInfoInternal(HANDLE Handle, const AGY_FILE_CONTEXT *Ctx,
                                FSP_FSCTL_FILE_INFO *FileInfo)
{
    if (Ctx && Ctx->IsStatsFile) {
        ZeroMemory(FileInfo, sizeof(*FileInfo));
        FileInfo->FileAttributes = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_NORMAL;
        /* Actual size is computed dynamically by caller when Fs is available */
        return STATUS_SUCCESS;
    }

    BY_HANDLE_FILE_INFORMATION bh;
    if (!GetFileInformationByHandle(Handle, &bh))
        return FspNtStatusFromWin32(GetLastError());

    PopulateFileInfoFromByHandle(&bh, Ctx, FileInfo);
    return STATUS_SUCCESS;
}

/*
 * Resolve existing path for read/open/stat:
 * For task-*.log when offload is enabled, prefer OffloadDir if it exists there,
 * otherwise fall back to BackingDir so pre-existing SSD logs remain readable.
 */
static NTSTATUS ResolveExistingPath(const AGY_FS *Fs, PCWSTR RelPath, BOOL IsTaskLog,
                                    PWSTR FullPath, SIZE_T Cap)
{
    if (IsTaskLog && Fs->Config.HasOffload) {
        NTSTATUS st = AgyBuildTargetPath(Fs, RelPath, TRUE, FullPath, Cap);
        if (NT_SUCCESS(st) && GetFileAttributesW(FullPath) != INVALID_FILE_ATTRIBUTES)
            return STATUS_SUCCESS;
    }
    return AgyBuildTargetPath(Fs, RelPath, FALSE, FullPath, Cap);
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
    WCHAR fullPath[MAX_PATH];

    if (AgyIsStatsFilePath(FileName)) {
        if (PFileAttributes)
            *PFileAttributes = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_NORMAL;
        if (PSecurityDescriptorSize) {
            /* Borrow backing root security descriptor so user processes can read it */
            DWORD sdSize = (DWORD)*PSecurityDescriptorSize;
            if (!GetFileSecurityW(fs->Config.BackingDir,
                                  OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                  SecurityDescriptor, sdSize, &sdSize)) {
                DWORD err = GetLastError();
                if (err == ERROR_INSUFFICIENT_BUFFER) {
                    *PSecurityDescriptorSize = sdSize;
                    return STATUS_BUFFER_OVERFLOW;
                }
                *PSecurityDescriptorSize = 0;
            } else {
                *PSecurityDescriptorSize = sdSize;
            }
        }
        return STATUS_SUCCESS;
    }

    BOOL isTaskLog = AgyIsTaskLogPath(FileName);
    NTSTATUS st = ResolveExistingPath(fs, FileName, isTaskLog, fullPath, MAX_PATH);
    if (!NT_SUCCESS(st))
        return st;

    DWORD attrs = GetFileAttributesW(fullPath);
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return FspNtStatusFromWin32(GetLastError());

    if (PFileAttributes)
        *PFileAttributes = attrs;

    if (PSecurityDescriptorSize) {
        DWORD sdSize = (DWORD)*PSecurityDescriptorSize;
        if (!GetFileSecurityW(fullPath,
                              OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              SecurityDescriptor, sdSize, &sdSize)) {
            DWORD err = GetLastError();
            if (err == ERROR_INSUFFICIENT_BUFFER) {
                *PSecurityDescriptorSize = sdSize;
                return STATUS_BUFFER_OVERFLOW;
            }
            return FspNtStatusFromWin32(err);
        }
        *PSecurityDescriptorSize = sdSize;
    }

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

    WCHAR fullPath[MAX_PATH];
    NTSTATUS st = AgyBuildTargetPath(fs, FileName, useOffload, fullPath, MAX_PATH);
    if (!NT_SUCCESS(st))
        return st;

    if (useOffload) {
        st = AgyEnsureParentDirs(fullPath);
        if (!NT_SUCCESS(st))
            return st;
    }

    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = SecurityDescriptor;
    sa.bInheritHandle = FALSE;

    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (CreateOptions & FILE_DELETE_ON_CLOSE)
        flags |= FILE_FLAG_DELETE_ON_CLOSE;

    if (isDir) {
        flags |= FILE_ATTRIBUTE_DIRECTORY;
        if (!CreateDirectoryW(fullPath, SecurityDescriptor ? &sa : NULL))
            return FspNtStatusFromWin32(GetLastError());
        HANDLE h = CreateFileW(fullPath,
                               FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY | DELETE | READ_CONTROL | WRITE_DAC,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            /* Fallback with minimal access if WRITE_DAC is denied */
            h = CreateFileW(fullPath,
                            FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY | DELETE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        }
        if (h == INVALID_HANDLE_VALUE)
            return FspNtStatusFromWin32(GetLastError());

        AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)calloc(1, sizeof(AGY_FILE_CONTEXT));
        if (!ctx) {
            CloseHandle(h);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ctx->Handle = h;
        ctx->IsDirectory = TRUE;
        ctx->IsTasksDir = AgyIsTasksDirPath(FileName);
        ctx->RelPath = DupWideStr(FileName);
        *PFileContext = ctx;
        return AgyGetFileInfoInternal(h, ctx, FileInfo);
    }

    /* Regular file: always include GENERIC_READ for task-*.log so prefix-diff can read disk */
    DWORD desiredAccess = GrantedAccess;
    if (isTaskLog)
        desiredAccess |= GENERIC_READ | GENERIC_WRITE;

    HANDLE h = CreateFileW(fullPath,
                           desiredAccess,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           SecurityDescriptor ? &sa : NULL,
                           CREATE_NEW,
                           (FileAttributes & ~FILE_ATTRIBUTE_DIRECTORY) | flags,
                           NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FspNtStatusFromWin32(GetLastError());

    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)calloc(1, sizeof(AGY_FILE_CONTEXT));
    if (!ctx) {
        CloseHandle(h);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->Handle = h;
    ctx->IsDirectory = FALSE;
    ctx->IsTaskLog = isTaskLog;
    ctx->RelPath = DupWideStr(FileName);
    *PFileContext = ctx;
    return AgyGetFileInfoInternal(h, ctx, FileInfo);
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
        ctx->Handle = INVALID_HANDLE_VALUE;
        ctx->IsStatsFile = TRUE;
        ctx->RelPath = DupWideStr(FileName);

        char tmp[1024];
        SIZE_T len = 0;
        AgyFormatStatsText(fs, tmp, sizeof(tmp), &len);
        ZeroMemory(FileInfo, sizeof(*FileInfo));
        FileInfo->FileAttributes = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_NORMAL;
        FileInfo->FileSize = len;
        FileInfo->AllocationSize = (len + 4095ULL) & ~4095ULL;

        *PFileContext = ctx;
        return STATUS_SUCCESS;
    }

    BOOL isTaskLog = AgyIsTaskLogPath(FileName);
    WCHAR fullPath[MAX_PATH];
    NTSTATUS st = ResolveExistingPath(fs, FileName, isTaskLog, fullPath, MAX_PATH);
    if (!NT_SUCCESS(st))
        return st;

    DWORD attrs = GetFileAttributesW(fullPath);
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return FspNtStatusFromWin32(GetLastError());

    BOOL isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (CreateOptions & FILE_DELETE_ON_CLOSE)
        flags |= FILE_FLAG_DELETE_ON_CLOSE;

    DWORD desiredAccess = GrantedAccess;
    if (!isDir && isTaskLog && (GrantedAccess & (FILE_WRITE_DATA | GENERIC_WRITE | FILE_APPEND_DATA))) {
        desiredAccess |= GENERIC_READ | FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES;
    }

    HANDLE h = CreateFileW(fullPath,
                           desiredAccess,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL,
                           OPEN_EXISTING,
                           flags,
                           NULL);
    if (h == INVALID_HANDLE_VALUE) {
        /* Fallback: retry with exact GrantedAccess if extra bits were rejected */
        h = CreateFileW(fullPath,
                        GrantedAccess,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL,
                        OPEN_EXISTING,
                        flags,
                        NULL);
        if (h == INVALID_HANDLE_VALUE)
            return FspNtStatusFromWin32(GetLastError());
    }

    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)calloc(1, sizeof(AGY_FILE_CONTEXT));
    if (!ctx) {
        CloseHandle(h);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->Handle = h;
    ctx->IsDirectory = isDir;
    ctx->IsTaskLog = (!isDir) && isTaskLog;
    ctx->IsTasksDir = isDir && AgyIsTasksDirPath(FileName);
    ctx->RelPath = DupWideStr(FileName);

    if (ctx->IsTaskLog) {
        LARGE_INTEGER sz;
        if (GetFileSizeEx(h, &sz)) {
            ctx->DiskSize = (UINT64)sz.QuadPart;
            ctx->LogicalSize = ctx->DiskSize;
        }
    }

    *PFileContext = ctx;
    return AgyGetFileInfoInternal(h, ctx, FileInfo);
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
            if (GetFileInformationByHandle(ctx->Handle, &cur))
                FileAttributes |= cur.dwFileAttributes;
        }
        basicInfo.FileAttributes = FileAttributes;
        SetFileInformationByHandle(ctx->Handle, FileBasicInfo, &basicInfo, sizeof(basicInfo));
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

    if (ctx->IsTaskLog && ctx->PendingTruncate) {
        AgyLogCommitPendingTruncate(fs, ctx);
    }

    if (Flags & FspCleanupDelete) {
        FILE_DISPOSITION_INFO disp;
        disp.DeleteFile = TRUE;
        SetFileInformationByHandle(ctx->Handle, FileDispositionInfo, &disp, sizeof(disp));

        /* If deleting a directory under offload mode, also try removing mirrored offload dir */
        if (ctx->IsDirectory && fs->Config.HasOffload && FileName) {
            WCHAR offloadPath[MAX_PATH];
            if (NT_SUCCESS(AgyBuildTargetPath(fs, FileName, TRUE, offloadPath, MAX_PATH))) {
                RemoveDirectoryW(offloadPath);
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

    if (ctx->IsTaskLog && ctx->PendingTruncate) {
        AgyLogCommitPendingTruncate(fs, ctx);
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

    UINT64 actualOffset = Offset;
    if (WriteToEndOfFile) {
        if (ctx->IsTaskLog && ctx->PendingTruncate) {
            actualOffset = ctx->LogicalSize;
        } else {
            LARGE_INTEGER sz;
            if (!GetFileSizeEx(ctx->Handle, &sz))
                return FspNtStatusFromWin32(GetLastError());
            actualOffset = (UINT64)sz.QuadPart;
        }
    }

    if (ConstrainedIo) {
        UINT64 curSize = ctx->IsTaskLog && ctx->PendingTruncate ? ctx->LogicalSize : 0;
        if (!(ctx->IsTaskLog && ctx->PendingTruncate)) {
            LARGE_INTEGER sz;
            if (!GetFileSizeEx(ctx->Handle, &sz))
                return FspNtStatusFromWin32(GetLastError());
            curSize = (UINT64)sz.QuadPart;
        }
        if (actualOffset >= curSize)
            return STATUS_SUCCESS;
        if (actualOffset + Length > curSize)
            Length = (ULONG)(curSize - actualOffset);
    }

    NTSTATUS st;
    if (ctx->IsTaskLog) {
        st = AgyLogWrite(fs, ctx, Buffer, actualOffset, Length, PBytesTransferred);
    } else {
        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof(ov));
        ov.Offset = (DWORD)(actualOffset & 0xFFFFFFFFULL);
        ov.OffsetHigh = (DWORD)(actualOffset >> 32);
        DWORD written = 0;
        if (!WriteFile(ctx->Handle, Buffer, Length, &written, &ov))
            return FspNtStatusFromWin32(GetLastError());
        *PBytesTransferred = written;
        st = STATUS_SUCCESS;
    }

    if (!NT_SUCCESS(st))
        return st;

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
        char text[1024];
        SIZE_T len = 0;
        AgyFormatStatsText(fs, text, sizeof(text), &len);
        ZeroMemory(FileInfo, sizeof(*FileInfo));
        FileInfo->FileAttributes = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_NORMAL;
        FileInfo->FileSize = len;
        return STATUS_SUCCESS;
    }

    if (ctx->IsTaskLog && ctx->PendingTruncate) {
        AgyLogCommitPendingTruncate(fs, ctx);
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
        char text[1024];
        SIZE_T len = 0;
        AgyFormatStatsText(fs, text, sizeof(text), &len);
        ZeroMemory(FileInfo, sizeof(*FileInfo));
        FileInfo->FileAttributes = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_NORMAL;
        FileInfo->FileSize = len;
        FileInfo->AllocationSize = (len + 4095ULL) & ~4095ULL;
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

static NTSTATUS CanDelete(FSP_FILE_SYSTEM *FileSystem,
                          PVOID FileContext, PWSTR FileName)
{
    (void)FileSystem;
    (void)FileName;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    if (ctx->IsStatsFile)
        return STATUS_ACCESS_DENIED;

    FILE_DISPOSITION_INFO disp;
    disp.DeleteFile = TRUE;
    if (!SetFileInformationByHandle(ctx->Handle, FileDispositionInfo, &disp, sizeof(disp)))
        return FspNtStatusFromWin32(GetLastError());

    /* Reset disposition until Cleanup confirms FspCleanupDelete */
    disp.DeleteFile = FALSE;
    SetFileInformationByHandle(ctx->Handle, FileDispositionInfo, &disp, sizeof(disp));
    return STATUS_SUCCESS;
}

static NTSTATUS Rename(FSP_FILE_SYSTEM *FileSystem,
                       PVOID FileContext, PWSTR FileName, PWSTR NewFileName,
                       BOOLEAN ReplaceIfExists)
{
    (void)FileContext;
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;

    if (AgyIsStatsFilePath(FileName) || AgyIsStatsFilePath(NewFileName))
        return STATUS_ACCESS_DENIED;

    BOOL srcIsLog = AgyIsTaskLogPath(FileName);
    BOOL dstIsLog = AgyIsTaskLogPath(NewFileName);

    WCHAR srcPath[MAX_PATH];
    WCHAR dstPath[MAX_PATH];
    NTSTATUS st = ResolveExistingPath(fs, FileName, srcIsLog, srcPath, MAX_PATH);
    if (!NT_SUCCESS(st))
        return st;
    st = AgyBuildTargetPath(fs, NewFileName, dstIsLog && fs->Config.HasOffload, dstPath, MAX_PATH);
    if (!NT_SUCCESS(st))
        return st;

    if (dstIsLog && fs->Config.HasOffload) {
        st = AgyEnsureParentDirs(dstPath);
        if (!NT_SUCCESS(st))
            return st;
    }

    DWORD flags = MOVEFILE_COPY_ALLOWED;
    if (ReplaceIfExists)
        flags |= MOVEFILE_REPLACE_EXISTING;

    if (!MoveFileExW(srcPath, dstPath, flags))
        return FspNtStatusFromWin32(GetLastError());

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
        DWORD sdSize = (DWORD)*PSecurityDescriptorSize;
        if (!GetFileSecurityW(fs->Config.BackingDir,
                              OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              SecurityDescriptor, sdSize, &sdSize)) {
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

    DWORD sdSize = (DWORD)*PSecurityDescriptorSize;
    if (!GetKernelObjectSecurity(ctx->Handle,
                                 OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                 SecurityDescriptor, sdSize, &sdSize)) {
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

static NTSTATUS SetSecurity(FSP_FILE_SYSTEM *FileSystem,
                            PVOID FileContext,
                            SECURITY_INFORMATION SecurityInformation,
                            PSECURITY_DESCRIPTOR ModificationDescriptor)
{
    (void)FileSystem;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    if (ctx->IsStatsFile)
        return STATUS_ACCESS_DENIED;

    if (!SetKernelObjectSecurity(ctx->Handle, SecurityInformation, ModificationDescriptor))
        return FspNtStatusFromWin32(GetLastError());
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

static VOID NameSetAdd(NAME_SET *set, PCWSTR name)
{
    if (set->Count == set->Cap) {
        SIZE_T newCap = set->Cap ? set->Cap * 2 : 64;
        PWSTR *p = (PWSTR *)realloc(set->Items, newCap * sizeof(PWSTR));
        if (!p)
            return;
        set->Items = p;
        set->Cap = newCap;
    }
    PWSTR copy = DupWideStr(name);
    if (copy)
        set->Items[set->Count++] = copy;
}

static VOID NameSetFree(NAME_SET *set)
{
    for (SIZE_T i = 0; i < set->Count; i++)
        free(set->Items[i]);
    free(set->Items);
    set->Items = NULL;
    set->Count = set->Cap = 0;
}

static NTSTATUS FillFromPhysicalDir(PCWSTR DirPath, PCWSTR Pattern,
                                    PVOID *PDirBuffer, NAME_SET *Seen,
                                    BOOL SkipDots)
{
    WCHAR searchPath[MAX_PATH];
    int n = _snwprintf(searchPath, MAX_PATH, L"%s\\%s", DirPath, Pattern ? Pattern : L"*");
    if (n <= 0 || n >= MAX_PATH)
        return STATUS_OBJECT_NAME_INVALID;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(searchPath, &fd);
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
        dirInfoBuf.V.FileInfo.AllocationSize = (dirInfoBuf.V.FileInfo.FileSize + 4095ULL) & ~4095ULL;
        dirInfoBuf.V.FileInfo.CreationTime   = FileTimeToUint64(fd.ftCreationTime);
        dirInfoBuf.V.FileInfo.LastAccessTime = FileTimeToUint64(fd.ftLastAccessTime);
        dirInfoBuf.V.FileInfo.LastWriteTime  = FileTimeToUint64(fd.ftLastWriteTime);
        dirInfoBuf.V.FileInfo.ChangeTime     = dirInfoBuf.V.FileInfo.LastWriteTime;
        wmemcpy(dirInfoBuf.V.FileNameBuf, fd.cFileName, nameLen);

        if (!FspFileSystemFillDirectoryBuffer(PDirBuffer, &dirInfoBuf.V, &status))
            break;

        if (Seen)
            NameSetAdd(Seen, fd.cFileName);
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
    return status;
}

static NTSTATUS ReadDirectory(FSP_FILE_SYSTEM *FileSystem,
                              PVOID FileContext, PWSTR Pattern, PWSTR Marker,
                              PVOID Buffer, ULONG BufferLength,
                              PULONG PBytesTransferred)
{
    AGY_FS *fs = (AGY_FS *)FileSystem->UserContext;
    AGY_FILE_CONTEXT *ctx = (AGY_FILE_CONTEXT *)FileContext;
    NTSTATUS status = STATUS_SUCCESS;

    if (FspFileSystemAcquireDirectoryBuffer(&ctx->DirBuffer, Marker == NULL, &status)) {
        WCHAR backingPath[MAX_PATH];
        status = AgyBuildTargetPath(fs, ctx->RelPath, FALSE, backingPath, MAX_PATH);

        if (NT_SUCCESS(status)) {
            if (ctx->IsTasksDir && fs->Config.HasOffload) {
                /* Merged view: enumerate OffloadDir first (authoritative for new task-*.log), then BackingDir */
                NAME_SET seen = {0};
                WCHAR offloadPath[MAX_PATH];
                if (NT_SUCCESS(AgyBuildTargetPath(fs, ctx->RelPath, TRUE, offloadPath, MAX_PATH))) {
                    status = FillFromPhysicalDir(offloadPath, Pattern, &ctx->DirBuffer, &seen, TRUE);
                }
                if (NT_SUCCESS(status)) {
                    status = FillFromPhysicalDir(backingPath, Pattern, &ctx->DirBuffer, &seen, FALSE);
                }
                NameSetFree(&seen);
            } else {
                status = FillFromPhysicalDir(backingPath, Pattern, &ctx->DirBuffer, NULL, FALSE);
            }
        }
        FspFileSystemReleaseDirectoryBuffer(&ctx->DirBuffer);
    }

    if (!NT_SUCCESS(status))
        return status;

    FspFileSystemReadDirectoryBuffer(&ctx->DirBuffer, Marker, Buffer, BufferLength, PBytesTransferred);
    return STATUS_SUCCESS;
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
};
