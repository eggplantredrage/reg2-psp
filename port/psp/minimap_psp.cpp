// PspMinimap (minimap_psp.hpp): the ground map built once per city (and again when the territory under the player
// changes, for its tint), the game's own HUD sprites for the marks, frame J's art (port/docs/minimap/assets, drawn
// from code, no game pixel) for the frame. Everything goes through GuRenderer's draws in logical pixels.
#include "minimap_psp.hpp"
#include "../3ds/hud_theme.hpp"
#include "../3ds/minimap_game.hpp"
#include "gu_renderer.hpp"
#include "minimap_assets.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

// minimap_hud_psp.cpp: the brief's top in the HUD's 480 lines, 480 without one.
int PspMinimap_BriefTop();

namespace
{
using MinimapGame::kMapSize;

// Frame J at 2x: 220 pixels square, the map's window from 26 to 194; the lamps' places (nine.json, at 1x: the gang
// lamp at 45, 2 on the tab; the hostile one 11 from the right, 4 down).
const f32 kArt = 220.0f;
const f32 kHole0 = 26.0f, kHole1 = 194.0f;
const f32 kGangLampX = 90.0f, kGangLampY = 4.0f;
const f32 kHostileLampX = 220.0f - 22.0f, kHostileLampY = 8.0f;

// On the screen: the frame's size and place in logical pixels (846x480 in the game, 0.57 of them on the PSP's
// screen: 150 is 85 screen pixels), near the bottom of the screen; the map's scale.
const f32 kSize = 150.0f;
const f32 kLeft = 10.0f;
const f32 kBottomMargin = 10.0f;
const f32 kPxPerBlock = 3.5f;
const f32 kEdgeMargin = 5.0f;

struct Sprite
{
    RTexture* mpTex = 0;
    s32 mW = 0, mH = 0;
};

bool sDisabled;
u32 sCity;
f32 sRaise; // how far the frame stands raised over a brief, eased towards its target
bool sMapOk;
s32 sMapGang = -1;
u8 sMapArrows[MinimapGame::kMaxGangs];
RTexture* spMap;
Sprite sFrame, sGlass, sLampGang, sLampHostile, sArrow;
Sprite sPips[MinimapGame::kPipCount];
Sprite sIcons[MinimapGame::kMaxArrow + 1];
MinimapGame::View sView;
std::vector<u16> sGround;
std::vector<u8> sHeights;
std::vector<u8> sOwners;

u32 Rgba(u32 r, u32 g, u32 b, u32 a = 255)
{
    return r | (g << 8) | (b << 16) | (a << 24);
}

u32 Mix(u32 c, u32 tint, u32 amount)
{
    u32 out = 0;
    for (s32 s = 0; s < 24; s += 8)
    {
        const u32 a = (c >> s) & 0xFF, b = (tint >> s) & 0xFF;
        out |= ((a * (256 - amount) + b * amount) >> 8) << s;
    }
    return out | 0xFF000000u;
}

// A lamp's colour lit up: towards white, as a glowing bulb.
u32 Lit(u32 rgba)
{
    return Mix(rgba, 0xFFFFFFFFu, 90);
}

void Upload(GuRenderer& r, Sprite& s, const u32* pRgba, s32 w, s32 h)
{
    if (!s.mpTex)
    {
        s.mpTex = r.CreateTexture();
    }
    r.UploadTexture(s.mpTex, w, h, pRgba, RMIP_ALPHA);
    s.mW = w;
    s.mH = h;
}

void BuildArt(GuRenderer& r)
{
    Upload(r, sFrame, kMinimapFrame, kMinimapFrameW, kMinimapFrameH);
    Upload(r, sGlass, kMinimapGlass, kMinimapGlassW, kMinimapGlassH);
    Upload(r, sLampGang, kMinimapLampGang, kMinimapLampGangW, kMinimapLampGangH);
    Upload(r, sLampHostile, kMinimapLampHostile, kMinimapLampHostileW, kMinimapLampHostileH);
    Upload(r, sArrow, kMinimapArrow, kMinimapArrowW, kMinimapArrowH);
}

// The style's sprites the marks use: the phones' pips and the gangs' icons, as the respect meters show them.
void BuildSprites(GuRenderer& r)
{
    static u32 sTexels[64 * 64];
    for (s32 i = 0; i < MinimapGame::kPipCount; i++)
    {
        s32 w, h;
        if (MinimapGame::ReadUserSprite(MinimapGame::kPipSprite + i, sTexels, 64 * 64, &w, &h))
        {
            Upload(r, sPips[i], sTexels, w, h);
        }
    }
    for (s32 i = 1; i <= MinimapGame::kMaxArrow; i++)
    {
        s32 w, h;
        if (MinimapGame::ReadUserSprite(MinimapGame::kIconSprite + i, sTexels, 64 * 64, &w, &h))
        {
            Upload(r, sIcons[i], sTexels, w, h);
        }
    }
}

// The ground (each block's lid colour, lighter when taller), the territories' borders in their gang's colour, and the
// territory under the player tinted.
bool BuildMap(GuRenderer& r, bool ground)
{
    // The ground is the city's, read when it changes; a territory crossed or taken only redraws the borders and
    // the tint (reading the whole map each time hitched the frame).
    if (ground || sGround.empty())
    {
        sGround.resize(kMapSize * kMapSize);
        sHeights.resize(kMapSize * kMapSize);
        MinimapGame::ReadGround(sGround.data(), sHeights.data());
    }
    sOwners.resize(kMapSize * kMapSize);
    MinimapGame::ReadOwners(sView.arrows, sOwners.data());
    memcpy(sMapArrows, sView.arrows, sizeof(sMapArrows));
    sMapGang = sView.gang;
    // In the renderer's conversion buffer: the map is built again as territories change, and a fresh 256 KB each
    // time cut the PSP-1000's small heap up until one did not fit.
    u32* texels = r.Scratch(kMapSize * kMapSize);
    if (!texels)
    {
        return false;
    }
    const u32 fill = sView.gang ? MinimapGame::ArrowColour(sView.arrows[sView.gang - 1]) : 0;
    for (s32 y = 0; y < kMapSize; y++)
    {
        for (s32 x = 0; x < kMapSize; x++)
        {
            const s32 i = y * kMapSize + x;
            const u16 c = sGround[i];
            u32 rgba = Rgba(((c >> 11) & 31) * 255 / 31, ((c >> 5) & 63) * 255 / 63, (c & 31) * 255 / 31);
            const u8 o = sOwners[i];
            if (o)
            {
                const u32 gang = MinimapGame::ArrowColour(sView.arrows[o - 1]);
                const bool edge = (x > 0 && sOwners[i - 1] != o) || (x < kMapSize - 1 && sOwners[i + 1] != o) ||
                                  (y > 0 && sOwners[i - kMapSize] != o) || (y < kMapSize - 1 && sOwners[i + kMapSize] != o);
                if (edge && gang)
                {
                    rgba = Mix(rgba, gang, 190);
                }
                else if (o == sView.gang && fill)
                {
                    rgba = Mix(rgba, fill, 70);
                }
            }
            texels[i] = rgba;
        }
    }
    if (!spMap)
    {
        spMap = r.CreateTexture();
    }
    r.UploadTexture(spMap, kMapSize, kMapSize, texels, RMIP_OPAQUE);
    return true;
}

RVertex Vertex(f32 x, f32 y, u32 rgba, f32 u, f32 v)
{
    RVertex out;
    memset(&out, 0, sizeof(out));
    out.x = x;
    out.y = y;
    out.rhw = 1.0f;
    out.rgba = rgba;
    out.u = u;
    out.v = v;
    return out;
}

void Quad(GuRenderer& r, f32 x0, f32 y0, f32 x1, f32 y1, RTexture* pTex, u32 state, u32 rgba = 0xFFFFFFFFu, f32 u0 = 0.0f,
          f32 v0 = 0.0f, f32 u1 = 1.0f, f32 v1 = 1.0f)
{
    const RVertex v[4] = {Vertex(x0, y0, rgba, u0, v0), Vertex(x1, y0, rgba, u1, v0), Vertex(x1, y1, rgba, u1, v1),
                          Vertex(x0, y1, rgba, u0, v1)};
    r.DrawFan(v, 4, pTex, state | (pTex ? 0 : RS_NO_TEXTURE));
}

// A sprite centred on (x, y) at `scale` logical pixels per texel.
void SpriteAt(GuRenderer& r, const Sprite& s, f32 x, f32 y, f32 scale, u32 rgba = 0xFFFFFFFFu)
{
    if (!s.mpTex || r.Evicted(s.mpTex))
    {
        return;
    }
    const f32 hw = s.mW * scale * 0.5f, hh = s.mH * scale * 0.5f;
    Quad(r, x - hw, y - hh, x + hw, y + hh, s.mpTex, RS_BLEND_ALPHA, rgba);
}

// A save point: a small white cross with a dark rim.
void Cross(GuRenderer& r, f32 x, f32 y)
{
    const u32 rim = Rgba(0, 0, 0, 200), white = Rgba(255, 255, 255);
    Quad(r, x - 1.5f, y - 5.5f, x + 1.5f, y + 4.5f, 0, RS_BLEND_ALPHA, rim);
    Quad(r, x - 4.5f, y - 3.0f, x + 4.5f, y, 0, RS_BLEND_ALPHA, rim);
    Quad(r, x - 0.75f, y - 4.75f, x + 0.75f, y + 3.75f, 0, RS_BLEND_ALPHA, white);
    Quad(r, x - 3.75f, y - 2.25f, x + 3.75f, y - 0.75f, 0, RS_BLEND_ALPHA, white);
}

// The player's arrow, turned by the heading (Ang16, 1440 to the turn; heading 0 faces down the map, as the 3DS's).
void Arrow(GuRenderer& r, f32 x, f32 y, f32 scale)
{
    if (!sArrow.mpTex)
    {
        return;
    }
    const f32 a = sView.heading * (6.2831853f / 1440.0f), c = cosf(a), s = sinf(a);
    const f32 hw = sArrow.mW * scale * 0.5f, hh = sArrow.mH * scale * 0.5f;
    const f32 xs[4] = {-hw, hw, hw, -hw}, ys[4] = {-hh, -hh, hh, hh}, us[4] = {0, 1, 1, 0}, vs[4] = {0, 0, 1, 1};
    RVertex v[4];
    for (s32 i = 0; i < 4; i++)
    {
        // The art points up, (0, -1), and lands on (s, c).
        v[i] = Vertex(x - xs[i] * c - ys[i] * s, y + xs[i] * s - ys[i] * c, 0xFFFFFFFFu, us[i], vs[i]);
    }
    r.DrawFan(v, 4, sArrow.mpTex, RS_BLEND_ALPHA);
}
} // namespace

