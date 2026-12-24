// GuRenderer: the game's draws on the GE (see gu_renderer.hpp).
//
// - Vertices: the game's pre-transformed ones (logical pixels, rhw) go through the GE's transform as
//   (x * w, y * w, w) with w = 1 / rhw, and a projection whose w is that third component: the GE divides back,
//   so positions land where D3D put them and textures are interpolated perspective correct.
// - Textures: 16-bit (565 opaque, 5551 for binary alpha, 4444 otherwise), padded to powers of two, swizzled, in
//   main RAM. The game's textures (SetEvictable) live within a budget (GTA2_PSP_TEXMB, default 12): the least
//   recently drawn go when it runs short, and the game uploads them again (Evicted).
// - Memory the GE may still read (a freed or replaced texture) is freed after the frame's sync.
// - Draws are batched while texture, state and scissor stay the same, into the display list's own memory.
#include "gu_renderer.hpp"
#include "gu_context.hpp"
#include "minimap_psp.hpp"
#include <malloc.h>
#include "psp_types.hpp"
#include <pspgu.h>
#include <pspkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool port_LowMemory();
void port_AllocDump();

namespace
{
const s32 kMaxTexSize = 512; // the GE's limit
const s32 kMinTexSize = 8;   // swizzling works on 16-byte by 8-row blocks
const s32 kMaxBatchVerts = 4096;
// Leaves a quarter of the list (GuContext::ListBytes) for the commands between the batches.
size_t MaxFrameVertexBytes()
{
    return GuContext::ListBytes() / 4 * 3;
}
// The CPU surface as 5551, 1024 texels a row (the widest the game draws, 846, fits), drawn in 256-wide strips.
const s32 kSurfaceStride = 1024;
const s32 kSurfaceRows = 512;
const s32 kStripW = 256;
const s32 kMaxStrips = kSurfaceStride / kStripW;

struct GuVertex
{
    f32 u, v;
    u32 colour; // bytes r, g, b, a: the GE's 8888
    f32 x, y, z;
};
const int kVertexFormat = GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D;

struct ScreenRect
{
    s32 x0, y0, x1, y1;
    bool operator!=(const ScreenRect& o) const { return x0 != o.x0 || y0 != o.y0 || x1 != o.x1 || y1 != o.y1; }
};

s32 Pow2(s32 n)
{
    s32 p = kMinTexSize;
    while (p < n)
    {
        p <<= 1;
    }
    return p;
}

u32 ScanTexels(const u32* pRgba, size_t count, RMipmaps mipmaps)
{
    u32 bits = RTX_KNOWN | RTX_OPAQUE | RTX_BINARY | RTX_4444 | RTX_565;
    for (size_t i = 0; i < count && (bits & (RTX_OPAQUE | RTX_BINARY)); i++)
    {
        bits &= TexelBits(pRgba[i], mipmaps);
    }
    return bits;
}

inline u16 To5650(u32 c)
{
    const u32 r = c & 0xFF, g = (c >> 8) & 0xFF, b = (c >> 16) & 0xFF;
    return (u16)((r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11));
}

inline u16 To5551(u32 c)
{
    const u32 r = c & 0xFF, g = (c >> 8) & 0xFF, b = (c >> 16) & 0xFF, a = c >> 24;
    return (u16)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | (a >= 128 ? 0x8000 : 0));
}

inline u16 To4444(u32 c)
{
    const u32 r = c & 0xFF, g = (c >> 8) & 0xFF, b = (c >> 16) & 0xFF, a = c >> 24;
    return (u16)((r >> 4) | ((g >> 4) << 4) | ((b >> 4) << 8) | ((a >> 4) << 12));
}

// Linear rows (widthBytes each, a multiple of 16; height a multiple of 8) to the GE's swizzled layout.
void Swizzle(u8* pOut, const u8* pIn, u32 widthBytes, u32 height)
{
    const u32 widthBlocks = widthBytes / 16;
    const u32 heightBlocks = height / 8;
    const u32 srcPitch = (widthBytes - 16) / 4;
    const u32 srcRow = widthBytes * 8;
    const u8* pYSrc = pIn;
    u32* pDst = (u32*)pOut;
    for (u32 by = 0; by < heightBlocks; by++)
    {
        const u8* pXSrc = pYSrc;
        for (u32 bx = 0; bx < widthBlocks; bx++)
        {
            const u32* pSrc = (const u32*)pXSrc;
            for (u32 j = 0; j < 8; j++)
            {
                *pDst++ = *pSrc++;
                *pDst++ = *pSrc++;
                *pDst++ = *pSrc++;
                *pDst++ = *pSrc++;
                pSrc += srcPitch;
            }
            pXSrc += 16;
        }
        pYSrc += srcRow;
    }
}
} // namespace

struct RTexture
{
    u16* mData;         // null: no storage (never uploaded, evicted, or out of memory)
    s32 mTw, mTh;       // storage size, powers of two
    s32 mBufW;          // the row stride the GE reads, in texels
    int mFormat;        // GU_PSM_*
    bool mSwizzled;
    bool mStatic;       // the CPU surface's strips: storage not owned
    f32 mScaleU, mScaleV; // the content's part of the storage
    u32 mBytes;
    bool mEvictable;
    bool mEvicted;
    bool mDirty;        // uploaded since the GE's texture cache last saw it bound
    u32 mUsedFrame;
    u32 mFailedFrame;   // an upload that did not fit: Evicted asks again from the next frame on
    RTexture* mPrev;
    RTexture* mNext;
};

