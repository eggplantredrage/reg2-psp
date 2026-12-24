// Network games without the Windows lobby (NetUi's dialog, which the port cannot show): the connection chosen before
// the game reads it, then a lobby to host or join, set the game up and start it. Drawn by each platform's view.
#pragma once

#include <string>
#include <vector>

class NetUi;

namespace PortLobby
{
// Whether to play a network game: -N on the command line, GTA2_NET=1, or the platform's way (the PSP: SELECT held
// at start-up).
bool Requested();
// The connection, written where Start_NetworkGame reads it (the registry's UseProtocol and UseConnection). False to
// play alone instead.
bool ChooseConnection();
// NetUi::ShowNetworkUiBlocking's work: 1 to start the game, 0 when the player left.
int Run(NetUi* pUi);
// After Run gave 0: back to the single player game rather than quitting.
bool BackToSinglePlayer();

struct Screen;
// The frontend's MULTIPLAYER page (port/src/options_menu.cpp), one frame at a time: the connection, then the lobby.
// FrontendStep gives 0 to go on, 1 when the game is set up to boot, -1 when the player went back.
void FrontendOpen();
int FrontendStep(int key, Screen* pOut);

} // namespace PortLobby

// What each platform provides: a screen of text lines and the buttons.
namespace PortLobbyView
{
enum Key
{
    kNone,
    kUp,
    kDown,
    kLeft,
    kRight,
    kOk,
    kBack,
};

struct Line
{
    std::string mText;
    bool mSelectable = false;
    bool mDim = false;
};

// Before the first Show; false if this platform cannot show a lobby.
bool Begin();
void Show(const char* pTitle, const std::vector<Line>& lines, int cursor, const char* pHelp, const char* pStatus);
// One key pressed since the last call, without waiting.
Key Poll();
void End();
// The platform's way to ask for a network game at start-up.
bool StartupRequest();
// The player's name if the game has none saved (the PSP's nickname).
std::string DefaultName();
// The connections this platform offers, by name, with whether each is ad hoc.
struct Connection
{
    const char* mName;
    bool mAdhoc;
    bool mOffline = false; // no network: a game with bots
};
std::vector<Connection> Connections();
// Waits about a frame.
void Wait();

} // namespace PortLobbyView

namespace PortLobby
{
// What a frame shows.
struct Screen
{
    std::string mTitle;
    std::string mStatus;
    std::string mHelp;
    std::vector<PortLobbyView::Line> mLines;
    int mCursor = 0;
};
} // namespace PortLobby
