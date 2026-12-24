// PSP start-up: module info, the main thread, the heap, HOME and sleep, the game folder, the log and the environment,
// in place of port/setup. As port/3ds/platform_3ds.cpp for the 3DS.
#include "../setup/setup.hpp"
#include "../src/platform.hpp"
#include <SDL3/SDL_log.h>
#include "psp_types.hpp"
#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <psppower.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string>

PSP_MODULE_INFO(reG2, PSP_MODULE_USER, 0, 1);
// The game's maths is single precision floats; VFPU for the libraries that use it.
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
// The game has large locals (the 3DS gives it 2 MB).
PSP_MAIN_THREAD_STACK_SIZE_KB(1024);
// All the user memory for the heap (about 52 MB on a PSP-2000 or later with MEMSIZE=1, 20 MB on a PSP-1000), but
// for what the threads' stacks (SDL's audio, the callbacks) and the system's own allocations need.
PSP_HEAP_THRESHOLD_SIZE_KB(2048);

void port_Suspend(bool suspended);

namespace
{
const char* const kFolders[] = {"ms0:/PSP/GAME/reG2", "ef0:/PSP/GAME/reG2", "ms0:/PSP/GAME/gta2", "ef0:/PSP/GAME/gta2"};
char sTried[6][256];
int sTriedCount;
bool sHasData;

void SDLCALL LogToStderr(void*, int, SDL_LogPriority, const char* message)
{
    fprintf(stderr, "%s\n", message);
}

// gta2_env.txt: KEY=VALUE lines, the environment the port's options and tests read.
void LoadEnvironment()
{
    FILE* f = fopen("gta2_env.txt", "r");
    if (!f)
    {
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\r\n")] = 0;
        if (char* pEq = strchr(line, '='))
        {
            *pEq = 0;
            setenv(line, pEq + 1, 1);
        }
    }
    fclose(f);
}

bool HasData(const char* dir)
{
    char path[300];
    snprintf(path, sizeof(path), "%s/data/fstyle.sty", dir);
    struct stat st;
    return stat(path, &st) == 0;
}

bool TryFolder(const char* dir)
{
    if (!dir || !*dir)
    {
        return false;
    }
    for (int i = 0; i < sTriedCount; i++)
    {
        if (strcmp(sTried[i], dir) == 0)
        {
            return false;
        }
    }
    if (sTriedCount < 6)
    {
        snprintf(sTried[sTriedCount], sizeof(sTried[0]), "%s", dir);
        sTriedCount++;
    }
    return HasData(dir) && chdir(dir) == 0;
}

// A message on the screen until START, before or instead of the game's display.
void ShowError(const char* text)
{
    pspDebugScreenInit();
    pspDebugScreenSetTextColor(0xFFFFFFFF);
    pspDebugScreenPrintf("%s", text);
    SceCtrlData pad;
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);
    for (;;)
    {
        sceCtrlReadBufferPositive(&pad, 1);
        if (pad.Buttons & PSP_CTRL_START)
        {
            break;
        }
        sceDisplayWaitVblankStart();
    }
}

// HOME: the system's exit dialog. The game ends at once, as other homebrew does: its settings are saved as it goes.
int ExitCallback(int, int, void*)
{
    sceKernelExitGame();
    return 0;
}

// Sleep and resume, with the power switch or the lid: the game's clocks leave that time out (kernel.cpp).
// Only a suspend the callback saw is resumed: the system also calls it with the battery's and the AC's state.
int PowerCallback(int, int powerInfo, void*)
{
    static bool sSuspended;
    if (!sSuspended && (powerInfo & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)))
    {
        sSuspended = true;
        port_Suspend(true);
    }
    else if (sSuspended && (powerInfo & PSP_POWER_CB_RESUME_COMPLETE))
    {
        sSuspended = false;
        port_Suspend(false);
    }
    return 0;
}

int CallbackThread(SceSize, void*)
{
    const int exitCb = sceKernelCreateCallback("reG2 exit", ExitCallback, NULL);
    sceKernelRegisterExitCallback(exitCb);
    const int powerCb = sceKernelCreateCallback("reG2 power", PowerCallback, NULL);
    scePowerRegisterCallback(-1, powerCb);
    sceKernelSleepThreadCB();
    return 0;
}