// The 32 MB memory mode's textures, in one block taken at start-up: allocated and freed in it (first fit, freed
// spans merged), so their coming and going does not cut the heap into pieces too small for the game's next
// large allocation, as it did after a few minutes in a city.
class TexArena
{
  public:
    bool Init(size_t bytes)
    {
        mBase = (u8*)memalign(64, bytes);
        if (!mBase)
        {
            return false;
        }
        mSize = bytes;
        mFree.clear();
        mFree.push_back({0, (u32)bytes});
        return true;
    }

    bool Owns(const void* p) const
    {
        return mBase && (const u8*)p >= mBase && (const u8*)p < mBase + mSize;
    }

    void* Alloc(size_t bytes)
    {
        // 64 bytes ahead of each block hold its size; blocks stay 64-byte aligned, as the GE wants.
        const u32 need = (u32)((bytes + 63) & ~(size_t)63) + 64;
        for (size_t i = 0; i < mFree.size(); i++)
        {
            if (mFree[i].mLen >= need)
            {
                const u32 off = mFree[i].mOff;
                mFree[i].mOff += need;
                mFree[i].mLen -= need;
                if (!mFree[i].mLen)
                {
                    mFree.erase(mFree.begin() + i);
                }
                memcpy(mBase + off, &need, 4);
                return mBase + off + 64;
            }
        }
        return 0;
    }

    void Free(void* p)
    {
        const u32 off = (u32)((u8*)p - mBase) - 64;
        u32 len;
        memcpy(&len, mBase + off, 4);
        size_t i = 0;
        while (i < mFree.size() && mFree[i].mOff < off)
        {
            i++;
        }
        mFree.insert(mFree.begin() + i, Span{off, len});
        if (i + 1 < mFree.size() && mFree[i].mOff + mFree[i].mLen == mFree[i + 1].mOff)
        {
            mFree[i].mLen += mFree[i + 1].mLen;
            mFree.erase(mFree.begin() + i + 1);
        }
        if (i > 0 && mFree[i - 1].mOff + mFree[i - 1].mLen == mFree[i].mOff)
        {
            mFree[i - 1].mLen += mFree[i].mLen;
            mFree.erase(mFree.begin() + i);
        }
    }

  private:
    struct Span
    {
        u32 mOff;
        u32 mLen;
    };
    u8* mBase = 0;
    size_t mSize = 0;
    std::vector<Span> mFree;
};

struct GuRenderer::Impl
{
    bool mInFrame = false;
    u32 mFrame = 1;
    f32 mScale = 1.0f;
    f32 mOriginX = 0.0f;
    f32 mOriginY = 0.0f;
    ScePspFMatrix4 mProjection;
    ScreenRect mLogicalRect = {0, 0, GuContext::kScreenW, GuContext::kScreenH};
    ScreenRect mClip = {0, 0, GuContext::kScreenW, GuContext::kScreenH};

    GuVertex mBatch[kMaxBatchVerts];
    s32 mBatchCount = 0;
    RTexture* mBatchTex = 0;
    u32 mBatchState = 0;
    ScreenRect mBatchScissor = {0, 0, 0, 0};
    size_t mFrameVertexBytes = 0;
    size_t mPeakVertexBytes = 0;
    bool mWarnedList = false;

    bool mStateValid = false;
    u32 mAppliedState = 0;
    RTexture* mAppliedTex = 0;
    ScreenRect mAppliedScissor = {0, 0, 0, 0};

    // Freed after the GE is done with the frame.
    std::vector<void*> mPendingFree;
    TexArena mArena; // the 32 MB memory mode's (otherwise memalign and free)

    void* TexAlloc(size_t bytes)
    {
        return port_LowMemory() ? mArena.Alloc(bytes) : memalign(64, bytes);
    }

    void TexFree(void* p)
    {
        if (mArena.Owns(p))
        {
            mArena.Free(p);
        }
        else
        {
            free(p);
        }
    }

    RTexture* mLruHead = 0; // least recently drawn first
    RTexture* mLruTail = 0;
    size_t mTexBytes = 0;
    size_t mBudget = 12u << 20;
    u32 mEvictions = 0;
    u32 mAllocFails = 0;
    size_t mPeakHeap = 0;

    std::vector<u32> mConvert; // 16-bit texels before swizzling (two per word, so it stays aligned)
    std::vector<u32> mHalf;    // a texture above 512 texels, halved

    u16* mSurface = 0;
    u32 mSurfaceUsed = 0; // the frame it was last drawn from

    bool AllocSurface()
    {
        mSurface = (u16*)memalign(64, (size_t)kSurfaceStride * kSurfaceRows * 2);
        if (!mSurface)
        {
            return false;
        }
        for (s32 i = 0; i < kMaxStrips; i++)
        {
            RTexture& t = mStrips[i];
            memset(&t, 0, sizeof(t));
            t.mData = mSurface + i * kStripW;
            t.mTw = kStripW;
            t.mTh = kSurfaceRows;
            t.mBufW = kSurfaceStride;
            t.mFormat = GU_PSM_5551;
            t.mStatic = true;
        }
        return true;
    }
    RTexture mStrips[kMaxStrips];

    void BeginFrame();
    void Flush();
    void ApplyState(u32 state, RTexture* pTex, const ScreenRect& scissor);
    void Append(const RVertex* pVerts, s32 count, RTexture* pTex, u32 state, bool fan);
    ScreenRect ToScreen(f32 left, f32 top, f32 right, f32 bottom) const;
    void UpdateProjection(s32 width, s32 height);

