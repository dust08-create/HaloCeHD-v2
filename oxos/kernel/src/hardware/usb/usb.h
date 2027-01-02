// USB (src/hardware/usb/, spec/oxos_internal/32_file_manager_button.md §3): the first OHCI controller (the four controller ports) started by polling, with
// control transfers and interrupt-IN pipes (host_controller.c), and the devices on its ports and behind hubs given addresses and configurations
// (devices.c). Boot-only: the splash thread uses it for the gamepads, and it is stopped and reset before the first title starts, so the title's own USB
// driver finds it as after power-on.
#pragma once
#include <runtime/types.h>

// A device on the bus: its address (0 until SET_ADDRESS), endpoint 0's packet size and its speed.
typedef struct _USB_DEVICE {
    UCHAR Address;
    UCHAR MaxPacket0;
    bool LowSpeed;
} USB_DEVICE;

#define USB_HOST_PIPES ((ULONG)4)

typedef void (*USB_DEVICE_FOUND)(const USB_DEVICE *Device, const UCHAR *Configuration, LONG Length);

#ifdef __cplusplus
extern "C" {
#endif

// --- The host controller (host_controller.c)
bool UsbStart(void);
void UsbStop(void);
ULONG UsbRootPorts(void);
bool UsbResetPort(ULONG Port, bool *LowSpeed);
LONG UsbControlTransfer(const USB_DEVICE *Device, UCHAR RequestType, UCHAR Request, USHORT Value, USHORT Index, USHORT Length, PVOID Data);
bool UsbOpenPipe(ULONG Pipe, const USB_DEVICE *Device, UCHAR Endpoint, USHORT MaxPacket);
LONG UsbReadPipe(ULONG Pipe, PVOID Data, ULONG Size);

// --- Devices (devices.c)
void UsbSetUpDevices(USB_DEVICE_FOUND Found);

#ifdef __cplusplus
} // extern "C"

namespace xk::hardware::usb {
static inline bool Start() { return UsbStart(); }
static inline void Stop() { UsbStop(); }
static inline ULONG RootPorts() { return UsbRootPorts(); }
static inline bool ResetPort(ULONG Port, bool *LowSpeed) { return UsbResetPort(Port, LowSpeed); }
static inline LONG ControlTransfer(const USB_DEVICE &Device, UCHAR RequestType, UCHAR Request, USHORT Value, USHORT Index, USHORT Length, PVOID Data) {
    return UsbControlTransfer(&Device, RequestType, Request, Value, Index, Length, Data);
}
static inline bool OpenPipe(ULONG Pipe, const USB_DEVICE &Device, UCHAR Endpoint, USHORT MaxPacket) {
    return UsbOpenPipe(Pipe, &Device, Endpoint, MaxPacket);
}
static inline LONG ReadPipe(ULONG Pipe, PVOID Data, ULONG Size) { return UsbReadPipe(Pipe, Data, Size); }
using DEVICE_FOUND = USB_DEVICE_FOUND;
static inline void SetUpDevices(DEVICE_FOUND Found) { UsbSetUpDevices(Found); }
} // namespace xk::hardware::usb
#else
typedef USB_DEVICE_FOUND DEVICE_FOUND;
#endif
