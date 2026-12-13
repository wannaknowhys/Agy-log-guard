#include "agy_guard.h"
#include <stdio.h>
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

    /* Find the last occurrence of "\.system_generated\tasks\task-" */
    PCWSTR p = RelPath;
    PCWSTR found = NULL;
    for (SIZE_T i = 0; i + markerLen <= len; i++) {
        if (EqualsInsensitiveN(p + i, kMarker, markerLen)) {
            found = p + i;
        }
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

NTSTATUS AgyBuildTargetPath(const AGY_FS *Fs, PCWSTR RelPath, BOOL UseOffload,
                            PWSTR OutBuf, SIZE_T OutCap)
{
    PCWSTR base = (UseOffload && Fs->Config.HasOffload) ? Fs->Config.OffloadDir
                                                        : Fs->Config.BackingDir;
    SIZE_T baseLen = wcslen(base);
    SIZE_T relLen = RelPath ? wcslen(RelPath) : 0;

    /* Strip trailing slash from base if RelPath starts with '\' */
    while (baseLen > 0 && base[baseLen - 1] == L'\\')
        baseLen--;

    BOOL needSlash = (relLen > 0 && RelPath[0] != L'\\');
    SIZE_T total = baseLen + (needSlash ? 1 : 0) + relLen + 1;
    if (total > OutCap)
        return STATUS_OBJECT_NAME_INVALID;

    wmemcpy(OutBuf, base, baseLen);
    SIZE_T pos = baseLen;
    if (needSlash)
        OutBuf[pos++] = L'\\';
    if (relLen > 0) {
        wmemcpy(OutBuf + pos, RelPath, relLen);
        pos += relLen;
    }
    OutBuf[pos] = L'\0';
    return STATUS_SUCCESS;
}

NTSTATUS AgyEnsureParentDirs(PCWSTR FullFilePath)
{
    SIZE_T len = wcslen(FullFilePath);
    if (len >= MAX_PATH)
        return STATUS_OBJECT_NAME_INVALID;

    WCHAR tmp[MAX_PATH];
    wmemcpy(tmp, FullFilePath, len + 1);

    /* Strip filename to get parent directory */
    PWSTR lastSlash = wcsrchr(tmp, L'\\');
    if (!lastSlash)
        return STATUS_SUCCESS;
    *lastSlash = L'\0';

    /* Walk path components after drive prefix (e.g. F:\) */
    PWSTR p = tmp;
    if (len >= 3 && tmp[1] == L':' && tmp[2] == L'\\')
        p = tmp + 3;

    for (; *p; p++) {
        if (*p == L'\\') {
            *p = L'\0';
            if (!CreateDirectoryW(tmp, NULL)) {
                DWORD err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS)
                    return FspNtStatusFromWin32(err);
            }
            *p = L'\\';
        }
    }

    if (tmp[0] != L'\0') {
        if (!CreateDirectoryW(tmp, NULL)) {
            DWORD err = GetLastError();
            if (err != ERROR_ALREADY_EXISTS)
                return FspNtStatusFromWin32(err);
        }
    }

    return STATUS_SUCCESS;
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

NTSTATUS AgyLogBeginOverwrite(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                              UINT32 FileAttributes, BOOLEAN ReplaceFileAttributes)
{
    /* Update attributes if requested, but DO NOT truncate the backing file yet. */
    FILE_BASIC_INFO basicInfo;
    ZeroMemory(&basicInfo, sizeof(basicInfo));
    if (FileAttributes != 0) {
        if (!ReplaceFileAttributes) {
            BY_HANDLE_FILE_INFORMATION cur;
            if (GetFileInformationByHandle(Ctx->Handle, &cur))
                FileAttributes |= cur.dwFileAttributes;
        }
        basicInfo.FileAttributes = FileAttributes;
        SetFileInformationByHandle(Ctx->Handle, FileBasicInfo, &basicInfo, sizeof(basicInfo));
    }

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(Ctx->Handle, &sz))
        return FspNtStatusFromWin32(GetLastError());

    Ctx->DiskSize = (UINT64)sz.QuadPart;
    Ctx->PendingTruncate = TRUE;
    Ctx->PrefixDiverged = FALSE;
    Ctx->LogicalSize = 0;
    Ctx->HighWaterWrite = 0;

    InterlockedIncrement64(&Fs->Stats.OverwritesIntercepted);
    return STATUS_SUCCESS;
}

