#include "agy_guard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

static BOOL EqualsInsensitiveN(PCWSTR a, PCWSTR b, SIZE_T n)
{
    for (SIZE_T i = 0; i < n; i++) {
        if (towlower(a[i]) != towlower(b[i]))
            return FALSE;
    }
    return TRUE;
}

PWSTR AgyDupWideStr(PCWSTR Src)
{
    if (!Src)
        return NULL;
    SIZE_T n = wcslen(Src) + 1;
    PWSTR out = (PWSTR)malloc(n * sizeof(WCHAR));
    if (out)
        wmemcpy(out, Src, n);
    return out;
}

VOID AgyStripTrailingSlash(PWSTR Path)
{
    if (!Path)
        return;
    SIZE_T minKeep = 3;
    if (wcsncmp(Path, L"\\\\?\\", 4) == 0) {
        if (wcslen(Path) >= 7 && Path[5] == L':' && (Path[6] == L'\\' || Path[6] == L'/'))
            minKeep = 7;
        else
            minKeep = 4;
    }
    SIZE_T len = wcslen(Path);
    while (len > minKeep && (Path[len - 1] == L'\\' || Path[len - 1] == L'/')) {
        Path[--len] = L'\0';
    }
}

BOOL AgyIsStatsFilePath(PCWSTR RelPath)
{
    if (!RelPath)
        return FALSE;
    return _wcsicmp(RelPath, AGY_STATS_VIRTUAL_PATH) == 0;
}

/*
 * Matches: \<conv_id>\.system_generated\tasks  (optional trailing slash)
 */
BOOL AgyIsTasksDirPath(PCWSTR RelPath)
{
    static const WCHAR kSuffix[] = L"\\.system_generated\\tasks";
    const SIZE_T suffixLen = (sizeof(kSuffix) / sizeof(WCHAR)) - 1;
    if (!RelPath)
        return FALSE;

    SIZE_T len = wcslen(RelPath);
    while (len > 1 && RelPath[len - 1] == L'\\')
        len--;

    if (len < suffixLen)
        return FALSE;

    return EqualsInsensitiveN(RelPath + (len - suffixLen), kSuffix, suffixLen);
}

/*
 * Matches: \<conv_id>\.system_generated\tasks\task-<digits>.log
 */
BOOL AgyIsTaskLogPath(PCWSTR RelPath)
{
    static const WCHAR kMarker[] = L"\\.system_generated\\tasks\\task-";
    const SIZE_T markerLen = (sizeof(kMarker) / sizeof(WCHAR)) - 1;
    if (!RelPath)
        return FALSE;

    SIZE_T len = wcslen(RelPath);
    if (len <= markerLen + 4)
        return FALSE;

    PCWSTR found = NULL;
    for (SIZE_T i = 0; i + markerLen <= len; i++) {
        if (EqualsInsensitiveN(RelPath + i, kMarker, markerLen))
            found = RelPath + i;
    }
    if (!found)
        return FALSE;

    PCWSTR digits = found + markerLen;
    if (!iswdigit(*digits))
        return FALSE;
    while (iswdigit(*digits))
        digits++;

    return _wcsicmp(digits, L".log") == 0;
}

/*
 * Adds the \\?\ (or \\?\UNC\) extended-length prefix when Path approaches or
 * exceeds MAX_PATH so Win32 APIs handle paths up to AGY_MAX_PATH_LEN.
 */
NTSTATUS AgyEnsureExtendedPathAlloc(PCWSTR Path, PWSTR *OutPath)
{
    if (!Path || !OutPath)
        return STATUS_INVALID_PARAMETER;
    *OutPath = NULL;

    SIZE_T len = wcslen(Path);
    if (len >= AGY_MAX_PATH_LEN)
        return STATUS_OBJECT_NAME_INVALID;

    /* Already extended-length or device namespace */
    if (wcsncmp(Path, L"\\\\?\\", 4) == 0 || wcsncmp(Path, L"\\\\.\\", 4) == 0) {
        PWSTR copy = AgyDupWideStr(Path);
        if (!copy)
            return STATUS_INSUFFICIENT_RESOURCES;
        *OutPath = copy;
        return STATUS_SUCCESS;
    }

    if (len < MAX_PATH - 12) {
        PWSTR copy = AgyDupWideStr(Path);
        if (!copy)
            return STATUS_INSUFFICIENT_RESOURCES;
        *OutPath = copy;
        return STATUS_SUCCESS;
    }

    BOOL isUnc = (len >= 2 && Path[0] == L'\\' && Path[1] == L'\\');
    PCWSTR prefix = isUnc ? L"\\\\?\\UNC\\" : L"\\\\?\\";
    SIZE_T prefixLen = wcslen(prefix);
    SIZE_T bodyOffset = isUnc ? 2 : 0;
    SIZE_T bodyLen = len - bodyOffset;
    SIZE_T total = prefixLen + bodyLen + 1;

    if (total > AGY_MAX_PATH_LEN)
        return STATUS_OBJECT_NAME_INVALID;

    PWSTR out = (PWSTR)malloc(total * sizeof(WCHAR));
    if (!out)
        return STATUS_INSUFFICIENT_RESOURCES;

    wmemcpy(out, prefix, prefixLen);
    wmemcpy(out + prefixLen, Path + bodyOffset, bodyLen);
    out[prefixLen + bodyLen] = L'\0';
    *OutPath = out;
    return STATUS_SUCCESS;
}

