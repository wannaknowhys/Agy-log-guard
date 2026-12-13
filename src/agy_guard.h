#ifndef AGY_GUARD_H
#define AGY_GUARD_H

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <winfsp/winfsp.h>
#include <windows.h>
#include <stdint.h>
#include <stdbool.h>

#define AGY_SERVICE_NAME        L"AgyLogGuard"
#define AGY_VOLUME_LABEL        L"AgyLogGuard"
#define AGY_STATS_VIRTUAL_PATH  L"\\.agy_log_guard_stats.txt"
#define AGY_MAX_PATH_LEN        32768
#define AGY_CMP_CHUNK_SIZE      (64 * 1024)

typedef struct _AGY_CONFIG {
    WCHAR BackingDir[MAX_PATH];
    WCHAR MountPoint[MAX_PATH];
    WCHAR OffloadDir[MAX_PATH];   /* Empty string => Mode A (in-place prefix-diff) */
    BOOL  HasOffload;
    BOOL  DebugLog;
} AGY_CONFIG;

typedef struct _AGY_STATS {
    volatile LONG64 OverwritesIntercepted;
    volatile LONG64 LogicalWriteBytes;
    volatile LONG64 ActualDiskWriteBytes;
    volatile LONG64 SavedWriteBytes;
    volatile LONG64 FallbackRewrites;
    volatile LONG64 TruncationsCommitted;
} AGY_STATS;

typedef struct _AGY_FS {
    FSP_FILE_SYSTEM *FileSystem;
    AGY_CONFIG       Config;
    AGY_STATS        Stats;
} AGY_FS;

typedef struct _AGY_FILE_CONTEXT {
    HANDLE  Handle;
    PVOID   DirBuffer;
    BOOL    IsDirectory;
    BOOL    IsTaskLog;
    BOOL    IsStatsFile;
    BOOL    IsTasksDir;
    WCHAR  *RelPath;            /* Normalized WinFsp relative path, e.g. \id\.system_generated\tasks\task-1.log */

    /* Prefix-diff overwrite state (only active when IsTaskLog == TRUE) */
    BOOL    PendingTruncate;
    UINT64  DiskSize;           /* Committed size on backing/offload disk */
    UINT64  LogicalSize;        /* Logical size visible during an intercepted overwrite pass */
    BOOL    PrefixDiverged;     /* TRUE if a write inside [0, DiskSize) differed from disk content */
    UINT64  HighWaterWrite;     /* Highest offset written during current overwrite pass */
} AGY_FILE_CONTEXT;

/* diff_log.c */
BOOL     AgyIsTaskLogPath(PCWSTR RelPath);
BOOL     AgyIsTasksDirPath(PCWSTR RelPath);
BOOL     AgyIsStatsFilePath(PCWSTR RelPath);
NTSTATUS AgyBuildTargetPath(const AGY_FS *Fs, PCWSTR RelPath, BOOL UseOffload,
                            PWSTR OutBuf, SIZE_T OutCap);
NTSTATUS AgyEnsureParentDirs(PCWSTR FullFilePath);

NTSTATUS AgyLogBeginOverwrite(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                              UINT32 FileAttributes, BOOLEAN ReplaceFileAttributes);
NTSTATUS AgyLogWrite(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                     PVOID Buffer, UINT64 Offset, ULONG Length,
                     PULONG PBytesTransferred);
NTSTATUS AgyLogSetFileSize(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                           UINT64 NewSize, BOOLEAN SetAllocationSize);
NTSTATUS AgyLogCommitPendingTruncate(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx);
VOID     AgyFormatStatsText(const AGY_FS *Fs, char *Buf, SIZE_T Cap, SIZE_T *OutLen);

/* fs.c */
extern FSP_FILE_SYSTEM_INTERFACE AgyFsInterface;
NTSTATUS AgyGetFileInfoInternal(HANDLE Handle, const AGY_FILE_CONTEXT *Ctx,
                                FSP_FSCTL_FILE_INFO *FileInfo);

/* main.c helper */
NTSTATUS AgyRecoverPreemptedMountPoint(PCWSTR MountPoint, PCWSTR BackingDir);

#endif /* AGY_GUARD_H */