NTSTATUS AgyLogSetFileSize(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                           UINT64 NewSize, BOOLEAN SetAllocationSize)
{
    /* Intercept truncation to 0 on task-*.log so full-file rewrites can be prefix-diffed. */
    if (!SetAllocationSize && NewSize == 0) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(Ctx->Handle, &sz))
            return FspNtStatusFromWin32(GetLastError());
        if (sz.QuadPart > 0) {
            Ctx->DiskSize = (UINT64)sz.QuadPart;
            Ctx->PendingTruncate = TRUE;
            Ctx->PrefixDiverged = FALSE;
            Ctx->LogicalSize = 0;
            Ctx->HighWaterWrite = 0;
            InterlockedIncrement64(&Fs->Stats.OverwritesIntercepted);
            return STATUS_SUCCESS;
        }
    }

    /* Non-zero SetFileSize or allocation size: commit immediately if not shrinking during pending truncate. */
    if (SetAllocationSize) {
        if (Ctx->PendingTruncate && NewSize <= Ctx->DiskSize)
            return STATUS_SUCCESS;
        FILE_ALLOCATION_INFO allocInfo;
        allocInfo.AllocationSize.QuadPart = (LONGLONG)NewSize;
        if (!SetFileInformationByHandle(Ctx->Handle, FileAllocationInfo,
                                        &allocInfo, sizeof(allocInfo)))
            return FspNtStatusFromWin32(GetLastError());
        return STATUS_SUCCESS;
    }

    FILE_END_OF_FILE_INFO eofInfo;
    eofInfo.EndOfFile.QuadPart = (LONGLONG)NewSize;
    if (!SetFileInformationByHandle(Ctx->Handle, FileEndOfFileInfo,
                                    &eofInfo, sizeof(eofInfo)))
        return FspNtStatusFromWin32(GetLastError());

    Ctx->DiskSize = NewSize;
    Ctx->LogicalSize = NewSize;
    Ctx->PendingTruncate = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS AgyLogWrite(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                     PVOID Buffer, UINT64 Offset, ULONG Length,
                     PULONG PBytesTransferred)
{
    *PBytesTransferred = 0;
    if (Length == 0)
        return STATUS_SUCCESS;

    const BYTE *src = (const BYTE *)Buffer;
    InterlockedAdd64(&Fs->Stats.LogicalWriteBytes, (LONG64)Length);

    if (!Ctx->PendingTruncate) {
        ULONG written = 0;
        NTSTATUS st = WriteAtOffset(Ctx->Handle, Offset, src, Length, &written);
        if (!NT_SUCCESS(st))
            return st;
        InterlockedAdd64(&Fs->Stats.ActualDiskWriteBytes, (LONG64)written);
        if (Offset + written > Ctx->DiskSize)
            Ctx->DiskSize = Offset + written;
        if (Offset + written > Ctx->LogicalSize)
            Ctx->LogicalSize = Offset + written;
        *PBytesTransferred = written;
        return STATUS_SUCCESS;
    }

    /*
     * PendingTruncate == TRUE:
     * Compare the prefix portion [Offset, min(Offset + Length, DiskSize)) against
     * the existing file on disk (typically warm in OS page cache).
     * Skip writing matching prefix bytes; write only diverged prefix bytes or
     * newly appended tail bytes beyond DiskSize.
     */
    UINT64 curOff = Offset;
    ULONG remaining = Length;
    const BYTE *curSrc = src;

    if (curOff < Ctx->DiskSize) {
        UINT64 overlap64 = Ctx->DiskSize - curOff;
        ULONG overlap = (overlap64 > remaining) ? remaining : (ULONG)overlap64;

        BYTE cmpBuf[AGY_CMP_CHUNK_SIZE];
        ULONG processed = 0;

        while (processed < overlap) {
            ULONG chunk = overlap - processed;
            if (chunk > AGY_CMP_CHUNK_SIZE)
                chunk = AGY_CMP_CHUNK_SIZE;

            ULONG got = 0;
            NTSTATUS st = ReadAtOffset(Ctx->Handle, curOff + processed, cmpBuf, chunk, &got);
            if (!NT_SUCCESS(st))
                return st;

            if (got == chunk && memcmp(cmpBuf, curSrc + processed, chunk) == 0) {
                /* Exact match with existing disk content: skip disk write! */
                InterlockedAdd64(&Fs->Stats.SavedWriteBytes, (LONG64)chunk);
            } else {
                /* Content diverged from existing prefix: write actual bytes to disk. */
                ULONG written = 0;
                st = WriteAtOffset(Ctx->Handle, curOff + processed,
                                   curSrc + processed, chunk, &written);
                if (!NT_SUCCESS(st))
                    return st;
                InterlockedAdd64(&Fs->Stats.ActualDiskWriteBytes, (LONG64)written);
                if (!Ctx->PrefixDiverged) {
                    Ctx->PrefixDiverged = TRUE;
                    InterlockedIncrement64(&Fs->Stats.FallbackRewrites);
                }
                if (written < chunk) {
                    *PBytesTransferred = processed + written;
                    if (curOff + processed + written > Ctx->HighWaterWrite)
                        Ctx->HighWaterWrite = curOff + processed + written;
                    Ctx->LogicalSize = Ctx->HighWaterWrite;
                    return STATUS_SUCCESS;
                }
            }
            processed += chunk;
        }

        curOff += overlap;
        curSrc += overlap;
        remaining -= overlap;
    }

    /* Append tail portion beyond DiskSize */
    if (remaining > 0) {
        ULONG written = 0;
        NTSTATUS st = WriteAtOffset(Ctx->Handle, curOff, curSrc, remaining, &written);
        if (!NT_SUCCESS(st))
            return st;
        InterlockedAdd64(&Fs->Stats.ActualDiskWriteBytes, (LONG64)written);
        if (curOff + written > Ctx->DiskSize)
            Ctx->DiskSize = curOff + written;
        curOff += written;
        remaining -= written;
    }

    ULONG totalDone = Length - remaining;
    if (Offset + totalDone > Ctx->HighWaterWrite)
        Ctx->HighWaterWrite = Offset + totalDone;
    Ctx->LogicalSize = Ctx->HighWaterWrite;
    *PBytesTransferred = totalDone;
    return STATUS_SUCCESS;
}

