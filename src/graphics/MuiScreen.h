#pragma once

#include "configuration.h"

namespace graphics
{
#if HAS_TFT && defined(T_LORA_PAGER)
bool isMuiScreenSleeping();
void wakeMuiScreenForMotion();
#else
inline bool isMuiScreenSleeping() { return false; }
inline void wakeMuiScreenForMotion() {}
#endif

#if HAS_TFT && defined(HAS_QZSS_DCR)
void showMuiScreenForReceivedMessage();
#else
inline void showMuiScreenForReceivedMessage() {}
#endif
} // namespace graphics
