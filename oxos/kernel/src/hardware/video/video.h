// Video (src/hardware/video/): the AV pack, the video encoders (Conexant, Focus, Xcalibur) and display modes, and the boot display (video.cpp; spec/stock/12
// §4, spec/stock/17-20, spec/oxos_internal/02); the NV2A graphics engine's set-up at a cold boot (nv2a.cpp, spec/oxos_internal/24) with its default channel
// context (gpu_context.h).
#pragma once
#include <core/core.h>
#include <runtime/types.h>

// The AV exports (video.cpp) and the SMC's AV pack code read at the cold boot (7 = none): a 32-bit variable, as titles read it.
XBAPI ULONG NTAPI AvSetDisplayMode(PVOID RegisterBase, ULONG Step, ULONG Mode, ULONG Format, ULONG Pitch, ULONG FrameBuffer);
XBAPI void NTAPI AvSendTVEncoderOption(PVOID RegisterBase, ULONG Option, ULONG Param, PULONG Result);
XBAPI PVOID NTAPI AvGetSavedDataAddress(void);
XBAPI_EXTERN ULONG HalBootSMCVideoMode;

#ifdef __cplusplus
namespace xk::hardware::video {
constexpr LONG DISPLAY_FREE = 0, DISPLAY_MODE_CHANGE = 1, DISPLAY_PICTURE = 2;
constexpr ULONG XC_SHADOW_REGISTERS = 0x90;
extern "C" {
#else
#define DISPLAY_FREE ((LONG)0)
#define DISPLAY_MODE_CHANGE ((LONG)1)
#define DISPLAY_PICTURE ((LONG)2)
#define XC_SHADOW_REGISTERS 0x90U
#endif

void InitVideo(void);
void ResetQuickRebootVideo(void);
ULONG BootModeWord(void);
void PrepareBootDisplay(void);
ULONG GetDisplayState(UCHAR *Cr25Bits);
void SetDisplayState(ULONG Mode, UCHAR Cr25Bits);
void LoadBootGamma(void);
void VideoTablesInUse(ULONG_PTR *Start, ULONG_PTR *End);
void SmcSetOutputs(bool Enable);
void KeepScreenUntilNextMode(PVOID Screen);
bool LockDisplay(LONG User);
void UnlockDisplay(LONG User);
bool IsDisplayModeChanging(void);
void MoveSavedDisplay(void);
extern volatile UCHAR EncoderAddress;
extern volatile ULONG ScreenWidth;
extern volatile bool ScreenInterlaced;
extern volatile ULONG EncoderProgrammed;
extern volatile ULONG EncoderMismatches;
extern volatile ULONG XcShadow[XC_SHADOW_REGISTERS];

void InitGraphicsEngine(void);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::hardware::video
#endif
