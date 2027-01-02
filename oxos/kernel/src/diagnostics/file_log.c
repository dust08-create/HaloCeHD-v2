// SPDX-License-Identifier: GPL-2.0-only
// Log files in C:\OXOS\log (spec/oxos_internal/35): lines of text appended to a named file, for what a console without a serial port should still keep.
// A log over its size limit is rotated: NAME_1.log is the newest old part. Resident; file I/O, so PASSIVE_LEVEL only.
#include <diagnostics/diagnostics.h>
#include <core/core.h>
#include <io/io.h>
#include <objects/objects.h>
#include <runtime/runtime.h>

#if !H720_PROBE1
static const char OXOS_FOLDER[] = "\\Device\\Harddisk0\\Partition2\\OXOS";
static const char LOG_FOLDER[] = "\\Device\\Harddisk0\\Partition2\\OXOS\\log";
static const char CACHE_FOLDER[] = "\\Device\\Harddisk0\\Partition2\\OXOS\\cache";
static const char EXTENSIONS_FOLDER[] = "\\Device\\Harddisk0\\Partition2\\OXOS\\extensions";

#define LOG_ROTATE_BYTES ((ULONG)(XK_BOOT_SELFTEST ? 0x1000 : 10 * 1024 * 1024))

static bool LogPath(char *Path, size_t PathSize, const char *LogName, ULONG Part) {
    int n = Part ? snprintf(Path, PathSize, "%s\\%s_%lu.log", LOG_FOLDER, LogName, Part)
                 : snprintf(Path, PathSize, "%s\\%s.log", LOG_FOLDER, LogName);
    return n > 0 && n < (int)PathSize;
}

static HANDLE OpenLogFile(const char *Path, ACCESS_MASK Access, ULONG Disposition, ULONG Options) {
    HANDLE handle;
    return NT_SUCCESS(CreateFile(Path, Access, 0, Disposition, Options, &handle, 0)) ? handle : NULL;
}

static void RenameLogFile(const char *From, const char *To) {
    HANDLE file = OpenLogFile(From, DELETE, FILE_OPEN, FILE_NON_DIRECTORY_FILE);
    if (!file)
        return;
    RenameFile(file, To, true);
    NtClose(file);
}

static void RotateLog(const char *LogName) {
    char from[96], to[96];
    ULONG parts = 0;
    while (LogPath(from, sizeof(from), LogName, parts + 1)) {
        HANDLE part = OpenLogFile(from, FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_NON_DIRECTORY_FILE);
        if (!part)
            break;
        NtClose(part);
        parts++;
    }
    for (ULONG n = parts + 1; n >= 1; n--) {
        if (LogPath(from, sizeof(from), LogName, n - 1) && LogPath(to, sizeof(to), LogName, n))
            RenameLogFile(from, to);
    }
}
#endif

void CreateOXOSFolders(void) {
#if H720_PROBE1
    return; // the probe kernel makes no folder on the disk
#else
    const char *const folders[4] = {OXOS_FOLDER, LOG_FOLDER, EXTENSIONS_FOLDER, CACHE_FOLDER};
    for (ULONG i = 0; i < 4; i++) {
        HANDLE folder = OpenLogFile(folders[i], FILE_READ_DATA, FILE_OPEN_IF, FILE_DIRECTORY_FILE);
        if (folder)
            NtClose(folder);
    }
#endif
}

void AppendLogLine(const char *LogName, const char *Format, ...) {
#if H720_PROBE1
    (void)LogName;
    (void)Format;
    return; // and writes no log file
#else
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    char line[256];
    __builtin_va_list args;
    __builtin_va_start(args, Format);
    int length = vsnprintf(line, sizeof(line) - 2, Format, args);
    __builtin_va_end(args);
    if (length < 0 || length > (int)sizeof(line) - 3)
        length = (int)sizeof(line) - 3;
    line[length++] = '\r';
    line[length++] = '\n';

    char path[96];
    if (!LogPath(path, sizeof(path), LogName, 0))
        return;
    for (int pass = 0; pass < 2; pass++) {
        HANDLE file = OpenLogFile(path, GENERIC_WRITE, FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE);
        if (!file) {
            CreateOXOSFolders();
            file = OpenLogFile(path, GENERIC_WRITE, FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE);
        }
        if (!file)
            return; // no C: or a disk that refuses: nothing is kept
        IO_STATUS_BLOCK iosb;
        ULONG info[6] = {0}; // FILE_STANDARD_INFORMATION: EndOfFile at +8
        NTSTATUS status = NtQueryInformationFile(file, &iosb, info, sizeof(info), FileStandardInformation);
        bool full = NT_SUCCESS(status) && pass == 0 && info[2] && (info[3] || info[2] + (ULONG)length > LOG_ROTATE_BYTES);
        if (NT_SUCCESS(status) && !full) {
            LARGE_INTEGER end;
            end.QuadPart = (LONGLONG)(info[2] | ((ULONGLONG)info[3] << 32));
            NtWriteFile(file, NULL, NULL, NULL, &iosb, line, (ULONG)length, &end);
        }
        NtClose(file);
        if (!full)
            return;
        RotateLog(LogName);
    }
#endif
}
