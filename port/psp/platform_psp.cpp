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

// The PSP-1000 has 32 MB, the later models 64 MB (the EBOOT's MEMSIZE=1 gives the game the extra). Only kernel
// code is told the model, and the heap has taken the free memory by main: a page from the top of the user
// partition tells, ending at 0x0A000000 with 32 MB and at 0x0C000000 with 64.
static unsigned sPartitionTop;

int port_HardwareMemoryMb()
{
    if (!sPartitionTop)
    {
        const SceUID id = sceKernelAllocPartitionMemory(PSP_MEMORY_PARTITION_USER, "memprobe", PSP_SMEM_High, 256, NULL);
        if (id >= 0)
        {
            sPartitionTop = (unsigned)(uintptr_t)sceKernelGetBlockHeadAddr(id) + 256;
            sceKernelFreePartitionMemory(id);
        }
        else
        {
            sPartitionTop = 1;
        }
    }
    return (sPartitionTop & 0x1FFFFFFF) > 0x0A000000 ? 64 : 32;
}


PSP_MODULE_INFO(reG2, PSP_MODULE_USER, 0, 1);
// The game's maths is single precision floats; VFPU for the libraries that use it.
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
// The game has large locals (the 3DS gives it 2 MB).
PSP_MAIN_THREAD_STACK_SIZE_KB(1024);
// All the user memory for the heap (about 54 MB on a PSP-2000 or later with MEMSIZE=1, 15 MB on a PSP-1000), but
// for what the threads' stacks (SDL's audio, the callbacks), the network modules and the system's own allocations
// need: in a city over 2 MB of 2 were left, so a megabyte.
PSP_HEAP_THRESHOLD_SIZE_KB(1024);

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

static size_t sAllocLogFrom; // GTA2_PSP_ALLOCLOG, from the environment once it is loaded

// gta2_env.txt: KEY=VALUE lines, the environment the port's options and tests read.
void LoadEnvironment()
{
    struct Read
    {
        ~Read()
        {
            const char* p = getenv("GTA2_PSP_ALLOCLOG");
            sAllocLogFrom = p && *p ? (size_t)strtoul(p, NULL, 10) : 0;
        }
    } read;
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
        fprintf(stderr, "psp: build " __DATE__ " " __TIME__ ", free memory %u KB, largest block %u KB (a %d MB PSP)\n",
                (unsigned)(sceKernelTotalFreeMemSize() / 1024), (unsigned)(sceKernelMaxFreeMemSize() / 1024),
                port_HardwareMemoryMb());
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
    return feature == kConsoleControls || feature == kHudScale || feature == kFastFrames || feature == kMemoryModes;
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
    // Set when gta2_env.txt is loaded (LoadEnvironment), after the first allocations: none logged before.
    return sAllocLogFrom;
}
// Live blocks of 1 KB and more, so a dump shows who holds memory at the peak.
struct LiveBlock
{
    void* mPtr;
    void* mCaller;
    u32 mSize;
};
// Allocated at the first logged block, so the game without GTA2_PSP_ALLOCLOG keeps the memory.
static LiveBlock* sLive;
static size_t sPeakDumped;

extern "C" void* __real_calloc(size_t n, size_t size);
static LiveBlock* FindLive(void* p)
{
    if (!sLive)
    {
        sLive = (LiveBlock*)__real_calloc(65536, sizeof(LiveBlock));
        if (!sLive)
        {
            return nullptr;
        }
    }
    u32 h = ((u32)(uintptr_t)p >> 4) & 65535;
    for (u32 i = 0; i < 65536; i++, h = (h + 1) & 65535)
    {
        if (sLive[h].mPtr == p || !sLive[h].mPtr)
        {
            return &sLive[h];
        }
    }
    return nullptr;
}

static void ForgetLive(void* p)
{
    if (!p || !sLive)
    {
        return;
    }
    u32 h = ((u32)(uintptr_t)p >> 4) & 65535;
    for (u32 i = 0; i < 65536; i++, h = (h + 1) & 65535)
    {
        if (sLive[h].mPtr == p)
        {
            sLive[h].mPtr = nullptr; // keep mCaller set as a tombstone
            sLive[h].mCaller = (void*)1;
            return;
        }
        if (!sLive[h].mPtr && !sLive[h].mCaller)
        {
            return;
        }
    }
}

static void DumpLive(size_t heap)
{
    struct Sum
    {
        void* mCaller;
        u32 mBytes;
        u32 mCount;
    };
    static Sum* sums;
    if (!sLive || (!sums && !(sums = (Sum*)__real_calloc(2048, sizeof(Sum)))))
    {
        return;
    }
    u32 n = 0;
    for (u32 k = 0; k < 65536; k++)
    {
        const LiveBlock& b = sLive[k];
        if (!b.mPtr)
        {
            continue;
        }
        u32 i = 0;
        while (i < n && sums[i].mCaller != b.mCaller)
        {
            i++;
        }
        if (i == n)
        {
            if (n == 2048)
            {
                continue;
            }
            sums[n++] = {b.mCaller, 0, 0};
        }
        sums[i].mBytes += b.mSize;
        sums[i].mCount++;
    }
    u32 all = 0, blocks = 0;
    for (u32 i = 0; i < n; i++)
    {
        all += sums[i].mBytes;
        blocks += sums[i].mCount;
    }
    fprintf(stderr, "live: heap in use %u\n", (unsigned)heap);
    fprintf(stderr, "live: tracked %u in %u blocks from %u callers\n", all, blocks, n);
    for (u32 i = 0; i < n; i++)
    {
        if (sums[i].mBytes >= 16384)
        {
            fprintf(stderr, "live: %u %u from %p\n", sums[i].mBytes, sums[i].mCount, sums[i].mCaller);
        }
    }
}

