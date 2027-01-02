// The chipset (src/hardware/chipset/; spec/stock/02_executive_init.md §3, spec/stock/06, spec/stock/12): PCI set-up and HAL phase 0 (chipset.cpp, init.cpp),
// the PIC, PIT and CMOS clock (interrupts_timers.cpp), SMBus and the SMC (smbus.cpp), the EEPROM (eeprom.cpp), string port I/O (port_io.cpp); the debug serial
// port is in serial.h.
#pragma once
#include <core/core.h>
#include <runtime/runtime.h>
#include <runtime/types.h>
#include <hardware/chipset/thermal.h>

typedef struct _PCI_SLOT_NUMBER {
    union {
        struct {
            ULONG DeviceNumber : 5;
            ULONG FunctionNumber : 3;
            ULONG Reserved : 24;
        } bits;
        ULONG AsULONG;
    } u;
} PCI_SLOT_NUMBER;

XBAPI void NTAPI HalReadWritePCISpace(ULONG BusNumber, ULONG SlotNumber, ULONG RegisterNumber, PVOID Buffer, ULONG Length, BOOLEAN WritePCISpace);

XBAPI ULONG NTAPI HalGetInterruptVector(ULONG BusInterruptLevel, PKIRQL Irql);
XBAPI void NTAPI HalEnableSystemInterrupt(ULONG BusInterruptLevel, KINTERRUPT_MODE InterruptMode);
XBAPI void NTAPI HalDisableSystemInterrupt(ULONG BusInterruptLevel);

#define HAL_IRQ_BASE_VECTOR ((ULONG)0x30)

#ifdef __cplusplus
namespace xk::hardware::chipset {
extern "C" {
#endif
void InitHalPhase0(bool coldBoot);
void InitPic(void);
void InitRtc(void);
void InitRtcLate(void);
void InitPit(void);
void InitPci(void);
void IdleVideoOverlay(void);
void PowerCycle(void);
NTSTATUS ResetConsole(ULONG Kind);
extern volatile LONG ConsoleStopping;
void InitAcpiPm(void);
void Pulse(void);
void DetectHardware(void);

KIRQL GetIrqLevel(ULONG irq);
void SetIrqLevel(ULONG irq, KIRQL irql);
void ResetIrqLevel(ULONG irq);
void SetIrqlMask(KIRQL irql);
void SendEoi(ULONG irq);
bool IsSpuriousIrq(ULONG irq);

UCHAR ReadCmos(UCHAR reg);
void WriteCmos(UCHAR reg, UCHAR v);
void QueryRealTimeClock(TIME_FIELDS *t);
void ReadRtcRaw(UCHAR Out[16]);
void SetRealTimeClock(const TIME_FIELDS *t);
void WriteCmosSignature(void);
bool CmosSignatureValid(void);

UCHAR ReadPci8(ULONG bus, ULONG dev, ULONG reg);
ULONG ReadPci32(ULONG bus, ULONG dev, ULONG reg);
void WritePci8(ULONG bus, ULONG dev, ULONG reg, UCHAR v);
void WritePci16(ULONG bus, ULONG dev, ULONG reg, USHORT v);
void WritePci32(ULONG bus, ULONG dev, ULONG reg, ULONG v);

extern volatile ULONG H720FwLast[2];
void InitSmcColdBoot(bool HandedOver);
void StartSmcEvents(void);
BOOLEAN ArmSmcEvents(BOOLEAN Dashboard);
void HandleSmcEvents(ULONG reason);
#if H720_PROBE1 && H720_WATCHDOG
extern volatile ULONG SmcLastReason, SmcEventCount;
#endif
#if H720_PROBE1
extern H720_THERMAL_BLOCK H720Thermal;
#endif
extern volatile ULONG BootFlags;
void SetBootLed(UCHAR Pattern);

void InitEeprom(void);
#ifdef __cplusplus
} // extern "C"
} // namespace xk::hardware::chipset
#endif

// SMBus, the SMC and firmware return (smbus.cpp, spec/stock/12).
XBAPI NTSTATUS NTAPI HalReadSMBusValue(UCHAR SlaveAddress, UCHAR CommandCode, BOOLEAN ReadWordValue, PULONG DataValue);
XBAPI NTSTATUS NTAPI HalWriteSMBusValue(UCHAR SlaveAddress, UCHAR CommandCode, BOOLEAN WriteWordValue, ULONG DataValue);
XBAPI NTSTATUS NTAPI HalReadSMCTrayState(PULONG TrayState, PULONG TrayStateChangeCount);
XBAPI void NTAPI HalReturnToFirmware(ULONG Routine);

// Exported data: the console's hardware (init.cpp) and the EEPROM key, always zero (D-arch-314; eeprom.cpp).
XBAPI_EXTERN XBOX_HARDWARE_INFO XboxHardwareInfo;
XBAPI_EXTERN UCHAR XboxEEPROMKey[16];

// String port I/O exports (port_io.cpp).
XBAPI void NTAPI READ_PORT_BUFFER_UCHAR(PUCHAR Port, PUCHAR Buffer, ULONG Count);
XBAPI void NTAPI READ_PORT_BUFFER_USHORT(PUSHORT Port, PUSHORT Buffer, ULONG Count);
XBAPI void NTAPI READ_PORT_BUFFER_ULONG(PULONG Port, PULONG Buffer, ULONG Count);
XBAPI void NTAPI WRITE_PORT_BUFFER_UCHAR(PUCHAR Port, PUCHAR Buffer, ULONG Count);
XBAPI void NTAPI WRITE_PORT_BUFFER_USHORT(PUSHORT Port, PUSHORT Buffer, ULONG Count);
XBAPI void NTAPI WRITE_PORT_BUFFER_ULONG(PULONG Port, PULONG Buffer, ULONG Count);

// --- EEPROM settings and the security section (eeprom.cpp, spec/stock/12 §3)

XBAPI_EXTERN UCHAR XboxHDKey[16]; // exported for titles, always zero (D-arch-314: OXOS reads no security section)

XBAPI NTSTATUS NTAPI ExQueryNonVolatileSetting(ULONG ValueIndex, PULONG Type, PVOID Value, ULONG ValueLength, PULONG ResultLength);
XBAPI NTSTATUS NTAPI ExSaveNonVolatileSetting(ULONG ValueIndex, ULONG Type, PVOID Value, ULONG ValueLength);
XBAPI NTSTATUS NTAPI ExReadWriteRefurbInfo(PULONG RefurbInfo, ULONG ValueLength, BOOLEAN DoWrite);
