// The network lobby's view on a PC (net_lobby.hpp): text in the terminal the game was started from, keys read from
// it (arrows or WASD, Enter, Esc or Q). The game's window comes once the game starts.
#if !defined(__PSP__)
#include "net_lobby.hpp"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__3DS__) || defined(_WIN32)
#define LOBBY_NO_TERMINAL
#else
#include <termios.h>
#include <unistd.h>
#include <sys/select.h>
#endif

extern const char* port_gArgv0; // compat/src/main.cpp

namespace PortLobbyView
{
namespace
{
std::string sShown;
#ifndef LOBBY_NO_TERMINAL
bool sRaw;
termios sSaved;

void Restore()
{
    if (sRaw)
    {
        tcsetattr(0, TCSANOW, &sSaved);
        sRaw = false;
    }
}
#endif
} // namespace

bool Begin()
{
#ifdef LOBBY_NO_TERMINAL
    return false;
#else
    if (!sRaw && isatty(0) && tcgetattr(0, &sSaved) == 0)
    {
        termios t = sSaved;
        t.c_lflag &= ~(ICANON | ECHO);
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &t);
        sRaw = true;
        atexit(Restore);
    }
    sShown.clear();
    return true;
#endif
}

void Show(const char* pTitle, const std::vector<Line>& lines, int cursor, const char* pHelp, const char* pStatus)
{
    std::string out = "\x1b[2J\x1b[H\x1b[1;33m";
    out += pTitle;
    out += "\x1b[0m\n\n\x1b[32m";
    out += pStatus;
    out += "\x1b[0m\n\n";
    for (size_t i = 0; i < lines.size(); i++)
    {
        const bool sel = (int)i == cursor && lines[i].mSelectable;
        out += sel ? "\x1b[1;33m> " : lines[i].mDim ? "\x1b[2m  " : "  ";
        out += lines[i].mText;
        out += "\x1b[0m\n";
    }
    std::string help = pHelp;
    // The PSP's buttons, as keys.
    for (size_t p; (p = help.find("X:")) != std::string::npos;)
        help.replace(p, 2, "Enter:");
    for (size_t p; (p = help.find("O:")) != std::string::npos;)
        help.replace(p, 2, "Esc:");
    out += "\n\x1b[2m" + help + "\x1b[0m\n";
    if (out != sShown)
    {
        sShown = out;
        fputs(out.c_str(), stdout);
        fflush(stdout);
    }
}

Key Poll()
{
#ifdef LOBBY_NO_TERMINAL
    return kNone;
#else
    unsigned char c[8];
    const int n = (int)read(0, c, sizeof(c));
    if (n <= 0)
    {
        return kNone;
    }
    if (c[0] == 27 && n >= 3 && c[1] == '[')
    {
        switch (c[2])
        {
            case 'A':
                return kUp;
            case 'B':
                return kDown;
            case 'C':
                return kRight;
            case 'D':
                return kLeft;
        }
        return kNone;
    }
    switch (c[0])
    {
        case 27:
        case 'q':
            return kBack;
        case '\n':
        case '\r':
        case ' ':
            return kOk;
        case 'w':
            return kUp;
        case 's':
            return kDown;
        case 'a':
            return kLeft;
        case 'd':
            return kRight;
    }
    return kNone;
#endif
}

void End()
{
#ifndef LOBBY_NO_TERMINAL
    Restore();
#endif
    sShown.clear();
}

bool StartupRequest()
{
    return false;
}

std::string DefaultName()
{
    const char* p = getenv("USER");
    return p && *p ? p : "Player";
}

std::vector<Connection> Connections()
{
    return {{"Local network (TCP/IP): PCs and PSPs on Wi-Fi", false}, {"Offline: play against bots", false, true}};
}

void Wait()
{
#ifndef LOBBY_NO_TERMINAL
    usleep(16000);
#endif
}

bool Restart(const char* pArgs)
{
#ifdef LOBBY_NO_TERMINAL
    (void)pArgs;
    return false;
#else
    char* argv[] = {const_cast<char*>(port_gArgv0), const_cast<char*>(pArgs), NULL};
    execv("/proc/self/exe", argv);
    return false;
#endif
}
} // namespace PortLobbyView
#endif