namespace PspMinimap
{
void Draw(GuRenderer& r)
{
    if (sDisabled)
    {
        return;
    }
    static bool sChecked;
    if (!sChecked)
    {
        sChecked = true;
        const char* v = getenv("GTA2_PSP_MINIMAP");
        sDisabled = v && strcmp(v, "0") == 0;
        if (sDisabled)
        {
            return;
        }
    }
    const u32 city = HudTheme::CitySignature();
    if (!city || MinimapGame::PauseMenuOpen() || !MinimapGame::ReadView(&sView))
    {
        return;
    }
    if (city != sCity)
    {
        if (!sFrame.mpTex)
        {
            BuildArt(r);
        }
        sCity = city;
        BuildSprites(r);
        sMapOk = BuildMap(r, true);
        fprintf(stderr, "psp: minimap built for the city\n");
    }
    else if (sView.gang != sMapGang || memcmp(sView.arrows, sMapArrows, sizeof(sMapArrows)) != 0 || r.Evicted(spMap))
    {
        sMapOk = BuildMap(r, false);
    }
    if (!sMapOk)
    {
        return;
    }

    const f32 scale = kSize / kArt;
    // While a brief shows at the bottom left, the frame steps up above it, eased over a few frames.
    const f32 low = r.LogicalHeight() - kBottomMargin - kSize;
    const f32 briefTop = (f32)PspMinimap_BriefTop() * r.LogicalHeight() / 480.0f;
    const f32 target = low + kSize > briefTop - 6.0f ? low + kSize - (briefTop - 6.0f) : 0.0f;
    sRaise += (target - sRaise) * 0.25f;
    if (sRaise < 0.5f && target == 0.0f)
    {
        sRaise = 0.0f;
    }
    const f32 fx0 = kLeft, fy0 = low - sRaise;
    const f32 hx0 = fx0 + kHole0 * scale, hy0 = fy0 + kHole0 * scale, hx1 = fx0 + kHole1 * scale, hy1 = fy0 + kHole1 * scale;
    const f32 cx = (hx0 + hx1) * 0.5f, cy = (hy0 + hy1) * 0.5f;
    // Quarter block (0, 0) lands on (ox, oy), k logical pixels per quarter block.
    const f32 k = kPxPerBlock * 0.25f;
    const f32 ox = cx - sView.px4 * k, oy = cy - sView.py4 * k;

    r.SetClipRect(hx0, hy0, hx1 - 1.0f, hy1 - 1.0f);
    // Outside the city: dark.
    Quad(r, hx0, hy0, hx1, hy1, 0, 0, Rgba(12, 14, 12));
    const f32 span = kMapSize * kPxPerBlock;
    const f32 mx0 = hx0 > ox ? hx0 : ox, my0 = hy0 > oy ? hy0 : oy;
    const f32 mx1 = hx1 < ox + span ? hx1 : ox + span, my1 = hy1 < oy + span ? hy1 : oy + span;
    if (mx0 < mx1 && my0 < my1 && !r.Evicted(spMap))
    {
        const f32 ku = 1.0f / span;
        Quad(r, mx0, my0, mx1, my1, spMap, 0, 0xFFFFFFFFu, (mx0 - ox) * ku, (my0 - oy) * ku, (mx1 - ox) * ku, (my1 - oy) * ku);
    }

    // The marks: in the window where they are, else on its edge towards them.
    const f32 ex0 = hx0 + kEdgeMargin, ey0 = hy0 + kEdgeMargin, ex1 = hx1 - kEdgeMargin, ey1 = hy1 - kEdgeMargin;
    const f32 spriteScale = 0.75f;
    for (s32 i = 0; i < sView.markCount; i++)
    {
        const MinimapGame::Mark& m = sView.marks[i];
        f32 x = ox + m.x4 * k, y = oy + m.y4 * k;
        if (x < ex0 || x > ex1 || y < ey0 || y > ey1)
        {
            const f32 dx = x - cx, dy = y - cy;
            const f32 tx = dx ? ((dx > 0 ? ex1 : ex0) - cx) / dx : 1e9f, ty = dy ? ((dy > 0 ? ey1 : ey0) - cy) / dy : 1e9f;
            const f32 t = tx < ty ? tx : ty;
            x = cx + dx * t;
            y = cy + dy * t;
        }
        if (m.kind == MinimapGame::kSavePoint)
        {
            Cross(r, x, y);
        }
        else if (m.kind == MinimapGame::kMissionPhone && m.pip < MinimapGame::kPipCount)
        {
            SpriteAt(r, sPips[m.pip], x, y, spriteScale);
        }
        else if (m.arrow <= MinimapGame::kMaxArrow)
        {
            SpriteAt(r, sIcons[m.arrow], x, y, spriteScale);
        }
    }
    Arrow(r, cx, cy, scale * 0.9f);
    SpriteAt(r, sGlass, cx, cy, scale);

    r.SetClipRect(0.0f, 0.0f, r.LogicalWidth() - 1.0f, r.LogicalHeight() - 1.0f);
    SpriteAt(r, sFrame, fx0 + kSize * 0.5f, fy0 + kSize * 0.5f, scale);
    // The lamps: the territory's gang, and whether it hates the player (red) or not (green); dark outside any.
    if (sView.gang)
    {
        const u32 gang = MinimapGame::ArrowColour(sView.arrows[sView.gang - 1]);
        SpriteAt(r, sLampGang, fx0 + (kGangLampX + sLampGang.mW * 0.5f) * scale, fy0 + (kGangLampY + sLampGang.mH * 0.5f) * scale,
                 scale, Lit(gang));
        SpriteAt(r, sLampHostile, fx0 + (kHostileLampX + sLampHostile.mW * 0.5f) * scale,
                 fy0 + (kHostileLampY + sLampHostile.mH * 0.5f) * scale, scale,
                 sView.hostile ? Rgba(255, 70, 60) : Rgba(90, 255, 90));
    }
}

void Shutdown(GuRenderer& r)
{
    Sprite* const sprites[] = {&sFrame, &sGlass, &sLampGang, &sLampHostile, &sArrow};
    for (Sprite* s : sprites)
    {
        if (s->mpTex)
        {
            r.FreeTexture(s->mpTex);
            s->mpTex = 0;
        }
    }
    for (Sprite& s : sPips)
    {
        if (s.mpTex)
        {
            r.FreeTexture(s.mpTex);
            s.mpTex = 0;
        }
    }
    for (Sprite& s : sIcons)
    {
        if (s.mpTex)
        {
            r.FreeTexture(s.mpTex);
            s.mpTex = 0;
        }
    }
    if (spMap)
    {
        r.FreeTexture(spMap);
        spMap = 0;
    }
    sCity = 0;
}
} // namespace PspMinimap
