// The PSP's display: the GE's two 16-bit framebuffers in VRAM and the display list the renderer fills each frame.
#pragma once

#include <stddef.h>

namespace GuContext
{
const int kScreenW = 480;
const int kScreenH = 272;

// Null until CreateGLContext has succeeded.
unsigned int* List();
size_t ListBytes();

// sceGuSwapBuffers after the GE is done, on the vertical blank unless GTA2_PSP_VSYNC=0.
void Swap();
// The display back on the GE's framebuffers after something else showed its own (the lobby's debug screen).
void RestoreDisplay();

// Start-up trace in the log (stderr, unbuffered): each step of the GE's set-up and of the first frames, so a crash on
// hardware shows the last one reached. On until the third frame is shown, or always with GTA2_PSP_TRACE=1.
bool Tracing();
void Trace(const char* format, ...) __attribute__((format(printf, 1, 2)));
void FrameShown();
} // namespace GuContext