static bool sFromNew; // malloc inside operator new: the new is logged, with its own caller

static void AllocLog(const char* kind, size_t size, void* caller, void* p)
{
    if (sFromNew && kind[0] == 'm' && kind[1] == 'a')
    {
        return;
    }
    static bool sIn;
    static size_t sMin = 1024;
    if (sIn)
    {
        return;
    }
    if (!p)
    {
        sIn = true;
        struct mallinfo mi = mallinfo();
        fprintf(stderr, "alloc: %s %u from %p FAILED: heap %u, in use %u, free %u (largest %u at the top)\n", kind, (unsigned)size, caller,
                (unsigned)mi.arena, (unsigned)mi.uordblks, (unsigned)mi.fordblks, (unsigned)mi.keepcost);
        if (AllocLogFrom())
        {
            DumpLive(mi.uordblks);
        }
        sIn = false;
        return;
    }
    if (size < sMin)
    {
        // Small blocks are only counted by caller (all time, frees not seen).
        struct SmallSum
        {
            void* mCaller;
            u32 mBytes;
            u32 mCount;
        };
        static SmallSum* sSmall;
        if (!AllocLogFrom() || (!sSmall && !(sSmall = (SmallSum*)__real_calloc(1024, sizeof(SmallSum)))))
        {
            return;
        }
        static u32 sSmallTotal;
        u32 h = ((u32)(uintptr_t)caller >> 2) & 1023;
        for (u32 i = 0; i < 1024; i++, h = (h + 1) & 1023)
        {
            if (sSmall[h].mCaller == caller || !sSmall[h].mCaller)
            {
                sSmall[h].mCaller = caller;
                sSmall[h].mBytes += size + 8;
                sSmall[h].mCount++;
                break;
            }
        }
        sSmallTotal += size + 8;
        if (AllocLogFrom() && (sSmallTotal & ~0xFFFFF) != ((sSmallTotal - size - 8) & ~0xFFFFF))
        {
            sIn = true;
            fprintf(stderr, "small: total %u\n", sSmallTotal);
            for (u32 k = 0; k < 1024; k++)
            {
                const SmallSum& e = sSmall[k];
                if (e.mBytes >= 65536)
                {
                    fprintf(stderr, "small: %u %u from %p\n", e.mBytes, e.mCount, e.mCaller);
                }
            }
            sIn = false;
        }
        return;
    }
    static bool sMinRead;
    if (const char* m = sMinRead ? nullptr : getenv("GTA2_PSP_ALLOCMIN"))
    {
        sMinRead = true;
        sMin = (size_t)strtoul(m, NULL, 10);
        if (size < sMin)
        {
            return;
        }
    }
    const size_t from = AllocLogFrom();
    if (!from)
    {
        return;
    }
    sIn = true;
    if (LiveBlock* b = FindLive(p))
    {
        *b = {p, caller, (u32)size};
    }
    struct mallinfo mi = mallinfo();
    if (size >= from)
    {
        fprintf(stderr, "alloc: %s %u from %p -> %p (heap in use %u)\n", kind, (unsigned)size, caller, p, (unsigned)mi.uordblks);
    }
    static size_t sStep;
    if (!sStep)
    {
        const char* pStep = getenv("GTA2_PSP_ALLOCSTEP");
        sStep = pStep && *pStep ? (size_t)strtoul(pStep, NULL, 10) : 1024 * 1024;
    }
    if ((size_t)mi.uordblks > sPeakDumped + sStep)
    {
        sPeakDumped = mi.uordblks;
        DumpLive(mi.uordblks);
    }
    sIn = false;
}
extern "C" void __real_free(void* p);
extern "C" void __wrap_free(void* p)
{
    if (p && AllocLogFrom())
    {
        ForgetLive(p);
    }
    __real_free(p);
}
extern "C" void* __wrap_malloc(size_t size)
{
    void* p = __real_malloc(size);
    AllocLog("malloc", size, __builtin_return_address(0), p);
    return p;
}
extern "C" void* __wrap__Znwj(size_t size)
{
    sFromNew = true;
    void* p = __real__Znwj(size);
    sFromNew = false;
    AllocLog("new", size, __builtin_return_address(0), p);
    return p;
}
extern "C" void* __real_calloc(size_t n, size_t size);
extern "C" void* __real_realloc(void* p, size_t size);
extern "C" void* __real_memalign(size_t align, size_t size);
extern "C" void* __wrap_calloc(size_t n, size_t size)
{
    void* p = __real_calloc(n, size);
    AllocLog("calloc", n * size, __builtin_return_address(0), p);
    return p;
}
extern "C" void* __wrap_realloc(void* old, size_t size)
{
    if (old && AllocLogFrom())
    {
        ForgetLive(old);
    }
    void* p = __real_realloc(old, size);
    AllocLog("realloc", size, __builtin_return_address(0), p);
    return p;
}
extern "C" void* __wrap_memalign(size_t align, size_t size)
{
    void* p = __real_memalign(align, size);
    AllocLog("memalign", size, __builtin_return_address(0), p);
    return p;
}
extern "C" void* __wrap__Znaj(size_t size)
{
    sFromNew = true;
    void* p = __real__Znaj(size);
    sFromNew = false;
    AllocLog("new[]", size, __builtin_return_address(0), p);
    return p;
}

// With GTA2_PSP_ALLOCLOG: who holds the memory now (the renderer's GTA2_LOOP_STATS report asks).
void port_AllocDump()
{
    if (AllocLogFrom())
    {
        struct mallinfo mi = mallinfo();
        DumpLive(mi.uordblks);
    }
}