    void LruRemove(RTexture* pTex);
    void LruAppend(RTexture* pTex);
    bool EvictOne();
    void Release(RTexture* pTex);
    void FreeLater(void* p);
};

void GuRenderer::Impl::FreeLater(void* p)
{
    if (!p)
    {
        return;
    }
    if (mInFrame)
    {
        mPendingFree.push_back(p);
    }
    else
    {
        TexFree(p);
    }
}

void GuRenderer::Impl::LruRemove(RTexture* pTex)
{
    if (pTex->mPrev)
    {
        pTex->mPrev->mNext = pTex->mNext;
    }
    else if (mLruHead == pTex)
    {
        mLruHead = pTex->mNext;
    }
    if (pTex->mNext)
    {
        pTex->mNext->mPrev = pTex->mPrev;
    }
    else if (mLruTail == pTex)
    {
        mLruTail = pTex->mPrev;
    }
    pTex->mPrev = pTex->mNext = 0;
}

void GuRenderer::Impl::LruAppend(RTexture* pTex)
{
    pTex->mPrev = mLruTail;
    pTex->mNext = 0;
    if (mLruTail)
    {
        mLruTail->mNext = pTex;
    }
    else
    {
        mLruHead = pTex;
    }
    mLruTail = pTex;
}

// Drops the storage of a texture the game can upload again: never one drawn in this frame.
bool GuRenderer::Impl::EvictOne()
{
    for (RTexture* p = mLruHead; p; p = p->mNext)
    {
        if (p->mData && p->mUsedFrame != mFrame)
        {
            if (p == mBatchTex)
            {
                Flush();
            }
            Release(p);
            p->mEvicted = true;
            mEvictions++;
            return true;
        }
    }
    return false;
}

void GuRenderer::Impl::Release(RTexture* pTex)
{
    if (pTex == mAppliedTex)
    {
        mAppliedTex = 0;
    }
    if (pTex->mData && !pTex->mStatic)
    {
        FreeLater(pTex->mData);
        mTexBytes -= pTex->mBytes;
    }
    pTex->mData = 0;
    pTex->mBytes = 0;
}

ScreenRect GuRenderer::Impl::ToScreen(f32 left, f32 top, f32 right, f32 bottom) const
{
    ScreenRect r;
    r.x0 = (s32)((left - mOriginX) * mScale);
    r.y0 = (s32)((top - mOriginY) * mScale);
    r.x1 = (s32)((right - mOriginX) * mScale + 0.999f);
    r.y1 = (s32)((bottom - mOriginY) * mScale + 0.999f);
    r.x0 = r.x0 < 0 ? 0 : r.x0;
    r.y0 = r.y0 < 0 ? 0 : r.y0;
    r.x1 = r.x1 > GuContext::kScreenW ? GuContext::kScreenW : r.x1;
    r.y1 = r.y1 > GuContext::kScreenH ? GuContext::kScreenH : r.y1;
    return r;
}

// Logical pixels to the GE's clip space, with the vertex's third component as w (see the top of the file):
// ndc x = a x + b, ndc y = c y + d (the viewport turns y down).
void GuRenderer::Impl::UpdateProjection(s32 width, s32 height)
{
    const f32 sw = (f32)GuContext::kScreenW, sh = (f32)GuContext::kScreenH;
    mScale = sw / width < sh / height ? sw / width : sh / height;
    mOriginX = (width - sw / mScale) * 0.5f;
    mOriginY = (height - sh / mScale) * 0.5f;
    const f32 a = mScale / (sw * 0.5f);
    const f32 b = -mOriginX * a - 1.0f;
    const f32 c = -mScale / (sh * 0.5f);
    const f32 d = 1.0f - mOriginY * c;
    memset(&mProjection, 0, sizeof(mProjection));
    mProjection.x.x = a;
    mProjection.y.y = c;
    mProjection.z.x = b;
    mProjection.z.y = d;
    mProjection.z.w = 1.0f;
    mLogicalRect = ToScreen(0.0f, 0.0f, (f32)width, (f32)height);
    mClip = mLogicalRect;
}

void GuRenderer::Impl::BeginFrame()
{
    if (mInFrame)
    {
        return;
    }
    unsigned int* pList = GuContext::List();
    if (!pList)
    {
        return;
    }
    GuContext::Trace("psp: frame %u: begin", (unsigned)mFrame);
    sceGuStart(GU_DIRECT, pList);
    ScePspFMatrix4 identity;
    memset(&identity, 0, sizeof(identity));
    identity.x.x = identity.y.y = identity.z.z = identity.w.w = 1.0f;
    sceGuSetMatrix(GU_PROJECTION, &mProjection);
    sceGuSetMatrix(GU_VIEW, &identity);
    sceGuSetMatrix(GU_MODEL, &identity);
    sceGuScissor(0, 0, GuContext::kScreenW, GuContext::kScreenH);
    sceGuClearColor(0xFF000000);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    // Textures uploaded since the last frame may reuse memory the GE's texture cache still holds.
    sceGuTexFlush();
    mInFrame = true;
    mStateValid = false;
    mAppliedTex = 0;
    mFrameVertexBytes = 0;
}