// Before main.cpp's EnterGameFolderAtStart (101) and the game's constructors.
__attribute__((constructor(100))) void StartUp()
{
    const int thid = sceKernelCreateThread("reG2 callbacks", CallbackThread, 0x11, 64 * 1024, PSP_THREAD_ATTR_USER, NULL);
    if (thid >= 0)
    {
        sceKernelStartThread(thid, 0, NULL);
    }
    // The CPU and bus at full speed: the game was made for a Pentium.
    scePowerSetClockFrequency(333, 333, 166);

    // The EBOOT's own folder (newlib starts there), else the usual ones.
    char cwd[256];
    sHasData = TryFolder(getcwd(cwd, sizeof(cwd)));
    for (size_t i = 0; !sHasData && i < sizeof(kFolders) / sizeof(kFolders[0]); i++)
    {
        sHasData = TryFolder(kFolders[i]);
    }
    if (!sHasData)
    {
        return;
    }
    // The log: stderr and SDL's, unbuffered so that it survives a crash.
    freopen("gta2_log.txt", "w", stderr);
    setvbuf(stderr, NULL, _IONBF, 0);
    SDL_SetLogOutputFunction(LogToStderr, NULL);
    LoadEnvironment();
}
} // namespace

bool port_PrepareGameFolder(bool)
{
    if (sHasData)
    {
        // Folders the game writes to and does not create, as the PC setup makes them.
        mkdir("player", 0777);
        mkdir("test", 0777);
        char cwd[256];
        fprintf(stderr, "gta2: game folder %s\n", getcwd(cwd, sizeof(cwd)) ? cwd : "?");
        fprintf(stderr, "psp: build " __DATE__ " " __TIME__ ", free memory %u KB, largest block %u KB\n",
                (unsigned)(sceKernelTotalFreeMemSize() / 1024), (unsigned)(sceKernelMaxFreeMemSize() / 1024));
        return true;
    }
    std::string text = "GTA2: no game data found\n\nLooked for data/fstyle.sty in:\n";
    for (int i = 0; i < sTriedCount; i++)
    {
        text += "  ";
        text += sTried[i];
        text += "/\n";
    }
    text += "\nCopy the PC version's data folder (fstyle.sty, e.gxt,\n"
            "the cities' .gmp, .sty and .scr files) next to EBOOT.PBP,\n"
            "as data/.\n"
            "\nPress START to exit.";
    ShowError(text.c_str());
    return false;
}

namespace PortPlatform
{
bool Has(Feature feature)
{
    // One fixed screen with the HUD over the world, the original's camera, the GE renderer's classic look and the
    // console's own buttons (one stick: no TWIN STICK).
    return feature == kConsoleControls || feature == kHudScale || feature == kFastFrames;
}

const wchar_t* PadButtonName(int code)
{
    // SDL's positions on the PSP's buttons (its "PSP builtin joypad" mapping). No stick presses or triggers.
    static const wchar_t* const kNames[12] = {L"CROSS", L"CIRCLE", L"SQUARE", L"TRIANGLE", L"L", L"R", L"SELECT", L"START", L"-", L"-", L"-", L"-"};
    return code >= 0 && code < 12 ? kNames[code] : L"-";
}

// As the western system menus: cross selects, circle goes back; GTA2_PSP_CIRCLE_SELECT=1 for the Japanese way.
static bool CircleSelects()
{
    const char* v = getenv("GTA2_PSP_CIRCLE_SELECT");
    return v && strcmp(v, "1") == 0;
}

int MenuSelectButton()
{
    return CircleSelects() ? 1 : 0;
}

int MenuBackButton()
{
    return CircleSelects() ? 0 : 1;
}
} // namespace PortPlatform

// GTA2_PSP_ALLOCLOG=<bytes>: every allocation of that size or more logged with its caller (against gta2.map), to see
// what fills the heap (the PSP-1000 has about a third of the others' memory for it).
extern "C" void* __real_malloc(size_t size);
extern "C" void* __real__Znwj(size_t size);
extern "C" void* __real__Znaj(size_t size);
static size_t AllocLogFrom()
{
    // Read each time (only for large blocks): gta2_env.txt is loaded after the first allocations.
    const char* p = getenv("GTA2_PSP_ALLOCLOG");
    return p && *p ? (size_t)strtoul(p, NULL, 10) : 0;
}
static void AllocLog(const char* kind, size_t size, void* caller, void* p)
{
    static bool sIn;
    if (size < 4096 || sIn)
    {
        return;
    }
    const size_t from = AllocLogFrom();
    if (from && size >= from)
    {
        sIn = true;
        struct mallinfo mi = mallinfo();
        fprintf(stderr, "alloc: %s %u from %p -> %p (heap in use %u)\n", kind, (unsigned)size, caller, p, (unsigned)mi.uordblks);
        sIn = false;
    }
}
extern "C" void* __wrap_malloc(size_t size)
{
    void* p = __real_malloc(size);
    AllocLog("malloc", size, __builtin_return_address(0), p);
    return p;
}
extern "C" void* __wrap__Znwj(size_t size)
{
    void* p = __real__Znwj(size);
    AllocLog("new", size, __builtin_return_address(0), p);
    return p;
}
extern "C" void* __wrap__Znaj(size_t size)
{
    void* p = __real__Znaj(size);
    AllocLog("new[]", size, __builtin_return_address(0), p);
    return p;
}
