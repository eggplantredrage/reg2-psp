// Include before any pspsdk header. pspsdk's legacy u32 and s32 (psptypes.h) are (u)int32_t, which newlib for MIPS
// makes long; the game's are int (Source/types.hpp, port/renderer/gta2_api.hpp). Both are 32 bits, so pspsdk's C
// functions take the game's types as they are; pspsdk's typedefs are left out.
#pragma once

#include "../renderer/gta2_api.hpp"
#include <stdint.h>

typedef uint64_t u64;
typedef int64_t s64;
#define PSP_LEGACY_TYPES_DEFINED