void GuRenderer::Impl::ApplyState(u32 state, RTexture* pTex, const ScreenRect& scissor)
{
    if (!mStateValid || scissor != mAppliedScissor)
    {
        sceGuScissor(scissor.x0, scissor.y0, scissor.x1 - scissor.x0, scissor.y1 - scissor.y0);
        mAppliedScissor = scissor;
    }
    if (!mStateValid || state != mAppliedState)
    {
        if (state & RS_BLEND_ADD)
        {
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, 0xFFFFFFFF, 0xFFFFFFFF); // one, one
        }
        else if (state & (RS_BLEND_ALPHA | RS_SHADOW))
        {
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
        }
        else
        {
            sceGuDisable(GU_BLEND);
        }
        if (state & RS_ALPHA_TEST)
        {
            sceGuEnable(GU_ALPHA_TEST);
        }
        else
        {
            sceGuDisable(GU_ALPHA_TEST);
        }
        if (state & RS_NO_TEXTURE)
        {
            sceGuDisable(GU_TEXTURE_2D);
        }
        else
        {
            sceGuEnable(GU_TEXTURE_2D);
        }
        if (state & RS_FILTER_LINEAR)
        {
            sceGuTexFilter(GU_LINEAR, GU_LINEAR);
        }
        else
        {
            sceGuTexFilter(GU_NEAREST, GU_NEAREST);
        }
        mAppliedState = state;
    }
    if (pTex && !(state & RS_NO_TEXTURE) && (!mStateValid || pTex != mAppliedTex))
    {
        sceGuTexMode(pTex->mFormat, 0, 0, pTex->mSwizzled ? 1 : 0);
        sceGuTexImage(0, pTex->mTw, pTex->mTh, pTex->mBufW, pTex->mData);
        if (pTex->mDirty)
        {
            sceGuTexFlush();
            pTex->mDirty = false;
        }
        mAppliedTex = pTex;
    }
    mStateValid = true;
}

void GuRenderer::Impl::Flush()
{
    if (mBatchCount == 0 || !mInFrame)
    {
        mBatchCount = 0;
        return;
    }
    const size_t bytes = (size_t)mBatchCount * sizeof(GuVertex);
    if (mFrameVertexBytes + bytes > MaxFrameVertexBytes())
    {
        if (!mWarnedList)
        {
            fprintf(stderr, "psp: the frame's display list is full, the rest of its draws are dropped\n");
            mWarnedList = true;
        }
        mBatchCount = 0;
        return;
    }
    if (GuContext::Tracing())
    {
        GuContext::Trace("psp: frame %u: draw %d vertices, state %x, texture %p (%dx%d format %d), scissor %d %d %d %d",
                         (unsigned)mFrame, (int)mBatchCount, (unsigned)mBatchState, mBatchTex ? (void*)mBatchTex->mData : 0,
                         mBatchTex ? (int)mBatchTex->mTw : 0, mBatchTex ? (int)mBatchTex->mTh : 0, mBatchTex ? mBatchTex->mFormat : -1,
                         (int)mBatchScissor.x0, (int)mBatchScissor.y0, (int)mBatchScissor.x1, (int)mBatchScissor.y1);
    }
    ApplyState(mBatchState, mBatchTex, mBatchScissor);
    // The list is in uncached memory (sceGuStart maps it so): the GE reads what is written here.
    GuVertex* pDst = (GuVertex*)sceGuGetMemory((int)bytes);
    memcpy(pDst, mBatch, bytes);
    sceGuDrawArray(GU_TRIANGLES, kVertexFormat, mBatchCount, 0, pDst);
    mFrameVertexBytes += bytes;
    mBatchCount = 0;
}

void GuRenderer::Impl::Append(const RVertex* pVerts, s32 count, RTexture* pTex, u32 state, bool fan)
{
    BeginFrame();
    if (!mInFrame)
    {
        return;
    }
    if (!pTex || !pTex->mData || (state & RS_NO_TEXTURE))
    {
        pTex = 0;
        state |= RS_NO_TEXTURE;
    }
    // The screen shows the logical frame at 0.57: nearest sampling would drop texels.
    state |= RS_FILTER_LINEAR;
    state &= RS_ALPHA_TEST | RS_BLEND_ALPHA | RS_BLEND_ADD | RS_FILTER_LINEAR | RS_NO_TEXTURE | RS_SHADOW;
    const s32 n = fan ? (count - 2) * 3 : count;
    if (mBatchCount > 0 && (pTex != mBatchTex || state != mBatchState || mClip != mBatchScissor || mBatchCount + n > kMaxBatchVerts))
    {
        Flush();
    }
    if (n > kMaxBatchVerts)
    {
        return;
    }
    mBatchTex = pTex;
    mBatchState = state;
    mBatchScissor = mClip;
    if (pTex)
    {
        if (pTex->mEvictable && pTex->mUsedFrame != mFrame)
        {
            LruRemove(pTex);
            LruAppend(pTex);
        }
        pTex->mUsedFrame = mFrame;
    }
    const f32 su = pTex ? pTex->mScaleU : 0.0f;
    const f32 sv = pTex ? pTex->mScaleV : 0.0f;
    GuVertex* pDst = mBatch + mBatchCount;
    for (s32 i = 0; i < n; i++)
    {
        // A fan's triangle t is corners 0, t + 1, t + 2.
        const s32 k = fan ? ((i % 3) == 0 ? 0 : i / 3 + (i % 3)) : i;
        const RVertex& s = pVerts[k];
        const f32 w = s.rhw > 0.0f ? 1.0f / s.rhw : 1.0f;
        GuVertex& d = pDst[i];
        d.u = s.u * su;
        d.v = s.v * sv;
        d.colour = s.rgba;
        d.x = s.x * w;
        d.y = s.y * w;
        d.z = w;
    }
    mBatchCount += n;
}