NTSTATUS AgyJoinPathAlloc(PCWSTR BaseDir, PCWSTR RelPath, PWSTR *OutPath)
{
    if (!BaseDir || !OutPath)
        return STATUS_INVALID_PARAMETER;
    *OutPath = NULL;

    SIZE_T baseLen = wcslen(BaseDir);
    SIZE_T relLen = RelPath ? wcslen(RelPath) : 0;

    while (baseLen > 0 && BaseDir[baseLen - 1] == L'\\')
        baseLen--;
    while (relLen > 0 && RelPath[0] == L'\\') {
        RelPath++;
        relLen--;
    }

    BOOL needSlash = (relLen > 0);
    SIZE_T total = baseLen + (needSlash ? 1 : 0) + relLen + 1;
    if (total > AGY_MAX_PATH_LEN)
        return STATUS_OBJECT_NAME_INVALID;

    PWSTR raw = (PWSTR)malloc(total * sizeof(WCHAR));
    if (!raw)
        return STATUS_INSUFFICIENT_RESOURCES;

    wmemcpy(raw, BaseDir, baseLen);
    SIZE_T pos = baseLen;
    if (needSlash)
        raw[pos++] = L'\\';
    if (relLen > 0) {
        wmemcpy(raw + pos, RelPath, relLen);
        pos += relLen;
    }
    raw[pos] = L'\0';

    /* Normalize forward slashes only before deciding whether to prepend \\?\ */
    for (SIZE_T i = 0; i < pos; i++) {
        if (raw[i] == L'/')
            raw[i] = L'\\';
    }

    NTSTATUS st = AgyEnsureExtendedPathAlloc(raw, OutPath);
    free(raw);
    return st;
}

NTSTATUS AgyBuildTargetPathAlloc(const AGY_FS *Fs, PCWSTR RelPath, BOOL UseOffload,
                                 PWSTR *OutPath)
{
    PCWSTR base = (UseOffload && Fs->Config.HasOffload) ? Fs->Config.OffloadDir
                                                        : Fs->Config.BackingDir;
    return AgyJoinPathAlloc(base, RelPath, OutPath);
}

/*
 * Apply security descriptor from matching BackingDir path (or BackingDir root)
 * to a newly created OffloadDir directory so ownership/ACLs stay aligned.
 * Best-effort only when caller explicitly holds or matches privileges; failures
 * are logged only if the directory already exists or SD cannot be queried.
 */
