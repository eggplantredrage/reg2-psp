// CreateGLContext for the PSP: sceGu set up once, two RGB565 framebuffers at the start of VRAM (dithered), no depth
// buffer: the game draws back to front. The rest of VRAM (about 1.4 MB) is left for a texture cache later.
#include <malloc.h>
#include "gu_context.hpp"
#include "../renderer/gl_context.hpp"
#include "psp_types.hpp"
#include <pspdisplay.h>
#include <pspgu.h>
#include <pspkernel.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool port_LowMemory();

namespace
{
const int kBufferWidth = 512; // the GE's framebuffer stride, in pixels
const size_t kFrameBytes = (size_t)kBufferWidth * GuContext::kScreenH * 2;
// One frame's commands and vertices; the renderer syncs at the end of each frame, so one list is enough. A
// megabyte, a quarter in the 32 MB memory mode (a busy street takes under 40 KB), from the heap.
size_t sListBytes;
unsigned int* sList;
bool sUp;
bool sVsync = true;
int sFramesShown;

class GuDisplayContext : public IGLContext
{
  public:
    ~GuDisplayContext()
    {
        if (sUp)
        {
            sceGuTerm();
            sUp = false;
        }
    }
    void* GetProcAddress(const char*) { return 0; }
    void GetDrawableSize(int* pW, int* pH)
    {
        *pW = GuContext::kScreenW;
        *pH = GuContext::kScreenH;
    }
    // The renderer's Present swaps (GuContext::Swap): it must wait for the GE first.
    void SwapBuffers() {}
    void MakeCurrent() {}
};
} // namespace

unsigned long long GLWindowFlags()
{
    return 0;
}

IGLContext* CreateGLContext(SDL_Window*, const char** ppError)
{
    if (!sUp)
    {
        const char* vsync = getenv("GTA2_PSP_VSYNC");
        sVsync = !(vsync && strcmp(vsync, "0") == 0);

        GuContext::Trace("psp: GE set-up: sceGuInit");
        sListBytes = port_LowMemory() ? 256 * 1024 : 1024 * 1024;
        sList = (unsigned int*)memalign(64, sListBytes);
        if (!sList)
        {
            if (ppError)
            {
                *ppError = "no memory for the GE's display list";
            }
            return 0;
        }
        // The list is written through its uncached mirror (sceGuStart): no dirty cache line of it may be written back
        // over it later.
        sceKernelDcacheWritebackInvalidateRange(sList, sListBytes);
        sceGuInit();
        GuContext::Trace("psp: GE set-up: first list");
        sceGuStart(GU_DIRECT, sList);
        // VRAM-relative: framebuffer 0, then 1, then a depth buffer the GE is never told to use (no depth test,
        // no depth writes), so that its address points at no framebuffer.
        sceGuDrawBuffer(GU_PSM_5650, (void*)0, kBufferWidth);
        sceGuDispBuffer(GuContext::kScreenW, GuContext::kScreenH, (void*)kFrameBytes, kBufferWidth);
        sceGuDepthBuffer((void*)(2 * kFrameBytes), kBufferWidth);
        sceGuOffset(2048 - GuContext::kScreenW / 2, 2048 - GuContext::kScreenH / 2);
        sceGuViewport(2048, 2048, GuContext::kScreenW, GuContext::kScreenH);
        sceGuDepthRange(65535, 0);
        sceGuScissor(0, 0, GuContext::kScreenW, GuContext::kScreenH);
        sceGuEnable(GU_SCISSOR_TEST);
        sceGuDisable(GU_DEPTH_TEST);
        sceGuDepthMask(GU_TRUE); // no depth writes
        sceGuDisable(GU_CULL_FACE);
        sceGuEnable(GU_CLIP_PLANES);
        sceGuEnable(GU_DITHER);
        sceGuShadeModel(GU_SMOOTH);
        sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
        sceGuTexWrap(GU_CLAMP, GU_CLAMP);
        sceGuTexOffset(0.0f, 0.0f);
        sceGuTexScale(1.0f, 1.0f);
        sceGuAlphaFunc(GU_GEQUAL, 128, 0xFF);
        sceGuClearColor(0xFF000000);
        sceGuClear(GU_COLOR_BUFFER_BIT);
        sceGuFinish();
        GuContext::Trace("psp: GE set-up: sync");
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
        GuContext::Trace("psp: GE set-up: display on");
        sceDisplayWaitVblankStart();
        sceGuDisplay(GU_TRUE);
        sUp = true;
        fprintf(stderr, "psp: GE up, 480x272 RGB565, vsync %s\n", sVsync ? "on" : "off");
    }
    if (ppError)
    {
        *ppError = "";
    }
    return new GuDisplayContext;
}

namespace GuContext
{
unsigned int* List()
{
    return sUp ? sList : 0;
}

size_t ListBytes()
{
    return sListBytes;
}

bool Tracing()
{
    static const bool sAlways = getenv("GTA2_PSP_TRACE") && strcmp(getenv("GTA2_PSP_TRACE"), "1") == 0;
    return sAlways || sFramesShown < 3;
}

void Trace(const char* format, ...)
{
    if (!Tracing())
    {
        return;
    }
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

void FrameShown()
{
    sFramesShown++;
    if (sFramesShown == 3)
    {
        Trace("psp: three frames shown, start-up trace off");
    }
}

void RestoreDisplay()
{
    if (sUp)
    {
        sceDisplayWaitVblankStart();
        sceGuDisplay(GU_TRUE);
    }
}

void Swap()
{
    if (sVsync)
    {
        sceDisplayWaitVblankStart();
    }
    sceGuSwapBuffers();
}
} // namespace GuContext