GuRenderer::GuRenderer() : mImpl(0), mLogicalW(640), mLogicalH(480), mDrawCalls(0), mUploads(0), mVertices(0)
{
}

GuRenderer::~GuRenderer()
{
    Shutdown();
}

bool GuRenderer::Init(Loader, const char** ppError)
{
    if (mImpl)
    {
        return true;
    }
    if (!GuContext::List())
    {
        if (ppError)
        {
            *ppError = "the GE is not set up";
        }
        return false;
    }
    Impl* p = new Impl;
    // The 32 MB memory mode's textures are a third the size (half-size tiles), and the heap is small: 1.4 MB of
    // them, in a block of their own with room for the ones never evicted (the minimap's). Its conversion scratch
    // is kept from the start too, at the largest size uploaded (a frontend picture, 512x256).
    if (port_LowMemory())
    {
        p->mBudget = (size_t)1400 * 1024;
        if (!p->mArena.Init((size_t)1664 * 1024))
        {
            delete p;
            if (ppError)
            {
                *ppError = "no memory for the textures";
            }
            return false;
        }
        p->mConvert.reserve(512 * 256 / 2);
    }
    if (const char* mb = getenv("GTA2_PSP_TEXMB"))
    {
        const int v = atoi(mb);
        p->mBudget = v > 0 ? (size_t)v << 20 : p->mBudget;
    }
    // The 32 MB memory mode takes the CPU surface's megabyte when the game draws on it (the frontend, messages)
    // and gives it back once it has gone unused for a few seconds (FinishFrame).
    if (!port_LowMemory() && !p->AllocSurface())
    {
        delete p;
        if (ppError)
        {
            *ppError = "no memory for the CPU surface";
        }
        return false;
    }
    mImpl = p;
    p->UpdateProjection(mLogicalW, mLogicalH);
    fprintf(stderr, "psp: renderer up, texture budget %u MB\n", (unsigned)(p->mBudget >> 20));
    return true;
}

void GuRenderer::Shutdown()
{
    Impl* p = mImpl;
    if (!p)
    {
        return;
    }
    PspMinimap::Shutdown(*this);
    if (p->mInFrame)
    {
        sceGuFinish();
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
        p->mInFrame = false;
    }
    for (size_t i = 0; i < p->mPendingFree.size(); i++)
    {
        p->TexFree(p->mPendingFree[i]);
    }
    free(p->mSurface);
    delete p;
    mImpl = 0;
}

void GuRenderer::SetLogicalSize(s32 width, s32 height)
{
    if (width <= 0 || height <= 0)
    {
        return;
    }
    if (mImpl)
    {
        mImpl->Flush();
    }
    mLogicalW = width;
    mLogicalH = height;
    if (!mImpl)
    {
        return;
    }
    mImpl->UpdateProjection(width, height);
    if (mImpl->mInFrame)
    {
        sceGuSetMatrix(GU_PROJECTION, &mImpl->mProjection);
        mImpl->mStateValid = false;
    }
    fprintf(stderr, "psp: logical %dx%d, scale %.4f\n", (int)width, (int)height, mImpl->mScale);
}

void GuRenderer::Clear(u8 r, u8 g, u8 b, s32 left, s32 top, s32 right, s32 bottom)
{
    if (!mImpl)
    {
        return;
    }
    if (left == 0 && top == 0 && right == 0 && bottom == 0)
    {
        right = mLogicalW;
        bottom = mLogicalH;
    }
    left = left > 0 ? left : 0;
    top = top > 0 ? top : 0;
    right = right < mLogicalW ? right : mLogicalW;
    bottom = bottom < mLogicalH ? bottom : mLogicalH;
    if (left >= right || top >= bottom)
    {
        return;
    }
    RVertex v[4];
    memset(v, 0, sizeof(v));
    const f32 xs[4] = {(f32)left, (f32)right, (f32)right, (f32)left};
    const f32 ys[4] = {(f32)top, (f32)top, (f32)bottom, (f32)bottom};
    for (s32 i = 0; i < 4; i++)
    {
        v[i].x = xs[i];
        v[i].y = ys[i];
        v[i].rhw = 1.0f;
        v[i].rgba = r | (g << 8) | (b << 16) | 0xFF000000u;
    }
    const ScreenRect clip = mImpl->mClip;
    mImpl->mClip = mImpl->mLogicalRect;
    mImpl->Append(v, 4, 0, RS_NO_TEXTURE, true);
    mImpl->mClip = clip;
}

