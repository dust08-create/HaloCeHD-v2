// The pads' state while titles run (pad_reports.c, spec/oxos_internal/22 §9, spec/oxos_internal/34 §7.3): read from the USB host controllers' done lists
// at their interrupts, before the title's own USB interrupt routine, for every title however it was built. Resident (unlike the rest of src/hardware/usb/,
// which is boot-only).
#pragma once
#include <core/core.h>

static inline bool DecodePadReportPtr(const UCHAR *Report, OXOS_PAD_STATE *State) {
    if (Report[0] != 0 || Report[1] != 0x14)
        return false;
    if ((Report[2] & 0x03) == 0x03 || (Report[2] & 0x0C) == 0x0C) // up + down, left + right
        return false;
    ULONG buttons = Report[2];
    for (ULONG i = 0; i < 8; i++) {
        State->Analog[i] = Report[4 + i];
        if (Report[4 + i] > 0x80)
            buttons |= 0x100u << i;
    }
    State->Buttons = buttons;
    State->ThumbLX = (SHORT)(Report[12] | Report[13] << 8);
    State->ThumbLY = (SHORT)(Report[14] | Report[15] << 8);
    State->ThumbRX = (SHORT)(Report[16] | Report[17] << 8);
    State->ThumbRY = (SHORT)(Report[18] | Report[19] << 8);
    return true;
}

#ifdef __cplusplus
namespace xk::hardware::usb {
constexpr ULONG PAD_SLOTS = 4; // pads tracked at once (OXOS_PAD_STATE::Port)
static inline bool DecodePadReport(const UCHAR *Report, OXOS_PAD_STATE &State) {
    return DecodePadReportPtr(Report, &State);
}
extern "C" {
#else
#define PAD_SLOTS ((ULONG)4)
static inline bool DecodePadReport(const UCHAR *Report, OXOS_PAD_STATE *State) {
    return DecodePadReportPtr(Report, State);
}
#endif

BOOLEAN GetPadState(ULONG Port, OXOS_PAD_STATE *State); // exported as oxos_pad_state
void StartPadReports(void);
void ReadPadReports(ULONG Irq);
void AddPadReport(ULONG Buffer, const UCHAR *Report);
ULONG TakePadChanges(void);
void CheckPadLastResort(void);

#ifdef __cplusplus
} // extern "C"
static inline BOOLEAN GetPadState(ULONG Port, OXOS_PAD_STATE &State) {
    return GetPadState(Port, &State);
}
} // namespace xk::hardware::usb
#endif
