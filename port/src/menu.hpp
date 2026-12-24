// The settings menu, the same in the frontend (options_menu.cpp) and in game (pause_menu.cpp): its
// pages, navigation, settings, key and pad bindings, and its drawing with the frontend's fonts.
#pragma once

#include "types.hpp"
#include "net_lobby.hpp"

namespace PortMenu
{
enum Input
{
    kUp,
    kDown,
    kLeft,
    kRight,
    kSelect,
    kCancel,
};

// What an input did, numbered as the frontend's sounds up to kWentBack.
enum Result
{
    kNothing,
    kMovedUp,
    kMovedDown,
    kLowered,
    kRaised,
    kEntered,
    kWentBack,
    kClosed, // Back on the main page, BACK there, or RESUME
    kQuitGame,
};

// The gamepad gave the last input.
bool PadMode();

// On the main page; in game it starts with RESUME and ends with QUIT GAME.
void Open();
// The menu is gone: the settings changed in it are saved now rather than at each change.
void Close();
// The pause menu in the 32 MB memory mode draws with the level's fonts: there is no room for the frontend's style.
void UseGameFonts(bool use);

Result HandleInput(Input input);

// While waiting for a key or pad input to bind: every frame, as no input goes to HandleInput.
bool IsCapturing();
Result UpdateCapture();

// The mouse's moves, clicks and wheel since the last call, with the layout placed as Draw places it.
// Needs the frontend's style.
Result HandleMouse(f32 scale, f32 left, f32 top);

const wchar_t* Title();

// The MULTIPLAYER page's lines (port/src/net_lobby.cpp), in the same style: its status, a scrolled list and its help.
void DrawLobby(const PortLobby::Screen& screen);

// The 640x480 layout at that scale and screen position, on a black panel sized to the page if asked.
// Needs the frontend's style.
void Draw(f32 scale, f32 left, f32 top, bool panel);
} // namespace PortMenu
