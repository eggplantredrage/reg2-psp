cmake_minimum_required(VERSION 3.20)
project(gta2_psp C CXX)

# PSP build: the Linux port's sources (game, port/src, compat, the gbh_* layer) with the GE renderer of this folder
# in place of the OpenGL one, as port/3ds does with citro3d. See port/docs/psp.md.
#   psp-cmake -S port/psp -B build_psp -DCMAKE_BUILD_TYPE=Release && cmake --build build_psp
#
# psp-g++ compiles everything: clang has no MIPS EABI, which pspdev's libraries use, so the 3DS's clang and GCC
# split is no option. The game's MSVC keywords are macros for GCC (port/compat/prelude.hpp).

if(NOT PSP)
    message(FATAL_ERROR "Configure with psp-cmake (pspdev's toolchain file)")
endif()

set(PORT ${CMAKE_CURRENT_LIST_DIR}/..)
set(ROOT ${PORT}/..)

set(GTA2_VERSION "0.1.0-dev" CACHE STRING "reG2's version")
if(NOT GTA2_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
    message(FATAL_ERROR "GTA2_VERSION ${GTA2_VERSION} does not start with x.y.z")
endif()
set(version_short ${CMAKE_MATCH_1}.${CMAKE_MATCH_2})
file(CONFIGURE OUTPUT reg2_version.h CONTENT "#define GTA2_VERSION \"${GTA2_VERSION}\"
")

# The game sources are the VC6 build's gta2_lib_src list, as in port/CMakeLists.txt.
file(READ ${ROOT}/CMakeLists.txt top)
string(REGEX MATCH "set\\(gta2_lib_src\n([^)]*)\\)" _ "${top}")
string(REGEX MATCHALL "Source/[^\n ]+\\.cpp" lib_src "${CMAKE_MATCH_1}")
list(REMOVE_ITEM lib_src Source/ImGuiDebug.cpp)
list(TRANSFORM lib_src PREPEND ${ROOT}/)

# Everything the Linux build takes from port/, except the OpenGL renderer and the first-start setup.
file(GLOB port_src CONFIGURE_DEPENDS ${PORT}/src/*.cpp ${PORT}/compat/src/*.cpp ${PORT}/renderer/*.cpp)
list(FILTER port_src EXCLUDE REGEX "/renderer/(gl_[a-z_]+|sdl_gl_context)\\.cpp$")
file(GLOB psp_src CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/*.cpp)

# -O2 as the 3DS build: CMake's -O3 grows the code (in the 32 MB the PSP-1000 has, or the 64 MB of the others) for
# little.
string(REPLACE "-O3" "-O2" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
string(REPLACE "-O3" "-O2" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

# As the other builds: the game relies on what VC6 did with undefined behaviour. -G0: no small data section, which
# the game's many globals overflow. -fpermissive and -Wno-narrowing take what clang's MSVC mode takes (extra
# qualifications, HRESULT constants in longs). _GNU_SOURCE: newlib's FNM_CASEFOLD.
# -fsingle-precision-constant: the game's double literals (1.0 / (z + 8.0) in each sprite corner's projection, from the
# decompilation's x87 code) would make each such expression a libgcc call, the Allegrex's FPU having single precision
# only; as floats they are FPU instructions. Exact for the port's constants (powers of two, 1e9, 1000.0).
add_compile_options(
    -G0 -fsingle-precision-constant -fshort-wchar -fsigned-char -fno-strict-aliasing -fwrapv -ftrivial-auto-var-init=zero
    -fno-delete-null-pointer-checks -w
    $<$<COMPILE_LANGUAGE:CXX>:-fms-extensions> $<$<COMPILE_LANGUAGE:CXX>:-fpermissive> $<$<COMPILE_LANGUAGE:CXX>:-Wno-narrowing>)
add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NON_CONFORMING_SWPRINTFS GTA2_PORT GTA2_PORT_SDL __NT__ _GNU_SOURCE)

find_package(SDL3 REQUIRED CONFIG)

# The minimap (minimap_psp.cpp): the 3DS's reading of the game's state and its city signature, and frame J's art
# (port/docs/minimap/assets, drawn from code, no game pixel) as C arrays.
set(minimap_shared ${PORT}/3ds/minimap_game.cpp ${PORT}/3ds/hud_theme.cpp)
set(minimap_assets ${PORT}/docs/minimap/assets)
set(minimap_png MinimapFrame=${minimap_assets}/frames/J_police_scanner/frame_2x.png
    MinimapGlass=${minimap_assets}/frames/J_police_scanner/glass_2x.png
    MinimapLampGang=${minimap_assets}/frames/J_police_scanner/lamp_gang_2x.png
    MinimapLampHostile=${minimap_assets}/frames/J_police_scanner/lamp_hostile_2x.png
    MinimapArrow=${minimap_assets}/markers/player_arrow_2x.png)
string(REGEX REPLACE "[A-Za-z]+=" "" minimap_png_files "${minimap_png}")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/minimap_assets.h
    COMMAND ${Python3_EXECUTABLE} ${PORT}/3ds/embed_png.py ${CMAKE_CURRENT_BINARY_DIR}/minimap_assets.h ${minimap_png}
    DEPENDS ${PORT}/3ds/embed_png.py ${minimap_png_files} VERBATIM)

add_executable(gta2 ${lib_src} ${ROOT}/test.cpp ${ROOT}/StdAfx.cpp ${ROOT}/Source/3rdParty/bink.cpp ${port_src} ${psp_src}
    ${minimap_shared} ${CMAKE_CURRENT_BINARY_DIR}/minimap_assets.h)
set_source_files_properties(${PORT}/compat/src/miles.cpp ${PORT}/compat/src/miles3d.cpp PROPERTIES COMPILE_DEFINITIONS BUILD_MSS)
set_source_files_properties(${ROOT}/Source/3rdParty/bink.cpp PROPERTIES COMPILE_DEFINITIONS BUILD_BINK)
# Every file sees compat's Win32 headers through the prelude, with the game's 2-byte wchar_t (PadButtonName's names
# too); newlib's wide string functions are left alone (port/compat/wstr.hpp has the game's).
target_compile_options(gta2 PRIVATE -include ${PORT}/compat/prelude.hpp
    -fno-builtin-wcslen -fno-builtin-wcscpy -fno-builtin-wcscmp -fno-builtin-wcsncmp -fno-builtin-wcschr
    -fno-builtin-wmemcpy -fno-builtin-wmemset -fno-builtin-wmemcmp)
target_include_directories(gta2 PRIVATE ${PORT}/compat/include ${PORT}/include ${ROOT}/Source ${ROOT} ${CMAKE_CURRENT_BINARY_DIR})

option(GTA2_PSP_LTO "Link time optimisation" OFF)
if(GTA2_PSP_LTO)
    set_property(TARGET gta2 PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
endif()

target_link_libraries(gta2 PRIVATE SDL3::SDL3-static
    pspdebug pspctrl psppower pspgu pspge pspdisplay psputility psprtc pspaudio pspvfpu
    pspnet pspnet_inet pspnet_apctl pspnet_adhoc pspnet_adhocctl pthread m)
target_link_options(gta2 PRIVATE -Wl,-Map,gta2.map -Wl,--wrap=malloc,--wrap=_Znwj,--wrap=_Znaj,--wrap=calloc,--wrap=realloc,--wrap=memalign,--wrap=free)

# The XMB's title, art and sound, if present in GTA2_PSP_XMB_DIR: ICON0.PNG (144x80), PIC1.PNG (480x272, the
# background), SND0.AT3 (ATRAC3 in RIFF, 44.1 kHz, under 500 KB: about 30 s at 132 kbps; atracdenc -e atrac3
# --container riff makes one), ICON1.PMF (the video played while the icon is highlighted: 144x80 H.264 in PSMF;
# port/psp/tools/mkpmf.py makes one). SND0.AT3 and ICON1.PMF together must stay under 500 KB. Keep the sound at
# ATRAC3 132 kbps: the XMB played no sound at 66 kbps (atrac3_lp4). The repository has none, so the game's own art stays out of what is shared.
set(GTA2_PSP_TITLE "reG2" CACHE STRING "The XMB's title")
set(GTA2_PSP_XMB_DIR ${CMAKE_CURRENT_LIST_DIR}/xmb CACHE PATH "Folder of ICON0.PNG, ICON1.PMF, PIC1.PNG and SND0.AT3 for the EBOOT")
set(pbp_args TARGET gta2 TITLE "${GTA2_PSP_TITLE}" VERSION ${version_short} MEMSIZE 1)
if(EXISTS ${GTA2_PSP_XMB_DIR}/ICON0.PNG)
    list(APPEND pbp_args ICON_PATH ${GTA2_PSP_XMB_DIR}/ICON0.PNG)
endif()
if(EXISTS ${GTA2_PSP_XMB_DIR}/ICON1.PMF)
    list(APPEND pbp_args ANIM_PATH ${GTA2_PSP_XMB_DIR}/ICON1.PMF)
endif()
if(EXISTS ${GTA2_PSP_XMB_DIR}/PIC1.PNG)
    list(APPEND pbp_args BACKGROUND_PATH ${GTA2_PSP_XMB_DIR}/PIC1.PNG)
endif()
if(EXISTS ${GTA2_PSP_XMB_DIR}/SND0.AT3)
    list(APPEND pbp_args MUSIC_PATH ${GTA2_PSP_XMB_DIR}/SND0.AT3)
endif()
create_pbp_file(${pbp_args})
