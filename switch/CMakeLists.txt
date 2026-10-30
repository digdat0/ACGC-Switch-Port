# Nintendo Switch build of the Animal Crossing PC port (devkitA64 / libnx).
#
#   cmake -S switch -B build-switch -G "Unix Makefiles" \
#         -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake
#   cmake --build build-switch -j
#
# Mirrors app/src/main/cpp/CMakeLists.txt (the 64-bit ARM / OpenGL ES 3 Android
# build): the game runs with TARGET_ANDROID's code paths, and switch_glue.c
# provides the platform glue. Output: build-switch/AnimalCrossing.nro plus the
# SD card folder layout in build-switch/sdcard/switch/AnimalCrossing-gcNX/.
cmake_minimum_required(VERSION 3.13)
project(ac_switch C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_EXTENSIONS ON)

# ~1500 objects overflow the Windows command line at link time: pass them in a response file
set(CMAKE_C_USE_RESPONSE_FILE_FOR_OBJECTS ON)
set(CMAKE_CXX_USE_RESPONSE_FILE_FOR_OBJECTS ON)
set(CMAKE_C_RESPONSE_FILE_LINK_FLAG "@")
set(CMAKE_CXX_RESPONSE_FILE_LINK_FLAG "@")

# The game's ::operator new/delete (JKRHeap) must not capture Mesa's allocations: see cxx_launcher.sh
set(CMAKE_CXX_COMPILER_LAUNCHER bash "${CMAKE_CURRENT_SOURCE_DIR}/cxx_launcher.sh")