NTSTATUS AgyLogCommitPendingTruncate(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx)
{
    if (!Ctx || !Ctx->IsTaskLog || !Ctx->PendingTruncate)
        return STATUS_SUCCESS;

    /*
     * If the writer truly overwrote the file with shorter content than DiskSize,
     * commit the real truncation now so file semantics remain 100% exact.
     */
    if (Ctx->HighWaterWrite < Ctx->DiskSize) {
        FILE_END_OF_FILE_INFO eofInfo;
        eofInfo.EndOfFile.QuadPart = (LONGLONG)Ctx->HighWaterWrite;
        if (!SetFileInformationByHandle(Ctx->Handle, FileEndOfFileInfo,
                                        &eofInfo, sizeof(eofInfo))) {
            return FspNtStatusFromWin32(GetLastError());
        }
        Ctx->DiskSize = Ctx->HighWaterWrite;
        InterlockedIncrement64(&Fs->Stats.TruncationsCommitted);
    }

    Ctx->LogicalSize = Ctx->DiskSize;
    Ctx->PendingTruncate = FALSE;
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
        "overwrites_intercepted=%lld\r\n"
        "logical_write_bytes=%lld\r\n"
        "actual_disk_write_bytes=%lld\r\n"
        "saved_write_bytes=%lld\r\n"
        "saved_ratio_pct=%.2f\r\n"
        "fallback_rewrites=%lld\r\n"
        "truncations_committed=%lld\r\n",
        Fs->Config.HasOffload ? "offload_hdd_merged" : "in_place_prefix_diff",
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
