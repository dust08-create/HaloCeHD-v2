// SPDX-License-Identifier: GPL-2.0-only
// Debug serial log (spec/oxos_internal/03_debug_serial.md).
#include <diagnostics/diagnostics.h>
#include <arch/arch.h>
#include <hardware/chipset/serial.h>
#include <runtime/runtime.h>

#if XK_DEBUG_SERIAL
char DebugLog[256];
volatile ULONG DebugLogPosition;

static void WriteLogText(const char *Text, ULONG Length) {
    ULONG flags = save_flags_cli();
    for (ULONG i = 0; i < Length; i++)
        DebugLog[(DebugLogPosition + i) % sizeof(DebugLog)] = Text[i];
    DebugLogPosition = DebugLogPosition + Length;
    WriteSerial(Text, Length); /* cli-bounded: bounded by SERIAL_TIMEOUT (disables SerialPresent on timeout) */
    restore_flags(flags);
}

void PrintLogText(const char *Text, ULONG Length) {
    WriteLogText(Text, Length);
}

void LogLineArgs(const char *Format, __builtin_va_list Args) {
    BootMark(Format);
    char line[256];
    int length = vsnprintf(line, sizeof(line), Format, Args);
    if (length < 0 || length >= (int)sizeof(line))
        length = (int)sizeof(line) - 1;
    WriteLogText(line, (ULONG)length);
}

void LogLine(const char *Format, ...) {
    __builtin_va_list args;
    __builtin_va_start(args, Format);
    LogLineArgs(Format, args);
    __builtin_va_end(args);
}
#else
void LogLineArgs(const char *Format, __builtin_va_list Args) {
    (void)Format;
    (void)Args;
}

void LogLine(const char *Format, ...) {
    (void)Format;
}
#endif