set(DECOMP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(ANDROID_CPP "${DECOMP_ROOT}/app/src/main/cpp")

add_compile_definitions(
    TARGET_PC
    TARGET_ANDROID
    TARGET_SWITCH
    VERSION=0
    F3DEX_GBI_2
    NDEBUG
    BUGFIXES
    _LANGUAGE_C
    KEYBOARD_TYPING
)

add_compile_options(
    -O2
    -fno-strict-aliasing
    -fwrapv
    -fPIE
    "$<$<COMPILE_LANGUAGE:C>:-Wno-error=implicit-function-declaration>"
    "$<$<COMPILE_LANGUAGE:C>:-Wno-error=int-conversion>"
    "$<$<COMPILE_LANGUAGE:C>:-Wno-error=incompatible-pointer-types>"
    "$<$<COMPILE_LANGUAGE:C>:-Wno-error=int-to-pointer-cast>"
    # separate words: MSYS only converts a /unix/path to C:/... when it stands alone
    "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/switch_decls.h"
)

include_directories(
    ${ANDROID_CPP}/compat        # glad/gl.h -> GLES3 shim (first!)
    ${ANDROID_CPP}/android       # android_glue.h (API implemented by switch_glue.c)
    ${DECOMP_ROOT}/include
    ${DECOMP_ROOT}/src
    ${DECOMP_ROOT}
    ${DECOMP_ROOT}/pc/include
    ${DECOMP_ROOT}/pc/lib/fixnes
    ${DEVKITPRO}/portlibs/switch/include
    ${DEVKITPRO}/portlibs/switch/include/SDL2
)
link_directories(${DEVKITPRO}/portlibs/switch/lib)

# =============================================================================
# Game sources (same rules as the Android build)
# =============================================================================
file(GLOB_RECURSE GAME_C_SOURCES CONFIGURE_DEPENDS "${DECOMP_ROOT}/src/*.c")
file(GLOB_RECURSE GAME_CXX_SOURCES CONFIGURE_DEPENDS "${DECOMP_ROOT}/src/*.cpp")

foreach(pat
        ".*/AUS/.*" ".*/dolphin/gx/.*" ".*/dolphin/os/.*" ".*/dolphin/vi/.*" ".*/dolphin/pad/.*"
        ".*/dolphin/card/.*" ".*/dolphin/dvd/.*" ".*/dolphin/ai/.*" ".*/dolphin/ar/.*" ".*/dolphin/dsp/.*"
        ".*/dolphin/exi/.*" ".*/dolphin/si/.*" ".*/dolphin/db/.*" ".*/dolphin/mtx/.*" ".*/dolphin/base/.*"
        ".*/dolphin/gba/.*" ".*/dolphin/amcstubs/.*" ".*/dolphin/OdemuExi2/.*" ".*/dolphin/odenotstub/.*"
        ".*/TRK_MINNOW_DOLPHIN/.*" ".*/Runtime\\.PPCEABI\\.H/.*" ".*/MSL_C\\.PPCEABI\\.bare\\.H/.*"
        ".*/src/furniture/.*" ".*/src/data/model/obj_e_boat/.*" ".*/ac_npc_shop_common\\.c$"
        ".*/ac_animal_logo_misc\\.c$" ".*/m_item_debug\\.c$" ".*/actor/npc/.*_anime\\.c$" ".*/Famicom/.*"
        ".*/MSL_C/.*" ".*/jaudio_NES/internal/dsp_cardunlock\\.c$" ".*/jaudio_NES/internal/dsp_GBAKey\\.c$"
        ".*/libc64/malloc\\.c$" ".*/libc64/sprintf\\.c$" ".*/libc64/aprintf\\.c$" ".*/libultra/.*"
        ".*/ReconfigBATs\\.c$" ".*/executor\\.c$" ".*/ef_effect_lib\\.c$" ".*/m_card\\.c$"
        ".*/osreport\\.c$" ".*/emu64_utility\\.c$")
    list(FILTER GAME_C_SOURCES EXCLUDE REGEX "${pat}")
endforeach()
# src/data/*.c are part of the GLOB above already (the Android list appends them again)
list(REMOVE_DUPLICATES GAME_C_SOURCES)

foreach(pat
        ".*/AUS/.*" ".*/dolphin/.*" ".*/TRK_MINNOW_DOLPHIN/.*" ".*/Runtime\\.PPCEABI\\.H/.*"
        ".*/MSL_C\\.PPCEABI\\.bare\\.H/.*" ".*/Famicom/.*" ".*/emu64_print\\.cpp$"
        ".*/jsyswrapper_ext\\.cpp$" ".*/jsyswrapper_main\\.cpp$")
    list(FILTER GAME_CXX_SOURCES EXCLUDE REGEX "${pat}")
endforeach()
list(APPEND GAME_CXX_SOURCES
    ${DECOMP_ROOT}/src/static/Famicom/famicom.cpp
    ${DECOMP_ROOT}/src/static/Famicom/famicom_nesinfo.cpp
    ${DECOMP_ROOT}/src/static/Famicom/ks_nes_core.cpp
    ${DECOMP_ROOT}/src/static/Famicom/ks_nes_draw.cpp
)

# =============================================================================
# PC port sources
# =============================================================================
set(PC_SOURCES)
foreach(f
        pc_main pc_gx pc_gx_tev pc_gx_texture pc_gbi_runtime pc_os pc_dvd pc_pad pc_typing pc_card pc_vi
        pc_audio pc_aram pc_misc pc_mtx pc_m_card pc_save_bswap pc_model_viewer pc_texture_pack pc_settings
        pc_profiler pc_pause_menu pc_settings_menu pc_menu_util pc_text_draw pc_keybindings pc_nes_fixnes
        pc_stubs pc_assets pc_msg_eur pc_disc)
    list(APPEND PC_SOURCES ${DECOMP_ROOT}/pc/src/${f}.c)
endforeach()
list(APPEND PC_SOURCES
    ${DECOMP_ROOT}/src/static/dolphin/pad/Padclamp.c
    ${DECOMP_ROOT}/pc/src/pc_stubs_cpp.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/switch_glue.c
)

# fixNES (the in-game NES emulator)
set(FIXNES_DIR ${DECOMP_ROOT}/pc/lib/fixnes)
file(GLOB FIXNES_MAPPER_SOURCES ${FIXNES_DIR}/mapper/*.c)
set(FIXNES_SOURCES ${FIXNES_MAPPER_SOURCES})
foreach(f cpu ppu apu mem input mapper mapperList vrc_irq audio fm2play audio_fds audio_mmc5 audio_vrc6
          audio_vrc7 audio_n163 audio_s5b)
    list(APPEND FIXNES_SOURCES ${FIXNES_DIR}/${f}.c)
endforeach()
set_source_files_properties(${FIXNES_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-w;-O2"
    COMPILE_DEFINITIONS "COL_TEX_BSWAP;COL_GL_BSWAP;DO_INLINE_ATTRIBS=1")
set_source_files_properties(${DECOMP_ROOT}/pc/src/pc_nes_fixnes.c PROPERTIES COMPILE_OPTIONS "-w;-O2")

# main() renames: the game's and boot.c's main() step aside for pc_main.c's
set_source_files_properties("${DECOMP_ROOT}/src/main.c" PROPERTIES COMPILE_DEFINITIONS "main=ac_entry")
set_source_files_properties("${DECOMP_ROOT}/src/static/boot.c" PROPERTIES COMPILE_DEFINITIONS "main=boot_main")

# .c files that contain C++ code
set_source_files_properties(
    "${DECOMP_ROOT}/src/static/libforest/emu64/emu64.c"
    "${DECOMP_ROOT}/src/static/jaudio_NES/internal/ja_calc.c"
    "${DECOMP_ROOT}/src/static/jaudio_NES/internal/jammain_2.c"
    "${DECOMP_ROOT}/src/static/jaudio_NES/game/game64.c"
    PROPERTIES LANGUAGE CXX)

add_compile_options($<$<COMPILE_LANGUAGE:C>:-Dnullptr=NULL>)

set_source_files_properties(${GAME_C_SOURCES} ${GAME_CXX_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-fpermissive")
set(PC_C_SOURCES ${PC_SOURCES})
list(FILTER PC_C_SOURCES EXCLUDE REGEX "\\.cpp$")
# the GX -> GL translation layer is the hot path: -O3 there
set_source_files_properties(${PC_C_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-O3")
set_source_files_properties("${DECOMP_ROOT}/src/static/libforest/emu64/emu64.c" PROPERTIES COMPILE_OPTIONS "-w;-fpermissive;-O3")
set_source_files_properties(${DECOMP_ROOT}/pc/src/pc_stubs_cpp.cpp PROPERTIES COMPILE_OPTIONS "-w;-fpermissive")

# Shaders compiled into the .nro: pc/shaders/*.{vert,frag} -> switch_shaders.h (re-run on change)
set(SHADER_HEADER "${CMAKE_BINARY_DIR}/generated/switch_shaders.h")
set(SHADER_TEXT "/* generated from pc/shaders by switch/CMakeLists.txt */\n")
foreach(shader default.vert default.frag)
    set(path "${DECOMP_ROOT}/pc/shaders/${shader}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
    file(READ "${path}" hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," hex "${hex}")
    string(MAKE_C_IDENTIFIER "${shader}" id)
    string(APPEND SHADER_TEXT "static const char g_switch_shader_${id}[] = { ${hex} 0x00 };\n")
endforeach()
file(WRITE "${SHADER_HEADER}.tmp" "${SHADER_TEXT}")
file(COPY_FILE "${SHADER_HEADER}.tmp" "${SHADER_HEADER}" ONLY_IF_DIFFERENT)

# Loading-screen logo (switch/art/loading_logo.jpg, decoded at run time) -> switch_logo.h
set(LOGO_JPG "${CMAKE_CURRENT_SOURCE_DIR}/art/loading_logo.jpg")
set(LOGO_HEADER "${CMAKE_BINARY_DIR}/generated/switch_logo.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LOGO_JPG}")
file(READ "${LOGO_JPG}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," hex "${hex}")
file(WRITE "${LOGO_HEADER}.tmp"
    "/* generated from switch/art/loading_logo.jpg by switch/CMakeLists.txt */\n"
    "static const unsigned char g_switch_logo_jpg[] = { ${hex} };\n")
file(COPY_FILE "${LOGO_HEADER}.tmp" "${LOGO_HEADER}" ONLY_IF_DIFFERENT)
include_directories("${CMAKE_BINARY_DIR}/generated")

# App name and version: Homebrew Menu (NACP) and the loading screen
set(AC_APP_NAME "Animal Crossing gcNX")
set(AC_APP_VERSION "1.0.1")
add_compile_definitions(AC_APP_NAME="${AC_APP_NAME}" AC_APP_VERSION="${AC_APP_VERSION}")

# =============================================================================
# Executable -> .nro
# =============================================================================
add_executable(AnimalCrossing
    ${PC_SOURCES}
    ${FIXNES_SOURCES}
    ${GAME_C_SOURCES}
    ${GAME_CXX_SOURCES}
)
# Mesa with the persistent shader cache (switch/mesa/build_mesa.sh) when it has been built,
# devkitPro's switch-mesa otherwise
set(ACGC_MESA "${DECOMP_ROOT}/build-switch-mesa/prefix")
if(EXISTS "${ACGC_MESA}/lib/libEGL.a")
    message(STATUS "Linking Mesa with shader cache from ${ACGC_MESA}")
    target_compile_definitions(AnimalCrossing PRIVATE AC_SWITCH_MESA_CACHE)
    target_include_directories(AnimalCrossing PRIVATE "${ACGC_MESA}/include")
    set(ACGC_GL_LIBS "${ACGC_MESA}/lib/libEGL.a" "${ACGC_MESA}/lib/libGLESv2.a" "${ACGC_MESA}/lib/libglapi.a")
else()
    message(STATUS "Linking devkitPro's switch-mesa (no shader cache; run switch/mesa/build_mesa.sh)")
    set(ACGC_GL_LIBS EGL GLESv2 glapi)
endif()
target_link_libraries(AnimalCrossing
    SDL2 ${ACGC_GL_LIBS} drm_nouveau turbojpeg nx m
)

nx_generate_nacp(AnimalCrossing.nacp
    NAME "${AC_APP_NAME}"
    AUTHOR "ACreTeam decomp / FlyingMeta PC port / Switch port"
    VERSION "${AC_APP_VERSION}"
)
nx_create_nro(AnimalCrossing
    NACP AnimalCrossing.nacp
    ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg"
)

# SD card layout: sdmc:/switch/AnimalCrossing-gcNX/AnimalCrossing-gcNX.nro, with the disc image next to it
# (the folder name is also AC_SWITCH_DIR in switch_glue.c and the cache path in pc_gx_tev.c)
set(SD_DIR "${CMAKE_BINARY_DIR}/sdcard/switch/AnimalCrossing-gcNX")
# Only the .nro is (re)written; anything else placed there (a disc image, saves) is left alone.
add_custom_command(TARGET AnimalCrossing_nro POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SD_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_BINARY_DIR}/AnimalCrossing.nro" "${SD_DIR}/AnimalCrossing-gcNX.nro"
    COMMENT "Assembling sdcard/switch/AnimalCrossing-gcNX/")