static VOID ApplyMirroredDirSecurity(const AGY_FS *Fs, PCWSTR OffloadDirPath, PCWSTR BackingRelDir)
{
    PWSTR srcDir = NULL;
    if (!NT_SUCCESS(AgyJoinPathAlloc(Fs->Config.BackingDir, BackingRelDir, &srcDir)))
        return;

    DWORD srcAttrs = GetFileAttributesW(srcDir);
    if (srcAttrs == INVALID_FILE_ATTRIBUTES || !(srcAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
        free(srcDir);
        if (!NT_SUCCESS(AgyEnsureExtendedPathAlloc(Fs->Config.BackingDir, &srcDir)))
            return;
    }

    DWORD needed = 0;
    SECURITY_INFORMATION reqInfo =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    GetFileSecurityW(srcDir, reqInfo, NULL, 0, &needed);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed == 0) {
        free(srcDir);
        return;
    }

    PSECURITY_DESCRIPTOR sd = (PSECURITY_DESCRIPTOR)malloc(needed);
    if (!sd) {
        free(srcDir);
        return;
    }

    if (GetFileSecurityW(srcDir, reqInfo, sd, needed, &needed)) {
        HANDLE hDir = CreateFileW(OffloadDirPath,
                                  READ_CONTROL | WRITE_DAC | WRITE_OWNER,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  NULL, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (hDir != INVALID_HANDLE_VALUE) {
            SECURITY_INFORMATION setInfo = AgyGetSecurityInfoFlags(sd);
            if (setInfo != 0 && !SetKernelObjectSecurity(hDir, setInfo, sd)) {
                /* Avoid failing offload creation when running unprivileged in tests */
                if (Fs->HasRestorePrivilege) {
                    FspServiceLog(EVENTLOG_WARNING_TYPE,
                                  L"Failed to mirror security descriptor to offload dir '%s' (err=%lu)",
                                  OffloadDirPath, GetLastError());
                }
            }
            CloseHandle(hDir);
        }
    }

    free(sd);
    free(srcDir);
}

NTSTATUS AgyEnsureParentDirs(const AGY_FS *Fs, PCWSTR RelPath, PCWSTR FullFilePath)
{
    PWSTR tmp = AgyDupWideStr(FullFilePath);
    if (!tmp)
        return STATUS_INSUFFICIENT_RESOURCES;

    PWSTR lastSlash = wcsrchr(tmp, L'\\');
    if (!lastSlash) {
        free(tmp);
        return STATUS_SUCCESS;
    }
    *lastSlash = L'\0';

    /* Advance past extended-length, UNC, or drive prefix */
    PWSTR p = tmp;
    if (wcsncmp(tmp, L"\\\\?\\UNC\\", 8) == 0) {
        p = tmp + 8;
        /* Skip server\share */
        for (int seg = 0; seg < 2 && *p; seg++) {
            while (*p && *p != L'\\')
                p++;
            if (*p == L'\\')
                p++;
        }
    } else if (wcsncmp(tmp, L"\\\\?\\", 4) == 0) {
        p = tmp + 4;
        if (p[0] && p[1] == L':' && p[2] == L'\\')
            p += 3;
    } else if (tmp[0] && tmp[1] == L':' && tmp[2] == L'\\') {
        p = tmp + 3;
    } else if (tmp[0] == L'\\' && tmp[1] == L'\\') {
        p = tmp + 2;
        for (int seg = 0; seg < 2 && *p; seg++) {
            while (*p && *p != L'\\')
                p++;
            if (*p == L'\\')
                p++;
        }
    }

    /* Also track matching relative directory prefix for ACL mirroring */
    PWSTR relDir = AgyDupWideStr(RelPath ? RelPath : L"");
    if (relDir) {
        PWSTR relLast = wcsrchr(relDir, L'\\');
        if (relLast)
            *relLast = L'\0';
        else
            relDir[0] = L'\0';
    }

    NTSTATUS status = STATUS_SUCCESS;
    PWSTR curRel = relDir ? AgyDupWideStr(relDir) : NULL;
    SIZE_T baseLen = (SIZE_T)(p - tmp);
    /* Calculate where the relative portion starts inside tmp for per-level ACL mirroring */
    SIZE_T relStart = 0;
    if (Fs && Fs->Config.HasOffload && Fs->Config.OffloadDir) {
        PWSTR extOff = NULL;
        if (NT_SUCCESS(AgyEnsureExtendedPathAlloc(Fs->Config.OffloadDir, &extOff))) {
            relStart = wcslen(extOff);
            if (wcsncmp(tmp, L"\\\\?\\UNC\\", 8) == 0 && wcsncmp(extOff, L"\\\\?\\UNC\\", 8) != 0)
                relStart += 6; /* "\\server" -> "\\?\UNC\server" */
            else if (wcsncmp(tmp, L"\\\\?\\", 4) == 0 && wcsncmp(extOff, L"\\\\?\\", 4) != 0)
                relStart += 4; /* "X:\" -> "\\?\X:\" */
            free(extOff);
        }
        SIZE_T tmpLen = wcslen(tmp);
        if (relStart > 0 && relStart < tmpLen && tmp[relStart] == L'\\')
            relStart++;
    }
    (void)baseLen;

    for (; *p; p++) {
        if (*p == L'\\') {
            *p = L'\0';
            if (!CreateDirectoryW(tmp, NULL)) {
                DWORD err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS) {
                    status = FspNtStatusFromWin32(err);
                    *p = L'\\';
                    break;
                }
            } else if (Fs && Fs->Config.HasOffload) {
                PCWSTR levelRel = (relStart > 0 && (SIZE_T)(p - tmp) >= relStart) ? (tmp + relStart) : (curRel ? curRel : L"");
                ApplyMirroredDirSecurity(Fs, tmp, levelRel);
            }
            *p = L'\\';
        }
    }

    if (NT_SUCCESS(status) && tmp[0] != L'\0') {
        if (!CreateDirectoryW(tmp, NULL)) {
            DWORD err = GetLastError();
            if (err != ERROR_ALREADY_EXISTS)
                status = FspNtStatusFromWin32(err);
        } else if (Fs && Fs->Config.HasOffload) {
            ApplyMirroredDirSecurity(Fs, tmp, curRel ? curRel : L"");
        }
    }

    free(curRel);
    free(relDir);
    free(tmp);
    return status;
}