void GuRenderer::CompositeSurface(const u16* pPixels, s32 pitchBytes, s32 width, s32 height, u16 key)
{
    Impl* p = mImpl;
    if (!p || !pPixels || width <= 0 || height <= 0 || width > kSurfaceStride || height > kSurfaceRows)
    {
        return;
    }
    if (!p->mSurface && !p->AllocSurface())
    {
        return;
    }
    p->mSurfaceUsed = p->mFrame;
    p->BeginFrame();
    p->Flush();
    mUploads++;
    for (s32 y = 0; y < height; y++)
    {
        const u16* pRow = (const u16*)((const u8*)pPixels + (size_t)y * pitchBytes);
        u16* pDst = p->mSurface + (size_t)y * kSurfaceStride;
        for (s32 x = 0; x < width; x++)
        {
            const u16 c = pRow[x];
            // RGB565 to the GE's ABGR1555: red stays low, blue moves down a bit, green loses its lowest bit.
            pDst[x] = c == key ? 0 : (u16)(0x8000 | ((c >> 11) & 0x1F) | (((c >> 6) & 0x1F) << 5) | ((c & 0x1F) << 10));
        }
    }
    sceKernelDcacheWritebackRange(p->mSurface, (size_t)kSurfaceStride * height * 2);
    GuContext::Trace("psp: frame %u: CPU surface %dx%d", (unsigned)p->mFrame, (int)width, (int)height);
    const ScreenRect clip = p->mClip;
    p->mClip = p->mLogicalRect;
    for (s32 i = 0, x0 = 0; x0 < width && i < kMaxStrips; i++, x0 += kStripW)
    {
        const s32 w = width - x0 < kStripW ? width - x0 : kStripW;
        RTexture& strip = p->mStrips[i];
        strip.mScaleU = (f32)w / kStripW;
        strip.mScaleV = (f32)height / kSurfaceRows;
        strip.mDirty = true;
        RVertex v[4];
        memset(v, 0, sizeof(v));
        const f32 xs[4] = {(f32)x0, (f32)(x0 + w), (f32)(x0 + w), (f32)x0};
        const f32 ys[4] = {0.0f, 0.0f, (f32)height, (f32)height};
        const f32 us[4] = {0.0f, 1.0f, 1.0f, 0.0f};
        const f32 vs[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        for (s32 k = 0; k < 4; k++)
        {
            v[k].x = xs[k];
            v[k].y = ys[k];
            v[k].rhw = 1.0f;
            v[k].rgba = 0xFFFFFFFFu;
            v[k].u = us[k];
            v[k].v = vs[k];
        }
        p->Append(v, 4, &strip, RS_BLEND_ALPHA, true);
        p->Flush();
    }
    p->mClip = clip;
}

// GTA2_PSP_TESTPATTERN=1: a test card over each frame, through the same uploads and draws as the game's: vertex
// colours, a 565 checker (opaque), 5551 (alpha tested), 4444 (blended), additive light, a quad in perspective and a
// scissored one. For checking the GE path on hardware or in an emulator without the game's data.
namespace
{
RTexture* sTestTex[3];

void TestQuad(GuRenderer& r, RTexture* pTex, u32 state, f32 x0, f32 y0, f32 x1, f32 y1, const u32* pColours, f32 rhwTop = 1.0f,
              f32 rhwBottom = 1.0f)
{
    RVertex v[4];
    memset(v, 0, sizeof(v));
    const f32 xs[4] = {x0, x1, x1, x0}, ys[4] = {y0, y0, y1, y1}, us[4] = {0, 1, 1, 0}, vs[4] = {0, 0, 1, 1};
    for (s32 i = 0; i < 4; i++)
    {
        v[i].x = xs[i];
        v[i].y = ys[i];
        v[i].rhw = i < 2 ? rhwTop : rhwBottom;
        v[i].rgba = pColours[i];
        v[i].u = us[i];
        v[i].v = vs[i];
    }
    r.DrawFan(v, 4, pTex, state);
}
} // namespace

static void DrawTestPattern(GuRenderer& r)
{
    if (!sTestTex[0])
    {
        // 64x64 checkers: opaque, binary alpha (holes), and partial alpha (a horizontal ramp).
        std::vector<u32> texels(64 * 64);
        for (s32 k = 0; k < 3; k++)
        {
            for (s32 y = 0; y < 64; y++)
            {
                for (s32 x = 0; x < 64; x++)
                {
                    const bool on = ((x >> 3) ^ (y >> 3)) & 1;
                    u32 c = on ? 0xFF2080F0u : 0xFFF0F0F0u; // orange (r f0, g 80, b 20) and white
                    if (k == 1 && on)
                    {
                        c = 0; // holes
                    }
                    if (k == 2)
                    {
                        c = (c & 0x00FFFFFFu) | ((u32)(x * 4) << 24);
                    }
                    texels[(size_t)y * 64 + x] = c;
                }
            }
            sTestTex[k] = r.CreateTexture();
            r.UploadTexture(sTestTex[k], 64, 64, texels.data(), k == 2 ? RMIP_ALPHA : RMIP_NONE);
        }
    }
    const f32 w = (f32)r.LogicalWidth(), h = (f32)r.LogicalHeight();
    const u32 white[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    const u32 rgbw[4] = {0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u, 0xFFFFFFFFu}; // red, green, blue, white corners
    const u32 grey[4] = {0xFF404040u, 0xFF404040u, 0xFF404040u, 0xFF404040u};
    const u32 light[4] = {0xFF000060u, 0xFF006000u, 0xFF600000u, 0xFF606060u};
    r.SetClipRect(0, 0, w - 1, h - 1);
    TestQuad(r, 0, RS_NO_TEXTURE, 0, 0, w, h, grey);
    TestQuad(r, 0, RS_NO_TEXTURE, 20, 20, 220, 220, rgbw);
    TestQuad(r, sTestTex[0], 0, 240, 20, 440, 220, white);
    TestQuad(r, sTestTex[1], RS_ALPHA_TEST, 460, 20, 660, 220, white);
    TestQuad(r, sTestTex[2], RS_BLEND_ALPHA, 680, 20, 820, 220, white);
    TestQuad(r, sTestTex[0], RS_BLEND_ADD, 20, 260, 220, 460, light);
    // Perspective: the top edge 4 times farther than the bottom; the checker's rows narrow towards it.
    TestQuad(r, sTestTex[0], 0, 240, 260, 520, 460, white, 0.25f, 1.0f);
    // Scissored to its left half.
    r.SetClipRect(540, 260, 639, 459);
    TestQuad(r, sTestTex[0], 0, 540, 260, 740, 460, rgbw);
    r.SetClipRect(0, 0, w - 1, h - 1);
}

void GuRenderer::FinishFrame()
{
    if (mImpl)
    {
        mImpl->Flush();
    }
}

void GuRenderer::Present(s32, s32)
{
    Impl* p = mImpl;
    if (!p)
    {
        return;
    }
    // A frame without draws shows black.
    p->BeginFrame();
    if (!p->mInFrame)
    {
        return;
    }
    PspMinimap::Draw(*this);
    static const bool sTestPattern = getenv("GTA2_PSP_TESTPATTERN") && strcmp(getenv("GTA2_PSP_TESTPATTERN"), "1") == 0;
    if (sTestPattern)
    {
        DrawTestPattern(*this);
    }
    p->Flush();
    GuContext::Trace("psp: frame %u: finish (%u vertex bytes)", (unsigned)p->mFrame, (unsigned)p->mFrameVertexBytes);
    p->mPeakVertexBytes = p->mFrameVertexBytes > p->mPeakVertexBytes ? p->mFrameVertexBytes : p->mPeakVertexBytes;
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    GuContext::Trace("psp: frame %u: GE done", (unsigned)p->mFrame);
    p->mInFrame = false;
    for (size_t i = 0; i < p->mPendingFree.size(); i++)
    {
        p->TexFree(p->mPendingFree[i]);
    }
    p->mPendingFree.clear();
    if (p->mSurface && port_LowMemory() && p->mFrame - p->mSurfaceUsed > 180)
    {
        // The GE is done with this frame (sceGuSync above).
        free(p->mSurface);
        p->mSurface = 0;
    }
    GuContext::Swap();
    GuContext::Trace("psp: frame %u: shown", (unsigned)p->mFrame);
    GuContext::FrameShown();
    // GTA2_LOOP_STATS=1: memory every 5 seconds, beside the frame loop's figures.
    static const bool sStats = getenv("GTA2_LOOP_STATS") && strcmp(getenv("GTA2_LOOP_STATS"), "0") != 0;
    if (sStats && p->mFrame % 300 == 0)
    {
        // mallinfo walks the heap: only for the report, so the peak is the reports' highest.
        const struct mallinfo mi = mallinfo();
        p->mPeakHeap = (size_t)mi.uordblks > p->mPeakHeap ? (size_t)mi.uordblks : p->mPeakHeap;
        const f32 kMB = 1.0f / (1024 * 1024);
        fprintf(stderr, "psp: heap %.1f MB in use of %.1f MB taken, max %.1f MB; textures %.1f MB (%u evicted, %u failed); "
                "system free %.1f MB; list peak %u KB\n",
                mi.uordblks * kMB, mi.arena * kMB, p->mPeakHeap * kMB, p->mTexBytes * kMB, (unsigned)p->mEvictions,
                (unsigned)p->mAllocFails, sceKernelTotalFreeMemSize() * kMB, (unsigned)(p->mPeakVertexBytes / 1024));
        port_AllocDump();
    }
    p->mFrame++;
}

u32* GuRenderer::Scratch(size_t count)
{
    if (!mImpl)
    {
        return 0;
    }
    mImpl->mConvert.resize(count);
    return mImpl->mConvert.data();
}

RTexture* GuRenderer::CreateTexture()
{
    RTexture* pTex = new RTexture;
    memset(pTex, 0, sizeof(*pTex));
    return pTex;
}

void GuRenderer::UploadTexture(RTexture* pTex, s32 width, s32 height, const u32* pRgba, RMipmaps mipmaps, u32 texels)
{
    Impl* p = mImpl;
    if (!p || !pTex || !pRgba || width <= 0 || height <= 0)
    {
        return;
    }
    if (pTex == p->mBatchTex)
    {
        p->Flush();
    }
    mUploads++;
    // Above the GE's limit: halved (every other texel) until it fits.
    while (width > kMaxTexSize || height > kMaxTexSize)
    {
        const s32 hw = width > 1 ? width / 2 : 1, hh = height > 1 ? height / 2 : 1;
        p->mHalf.resize((size_t)hw * hh);
        for (s32 y = 0; y < hh; y++)
        {
            for (s32 x = 0; x < hw; x++)
            {
                p->mHalf[(size_t)y * hw + x] = pRgba[(size_t)(y * 2) * width + x * 2];
            }
        }
        pRgba = p->mHalf.data();
        width = hw;
        height = hh;
        texels = 0;
    }
    if (!(texels & RTX_KNOWN))
    {
        texels = ScanTexels(pRgba, (size_t)width * height, mipmaps);
    }
    const int fmt = (texels & RTX_OPAQUE) ? GU_PSM_5650 : (texels & RTX_BINARY) ? GU_PSM_5551 : GU_PSM_4444;
    const s32 tw = Pow2(width), th = Pow2(height);
    const u32 bytes = (u32)tw * th * 2;

    // The old storage goes once the GE is done with it.
    if (pTex->mEvictable)
    {
        p->LruRemove(pTex);
    }
    p->Release(pTex);
    pTex->mEvicted = false;
    if (pTex->mEvictable)
    {
        while (p->mTexBytes + bytes > p->mBudget && p->EvictOne())
        {
        }
    }
    u16* pData = (p->mTexBytes + bytes <= p->mBudget || !pTex->mEvictable) ? (u16*)p->TexAlloc(bytes) : 0;
    while (!pData && p->EvictOne())
    {
        pData = (u16*)p->TexAlloc(bytes);
    }
    if (!pData && port_LowMemory() && !pTex->mEvictable)
    {
        // The block full (the evicted storage comes back at the frame's end): a texture loaded once and never
        // again, as the minimap's, goes to the heap rather than staying blank.
        pData = (u16*)memalign(64, bytes);
    }
    if (pTex->mEvictable)
    {
        p->LruAppend(pTex);
    }
    if (!pData)
    {
        p->mAllocFails++;
        pTex->mEvicted = pTex->mEvictable;
        pTex->mFailedFrame = p->mFrame;
        return;
    }

    // To 16 bits in rows of the padded width (the padding repeats the edge texels, for filtering), then swizzled.
    // From the buffer itself (Scratch) only at the padded size: each 16-bit texel lands before the RGBA one it is
    // made from is read past.
    std::vector<u32> copy;
    if (pRgba == p->mConvert.data() && (tw != width || th != height))
    {
        copy.assign(pRgba, pRgba + (size_t)width * height);
        pRgba = copy.data();
    }
    if (pRgba != p->mConvert.data())
    {
        p->mConvert.resize(bytes / 4);
    }
    u16* pLinear = (u16*)p->mConvert.data();
    for (s32 y = 0; y < th; y++)
    {
        const u32* pRow = pRgba + (size_t)(y < height ? y : height - 1) * width;
        u16* pDst = pLinear + (size_t)y * tw;
        for (s32 x = 0; x < tw; x++)
        {
            const u32 c = pRow[x < width ? x : width - 1];
            pDst[x] = fmt == GU_PSM_5650 ? To5650(c) : fmt == GU_PSM_5551 ? To5551(c) : To4444(c);
        }
    }
    Swizzle((u8*)pData, (const u8*)pLinear, (u32)tw * 2, (u32)th);
    sceKernelDcacheWritebackRange(pData, bytes);

    pTex->mData = pData;
    pTex->mTw = tw;
    pTex->mTh = th;
    pTex->mBufW = tw;
    pTex->mFormat = fmt;
    pTex->mSwizzled = true;
    pTex->mScaleU = (f32)width / tw;
    pTex->mScaleV = (f32)height / th;
    pTex->mBytes = bytes;
    pTex->mDirty = true;
    p->mTexBytes += bytes;
    GuContext::Trace("psp: texture %dx%d as %dx%d format %d at %p", (int)width, (int)height, (int)tw, (int)th, fmt, (void*)pData);
}

void GuRenderer::SetEvictable(RTexture* pTex)
{
    if (!mImpl || !pTex || pTex->mEvictable)
    {
        return;
    }
    pTex->mEvictable = true;
    mImpl->LruAppend(pTex);
}

bool GuRenderer::Evicted(RTexture* pTex) const
{
    return mImpl && pTex && pTex->mEvicted && pTex->mFailedFrame != mImpl->mFrame;
}

void GuRenderer::FreeTexture(RTexture* pTex)
{
    if (!pTex)
    {
        return;
    }
    Impl* p = mImpl;
    if (p)
    {
        if (pTex == p->mBatchTex)
        {
            p->Flush();
            p->mBatchTex = 0;
        }
        if (pTex->mEvictable)
        {
            p->LruRemove(pTex);
        }
        p->Release(pTex);
    }
    else if (pTex->mData && !pTex->mStatic)
    {
        free(pTex->mData);
    }
    delete pTex;
}

void GuRenderer::EndScene()
{
    if (mImpl)
    {
        mImpl->Flush();
    }
}

void GuRenderer::DrawTriangles(const RVertex* pVerts, s32 count, RTexture* pTex, u32 state)
{
    if (mImpl && pVerts && count >= 3)
    {
        mDrawCalls++;
        mVertices += count;
        mImpl->Append(pVerts, count - count % 3, pTex, state, false);
    }
}

void GuRenderer::DrawFan(const RVertex* pVerts, s32 count, RTexture* pTex, u32 state)
{
    if (mImpl && pVerts && (count == 3 || count == 4))
    {
        mDrawCalls++;
        mVertices += count;
        mImpl->Append(pVerts, count, pTex, state, true);
    }
}

void GuRenderer::SetClipRect(f32 left, f32 top, f32 right, f32 bottom)
{
    Impl* p = mImpl;
    if (!p)
    {
        return;
    }
    // Right and bottom are inclusive: the game passes its window size minus one.
    ScreenRect r = p->ToScreen(left, top, right + 1.0f, bottom + 1.0f);
    const ScreenRect& l = p->mLogicalRect;
    r.x0 = r.x0 > l.x0 ? r.x0 : l.x0;
    r.y0 = r.y0 > l.y0 ? r.y0 : l.y0;
    r.x1 = r.x1 < l.x1 ? r.x1 : l.x1;
    r.y1 = r.y1 < l.y1 ? r.y1 : l.y1;
    p->mClip = (r.x0 < r.x1 && r.y0 < r.y1) ? r : l;
}
