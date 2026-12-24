// Kernel, shell and COM functions the game's platform code calls, on every platform: handles,
// timers, debug output, the CD check, and no network play.
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <dplay.h>
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include "port_platform.hpp"

namespace
{
bool sSuspended;
Uint64 sSuspendStart;
Uint64 sSuspendedNs;

enum class HandleKind
{
    Mutex,
    Event,
};

struct Handle
{
    HandleKind mKind;
};
} // namespace

void port_Suspend(bool suspended)
{
    if (suspended == sSuspended)
    {
        return;
    }
    sSuspended = suspended;
    if (suspended)
    {
        sSuspendStart = SDL_GetTicksNS();
    }
    else
    {
        sSuspendedNs += SDL_GetTicksNS() - sSuspendStart;
    }
    port_SuspendSound(suspended);
}

unsigned long long port_GameTicksNs()
{
    return (sSuspended ? sSuspendStart : SDL_GetTicksNS()) - sSuspendedNs;
}

HRESULT port_CreateDirectPlay(REFIID riid, LPVOID* ppv);

extern "C" {

BOOL WINAPI CloseHandle(HANDLE h)
{
    delete static_cast<Handle*>(h);
    return TRUE;
}

HANDLE WINAPI CreateEventA(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCSTR)
{
    return new Handle{HandleKind::Event};
}

HANDLE WINAPI CreateMutexA(LPSECURITY_ATTRIBUTES, BOOL, LPCSTR)
{
    return new Handle{HandleKind::Mutex};
}

// One instance per process: no other game holds the mutex.
HANDLE WINAPI OpenMutexA(DWORD, BOOL, LPCSTR)
{
    return NULL;
}

BOOL WINAPI ReleaseMutex(HANDLE)
{
    return TRUE;
}

void WINAPI Sleep(DWORD ms)
{
    SDL_Delay(ms);
}

DWORD WINAPI GetTickCount()
{
    return (DWORD)(port_GameTicksNs() / 1000000);
}

DWORD WINAPI timeGetTime()
{
    return (DWORD)(port_GameTicksNs() / 1000000);
}

void WINAPI OutputDebugStringA(LPCSTR s)
{
    static const bool sEnabled = getenv("GTA2_DEBUG_OUTPUT") != NULL;
    if (sEnabled)
    {
        SDL_Log("%s", s);
    }
}

UINT WINAPI GetDriveTypeA(LPCSTR)
{
    return DRIVE_FIXED;
}

HINSTANCE WINAPI ShellExecuteA(HWND, LPCSTR, LPCSTR, LPCSTR, LPCSTR, INT)
{
    return (HINSTANCE)(intptr_t)SE_ERR_FNF;
}

HRESULT WINAPI CoInitialize(LPVOID)
{
    return S_OK;
}

void WINAPI CoUninitialize()
{
}

// Only DirectPlay is created through COM: the port's (dplay_port.cpp).
HRESULT WINAPI CoCreateInstance(REFCLSID clsid, LPUNKNOWN, DWORD, REFIID riid, LPVOID* ppv)
{
    if (clsid == CLSID_DirectPlay)
    {
        return port_CreateDirectPlay(riid, ppv);
    }
    *ppv = NULL;
    return REGDB_E_CLASSNOTREG;
}

} // extern "C"
