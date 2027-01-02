// Debug serial port (spec/oxos_internal/03_debug_serial.md): the UART driver, SuperIO serial port 1 at 0x3F8, polled. Compiled in with SERIAL=1. The log lines
// that go out through it (XK_SERIAL, DbgPrint, oxos_log) are formatted by diagnostics::LogLine (diagnostics/serial_log.cpp).
#pragma once
#include <runtime/types.h>

#if XK_DEBUG_SERIAL
#ifdef __cplusplus
namespace xk::hardware::chipset {
extern "C" {
#endif
void InitSerial(void);
void WriteSerial(const char *Text, ULONG Length);
void WriteSerialWithInterruptsOn(const char *Text, ULONG Length);
extern volatile BOOLEAN SerialPresent;
#ifdef __cplusplus
} // extern "C"
} // namespace xk::hardware::chipset
#endif
#endif
