// The network lobby's view on the PSP (port/src/net_lobby.hpp): text on the debug screen, before the game sets up
// the GE, and the buttons. SELECT held at start-up asks for it.
#include "../src/net_lobby.hpp"
#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <psputility.h>
#include <psploadexec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char* port_gArgv0; // compat/src/main.cpp

namespace PortLobbyView
{
namespace
{
bool sBegun;
std::string sShown; // what is on the screen, not drawn again
unsigned sLastButtons;
unsigned sHeldSince;
unsigned sFrame;
bool sBootChecked, sBootRequest;

const unsigned kWhite = 0xFFFFFFFF, kGrey = 0xFF808080, kYellow = 0xFF30D8F0, kGreen = 0xFF40E040, kBlack = 0xFF000000;

bool CircleSelects()
{
    const char* p = getenv("GTA2_PSP_CIRCLE_SELECT");
    return p && *p == '1';
}
} // namespace

bool Begin()
{
    if (!sBegun)
    {
        pspDebugScreenInit();
        // The sampling mode stays SDL's (analog): set to digital, the game's stick reads centred from then on.
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(&pad, 1);
        sLastButtons = pad.Buttons; // a button still held from the XMB is not a press
        sBegun = true;
    }
    sShown.clear();
    return true;
}

void Show(const char* pTitle, const std::vector<Line>& lines, int cursor, const char* pHelp, const char* pStatus)
{
    // Drawn only when it changed: the debug screen has no back buffer.
    std::string key = std::string(pTitle) + '\x01' + pHelp + '\x01' + pStatus + '\x01' + std::to_string(cursor);
    for (const Line& l : lines)
    {
        key += '\x02' + l.mText + (l.mDim ? "d" : "") + (l.mSelectable ? "s" : "");
    }
    if (key == sShown)
    {
        return;
    }
    sShown = key;
    pspDebugScreenSetBackColor(kBlack);
    pspDebugScreenClear();
    pspDebugScreenSetXY(2, 1);
    pspDebugScreenSetTextColor(kYellow);
    pspDebugScreenPrintf("%s", pTitle);
    pspDebugScreenSetXY(2, 3);
    pspDebugScreenSetTextColor(kGreen);
    pspDebugScreenPrintf("%.56s", pStatus);
    // 34 rows of 8 pixels: the lines from row 5 to 30, scrolled to keep the cursor in view.
    const int kTop = 5, kRows = 25;
    int first = 0;
    if (cursor >= kRows)
    {
        first = cursor - kRows + 1;
    }
    for (int i = first; i < (int)lines.size() && i - first < kRows; i++)
    {
        const Line& l = lines[i];
        pspDebugScreenSetXY(2, kTop + i - first);
        const bool sel = i == cursor && l.mSelectable;
        pspDebugScreenSetTextColor(sel ? kYellow : l.mDim ? kGrey : kWhite);
        pspDebugScreenPrintf("%s%.54s", sel ? "> " : "  ", l.mText.c_str());
    }
    pspDebugScreenSetXY(2, 32);
    pspDebugScreenSetTextColor(kGrey);
    std::string help = pHelp;
    if (CircleSelects())
    {
        // The Japanese layout: the two swap.
        for (char& c : help)
        {
            c = c == 'X' ? '\x01' : c;
        }
        for (char& c : help)
        {
            c = c == 'O' ? 'X' : c == '\x01' ? 'O' : c;
        }
    }
    pspDebugScreenPrintf("%.56s", help.c_str());
}

Key Poll()
{
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(&pad, 1);
    const unsigned now = pad.Buttons;
    const unsigned pressed = now & ~sLastButtons;
    const unsigned dirs = PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT;
    sFrame++;
    if ((now & dirs) != (sLastButtons & dirs))
    {
        sHeldSince = sFrame;
    }
    sLastButtons = now;
    // The analogue stick counts as the pad, and a held direction repeats.
    unsigned fire = pressed;
    if ((now & dirs) && sFrame - sHeldSince > 20 && (sFrame - sHeldSince) % 5 == 0)
    {
        fire |= now & dirs;
    }
    const unsigned ok = CircleSelects() ? PSP_CTRL_CIRCLE : PSP_CTRL_CROSS;
    const unsigned back = CircleSelects() ? PSP_CTRL_CROSS : PSP_CTRL_CIRCLE;
    if (fire & PSP_CTRL_UP)
        return kUp;
    if (fire & PSP_CTRL_DOWN)
        return kDown;
    if (fire & PSP_CTRL_LEFT)
        return kLeft;
    if (fire & PSP_CTRL_RIGHT)
        return kRight;
    if (fire & (ok | PSP_CTRL_START))
        return kOk;
    if (fire & back)
        return kBack;
    return kNone;
}

void End()
{
    if (sBegun)
    {
        pspDebugScreenClear();
    }
    sShown.clear();
}

bool StartupRequest()
{
    if (!sBootChecked)
    {
        sBootChecked = true;
        SceCtrlData pad; // read in SDL's sampling mode, left as it is (see Begin)
        sceCtrlPeekBufferPositive(&pad, 1);
        sBootRequest = (pad.Buttons & PSP_CTRL_SELECT) != 0;
    }
    return sBootRequest;
}

std::string DefaultName()
{
    char nick[128] = {};
    if (sceUtilityGetSystemParamString(PSP_SYSTEMPARAM_ID_STRING_NICKNAME, nick, sizeof(nick)) == 0 && nick[0])
    {
        // ASCII only: the game's font is.
        std::string s;
        for (const char* p = nick; *p && s.size() < 15; p++)
        {
            if ((unsigned char)*p >= 32 && (unsigned char)*p < 127)
            {
                s.push_back(*p);
            }
        }
        if (!s.empty())
        {
            return s;
        }
    }
    return "PSP";
}

std::vector<Connection> Connections()
{
    return {{"Ad hoc: PSP to PSP, no router", true},
            {"Wi-Fi: PSPs and PCs on one network", false},
            {"Offline: play against bots", false, true}};
}

void Wait()
{
    sceDisplayWaitVblankStart();
}

bool Restart(const char* pArgs)
{
    // The EBOOT again (argv[0] is its path), its arguments as the new argv: the path, then pArgs.
    char path[256];
    snprintf(path, sizeof(path), "%s", port_gArgv0 && *port_gArgv0 ? port_gArgv0 : "ms0:/PSP/GAME/reG2/EBOOT.PBP");
    char args[320];
    const int pathLen = (int)strlen(path) + 1;
    const int argLen = (int)strlen(pArgs) + 1;
    if (pathLen + argLen > (int)sizeof(args))
    {
        return false;
    }
    memcpy(args, path, pathLen);
    memcpy(args + pathLen, pArgs, argLen);
    struct SceKernelLoadExecParam param;
    memset(&param, 0, sizeof(param));
    param.size = sizeof(param);
    param.args = pathLen + argLen;
    param.argp = args;
    param.key = NULL;
    return sceKernelLoadExec(path, &param) >= 0;
}
} // namespace PortLobbyView
