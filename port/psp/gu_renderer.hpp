// The PSP backend: GLRenderer's interface (gl_renderer.hpp) drawn with the GE through sceGu, on the 480x272 screen,
// with the classic look only (no per-pixel lighting, shadows or bloom), as the 3DS's citro3d one (port/3ds).
//
// The game draws in logical pixels (846x480 for the PSP's 16:9 screen, port/compat/src/video_port.cpp GameSize);
// the projection scales them by 272/480 to the screen. Vertices go through the GE's transform with w = 1/rhw, so
// textures are perspective correct on the buildings' walls, as with D3D's pre-transformed vertices.
#pragma once

#include "../renderer/renderer.hpp"
#include <vector>

class GuRenderer : public IRenderer
{
  public:
    typedef void* (*Loader)(const char* name);

    GuRenderer();
    ~GuRenderer();

    // The loader is OpenGL's; the GE needs none. The display (gu_context.cpp) must be up.
    bool Init(Loader loader, const char** ppError);
    void Shutdown();

    void SetLogicalSize(s32 width, s32 height);
    void SetSmoothMagnify(bool) {}
    s32 LogicalWidth() const { return mLogicalW; }
    s32 LogicalHeight() const { return mLogicalH; }
    s32 TargetWidth() const { return mLogicalW; }
    s32 TargetHeight() const { return mLogicalH; }

    void Clear(u8 r, u8 g, u8 b, s32 left, s32 top, s32 right, s32 bottom);
    // The game's 16-bit CPU surface (RGB565); pixels equal to key are left out.
    void CompositeSurface(const u16* pPixels, s32 pitchBytes, s32 width, s32 height, u16 key);
    void FinishFrame();
    // Ends the frame: waits for the GE, then swaps the framebuffers (on the vertical blank unless GTA2_PSP_VSYNC=0).
    void Present(s32 drawableW, s32 drawableH);
    void ThrottleFrames() {}
    void SetGamma(f32, f32, f32) {}
    void ReadLogical(std::vector<u8>& out) { out.assign((size_t)mLogicalW * mLogicalH * 4, 0); }
    void SetVertexOffset(f32, f32) {}
    void SetSampleShift(f32) {}
    void SetOptions(const RenderOptions& options) { mOptions = options; }
    s32 MaxSamples() const { return 0; }

    RTexture* CreateTexture() override;
    // The renderer's conversion buffer, as count RGBA texels: an image built there and uploaded square at a power of
    // two converts in place, no buffer of its own (the minimap's, on the PSP-1000's small heap).
    u32* Scratch(size_t count);
    void UploadTexture(RTexture* pTex, s32 width, s32 height, const u32* pRgba, RMipmaps mipmaps, u32 texels = 0) override;
    void FreeTexture(RTexture* pTex) override;
    void SetEvictable(RTexture* pTex) override;
    bool Evicted(RTexture* pTex) const override;
    void BeginScene() override {}
    void EndScene() override;
    void DrawTriangles(const RVertex* pVerts, s32 count, RTexture* pTex, u32 state) override;
    void DrawFan(const RVertex* pVerts, s32 count, RTexture* pTex, u32 state) override;
    void SetClipRect(f32 left, f32 top, f32 right, f32 bottom) override;
    const RenderOptions& Options() const override { return mOptions; }
    // No vertex shader: gbh_api.cpp lights the vertices (LightVertex) and passes their colours.
    void SetLights(const RLight*, s32, const f32*, f32) override {}
    s32 MaxShaderLights() const override { return -1; }
    u32 GetDrawCallCount() const override { return mDrawCalls; }
    u32 GetUploadCount() const { return mUploads; }
    u32 GetVertexCount() const { return mVertices; }

    struct Impl;

  private:
    Impl* mImpl;
    RenderOptions mOptions;
    s32 mLogicalW;
    s32 mLogicalH;
    u32 mDrawCalls;
    u32 mUploads;
    u32 mVertices;
};
