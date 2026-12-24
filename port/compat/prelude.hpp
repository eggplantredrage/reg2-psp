// Forced first include of every TU of the non-Windows build.
#pragma once

// Before <windows.h>, whose min/max macros break these headers.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <math.h>
#include <cstdio>
#include <stdio.h>
#include <cstdlib>
#include <stdlib.h>
#include <cstring>
#include <string.h>
#include <cwchar>
#include <deque>
#include <wchar.h>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#define __forceinline inline

// GCC (the PSP's psp-g++; clang is no option there, as it has no MIPS EABI) lacks the MSVC keywords that clang's
// -fms-extensions takes: calling conventions are the one MIPS convention, __declspec is dropped.
#if defined(__GNUC__) && !defined(__clang__)
#define __stdcall
#define _stdcall
#define __cdecl
#define _cdecl
#define __fastcall
#define __thiscall
#define __declspec(x)
#define __int64 long long
#define __int32 int
#define __int16 short
#define __int8 char
#endif

#include "crt.hpp"
#include "wstr.hpp"
