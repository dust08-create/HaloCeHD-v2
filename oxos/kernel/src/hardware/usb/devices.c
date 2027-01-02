// SPDX-License-Identifier: GPL-2.0-only
// The devices on the USB ports (spec/oxos_internal/32 §2-4): every device on the root hub's ports is given an address and its first configuration, a hub's own
// ports too (each Xbox controller is a hub with the pad and its memory-unit slots on it), and every device that is not a hub is handed to the caller.
// Boot-only.
#include <hardware/usb/usb.h>
#include <core/core.h>
#include <diagnostics/diagnostics.h>

#if !H720_BESPOKE
#pragma code_seg(".xkb")
#pragma const_seg(".xka$y")

// USB standard requests and descriptor types (USB 2.0 chapter 9, chapter 11 for hubs).
#define REQUEST_GET_STATUS ((UCHAR)0)
#define REQUEST_CLEAR_FEATURE ((UCHAR)1)
#define REQUEST_SET_FEATURE ((UCHAR)3)
#define REQUEST_SET_ADDRESS ((UCHAR)5)
#define REQUEST_GET_DESCRIPTOR ((UCHAR)6)
#define REQUEST_SET_CONFIGURATION ((UCHAR)9)
#define TO_DEVICE ((UCHAR)0x00)
#define FROM_DEVICE ((UCHAR)0x80)
#define FROM_HUB ((UCHAR)0xA0)
#define TO_HUB_PORT ((UCHAR)0x23)
#define FROM_HUB_PORT ((UCHAR)0xA3)
#define DESCRIPTOR_DEVICE ((USHORT)0x0100)
#define DESCRIPTOR_CONFIGURATION ((USHORT)0x0200)
#define DESCRIPTOR_HUB ((USHORT)0x2900)
#define CLASS_HUB ((UCHAR)0x09)
#define HUB_PORT_RESET ((USHORT)4)
#define HUB_PORT_POWER ((USHORT)8)
#define HUB_C_PORT_CONNECTION ((USHORT)16)
#define HUB_C_PORT_RESET ((USHORT)20)

// Hubs followed from a root port: a controller is a hub (1); xemu puts its own hub in front of the controllers (2).
#define MAX_HUB_DEPTH 3U

static UCHAR LastAddress;            // the last address given
static USB_DEVICE_FOUND DeviceFound; // UsbSetUpDevices's caller

static void SleepMs(ULONG Ms) {
    SleepMilliseconds(Ms);
}

static void SetUpDevice(bool LowSpeed, ULONG Depth);

// A hub's ports: powered, then each connected one reset and its device set up.
static void SetUpHub(const USB_DEVICE *Hub, ULONG Depth) {
    UCHAR descriptor[9];
    if (UsbControlTransfer(Hub, FROM_HUB, REQUEST_GET_DESCRIPTOR, DESCRIPTOR_HUB, 0, sizeof(descriptor), descriptor) < 6)
        return;
    ULONG ports = descriptor[2] < 8 ? descriptor[2] : 7;
    for (USHORT p = 1; p <= ports; p++)
        UsbControlTransfer(Hub, TO_HUB_PORT, REQUEST_SET_FEATURE, HUB_PORT_POWER, p, 0, NULL);
    SleepMs((ULONG)descriptor[5] * 2 + 100); // the hub's power-good time (2 ms units), then 100 ms for its devices to settle
    for (USHORT p = 1; p <= ports; p++) {
        UCHAR status[4];
        if (UsbControlTransfer(Hub, FROM_HUB_PORT, REQUEST_GET_STATUS, 0, p, 4, status) != 4 || !(status[0] & 1u))
            continue; // nothing connected
        UsbControlTransfer(Hub, TO_HUB_PORT, REQUEST_SET_FEATURE, HUB_PORT_RESET, p, 0, NULL);
        for (ULONG ms = 0; ms < 100; ms += 10) {
            SleepMs(10);
            if (UsbControlTransfer(Hub, FROM_HUB_PORT, REQUEST_GET_STATUS, 0, p, 4, status) == 4 && (status[2] & 0x10u))
                break; // the reset has ended
        }
        UsbControlTransfer(Hub, TO_HUB_PORT, REQUEST_CLEAR_FEATURE, HUB_C_PORT_RESET, p, 0, NULL);
        UsbControlTransfer(Hub, TO_HUB_PORT, REQUEST_CLEAR_FEATURE, HUB_C_PORT_CONNECTION, p, 0, NULL);
        if (!(status[0] & 2u)) // not enabled
            continue;
        SleepMs(10); // reset recovery
        SetUpDevice((status[1] & 0x02u) != 0, Depth + 1);
    }
}

// The device just reset at address 0 (behind Depth hubs): an address, its configuration, then a hub's ports, or (any other device, or a hub too deep to follow)
// the device handed to the caller.
static void SetUpDevice(bool LowSpeed, ULONG Depth) {
    USB_DEVICE device = {0, 8, LowSpeed};
    UCHAR head[8];
    if (UsbControlTransfer(&device, FROM_DEVICE, REQUEST_GET_DESCRIPTOR, DESCRIPTOR_DEVICE, 0, 8, head) < 8)
        return;
    device.MaxPacket0 = head[7] ? head[7] : 8;
    UCHAR address = ++LastAddress;
    if (address > 127 || UsbControlTransfer(&device, TO_DEVICE, REQUEST_SET_ADDRESS, address, 0, 0, NULL) < 0)
        return;
    device.Address = address;
    SleepMs(2); // the device takes its address
    UCHAR config[256];
    if (UsbControlTransfer(&device, FROM_DEVICE, REQUEST_GET_DESCRIPTOR, DESCRIPTOR_CONFIGURATION, 0, 9, config) < 9)
        return;
    ULONG total = (ULONG)config[2] | ((ULONG)config[3] << 8);
    if (total > sizeof(config))
        total = sizeof(config);
    LONG length = UsbControlTransfer(&device, FROM_DEVICE, REQUEST_GET_DESCRIPTOR, DESCRIPTOR_CONFIGURATION, 0, (USHORT)total, config);
    // A hub by its device class or by one of its interfaces.
    bool hub = head[4] == CLASS_HUB;
    for (LONG i = 0; i + 2 <= length && config[i] >= 2; i += config[i]) {
        if (config[i + 1] == 4 && i + 6 <= length) // an interface
            hub = hub || (config[i + 5] == CLASS_HUB);
    }
    if (UsbControlTransfer(&device, TO_DEVICE, REQUEST_SET_CONFIGURATION, config[5], 0, 0, NULL) < 0)
        return;
    if (hub && Depth < MAX_HUB_DEPTH) {
        SetUpHub(&device, Depth);
        return;
    }
    DeviceFound(&device, config, length);
}

void UsbSetUpDevices(USB_DEVICE_FOUND Found) {
    DeviceFound = Found;
    LastAddress = 0;
    for (ULONG p = 0; p < UsbRootPorts(); p++) {
        bool lowSpeed;
        if (UsbResetPort(p, &lowSpeed))
            SetUpDevice(lowSpeed, 0);
    }
}
#endif // !H720_BESPOKE
