// The PSP's minimap: a north-up map of the blocks around the player in frame J (port/docs/minimap), over the world in
// the bottom left corner, from what the game holds (port/3ds/minimap_game.cpp, shared with the 3DS). Nothing secret:
// the ground, the territories, the phones and save points, as the 3DS's.
#pragma once

class GuRenderer;

namespace PspMinimap
{
// Draws it over the frame, in the game's logical pixels, when a player is in a city and the pause menu is closed
// (GTA2_PSP_MINIMAP=0: never). Called by GuRenderer::Present before the frame is finished.
void Draw(GuRenderer& renderer);
// Frees its textures.
void Shutdown(GuRenderer& renderer);
} // namespace PspMinimap
