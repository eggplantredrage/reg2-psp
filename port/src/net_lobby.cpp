// Network games without the Windows lobby: see net_lobby.hpp. It does what NetUi's dialog does (NetUi.cpp's
// OnWmCommand, OnTimer and callbacks) through the same NetPlay calls, so the games it sets up are the original's.
#include "net_lobby.hpp"
#include "net_bots.hpp"
#include "NetPlay.hpp"
#include "NetUi.hpp"
#include "registry.hpp"
#include "multiplayer_game_type.hpp"
#include <dplay.h>
#include <dplobby.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>

EXTERN_GLOBAL(s32, bStartNetworkGame);

HRESULT port_CreateDirectPlayLobby(LPDIRECTPLAYLOBBY* ppLobby);
const GUID& port_DirectPlayAdhocGuid();
const GUID& port_DirectPlayLocalGuid();
DWORD port_DirectPlayAddBot(const wchar_t* pName, DWORD group);
void port_DirectPlayRemoveBot(DWORD id);

namespace PortLobby
{
namespace
{
bool sBackToSingle;
bool sOffline;

const char* const kBotNames[] = {"Zaibatsu", "Loony", "Yakuza", "Redneck", "Scientist", "Krishna", "Russian", "Rasta"};

std::string Narrow(const wchar_t* p)
{
    std::string s;
    while (p && *p)
    {
        s.push_back(*p < 128 ? (char)*p : '?');
        p++;
    }
    return s;
}

void Widen(wchar_t* pOut, const std::string& s, size_t max)
{
    size_t i = 0;
    for (; i < s.size() && i + 1 < max; i++)
    {
        pOut[i] = (unsigned char)s[i];
    }
    pOut[i] = 0;
}

// What the callbacks have seen since the last frame.
struct Events
{
    std::vector<std::string> mSessions;
    bool mSessionsChanged = false;
    std::vector<std::string> mChat;
    std::map<std::string, int> mPings;
    bool mStart = false;
    bool mDisconnected = false;
    bool mSettings = false;
    const char* mpSettings = 0;
};
Events sEv;

void __stdcall OnSessions(NetUi*, Network_NameList* pList)
{
    sEv.mSessions.clear();
    for (u32 i = 0; pList && i < pList->mCount && i < 16; i++)
    {
        sEv.mSessions.push_back(Narrow(pList->mNames[i]));
    }
    sEv.mSessionsChanged = true;
}
void __stdcall OnPlayerAdded(void*, wchar_t*, s32)
{
}
void __stdcall OnPlayerRemoved(void*, wchar_t*)
{
}
void __stdcall OnDisconnect(void*)
{
    sEv.mDisconnected = true;
}
void __stdcall OnPing(void*, Network_PlayerPing* pPing)
{
    if (pPing)
    {
        sEv.mPings[Narrow(pPing->mName)] = pPing->mAvgPing;
    }
}
void __stdcall OnChat(void*, Network_ChatMessage* pMsg)
{
    if (pMsg)
    {
        sEv.mChat.push_back(Narrow(pMsg->mName) + ": " + Narrow(pMsg->mMessage));
        if (sEv.mChat.size() > 4)
        {
            sEv.mChat.erase(sEv.mChat.begin());
        }
    }
}
void __stdcall OnSettings(void*, const char_type** ppData)
{
    sEv.mSettings = true;
    sEv.mpSettings = ppData ? *ppData : 0;
}
void __stdcall OnStart(void*)
{
    sEv.mStart = true;
}

std::vector<std::string> Players()
{
    std::vector<std::string> out;
    for (int i = 0; i < MAX_PLAYERS; i++)
    {
        const Network_Player& p = gNetPlay.mN2.mPlayers[i];
        if (p.mInUse && p.mPlayerName)
        {
            out.push_back(Narrow(p.mPlayerName));
        }
    }
    return out;
}

const char* GameTypeName(u32 type)
{
    switch (type)
    {
        case FRAG_GAME_1:
            return GetNarrowText("netui19");
        case POINTS_GAME_2:
            return GetNarrowText("netui20");
        default:
            return GetNarrowText("netui22");
    }
}

const char* SpeedName(u32 speed)
{
    return GetNarrowText(speed == 0 ? "netui10" : speed == 1 ? "netui11" : "netui12");
}

std::string Num(const char* pLabel, long v)
{
    char b[96];
    snprintf(b, sizeof(b), "%s%ld", pLabel, v);
    return b;
}

PortLobbyView::Line Item(const std::string& text, bool selectable = true, bool dim = false)
{
    PortLobbyView::Line l;
    l.mText = text;
    l.mSelectable = selectable;
    l.mDim = dim;
    return l;
}

// The map with the same city for this many players, if there is one: the host's choice follows who joined.
void MatchMapToPlayers(NetUi* pUi, u32 players)
{
    const Network_Enumerated_Map& cur = pUi->mMaps[pUi->mGameSettings.mMapIdx];
    if (cur.mPlayerCount == players)
    {
        return;
    }
    for (s32 i = 0; i < pUi->mTotalMapCount; i++)
    {
        if (pUi->mMaps[i].mPlayerCount == players && !strcmp(pUi->mMaps[i].mMapName, cur.mMapName) &&
            !strcmp(pUi->mMaps[i].mStyleName, cur.mStyleName))
        {
            pUi->SetSetting(1, i);
            return;
        }
    }
}

// The settings, as lines: the host's to change, a guest's to read.
enum Row
{
    kRowMap,
    kRowType,
    kRowLimit,
    kRowTime,
    kRowPolice,
    kRowSpeed,
    kRowBots,
    kRowSkill,
    kNumRows,
};

std::string SettingText(NetUi* pUi, int row)
{
    const NetworkGameSettings& g = pUi->mGameSettings;
    switch (row)
    {
        case kRowMap:
        {
            const Network_Enumerated_Map& m = pUi->mMaps[g.mMapIdx];
            return std::string("Map: ") + m.mDescription + Num("  (", m.mPlayerCount) + " players)";
        }
        case kRowType:
            return std::string("Game: ") + GameTypeName(g.mGameType);
        case kRowLimit:
            return g.mGameType == TAG_GAME_3 ? std::string("Limit: -")
                                             : Num(g.mGameType == FRAG_GAME_1 ? "Frag limit: " : "Points limit: ", g.mFragLimit);
        case kRowTime:
            return g.mGameTimeLimit ? Num("Time limit: ", g.mGameTimeLimit) + " min" : std::string("Time limit: none");
        case kRowPolice:
            return std::string("Police: ") + (g.mPoliceOn ? "on" : "off");
        case kRowSpeed:
            return std::string("Speed: ") + SpeedName(g.mGameSpeed);
        case kRowBots:
            return Num("Bots: ", PortBots::Count());
        default:
            return std::string("Bot skill: ") + (PortBots::Skill() == 0 ? "easy" : PortBots::Skill() == 1 ? "normal" : "hard");
    }
}

// The bots in the session: as many as asked for, in the game's group.
void SetBotCount(int want)
{
    int humans = 0;
    for (int i = 0; i < MAX_PLAYERS; i++)
    {
        humans += gNetPlay.mN2.mPlayers[i].mInUse ? 1 : 0;
    }
    humans -= PortBots::Count();
    if (want > MAX_PLAYERS - humans)
    {
        want = MAX_PLAYERS - humans;
    }
    if (want < 0)
    {
        want = 0;
    }
    while (PortBots::Count() > want)
    {
        const u32 id = PortBots::Id(PortBots::Count() - 1);
        port_DirectPlayRemoveBot(id);
        PortBots::Remove(id);
    }
    while (PortBots::Count() < want)
    {
        wchar_t name[32];
        const char* n = kBotNames[PortBots::Count() % 8];
        size_t k = 0;
        for (; n[k] && k < 31; k++)
        {
            name[k] = (unsigned char)n[k];
        }
        name[k] = 0;
        const u32 id = port_DirectPlayAddBot(name, gNetPlay.mN2.mGroupId);
        if (!id)
        {
            break;
        }
        PortBots::Add(id);
    }
    // NetPlay takes them in from the system messages.
    for (int i = 0; i < 4; i++)
    {
        gNetPlay.NetworkTick();
    }
}

void ChangeSetting(NetUi* pUi, int row, int dir)
{
    const NetworkGameSettings& g = pUi->mGameSettings;
    switch (row)
    {
        case kRowMap:
            if (pUi->mTotalMapCount > 0)
            {
                pUi->SetSetting(1, (g.mMapIdx + pUi->mTotalMapCount + dir) % pUi->mTotalMapCount);
            }
            break;
        case kRowType:
            pUi->SetSetting(3, (g.mGameType - 1 + 3 + dir) % 3 + 1);
            pUi->SetSetting(2, g.mFragLimit); // sends the limit that comes with the type
            break;
        case kRowLimit:
            if (g.mGameType == FRAG_GAME_1)
            {
                pUi->SetSetting(2, (int)g.mFragLimit + dir < 1 ? 1 : (int)g.mFragLimit + dir > 99 ? 99 : g.mFragLimit + dir);
            }
            else if (g.mGameType == POINTS_GAME_2)
            {
                const int v = (int)g.mFragLimit + dir * 1000;
                pUi->SetSetting(2, v < 1000 ? 1000 : v > 1000000 ? 1000000 : v);
            }
            break;
        case kRowTime:
        {
            const int v = (int)g.mGameTimeLimit + dir;
            pUi->SetSetting(7, v < 0 ? 0 : v > 60 ? 60 : v);
            break;
        }
        case kRowPolice:
            pUi->SetSetting(6, !g.mPoliceOn);
            break;
        case kRowSpeed:
            pUi->SetSetting(5, (g.mGameSpeed + 3 + dir) % 3);
            gRegistry.Set_Network_Setting("port_speed_set", 1);
            break;
        case kRowBots:
            SetBotCount(PortBots::Count() + dir);
            break;
        case kRowSkill:
            PortBots::SetSkill((PortBots::Skill() + 3 + dir) % 3);
            break;
    }
}

// Moves the cursor to the next selectable line.
int Step(const std::vector<PortLobbyView::Line>& lines, int cursor, int dir)
{
    const int n = (int)lines.size();
    for (int i = 1; i <= n; i++)
    {
        const int c = ((cursor + dir * i) % n + n) % n;
        if (lines[c].mSelectable)
        {
            return c;
        }
    }
    return cursor;
}

int FirstSelectable(const std::vector<PortLobbyView::Line>& lines)
{
    for (size_t i = 0; i < lines.size(); i++)
    {
        if (lines[i].mSelectable)
        {
            return (int)i;
        }
    }
    return 0;
}

void Tick()
{
    gNetPlay.NetworkTick();
    PortLobbyView::Wait();
}
} // namespace

bool Requested()
{
    if (const char* p = getenv("GTA2_NET"))
    {
        return *p && *p != '0';
    }
    return PortLobbyView::StartupRequest();
}

bool ChooseConnection()
{
    if (!PortLobbyView::Begin())
    {
        return false;
    }
    const std::vector<PortLobbyView::Connection> conns = PortLobbyView::Connections();
    int choice = -1;
    if (const char* p = getenv("GTA2_NET_CONNECTION")) // 0, 1: which of them, without asking
    {
        choice = atoi(p);
    }
    std::vector<PortLobbyView::Line> lines;
    for (const PortLobbyView::Connection& c : conns)
    {
        lines.push_back(Item(c.mName));
    }
    lines.push_back(Item(""
                         , false));
    lines.push_back(Item("Play alone instead"));
    int cursor = 0;
    bool dirty = true;
    while (choice < 0 || choice >= (int)conns.size())
    {
        if (choice >= (int)conns.size())
        {
            PortLobbyView::End();
            return false;
        }
        if (dirty)
        {
            PortLobbyView::Show("GTA 2 - MULTIPLAYER", lines, cursor, "Up/Down: choose   X: OK   O: back", "How do you want to connect?");
            dirty = false;
        }
        switch (PortLobbyView::Poll())
        {
            case PortLobbyView::kUp:
                cursor = Step(lines, cursor, -1);
                dirty = true;
                break;
            case PortLobbyView::kDown:
                cursor = Step(lines, cursor, 1);
                dirty = true;
                break;
            case PortLobbyView::kOk:
                choice = cursor < (int)conns.size() ? cursor : (int)conns.size();
                break;
            case PortLobbyView::kBack:
                choice = (int)conns.size();
                break;
            default:
                PortLobbyView::Wait();
                break;
        }
    }
    // As the GTA2 Manager wrote it: the provider's GUID, and a compound address with it (and an empty host for
    // TCP/IP, to find games by broadcast).
    sOffline = conns[choice].mOffline;
    const GUID sp = sOffline ? port_DirectPlayLocalGuid() : conns[choice].mAdhoc ? port_DirectPlayAdhocGuid() : DPSPGUID_TCPIP;
    const bool oneElement = conns[choice].mAdhoc || sOffline;
    LPDIRECTPLAYLOBBY pLobby = 0;
    port_CreateDirectPlayLobby(&pLobby);
    IDirectPlayLobby2* pLobby2 = 0;
    pLobby->QueryInterface(IID_IDirectPlayLobby2, reinterpret_cast<void**>(&pLobby2));
    pLobby->Release();
    static const wchar_t kNoHost[] = L"";
    DPCOMPOUNDADDRESSELEMENT e[2];
    e[0].guidDataType = DPAID_ServiceProvider;
    e[0].dwDataSize = sizeof(GUID);
    e[0].lpData = const_cast<GUID*>(&sp);
    e[1].guidDataType = DPAID_INetW;
    e[1].dwDataSize = sizeof(kNoHost);
    e[1].lpData = const_cast<wchar_t*>(kNoHost);
    DWORD size = 0;
    pLobby2->CreateCompoundAddress(e, oneElement ? 1 : 2, NULL, &size);
    std::vector<BYTE> address(size);
    pLobby2->CreateCompoundAddress(e, oneElement ? 1 : 2, address.data(), &size);
    pLobby2->Release();
    HKEY hKey;
    gRegistry.CreateNetworkRoot(&hKey);
    gRegistry.Set_Binary(hKey, "UseProtocol", reinterpret_cast<const BYTE*>(&sp), sizeof(GUID));
    gRegistry.Set_Binary(hKey, "UseConnection", address.data(), size);
    RegCloseKey(hKey);
    PortLobbyView::Show("GTA 2 - MULTIPLAYER", std::vector<PortLobbyView::Line>(), 0, "", sOffline ? "Setting up..." : "Connecting...");
    fprintf(stderr, "lobby: connection %s\n", conns[choice].mName);
    return true;
}

int Run(NetUi* pUi)
{
    sBackToSingle = false;
    sEv = Events();
    gNetPlay.Set15(reinterpret_cast<int>(OnSessions), pUi);
    gNetPlay.Set6(reinterpret_cast<void*>(OnPlayerAdded), pUi);
    gNetPlay.Set9(reinterpret_cast<int>(OnPlayerRemoved), reinterpret_cast<int>(pUi));
    gNetPlay.Set3_Disconnect(reinterpret_cast<int>(OnDisconnect), reinterpret_cast<int>(pUi));
    gNetPlay.Set18(reinterpret_cast<int>(OnPing), reinterpret_cast<int>(pUi));
    gNetPlay.Set21(reinterpret_cast<int>(OnChat), reinterpret_cast<int>(pUi));
    gNetPlay.Set24(reinterpret_cast<int>(OnSettings), reinterpret_cast<int>(pUi));
    gNetPlay.Set27SavePlayerName(reinterpret_cast<int>(OnStart), reinterpret_cast<int>(pUi));

    // The port's own mark of a speed the host picked: game_speed alone does not say, as the load writes its default.
    const bool speedChosen = gRegistry.Network_Setting_Exists("port_speed_set");
    pUi->LoadGameSettingsFromRegistry();
    // FAST unless the host chose otherwise: GTA2's network speeds are 20 (slow), 25 (normal, its default) and 30
    // steps a second, and 30 is the single player game's, which a network game felt laggy beside.
    if (!speedChosen)
    {
        pUi->mGameSettings.mGameSpeed = 2;
        gRegistry.Set_Network_Setting("game_speed", 2);
    }
    std::string name = pUi->mPlayerName;
    if (const char* p = getenv("GTA2_NET_NAME"))
    {
        name = p;
    }
    if (name.empty())
    {
        name = PortLobbyView::DefaultName();
    }
    if (name.size() > 15)
    {
        name.resize(15);
    }
    wchar_t nameW[260];
    Widen(nameW, name, 260);

    enum Screen
    {
        kMain,
        kHosting,
        kJoined,
    };
    Screen screen = kMain;
    int cursor = -1;
    std::string status = "Looking for games...";
    // GTA2_NET_AUTO=host or join: no buttons (tests); host starts once GTA2_NET_PLAYERS have joined.
    const char* pAuto = getenv("GTA2_NET_AUTO");
    const int autoPlayers = getenv("GTA2_NET_PLAYERS") ? atoi(getenv("GTA2_NET_PLAYERS")) : 2;
    uint32_t frames = 0;
    PortBots::Clear();
    if (const char* p = getenv("GTA2_NET_BOT_SKILL"))
    {
        PortBots::SetSkill(atoi(p));
    }
    bool offlineHosted = false;

    while (true)
    {
        Tick();
        frames++;
        if (sEv.mDisconnected)
        {
            sEv.mDisconnected = false;
            if (screen != kMain)
            {
                gNetPlay.Disconnect();
                status = screen == kHosting ? "The connection was lost." : "Lost the host.";
                screen = kMain;
                cursor = -1;
                gNetPlay.InitializeConnection();
            }
        }
        if (screen == kJoined && sEv.mSettings)
        {
            sEv.mSettings = false;
            if (sEv.mpSettings)
            {
                pUi->ApplyHostGameSettings(sEv.mpSettings);
            }
        }
        if (screen == kJoined && sEv.mStart)
        {
            fprintf(stderr, "lobby: the host started the game\n");
            pUi->SetPlayNameAndSaveToRegistry(nameW, const_cast<char*>(name.c_str()));
            PortLobbyView::End();
            return 1;
        }

        // The screen's lines, and what each does.
        std::vector<PortLobbyView::Line> lines;
        std::vector<int> actions; // per line: -1 none, 0..15 join that session, 100 host, 101 leave, 102 start, 200+ a setting
        auto add = [&](const PortLobbyView::Line& l, int action) {
            lines.push_back(l);
            actions.push_back(action);
        };
        // Offline: straight to hosting, with bots for the other players.
        if (sOffline && !offlineHosted)
        {
            offlineHosted = true;
            NetworkGameSettings settings = pUi->mGameSettings;
            Network_Buffer groupData = {&settings, sizeof(NetworkGameSettings)};
            Network_Buffer playerData = {NULL, 0};
            wchar_t sessionW[260];
            Widen(sessionW, name + "'s Game", 260);
            if (gNetPlay.HostSession(sessionW, nameW, &groupData, &playerData))
            {
                screen = kHosting;
                cursor = -1;
                const char* p = getenv("GTA2_NET_BOTS");
                SetBotCount(p ? atoi(p) : 3);
                if (const char* t = getenv("GTA2_NET_TIME")) // tests: the time limit in minutes
                {
                    pUi->SetSetting(7, atoi(t));
                }
                status = "Offline: you against the bots";
            }
            else
            {
                status = "Could not set up the game.";
            }
            continue;
        }
        const char* title = "GTA 2 - MULTIPLAYER";
        const char* help = "X: OK   O: back";
        const std::vector<std::string> players = Players();
        if (screen == kMain)
        {
            add(Item("Name: " + name, false), -1);
            add(Item("", false), -1);
            add(Item("Host a game"), 100);
            add(Item("", false), -1);
            if (sEv.mSessions.empty())
            {
                add(Item("No games found yet", false, true), -1);
            }
            for (size_t i = 0; i < sEv.mSessions.size(); i++)
            {
                add(Item("Join " + sEv.mSessions[i]), (int)i);
            }
            add(Item("", false), -1);
            add(Item("Leave"), 101);
        }
        else
        {
            title = sOffline ? "GTA 2 - OFFLINE" : screen == kHosting ? "GTA 2 - HOSTING" : "GTA 2 - JOINED";
            add(Item(Num("Players ", (long)players.size()) + Num("/", pUi->mMaps[pUi->mGameSettings.mMapIdx].mPlayerCount) + ":",
                     false),
                -1);
            for (const std::string& p : players)
            {
                auto it = sEv.mPings.find(p);
                add(Item("  " + p + (it != sEv.mPings.end() ? Num("  ", it->second) + " ms" : std::string()), false), -1);
            }
            add(Item("", false), -1);
            for (int r = 0; r < kNumRows; r++)
            {
                if ((r == kRowBots || r == kRowSkill) && !(screen == kHosting && (sOffline || PortBots::Count())))
                {
                    continue; // bots are for the offline game
                }
                add(Item(SettingText(pUi, r), screen == kHosting), screen == kHosting ? 200 + r : -1);
            }
            add(Item("", false), -1);
            if (screen == kHosting)
            {
                const bool ready = players.size() == pUi->mMaps[pUi->mGameSettings.mMapIdx].mPlayerCount && players.size() > 1;
                add(Item(ready         ? "START GAME"
                         : sOffline    ? "Start game (add a bot, or pick a map for this many)"
                                       : "Start game (when the map's players are in)",
                         ready, !ready),
                    ready ? 102 : -1);
                help = sOffline ? "Left/Right: change   X: OK   O: back" : "Left/Right: change   X: OK   O: close the game";
            }
            else
            {
                add(Item("Waiting for the host to start...", false, true), -1);
                help = "O: leave";
            }
            add(Item("Leave"), 101);
            for (const std::string& c : sEv.mChat)
            {
                add(Item(c, false, true), -1);
            }
        }
        if (cursor < 0 || cursor >= (int)lines.size() || !lines[cursor].mSelectable)
        {
            cursor = FirstSelectable(lines);
        }
        PortLobbyView::Show(title, lines, cursor, help, status.c_str());

        // The host follows who joined with the map for that many.
        if (screen == kHosting && players.size() > 1)
        {
            MatchMapToPlayers(pUi, (u32)players.size());
        }

        PortLobbyView::Key key = PortLobbyView::Poll();
        int action = actions[cursor];
        if (pAuto)
        {
            key = PortLobbyView::kNone;
            if (!strcmp(pAuto, "host") && screen == kMain && frames > 30)
            {
                key = PortLobbyView::kOk, action = 100;
            }
            else if (!strcmp(pAuto, "join") && screen == kMain && !sEv.mSessions.empty())
            {
                key = PortLobbyView::kOk, action = 0;
            }
            else if (screen == kHosting && (int)players.size() >= (sOffline ? 2 : autoPlayers))
            {
                MatchMapToPlayers(pUi, (u32)players.size());
                if (players.size() == pUi->mMaps[pUi->mGameSettings.mMapIdx].mPlayerCount)
                {
                    key = PortLobbyView::kOk, action = 102;
                }
            }
        }
        switch (key)
        {
            case PortLobbyView::kUp:
                cursor = Step(lines, cursor, -1);
                break;
            case PortLobbyView::kDown:
                cursor = Step(lines, cursor, 1);
                break;
            case PortLobbyView::kLeft:
            case PortLobbyView::kRight:
                if (action >= 200)
                {
                    ChangeSetting(pUi, action - 200, key == PortLobbyView::kLeft ? -1 : 1);
                }
                break;
            case PortLobbyView::kBack:
                action = 101;
                // fall through
            case PortLobbyView::kOk:
                if (action >= 0 && action < 16)
                {
                    // As NetUi's Join.
                    Network_Buffer playerData = {NULL, 0};
                    Network_Buffer groupData = {NULL, 0};
                    pUi->SetPlayNameAndSaveToRegistry(nameW, const_cast<char*>(name.c_str()));
                    status = "Joining " + sEv.mSessions[action] + "...";
                    PortLobbyView::Show(title, lines, cursor, help, status.c_str());
                    if (gNetPlay.JoinSession(action, nameW, &playerData, &groupData))
                    {
                        pUi->ApplyHostGameSettings(static_cast<const char_type*>(groupData.mData));
                        screen = kJoined;
                        cursor = -1;
                        status = "Joined " + sEv.mSessions[action];
                    }
                    else
                    {
                        status = "Could not join that game.";
                    }
                }
                else if (action == 100)
                {
                    // As NetUi's Create.
                    NetworkGameSettings settings = pUi->mGameSettings;
                    Network_Buffer groupData = {&settings, sizeof(NetworkGameSettings)};
                    Network_Buffer playerData = {NULL, 0};
                    wchar_t sessionW[260];
                    Widen(sessionW, name + "'s Game", 260);
                    if (gNetPlay.HostSession(sessionW, nameW, &groupData, &playerData))
                    {
                        pUi->SetPlayNameAndSaveToRegistry(nameW, const_cast<char*>(name.c_str()));
                        screen = kHosting;
                        cursor = -1;
                        status = "Waiting for players...";
                    }
                    else
                    {
                        status = "Could not host a game.";
                    }
                }
                else if (action == 102)
                {
                    // As NetUi's Start.
                    fprintf(stderr, "lobby: starting %s with %d players, speed %u\n", pUi->GetMapName(), (int)players.size(),
                            (unsigned)pUi->mGameSettings.mGameSpeed);
                    gNetPlay.NetworkTick();
                    Sleep(100);
                    pUi->SetPlayNameAndSaveToRegistry(nameW, const_cast<char*>(name.c_str()));
                    gNetPlay.DisableJoining();
                    PortLobbyView::End();
                    return 1;
                }
                else if (action == 101)
                {
                    if (screen == kMain || sOffline)
                    {
                        if (screen != kMain)
                        {
                            SetBotCount(0);
                            gNetPlay.Disconnect();
                        }
                        PortBots::Clear();
                        PortLobbyView::End();
                        sBackToSingle = true;
                        return 0;
                    }
                    gNetPlay.Disconnect();
                    screen = kMain;
                    cursor = -1;
                    status = "Looking for games...";
                    // Find games again (Disconnect closed the session).
                    gNetPlay.InitializeConnection();
                }
                break;
            default:
                break;
        }
    }
}

bool BackToSinglePlayer()
{
    return sBackToSingle;
}

} // namespace PortLobby
