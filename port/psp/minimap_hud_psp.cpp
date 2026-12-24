// The HUD's brief (a character's portrait and lines at the bottom left) for the PSP's minimap, which steps up above it
// while it shows. Apart from minimap_psp.cpp: the game's headers and the renderer's define the same structs.
#include "Draw.hpp"
#include "Hud.hpp"

EXTERN_GLOBAL(u16, gBriefFont);

// The top of the brief in the HUD's 480 lines (its first line, or the portrait's top if higher), 480 without one.
int PspMinimap_BriefTop()
{
    if (!gHud_2B00 || !gHud_2B00->mBrief.mCurrBriefs)
    {
        return 480;
    }
    const int lines = gHud_2B00->mBrief.mNumLines > 0 ? gHud_2B00->mBrief.mNumLines : 1;
    const int text = 480 - GetLineSpacingFromFontType_5D7700_inlined(gBriefFont) * lines;
    // The portrait is drawn centred on 443, about 64 lines high.
    const int portrait = 443 - 34;
    return text < portrait ? text : portrait;
}
