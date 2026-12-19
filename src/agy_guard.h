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
    PWSTR BackingDir;           /* Heap-allocated, no trailing slash (except drive root) */
    PWSTR MountPoint;           /* Heap-allocated plain Win32 path, no leading \\.\ */
    PWSTR OffloadDir;           /* Heap-allocated, empty string => Mode A */
    BOOL  HasOffload;
    BOOL  DebugLog;
    int   MountMgrMode;         /* -1 = auto (default), 0 = disabled, 1 = required */
} AGY_CONFIG;

typedef struct _AGY_STATS {
    volatile LONG64 OverwritesIntercepted;
    volatile LONG64 LogicalWriteBytes;
    volatile LONG64 ActualDiskWriteBytes;
    volatile LONG64 SavedWriteBytes;
    volatile LONG64 FallbackRewrites;
    volatile LONG64 TruncationsCommitted;
} AGY_STATS;

/*
 * Shared per-file state for open task-*.log handles.
 * Allows UmFileContextIsUserContext2=1 (one AGY_FILE_CONTEXT per handle)
 * while keeping PendingTruncate, LogicalSize, and sparse gap zeroing exact
 * across concurrent readers and writers.
 */
typedef struct _AGY_LOG_STATE {
    struct _AGY_LOG_STATE *Next;
    CRITICAL_SECTION       Lock;
    LONG                   RefCount;
    PWSTR                  RelPath;

    BOOL                   PendingTruncate;
    UINT64                 DiskSize;       /* Actual size known on backing/offload disk */
    UINT64                 LogicalSize;    /* Visible size during PendingTruncate */
    BOOL                   PrefixDiverged; /* TRUE if a write inside [0, DiskSize) differed */
    UINT64                 HighWaterWrite; /* Highest offset written during overwrite pass */
    PVOID                  TruncateOwner;  /* AGY_FILE_CONTEXT* that began PendingTruncate */
} AGY_LOG_STATE;

typedef struct _AGY_FS {
    FSP_FILE_SYSTEM *FileSystem;
    AGY_CONFIG       Config;
    AGY_STATS        Stats;
    CRITICAL_SECTION LogTableLock;
    AGY_LOG_STATE   *LogTableHead;
    BOOL             HasBackupPrivilege;
    BOOL             HasRestorePrivilege;
    BOOL             UsingMountMgr;
} AGY_FS;

typedef struct _AGY_FILE_CONTEXT {
    HANDLE          Handle;
    PVOID           DirBuffer;
    BOOL            IsDirectory;
    BOOL            IsTaskLog;
    BOOL            IsStatsFile;
    BOOL            IsTasksDir;
    BOOL            CanRead;
    BOOL            OnOffload;
    DWORD           OpenedAccess;
    DWORD           OpenedFlags;
    PWSTR           RelPath;    /* Normalized WinFsp relative path, e.g. \id\.system_generated\tasks\task-1.log */
    AGY_LOG_STATE  *LogState;   /* Refcounted shared state when IsTaskLog == TRUE */
} AGY_FILE_CONTEXT;

/* Path and string utilities (diff_log.c) */
PWSTR    AgyDupWideStr(PCWSTR Src);
BOOL     AgyIsTaskLogPath(PCWSTR RelPath);
BOOL     AgyIsTasksDirPath(PCWSTR RelPath);
BOOL     AgyIsStatsFilePath(PCWSTR RelPath);
VOID     AgyStripTrailingSlash(PWSTR Path);
NTSTATUS AgyEnsureExtendedPathAlloc(PCWSTR Path, PWSTR *OutPath);
NTSTATUS AgyJoinPathAlloc(PCWSTR BaseDir, PCWSTR RelPath, PWSTR *OutPath);
NTSTATUS AgyBuildTargetPathAlloc(const AGY_FS *Fs, PCWSTR RelPath, BOOL UseOffload,
                                 PWSTR *OutPath);
NTSTATUS AgyEnsureParentDirs(const AGY_FS *Fs, PCWSTR RelPath, PCWSTR FullFilePath);

/* Shared task-log state management (diff_log.c) */
NTSTATUS AgyLogStateAcquire(AGY_FS *Fs, PCWSTR RelPath, HANDLE Handle, AGY_LOG_STATE **OutState);
VOID     AgyLogStateRelease(AGY_FS *Fs, AGY_LOG_STATE *State);
VOID     AgyLogStateRename(AGY_FS *Fs, PCWSTR OldRelPath, PCWSTR NewRelPath);
BOOL     AgyLogStateGetPendingSize(AGY_FS *Fs, PCWSTR RelPath, UINT64 *OutLogicalSize);

/* Prefix-diff engine (diff_log.c) */
NTSTATUS AgyLogBeginOverwrite(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                              UINT32 FileAttributes, BOOLEAN ReplaceFileAttributes);
NTSTATUS AgyLogWrite(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                     PVOID Buffer, UINT64 Offset, ULONG Length,
                     BOOLEAN WriteToEndOfFile, BOOLEAN ConstrainedIo,
                     PULONG PBytesTransferred, UINT64 *OutLogicalSize);
NTSTATUS AgyLogSetFileSize(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                           UINT64 NewSize, BOOLEAN SetAllocationSize);
NTSTATUS AgyLogCommitPendingTruncate(AGY_FS *Fs, AGY_FILE_CONTEXT *Ctx,
                                     BOOL OnlyIfOwner);
VOID     AgyFormatStatsText(const AGY_FS *Fs, char *Buf, SIZE_T Cap, SIZE_T *OutLen);

/* fs.c */
extern FSP_FILE_SYSTEM_INTERFACE AgyFsInterface;
NTSTATUS AgyGetFileInfoInternal(HANDLE Handle, const AGY_FILE_CONTEXT *Ctx,
                                FSP_FSCTL_FILE_INFO *FileInfo);
SECURITY_INFORMATION AgyGetSecurityInfoFlags(PSECURITY_DESCRIPTOR Sd);

/* main.c helpers */
NTSTATUS AgyRecoverPreemptedMountPoint(PCWSTR MountPoint, PCWSTR BackingDir);

#endif /* AGY_GUARD_H */