static NTSTATUS WriteAtOffset(HANDLE Handle, UINT64 Offset, const BYTE *Buf,
                              ULONG Length, PULONG OutWritten)
{
    OVERLAPPED ov;
    ZeroMemory(&ov, sizeof(ov));
    ov.Offset = (DWORD)(Offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = (DWORD)(Offset >> 32);

    DWORD written = 0;
    if (!WriteFile(Handle, Buf, Length, &written, &ov))
        return FspNtStatusFromWin32(GetLastError());

    if (OutWritten)
        *OutWritten = written;
    return STATUS_SUCCESS;
}

static NTSTATUS ReadAtOffset(HANDLE Handle, UINT64 Offset, BYTE *Buf,
                             ULONG Length, PULONG OutRead)
{
    OVERLAPPED ov;
    ZeroMemory(&ov, sizeof(ov));
    ov.Offset = (DWORD)(Offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = (DWORD)(Offset >> 32);

    DWORD bytesRead = 0;
    if (!ReadFile(Handle, Buf, Length, &bytesRead, &ov)) {
        DWORD err = GetLastError();
        if (err == ERROR_HANDLE_EOF) {
            if (OutRead)
                *OutRead = 0;
            return STATUS_SUCCESS;
        }
        return FspNtStatusFromWin32(err);
    }

    if (OutRead)
        *OutRead = bytesRead;
    return STATUS_SUCCESS;
}

static NTSTATUS ZeroFillGap(AGY_FS *Fs, HANDLE Handle, UINT64 StartOff, UINT64 EndOff)
{
    if (EndOff <= StartOff)
        return STATUS_SUCCESS;

    BYTE *zeroBuf = (BYTE *)calloc(1, AGY_CMP_CHUNK_SIZE);
    if (!zeroBuf)
        return STATUS_INSUFFICIENT_RESOURCES;

    NTSTATUS status = STATUS_SUCCESS;
    UINT64 cur = StartOff;
    while (cur < EndOff) {
        UINT64 rem64 = EndOff - cur;
        ULONG chunk = (rem64 > AGY_CMP_CHUNK_SIZE) ? AGY_CMP_CHUNK_SIZE : (ULONG)rem64;
        ULONG written = 0;
        status = WriteAtOffset(Handle, cur, zeroBuf, chunk, &written);
        if (!NT_SUCCESS(status))
            break;
        if (written == 0) {
            status = STATUS_UNSUCCESSFUL;
            break;
        }
        InterlockedAdd64(&Fs->Stats.ActualDiskWriteBytes, (LONG64)written);
        cur += written;
    }

    free(zeroBuf);
    return status;
}

/* ---------------- Shared AGY_LOG_STATE Table ---------------- */

NTSTATUS AgyLogStateAcquire(AGY_FS *Fs, PCWSTR RelPath, HANDLE Handle, AGY_LOG_STATE **OutState)
{
    *OutState = NULL;
    if (!RelPath)
        return STATUS_INVALID_PARAMETER;

    EnterCriticalSection(&Fs->LogTableLock);
    for (AGY_LOG_STATE *cur = Fs->LogTableHead; cur; cur = cur->Next) {
        if (_wcsicmp(cur->RelPath, RelPath) == 0) {
            cur->RefCount++;
            *OutState = cur;
            LeaveCriticalSection(&Fs->LogTableLock);
            return STATUS_SUCCESS;
        }
    }

    AGY_LOG_STATE *st = (AGY_LOG_STATE *)calloc(1, sizeof(AGY_LOG_STATE));
    if (!st) {
        LeaveCriticalSection(&Fs->LogTableLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    st->RelPath = AgyDupWideStr(RelPath);
    if (!st->RelPath) {
        free(st);
        LeaveCriticalSection(&Fs->LogTableLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    InitializeCriticalSection(&st->Lock);
    st->RefCount = 1;

    if (Handle != INVALID_HANDLE_VALUE && Handle != NULL) {
        LARGE_INTEGER sz;
        if (GetFileSizeEx(Handle, &sz)) {
            st->DiskSize = (UINT64)sz.QuadPart;
            st->LogicalSize = st->DiskSize;
        }
    }

    st->Next = Fs->LogTableHead;
    Fs->LogTableHead = st;
    *OutState = st;
    LeaveCriticalSection(&Fs->LogTableLock);
    return STATUS_SUCCESS;
}

VOID AgyLogStateRelease(AGY_FS *Fs, AGY_LOG_STATE *State)
{
    if (!State)
        return;

    BOOL shouldFree = FALSE;
    EnterCriticalSection(&Fs->LogTableLock);
    State->RefCount--;
    if (State->RefCount == 0) {
        AGY_LOG_STATE **pp = &Fs->LogTableHead;
        while (*pp) {
            if (*pp == State) {
                *pp = State->Next;
                shouldFree = TRUE;
                break;
            }
            pp = &(*pp)->Next;
        }
    }
    LeaveCriticalSection(&Fs->LogTableLock);

    if (shouldFree) {
        DeleteCriticalSection(&State->Lock);
        free(State->RelPath);
        free(State);
    }
}

VOID AgyLogStateRename(AGY_FS *Fs, PCWSTR OldRelPath, PCWSTR NewRelPath)
{
    if (!OldRelPath || !NewRelPath)
        return;

    EnterCriticalSection(&Fs->LogTableLock);
    for (AGY_LOG_STATE *cur = Fs->LogTableHead; cur; cur = cur->Next) {
        if (_wcsicmp(cur->RelPath, OldRelPath) == 0) {
            PWSTR dup = AgyDupWideStr(NewRelPath);
            if (dup) {
                free(cur->RelPath);
                cur->RelPath = dup;
            }
            break;
        }
    }
    LeaveCriticalSection(&Fs->LogTableLock);
}

BOOL AgyLogStateGetPendingSize(AGY_FS *Fs, PCWSTR RelPath, UINT64 *OutLogicalSize)
{
    BOOL found = FALSE;
    EnterCriticalSection(&Fs->LogTableLock);
    for (AGY_LOG_STATE *cur = Fs->LogTableHead; cur; cur = cur->Next) {
        if (_wcsicmp(cur->RelPath, RelPath) == 0) {
            EnterCriticalSection(&cur->Lock);
            if (cur->PendingTruncate) {
                *OutLogicalSize = cur->LogicalSize;
                found = TRUE;
            }
            LeaveCriticalSection(&cur->Lock);
            break;
        }
    }
    LeaveCriticalSection(&Fs->LogTableLock);
    return found;
}

/* ---------------- Prefix-Diff Engine ---------------- */

NTSTATUS AgyLogBeginOverwrite(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                              UINT32 FileAttributes, BOOLEAN ReplaceFileAttributes)
{
    if (FileAttributes != 0) {
        FILE_BASIC_INFO basicInfo;
        ZeroMemory(&basicInfo, sizeof(basicInfo));
        if (!ReplaceFileAttributes) {
            BY_HANDLE_FILE_INFORMATION cur;
            if (!GetFileInformationByHandle(Ctx->Handle, &cur))
                return FspNtStatusFromWin32(GetLastError());
            FileAttributes |= cur.dwFileAttributes;
        }
        basicInfo.FileAttributes = FileAttributes;
        if (!SetFileInformationByHandle(Ctx->Handle, FileBasicInfo, &basicInfo, sizeof(basicInfo)))
            return FspNtStatusFromWin32(GetLastError());
    }

    AGY_LOG_STATE *st = Ctx->LogState;
    EnterCriticalSection(&st->Lock);

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(Ctx->Handle, &sz)) {
        DWORD err = GetLastError();
        LeaveCriticalSection(&st->Lock);
        return FspNtStatusFromWin32(err);
    }

    st->DiskSize = (UINT64)sz.QuadPart;
    st->PendingTruncate = TRUE;
    st->PrefixDiverged = FALSE;
    st->LogicalSize = 0;
    st->HighWaterWrite = 0;
    st->TruncateOwner = Ctx;

    LeaveCriticalSection(&st->Lock);
    InterlockedIncrement64(&Fs->Stats.OverwritesIntercepted);
    return STATUS_SUCCESS;
}

NTSTATUS AgyLogSetFileSize(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                           UINT64 NewSize, BOOLEAN SetAllocationSize)
{
    AGY_LOG_STATE *st = Ctx->LogState;
    EnterCriticalSection(&st->Lock);

    /* Intercept truncation to 0 on task-*.log so full-file rewrites can be prefix-diffed. */
    if (!SetAllocationSize && NewSize == 0) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(Ctx->Handle, &sz)) {
            DWORD err = GetLastError();
            LeaveCriticalSection(&st->Lock);
            return FspNtStatusFromWin32(err);
        }
        if (sz.QuadPart > 0) {
            st->DiskSize = (UINT64)sz.QuadPart;
            st->PendingTruncate = TRUE;
            st->PrefixDiverged = FALSE;
            st->LogicalSize = 0;
            st->HighWaterWrite = 0;
            st->TruncateOwner = Ctx;
            LeaveCriticalSection(&st->Lock);
            InterlockedIncrement64(&Fs->Stats.OverwritesIntercepted);
            return STATUS_SUCCESS;
        }
    }

    if (SetAllocationSize) {
        if (st->PendingTruncate && NewSize <= st->DiskSize) {
            LeaveCriticalSection(&st->Lock);
            return STATUS_SUCCESS;
        }
        FILE_ALLOCATION_INFO allocInfo;
        allocInfo.AllocationSize.QuadPart = (LONGLONG)NewSize;
        if (!SetFileInformationByHandle(Ctx->Handle, FileAllocationInfo,
                                        &allocInfo, sizeof(allocInfo))) {
            DWORD err = GetLastError();
            LeaveCriticalSection(&st->Lock);
            return FspNtStatusFromWin32(err);
        }
        LeaveCriticalSection(&st->Lock);
        return STATUS_SUCCESS;
    }

    /*
     * Non-zero EndOfFile during PendingTruncate: zero-fill any gap between
     * HighWaterWrite and min(NewSize, DiskSize) before committing EOF so stale
     * pre-truncate bytes are never exposed.
     */
    if (st->PendingTruncate && NewSize > st->HighWaterWrite) {
        UINT64 fillEnd = (NewSize < st->DiskSize) ? NewSize : st->DiskSize;
        NTSTATUS zst = ZeroFillGap(Fs, Ctx->Handle, st->HighWaterWrite, fillEnd);
        if (!NT_SUCCESS(zst)) {
            LeaveCriticalSection(&st->Lock);
            return zst;
        }
    }

    FILE_END_OF_FILE_INFO eofInfo;
    eofInfo.EndOfFile.QuadPart = (LONGLONG)NewSize;
    if (!SetFileInformationByHandle(Ctx->Handle, FileEndOfFileInfo,
                                    &eofInfo, sizeof(eofInfo))) {
        DWORD err = GetLastError();
        LeaveCriticalSection(&st->Lock);
        return FspNtStatusFromWin32(err);
    }

    st->DiskSize = NewSize;
    st->LogicalSize = NewSize;
    st->HighWaterWrite = NewSize;
    st->PendingTruncate = FALSE;
    st->TruncateOwner = NULL;
    LeaveCriticalSection(&st->Lock);
    return STATUS_SUCCESS;
}

NTSTATUS AgyLogWrite(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                     PVOID Buffer, UINT64 Offset, ULONG Length,
                     BOOLEAN WriteToEndOfFile, BOOLEAN ConstrainedIo,
                     PULONG PBytesTransferred, UINT64 *OutLogicalSize)
{
    *PBytesTransferred = 0;
    AGY_LOG_STATE *st = Ctx->LogState;
    EnterCriticalSection(&st->Lock);

    UINT64 actualOffset = Offset;
    if (WriteToEndOfFile) {
        if (st->PendingTruncate) {
            actualOffset = st->LogicalSize;
        } else {
            LARGE_INTEGER sz;
            if (!GetFileSizeEx(Ctx->Handle, &sz)) {
                DWORD err = GetLastError();
                LeaveCriticalSection(&st->Lock);
                return FspNtStatusFromWin32(err);
            }
            actualOffset = (UINT64)sz.QuadPart;
        }
    }

    if (ConstrainedIo) {
        UINT64 curSize = st->LogicalSize;
        if (!st->PendingTruncate) {
            LARGE_INTEGER sz;
            if (!GetFileSizeEx(Ctx->Handle, &sz)) {
                DWORD err = GetLastError();
                LeaveCriticalSection(&st->Lock);
                return FspNtStatusFromWin32(err);
            }
            curSize = (UINT64)sz.QuadPart;
        }
        if (actualOffset >= curSize) {
            if (OutLogicalSize)
                *OutLogicalSize = curSize;
            LeaveCriticalSection(&st->Lock);
            return STATUS_SUCCESS;
        }
        if (actualOffset + Length > curSize)
            Length = (ULONG)(curSize - actualOffset);
    }

    if (Length == 0) {
        if (OutLogicalSize)
            *OutLogicalSize = st->PendingTruncate ? st->LogicalSize : st->DiskSize;
        LeaveCriticalSection(&st->Lock);
        return STATUS_SUCCESS;
    }

    const BYTE *src = (const BYTE *)Buffer;
    InterlockedAdd64(&Fs->Stats.LogicalWriteBytes, (LONG64)Length);

    if (!st->PendingTruncate) {
        ULONG written = 0;
        NTSTATUS wst = WriteAtOffset(Ctx->Handle, actualOffset, src, Length, &written);
        if (!NT_SUCCESS(wst)) {
            LeaveCriticalSection(&st->Lock);
            return wst;
        }
        InterlockedAdd64(&Fs->Stats.ActualDiskWriteBytes, (LONG64)written);
        if (actualOffset + written > st->DiskSize)
            st->DiskSize = actualOffset + written;
        if (actualOffset + written > st->LogicalSize)
            st->LogicalSize = actualOffset + written;
        if (OutLogicalSize)
            *OutLogicalSize = st->LogicalSize;
        *PBytesTransferred = written;
        LeaveCriticalSection(&st->Lock);
        return STATUS_SUCCESS;
    }

    /*
     * Zero-fill sparse gaps inside [HighWaterWrite, min(actualOffset, DiskSize))
     * so non-sequential writes after a deferred truncate never leak stale bytes.
     */
    if (actualOffset > st->HighWaterWrite) {
        UINT64 fillEnd = (actualOffset < st->DiskSize) ? actualOffset : st->DiskSize;
        NTSTATUS zst = ZeroFillGap(Fs, Ctx->Handle, st->HighWaterWrite, fillEnd);
        if (!NT_SUCCESS(zst)) {
            LeaveCriticalSection(&st->Lock);
            return zst;
        }
    }

    UINT64 curOff = actualOffset;
    ULONG remaining = Length;
    const BYTE *curSrc = src;

    if (curOff < st->DiskSize) {
        UINT64 overlap64 = st->DiskSize - curOff;
        ULONG overlap = (overlap64 > remaining) ? remaining : (ULONG)overlap64;

        if (!Ctx->CanRead) {
            /* Handle lacks read permission: write directly instead of failing prefix read */
            ULONG written = 0;
            NTSTATUS wst = WriteAtOffset(Ctx->Handle, curOff, curSrc, overlap, &written);
            if (!NT_SUCCESS(wst)) {
                LeaveCriticalSection(&st->Lock);
                return wst;
            }
            InterlockedAdd64(&Fs->Stats.ActualDiskWriteBytes, (LONG64)written);
            if (!st->PrefixDiverged) {
                st->PrefixDiverged = TRUE;
                InterlockedIncrement64(&Fs->Stats.FallbackRewrites);
            }
            curOff += written;
            curSrc += written;
            remaining -= written;
            if (written < overlap) {
                if (curOff > st->HighWaterWrite)
                    st->HighWaterWrite = curOff;
                st->LogicalSize = st->HighWaterWrite;
                if (OutLogicalSize)
                    *OutLogicalSize = st->LogicalSize;
                *PBytesTransferred = Length - remaining;
                LeaveCriticalSection(&st->Lock);
                return STATUS_SUCCESS;
            }
        } else {
            BYTE *cmpBuf = (BYTE *)malloc(AGY_CMP_CHUNK_SIZE);
            if (!cmpBuf) {
                LeaveCriticalSection(&st->Lock);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            ULONG processed = 0;
            NTSTATUS loopStatus = STATUS_SUCCESS;
            while (processed < overlap) {
                ULONG chunk = overlap - processed;
                if (chunk > AGY_CMP_CHUNK_SIZE)
                    chunk = AGY_CMP_CHUNK_SIZE;

                ULONG got = 0;
                NTSTATUS rst = ReadAtOffset(Ctx->Handle, curOff + processed, cmpBuf, chunk, &got);
                if (!NT_SUCCESS(rst)) {
                    loopStatus = rst;
                    break;
                }

                if (got == chunk && memcmp(cmpBuf, curSrc + processed, chunk) == 0) {
                    InterlockedAdd64(&Fs->Stats.SavedWriteBytes, (LONG64)chunk);
                } else {
                    ULONG written = 0;
                    NTSTATUS wst = WriteAtOffset(Ctx->Handle, curOff + processed,
                                                 curSrc + processed, chunk, &written);
                    if (!NT_SUCCESS(wst)) {
                        loopStatus = wst;
                        break;
                    }
                    InterlockedAdd64(&Fs->Stats.ActualDiskWriteBytes, (LONG64)written);
                    if (!st->PrefixDiverged) {
                        st->PrefixDiverged = TRUE;
                        InterlockedIncrement64(&Fs->Stats.FallbackRewrites);
                    }
                    if (written < chunk) {
                        processed += written;
                        break;
                    }
                }
                processed += chunk;
            }
            free(cmpBuf);

            if (!NT_SUCCESS(loopStatus)) {
                LeaveCriticalSection(&st->Lock);
                return loopStatus;
            }

            curOff += processed;
            curSrc += processed;
            remaining -= processed;
            if (processed < overlap) {
                if (curOff > st->HighWaterWrite)
                    st->HighWaterWrite = curOff;
                st->LogicalSize = st->HighWaterWrite;
                if (OutLogicalSize)
                    *OutLogicalSize = st->LogicalSize;
                *PBytesTransferred = Length - remaining;
                LeaveCriticalSection(&st->Lock);
                return STATUS_SUCCESS;
            }
        }
    }

    /* Append tail portion beyond DiskSize */
    if (remaining > 0) {
        ULONG written = 0;
        NTSTATUS wst = WriteAtOffset(Ctx->Handle, curOff, curSrc, remaining, &written);
        if (!NT_SUCCESS(wst)) {
            LeaveCriticalSection(&st->Lock);
            return wst;
        }
        InterlockedAdd64(&Fs->Stats.ActualDiskWriteBytes, (LONG64)written);
        if (curOff + written > st->DiskSize)
            st->DiskSize = curOff + written;
        curOff += written;
        remaining -= written;
    }

    ULONG totalDone = Length - remaining;
    if (actualOffset + totalDone > st->HighWaterWrite)
        st->HighWaterWrite = actualOffset + totalDone;
    st->LogicalSize = st->HighWaterWrite;
    if (OutLogicalSize)
        *OutLogicalSize = st->LogicalSize;
    *PBytesTransferred = totalDone;
    LeaveCriticalSection(&st->Lock);
    return STATUS_SUCCESS;
}

NTSTATUS AgyLogCommitPendingTruncate(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                                     BOOL OnlyIfOwner)
{
    if (!Ctx || !Ctx->IsTaskLog || !Ctx->LogState)
        return STATUS_SUCCESS;

    AGY_LOG_STATE *st = Ctx->LogState;
    EnterCriticalSection(&st->Lock);

    if (!st->PendingTruncate || (OnlyIfOwner && st->TruncateOwner != Ctx)) {
        LeaveCriticalSection(&st->Lock);
        return STATUS_SUCCESS;
    }

    if (st->HighWaterWrite < st->DiskSize) {
        FILE_END_OF_FILE_INFO eofInfo;
        eofInfo.EndOfFile.QuadPart = (LONGLONG)st->HighWaterWrite;
        if (!SetFileInformationByHandle(Ctx->Handle, FileEndOfFileInfo,
                                        &eofInfo, sizeof(eofInfo))) {
            DWORD err = GetLastError();
            LeaveCriticalSection(&st->Lock);
            return FspNtStatusFromWin32(err);
        }
        st->DiskSize = st->HighWaterWrite;
        InterlockedIncrement64(&Fs->Stats.TruncationsCommitted);
    }

    st->LogicalSize = st->DiskSize;
    st->PendingTruncate = FALSE;
    st->TruncateOwner = NULL;
    LeaveCriticalSection(&st->Lock);
    return STATUS_SUCCESS;
}

VOID AgyFormatStatsText(const AGY_FS *Fs, char *Buf, SIZE_T Cap, SIZE_T *OutLen)
{
    LONG64 intercepted = InterlockedCompareExchange64((volatile LONG64 *)&Fs->Stats.OverwritesIntercepted, 0, 0);
    LONG64 logical     = InterlockedCompareExchange64((volatile LONG64 *)&Fs->Stats.LogicalWriteBytes, 0, 0);
    LONG64 actual      = InterlockedCompareExchange64((volatile LONG64 *)&Fs->Stats.ActualDiskWriteBytes, 0, 0);
    LONG64 saved       = InterlockedCompareExchange64((volatile LONG64 *)&Fs->Stats.SavedWriteBytes, 0, 0);
    LONG64 fallbacks   = InterlockedCompareExchange64((volatile LONG64 *)&Fs->Stats.FallbackRewrites, 0, 0);
    LONG64 truncs      = InterlockedCompareExchange64((volatile LONG64 *)&Fs->Stats.TruncationsCommitted, 0, 0);

    double savedPct = (logical > 0) ? (100.0 * (double)saved / (double)logical) : 0.0;

    int n = _snprintf(Buf, Cap,
        "Agy-log-guard runtime statistics\r\n"
        "mode=%s\r\n"
        "mountmgr=%d\r\n"
        "overwrites_intercepted=%lld\r\n"
        "logical_write_bytes=%lld\r\n"
        "actual_disk_write_bytes=%lld\r\n"
        "saved_write_bytes=%lld\r\n"
        "saved_ratio_pct=%.2f\r\n"
        "fallback_rewrites=%lld\r\n"
        "truncations_committed=%lld\r\n",
        Fs->Config.HasOffload ? "offload_hdd_merged" : "in_place_prefix_diff",
        Fs->UsingMountMgr ? 1 : 0,
        (long long)intercepted,
        (long long)logical,
        (long long)actual,
        (long long)saved,
        savedPct,
        (long long)fallbacks,
        (long long)truncs);

    if (n < 0)
        n = 0;
    if ((SIZE_T)n >= Cap)
        n = (int)(Cap - 1);
    *OutLen = (SIZE_T)n;
}
