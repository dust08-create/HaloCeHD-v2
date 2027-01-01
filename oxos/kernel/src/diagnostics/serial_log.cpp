#include <diagnostics/diagnostics.h>
#include <arch/arch.h>
#include <hardware/chipset/serial.h>
#include <runtime/runtime.h>

namespace xk::diagnostics {

#if XK_DEBUG_SERIAL
char DebugLog[256];
volatile ULONG DebugLogPosition;

static void WriteLogText(const char *Text, ULONG Length) {
    ULONG flags = save_flags_cli();
    for (ULONG i = 0; i < Length; i++)
        DebugLog[(DebugLogPosition + i) % sizeof(DebugLog)] = Text[i];
    DebugLogPosition = DebugLogPosition + Length;
    hardware::chipset::WriteSerial(Text, Length);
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
        length = sizeof(line) - 1;
    WriteLogText(line, length);
}

void LogLine(const char *Format, ...) {
    __builtin_va_list args;
    __builtin_va_start(args, Format);
    LogLineArgs(Format, args);
    __builtin_va_end(args);
}
#else
void LogLineArgs(const char *, __builtin_va_list) {}
void LogLine(const char *, ...) {}
#endif

} // namespace xk::diagnostics
