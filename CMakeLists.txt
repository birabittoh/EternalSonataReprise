
# eternalsonata - ReXGlue Recompiled Project
#
# This file is yours to edit. 'rexglue migrate' will NOT overwrite it.
# SDK boilerplate lives in generated/rexglue.cmake.

cmake_minimum_required(VERSION 3.25)
# C is here only for the embedded shader blobs: Plume's shader helper emits each
# compiled blob as a .c byte array, and CMake needs a C compiler to build them.
project(eternalsonata LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

# Plume, the RHI the native renderer is built on (see src/native_renderer.h).
# It is a low level interface over D3D12, Vulkan and Metal that does no shader
# compilation of its own, which is what makes it the right fit here: this
# project compiles the guest's shaders offline (ext/KryptonRecomp/xenos_hlsl.py) rather
# than translating microcode at runtime.
#
# Plume is tracked as a submodule, including its own dependencies (volk,
# Vulkan-Headers, VMA and D3D12MemoryAllocator). Keeping the renderer revision
# in the superproject makes local and CI builds use the same source.
set(ETERNALSONATA_PLUME_DIR "${CMAKE_SOURCE_DIR}/ext/plume")
if(NOT EXISTS "${ETERNALSONATA_PLUME_DIR}/plume_render_interface.h")
    message(FATAL_ERROR
        "Plume submodule is missing. Run: git submodule update --init --recursive")
endif()
message(STATUS "eternalsonata - using Plume submodule at ${ETERNALSONATA_PLUME_DIR}")
# ReXGlue owns this project's SDL window. Have Plume create its Vulkan surface
# from that SDL_Window directly instead of asking the host to expose raw X11
# handles, which are not represented by Window::GetNativeWindowHandle().
# Android does not need this — Plume has native VK_KHR_android_surface support.
# Apple must not get this either: plume_render_interface_types.h and
# plume_vulkan.cpp both check PLUME_SDL3_VULKAN_ENABLED in the same #elif chain
# as __APPLE__, before it. Defining it here would swap RenderWindow from
# Plume's native Apple {window, view} pair (fed to vkCreateMetalSurfaceEXT via
# a CAMetalLayer) to a bare SDL_Window*, which Plume's Apple surface-creation
# code does not accept — see native_renderer_plume.cpp for what actually needs
# to build that {window, view} pair from the SDL window (e.g. SDL_Metal_CreateView).
if(UNIX AND NOT APPLE AND NOT ANDROID)
    set(PLUME_SDL3_VULKAN_ENABLED ON CACHE BOOL "Enable SDL3 Vulkan integration" FORCE)
endif()
add_subdirectory("${ETERNALSONATA_PLUME_DIR}" "${CMAKE_BINARY_DIR}/plume" EXCLUDE_FROM_ALL)

# Plume's D3D12 backend returns D3D12_HEAP_TYPE_GPU_UPLOAD from its heap type
# mapping without guarding it, so it only builds against a Windows SDK new
# enough to declare it (10.0.26100+) or with the Agility SDK enabled, which
# needs vcpkg. Rather than take on either, supply the one missing enumerator --
# but only after checking it is actually missing, so this disappears by itself
# on a newer SDK instead of quietly shadowing the real declaration.
#
# 5 is the value the Agility SDK assigns it. Nothing here requests a GPU upload
# heap, so this only has to compile; if that changes it needs the real header,
# because the runtime support behind it is a driver feature and not a constant.
if(WIN32)
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_QUIET ON)
    check_cxx_source_compiles(
        "#include <d3d12.h>\nint main() { return D3D12_HEAP_TYPE_GPU_UPLOAD; }"
        ETERNALSONATA_HAVE_D3D12_GPU_UPLOAD_HEAP)
    unset(CMAKE_REQUIRED_QUIET)
    if(NOT ETERNALSONATA_HAVE_D3D12_GPU_UPLOAD_HEAP)
        message(STATUS "eternalsonata - Windows SDK predates D3D12_HEAP_TYPE_GPU_UPLOAD, shimming it for Plume")
        target_compile_definitions(plume PRIVATE
            "D3D12_HEAP_TYPE_GPU_UPLOAD=((D3D12_HEAP_TYPE)5)")
    endif()
endif()

# The D3D12 debug layer, opt in with -DETERNALSONATA_D3D12_DEBUG_LAYER=ON.
#
# Plume only enables it when NDEBUG is off, which this project's default build
# is not, so without this there is no way to find out *why* the driver rejected
# a pipeline or a resource -- and a rejected pipeline state object is a null
# pointer that crashes at bind time rather than an error at creation. Break on
# error is off so the messages are printed rather than trapping the debugger.
option(ETERNALSONATA_D3D12_DEBUG_LAYER "Enable Plume's D3D12 debug layer" OFF)
if(WIN32 AND ETERNALSONATA_D3D12_DEBUG_LAYER)
    target_compile_definitions(plume PRIVATE
        D3D12_DEBUG_LAYER_ENABLED
        D3D12_DEBUG_LAYER_BREAK_ON_ERROR=false
        D3D12_DEBUG_LAYER_BREAK_ON_WARNING=false
        D3D12_DEBUG_LAYER_SUPRESS_SAMPLE_POSITIONS_ERROR)
endif()

# Embedded window icon: extracted directly from assets/default.xex (already a
# required codegen input) so no extra asset needs to be checked in or fetched.
# src/icon.generated.h is a gitignored build artifact regenerated whenever the
# XEX or the generator script changes.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(ETERNALSONATA_ICON_HEADER ${CMAKE_SOURCE_DIR}/src/icon.generated.h)
set(ETERNALSONATA_ICON_ICO ${CMAKE_SOURCE_DIR}/src/icon.generated.ico)
add_custom_command(
    OUTPUT ${ETERNALSONATA_ICON_HEADER} ${ETERNALSONATA_ICON_ICO}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-icon.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-icon.py
        ${CMAKE_SOURCE_DIR}/assets/default.xex
    COMMENT "Generating src/icon.generated.h and src/icon.generated.ico"
    VERBATIM
)

# Rich-presence metadata: the XLast XML the SDK needs to resolve the
# XGIUserSetContext {cN} templates. Extracted from the same assets/default.xex
# and handed to the SDK at startup because the stripped guest image omits the
# XDBF resource it would otherwise read. src/xlast.generated.h is a gitignored
# build artifact regenerated whenever the XEX or the generator script changes.
set(ETERNALSONATA_XLAST_HEADER ${CMAKE_SOURCE_DIR}/src/xlast.generated.h)
add_custom_command(
    OUTPUT ${ETERNALSONATA_XLAST_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-xlast.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-xlast.py
        ${CMAKE_SOURCE_DIR}/scripts/gen-icon.py
        ${CMAKE_SOURCE_DIR}/assets/default.xex
    COMMENT "Generating src/xlast.generated.h"
    VERBATIM
)

# Achievement text: the XLast metadata in the same assets/default.xex names every
# achievement and carries its title/description in the five PAL locales. The one
# language it lacks (Japanese) is merged in from the committed
# src/engine/achievement_text_jp.toml.
# src/engine/achievement_text.generated.h is a gitignored build artifact.
set(ETERNALSONATA_ACHIEVEMENT_TEXT_HEADER ${CMAKE_SOURCE_DIR}/src/engine/achievement_text.generated.h)
add_custom_command(
    OUTPUT ${ETERNALSONATA_ACHIEVEMENT_TEXT_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-achievement-text.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-achievement-text.py
        ${CMAKE_SOURCE_DIR}/scripts/gen-xlast.py
        ${CMAKE_SOURCE_DIR}/scripts/gen-icon.py
        ${CMAKE_SOURCE_DIR}/src/engine/achievement_text_jp.toml
        ${CMAKE_SOURCE_DIR}/assets/default.xex
    COMMENT "Generating src/engine/achievement_text.generated.h"
    VERBATIM
)

# On Windows, also embed the same icon as the .exe's own resource (Explorer,
# taskbar before the window opens, Alt-Tab), separate from the in-window icon
# applied at runtime via Window::SetIcon (see eternalsonata_app.h). The .rc
# needs an absolute path to the .ico since it's not necessarily emitted next
# to it in an out-of-source build.
if(WIN32)
    set(ETERNALSONATA_ICON_ICO_PATH ${ETERNALSONATA_ICON_ICO})
    set(ETERNALSONATA_ICON_RC ${CMAKE_SOURCE_DIR}/src/eternalsonata.generated.rc)
    configure_file(
        ${CMAKE_SOURCE_DIR}/src/eternalsonata.rc.in
        ${ETERNALSONATA_ICON_RC}
        @ONLY
    )
    # rc.exe needs icon.generated.ico to exist by the time it compiles this
    # .rc; configure_file only stamped the path into it above, it doesn't
    # establish a build-order dependency on the custom command that (re)writes
    # the .ico itself.
    set_source_files_properties(${ETERNALSONATA_ICON_RC} PROPERTIES OBJECT_DEPENDS ${ETERNALSONATA_ICON_ICO})
endif()

# Embedded overlay font: src/fonts/*.ttf are the checked-in source of truth;
# src/fonts.generated.h is a gitignored build artifact regenerated whenever a
# .ttf or the generator script changes.
set(ETERNALSONATA_FONTS_HEADER ${CMAKE_SOURCE_DIR}/src/fonts.generated.h)
add_custom_command(
    OUTPUT ${ETERNALSONATA_FONTS_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-fonts.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-fonts.py
        ${CMAKE_SOURCE_DIR}/src/fonts/PTSerif-Regular.ttf
        ${CMAKE_SOURCE_DIR}/src/fonts/Roboto-Medium.ttf
        ${CMAKE_SOURCE_DIR}/src/fonts/NotoSansJP-Subset.ttf
    COMMENT "Generating src/fonts.generated.h"
    VERBATIM
)

# Embedded UI art: src/images/*.png and res/*.png are the checked-in source of truth;
# the button art in res/generated/ is rendered by scripts/gen-face-buttons.py from
# gen-images.py. src/images.generated.h is a gitignored build artifact regenerated
# whenever a .png or a generator script changes.
set(ETERNALSONATA_IMAGES_HEADER ${CMAKE_SOURCE_DIR}/src/images.generated.h)
# Globbed so that adding a .png cannot leave a stale header behind: naming them
# one by one means a new image silently never rebuilds it.
file(GLOB ETERNALSONATA_IMAGE_SOURCES CONFIGURE_DEPENDS
     ${CMAKE_SOURCE_DIR}/src/images/*.png
     ${CMAKE_SOURCE_DIR}/res/*.png
     ${CMAKE_SOURCE_DIR}/res/generated/*.png)
# Renaming or removing a .png changes no timestamp the header is older than,
# so the list itself is an input; file(CONFIGURE) only rewrites it on change.
set(ETERNALSONATA_IMAGE_LIST ${CMAKE_BINARY_DIR}/image_sources.txt)
string(REPLACE ";" "\n" _image_list "${ETERNALSONATA_IMAGE_SOURCES}")
file(CONFIGURE OUTPUT ${ETERNALSONATA_IMAGE_LIST} CONTENT "${_image_list}\n")
add_custom_command(
    OUTPUT ${ETERNALSONATA_IMAGES_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-images.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-images.py
        ${CMAKE_SOURCE_DIR}/scripts/gen-face-buttons.py
        ${CMAKE_SOURCE_DIR}/scripts/fonts/Arimo-Variable.ttf
        ${ETERNALSONATA_IMAGE_LIST}
        ${ETERNALSONATA_IMAGE_SOURCES}
    COMMENT "Generating src/images.generated.h"
    VERBATIM
)

# The start screen's music, embedded from res/bgm.wma.
set(ETERNALSONATA_BGM_HEADER ${CMAKE_SOURCE_DIR}/src/bgm.generated.h)
add_custom_command(
    OUTPUT ${ETERNALSONATA_BGM_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-audio.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-audio.py
        ${CMAKE_SOURCE_DIR}/res/bgm.wma
    COMMENT "Generating src/bgm.generated.h"
    VERBATIM
)

# The start screen's text, one file per language; globbed and listed for the
# same reasons as the images above.
set(ETERNALSONATA_LANG_HEADER ${CMAKE_SOURCE_DIR}/src/lang.generated.h)
file(GLOB ETERNALSONATA_LANG_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/res/lang/*.toml)
set(ETERNALSONATA_LANG_LIST ${CMAKE_BINARY_DIR}/lang_sources.txt)
string(REPLACE ";" "\n" _lang_list "${ETERNALSONATA_LANG_SOURCES}")
file(CONFIGURE OUTPUT ${ETERNALSONATA_LANG_LIST} CONTENT "${_lang_list}\n")
add_custom_command(
    OUTPUT ${ETERNALSONATA_LANG_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-lang.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-lang.py
        ${ETERNALSONATA_LANG_LIST}
        ${ETERNALSONATA_LANG_SOURCES}
    COMMENT "Generating src/lang.generated.h"
    VERBATIM
)

# Embedded id -> display-name table for the Discord Rich Presence, generated
# from docs/cfdata_names.txt (itself generated by scripts/cfdata_names.py).
set(ETERNALSONATA_AREA_NAMES_HEADER ${CMAKE_SOURCE_DIR}/src/area_names.generated.h)
add_custom_command(
    OUTPUT ${ETERNALSONATA_AREA_NAMES_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-area-names.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-area-names.py
        ${CMAKE_SOURCE_DIR}/docs/cfdata_names.txt
        ${CMAKE_SOURCE_DIR}/docs/cfdata_names_ps3.txt
    COMMENT "Generating src/area_names.generated.h"
    VERBATIM
)

# The chapter and save location names of the load menu, for the start screen.
set(ETERNALSONATA_SAVE_TEXT_HEADER ${CMAKE_SOURCE_DIR}/src/save_text.generated.h)
add_custom_command(
    OUTPUT ${ETERNALSONATA_SAVE_TEXT_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-save-text.py
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-save-text.py
        ${CMAKE_SOURCE_DIR}/src/guest_data/text/chapters.txt
        ${CMAKE_SOURCE_DIR}/src/guest_data/text/save_locations.txt
        ${CMAKE_SOURCE_DIR}/src/guest_data/ps3/text/save_locations.txt
    COMMENT "Generating src/save_text.generated.h"
    VERBATIM
)

# The PS3's item and magic text. Its tables are extracted from the EBOOT
# once and committed (src/engine/ps3_*.inc), so the build needs no EBOOT.
file(GLOB ETERNALSONATA_PS3_TEXT CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/guest_data/ps3/text/*.txt)
set(ETERNALSONATA_PS3_TABLES ${CMAKE_SOURCE_DIR}/src/engine/ps3_item_text.generated.inc)
add_custom_command(
    OUTPUT ${ETERNALSONATA_PS3_TABLES}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-ps3-item-text.py
            ${ETERNALSONATA_PS3_TABLES}
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-ps3-item-text.py
        ${CMAKE_SOURCE_DIR}/scripts/guest_data.py
        ${ETERNALSONATA_PS3_TEXT}
    COMMENT "Generating src/engine/ps3_item_text.generated.inc"
    VERBATIM
)

# Plume's shader helper, used both for the overlay shaders below and for the
# DXC it fetches -- the Windows SDK's DXC has no SPIR-V backend, so it cannot
# produce the Vulkan half. Initialised here rather than next to the overlay
# shaders because the guest shader pack, generated further down, needs
# PLUME_DXC_EXECUTABLE to exist by then.
include(${ETERNALSONATA_PLUME_DIR}/examples/cmake/PlumeShaders.cmake)
plume_shaders_init()

# The guest's own shaders, translated and compiled ahead of time.
#
# The game's whole shader inventory is a static blob inside default.xex (see
# scripts/extract_shaders.py), so this is a finite offline job rather than a
# runtime translator: extract the 260 containers, emit HLSL from the Xenos
# microcode (ext/KryptonRecomp/xenos_hlsl.py), compile each with DXC, and pack the results
# into guest_shaders.bin.
#
# The pack is linked into the exe: gen-guest-shaders.py also writes a `.S` that
# `.incbin`s the pack's bytes into read-only data (see write_pack_asm there), so
# there is no loose file to deploy, stage into an APK, or go missing on a user's
# machine. `.incbin` is assembled rather than compiled, which is what keeps this
# cheap despite the pack being a few megabytes per format; a C++ array
# initialiser of the same bytes would cost far more build time.
set(ETERNALSONATA_GUEST_SHADER_DIR ${CMAKE_BINARY_DIR}/guest_shaders)
set(ETERNALSONATA_GUEST_SHADER_PACK ${CMAKE_BINARY_DIR}/guest_shaders.bin)
set(ETERNALSONATA_GUEST_SHADER_PACK_ASM ${CMAKE_BINARY_DIR}/guest_shaders.bin.S)

# `.S` files need the ASM language enabled; pin its compiler to the same clang
# used for CXX; and since clang always uses its own integrated assembler for
# `.S`, `-Wno-ignored-attributes`-style CXX-only flags are not injected here.
if(NOT CMAKE_ASM_COMPILER)
    set(CMAKE_ASM_COMPILER ${CMAKE_CXX_COMPILER})
endif()
enable_language(ASM)

# The sidecar the F2 shader debugger reads: per shader, the microcode
# disassembly and the emitted HLSL. Separate from the pack above because it is
# the larger of the two and only the overlay reads it, not the renderer. Linked
# the same way as the main pack; see src/gpu/native_renderer_shader_debug.cpp.
set(ETERNALSONATA_GUEST_SHADER_DEBUG_PACK
    ${CMAKE_BINARY_DIR}/guest_shaders_debug.bin)
set(ETERNALSONATA_GUEST_SHADER_DEBUG_PACK_ASM
    ${CMAKE_BINARY_DIR}/guest_shaders_debug.bin.S)

# DXIL is Windows-only; SPIR-V is built everywhere, since Plume reaches Vulkan
# through volk on every platform it supports.
if(WIN32)
    set(ETERNALSONATA_SHADER_FORMATS "dxil,spirv")
else()
    set(ETERNALSONATA_SHADER_FORMATS "spirv")
endif()

if(PLUME_DXC_LIB_DIR)
    set(ETERNALSONATA_DXC_LIB_ARG --dxc-lib-dir ${PLUME_DXC_LIB_DIR})
else()
    set(ETERNALSONATA_DXC_LIB_ARG "")
endif()

add_custom_command(
    OUTPUT ${ETERNALSONATA_GUEST_SHADER_PACK} ${ETERNALSONATA_GUEST_SHADER_PACK_ASM}
           ${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK} ${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK_ASM}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-guest-shaders.py
        --xex ${CMAKE_SOURCE_DIR}/assets/default.xex
        --out ${ETERNALSONATA_GUEST_SHADER_DIR}
        --pack ${ETERNALSONATA_GUEST_SHADER_PACK}
        --pack-asm ${ETERNALSONATA_GUEST_SHADER_PACK_ASM}
        --debug-pack ${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK}
        --debug-pack-asm ${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK_ASM}
        --dxc ${PLUME_DXC_EXECUTABLE}
        ${ETERNALSONATA_DXC_LIB_ARG}
        --formats ${ETERNALSONATA_SHADER_FORMATS}
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-guest-shaders.py
        ${CMAKE_SOURCE_DIR}/scripts/extract_shaders.py
        ${CMAKE_SOURCE_DIR}/ext/KryptonRecomp/shader_build.py
        ${CMAKE_SOURCE_DIR}/ext/KryptonRecomp/shader_extract.py
        ${CMAKE_SOURCE_DIR}/ext/KryptonRecomp/xenos_hlsl.py
        ${CMAKE_SOURCE_DIR}/ext/KryptonRecomp/xenos_ucode.py
        ${CMAKE_SOURCE_DIR}/ext/KryptonRecomp/xex_image.py
        ${CMAKE_SOURCE_DIR}/assets/default.xex
    COMMENT "Translating and compiling the guest's 260 shaders"
    VERBATIM
)
add_custom_target(eternalsonata_guest_shaders
    DEPENDS ${ETERNALSONATA_GUEST_SHADER_PACK} ${ETERNALSONATA_GUEST_SHADER_PACK_ASM}
            ${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK} ${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK_ASM})

# The guest image, linked in so a game directory needs only the data files
# (src/core/guest_image.h). Built from src/guest_data; code sections are empty.
set(ETERNALSONATA_GUEST_IMAGE ${CMAKE_BINARY_DIR}/guest-image.xex)
file(GLOB ETERNALSONATA_GUEST_TEXT CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/guest_data/text/*.txt)
add_custom_command(
    OUTPUT ${ETERNALSONATA_GUEST_IMAGE}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-guest-image.py
        ${ETERNALSONATA_GUEST_IMAGE}
    DEPENDS
        ${CMAKE_SOURCE_DIR}/scripts/gen-guest-image.py
        ${CMAKE_SOURCE_DIR}/scripts/guest_data.py
        ${CMAKE_SOURCE_DIR}/scripts/xex_header.py
        ${CMAKE_SOURCE_DIR}/src/guest_data/xex_header.txt
        ${ETERNALSONATA_GUEST_TEXT}
        ${CMAKE_SOURCE_DIR}/src/guest_data/strings.txt
        ${CMAKE_SOURCE_DIR}/src/guest_data/wide_strings.txt
        ${CMAKE_SOURCE_DIR}/src/guest_data/pal50_messages.txt
        ${CMAKE_SOURCE_DIR}/src/guest_data/menu_layouts.txt
        ${CMAKE_SOURCE_DIR}/src/guest_data/tables.txt
    COMMENT "Building the guest image"
    VERBATIM
)
set(ETERNALSONATA_GUEST_IMAGE_ASM ${CMAKE_BINARY_DIR}/guest-image.S)
file(CONFIGURE OUTPUT ${ETERNALSONATA_GUEST_IMAGE_ASM} CONTENT [=[
#if defined(__APPLE__)
#define SYM(name) _##name
.section __TEXT,__const
#elif defined(_WIN32)
#define SYM(name) name
.section .rdata,"dr"
#else
#define SYM(name) name
.section .rodata
#endif

.p2align 4
.global SYM(kGuestImageData)
SYM(kGuestImageData):
.incbin "@ETERNALSONATA_GUEST_IMAGE@"
.global SYM(kGuestImageDataEnd)
SYM(kGuestImageDataEnd):
]=] @ONLY)
set_source_files_properties(${ETERNALSONATA_GUEST_IMAGE_ASM}
    PROPERTIES OBJECT_DEPENDS ${ETERNALSONATA_GUEST_IMAGE})

# Sources
set(ETERNALSONATA_SOURCES
    src/core/main.cpp
    src/engine/eternalsonata_hooks.cpp
    src/engine/eternalsonata_framerate.cpp
    src/engine/eternalsonata_lipsync.cpp
    src/engine/aim_input.cpp
    src/engine/special_attack_input.cpp
    src/engine/field_run.cpp
    src/engine/battle_timers.cpp
    src/engine/battle_load_wait.cpp
    src/engine/battle_intro_overview.cpp
    src/engine/battle_start_positions.cpp
    src/engine/async_load_order.cpp
    src/engine/native_asset_copy.cpp
    src/engine/eternalsonata_voice.cpp
    src/engine/eternalsonata_options.cpp
    src/engine/eternalsonata_presence.cpp
    src/engine/room_presence.cpp
    src/engine/party_system.cpp
    src/engine/party_level_menu.cpp
    src/engine/battle_system.cpp
    src/engine/no_encounter.cpp
    src/engine/overworld_system.cpp
    src/engine/cutscene_system.cpp
    src/engine/enemy_system.cpp
    src/engine/save_system.cpp
    src/engine/save_record.cpp
    src/engine/achievement_translation.cpp
    src/assets/eternalsonata_asset_container.cpp
    src/assets/eternalsonata_asset_mesh.cpp
    src/assets/eternalsonata_asset_texture.cpp
    src/assets/eternalsonata_asset_system.cpp
    src/engine/photo_system.cpp
    src/engine/piano_music_system.cpp
    src/engine/music_system.cpp
    src/engine/option_strip.cpp
    src/engine/achievements_menu.cpp
    src/engine/scrapbook_menu.cpp
    src/engine/score_piece_marks.cpp
    src/engine/score_piece_numbers.cpp
    src/engine/button_glyphs.cpp
    src/engine/achievement_system.cpp
    src/engine/cloud_saves.cpp
    src/engine/companion_system.cpp
    src/engine/item_system.cpp
    src/engine/equipment_system.cpp
    src/core/game_settings.cpp
    src/core/ui_language.cpp
    src/installer/aes128.cpp
    src/installer/disc_image.cpp
    src/installer/game_data.cpp
    src/installer/game_library.cpp
    src/installer/install_pipeline.cpp
    src/installer/intro_screen.cpp
    src/installer/mods_screen.cpp
    src/installer/ps3_pfd.cpp
    src/installer/releases_screen.cpp
    src/installer/save_slots.cpp
    src/installer/saves_screen.cpp
    src/installer/intro_music.cpp
    src/installer/ui_text.cpp
    src/installer/japanese_title.cpp
    src/installer/ps3_audio.cpp
    src/installer/ps3_convert.cpp
    src/installer/ps3_install.cpp
    src/installer/release_id.cpp
    src/installer/release_patch.cpp
    src/engine/flag_system.cpp
    src/core/guest_main_thread.cpp
    src/core/guest_profiler.cpp
    src/core/host_timer_resolution.cpp
    src/core/target.cpp
    src/core/guest_image.cpp
    src/engine/force_load_area.cpp
    src/engine/field_player_model_override.cpp
    src/platform/active_input.cpp
    src/platform/android_gpu_driver.cpp
    src/platform/big_core_affinity.cpp
    src/platform/fast_forward_key.cpp
    src/platform/discord_social_sdk.cpp
    src/platform/document_picker.cpp
    src/platform/host_menu.cpp
    src/platform/input_overlay.cpp
    src/platform/touch_controls_overlay.cpp
    src/platform/touch_input_driver.cpp
    src/engine/dlc_auto_install.cpp
    src/engine/costume_system.cpp
    src/engine/costume_tint.cpp
    src/engine/character_roster.cpp
    src/engine/party_arrays.cpp
    src/engine/progression_curves.cpp
    src/engine/party_positions.cpp
    src/engine/party_bounds.cpp
    src/engine/party_camp_menu.cpp
    src/engine/party_battle.cpp
    src/engine/party_status_menu.cpp
    src/engine/party_shop_menu.cpp
    src/engine/shop_stock.cpp
    src/engine/ps3_appkeep.cpp
    src/engine/ps3_battlekeep.cpp
    src/engine/ps3_buttons.cpp
    src/engine/ps3_credits.cpp
    src/engine/ps3_enemies.cpp
    src/engine/ps3_item_tables.cpp
    src/engine/ps3_hit_effects.cpp
    src/engine/ps3_maptex.cpp
    src/engine/ps3_map_gradient.cpp
    src/engine/ps3_models.cpp
    src/engine/ps3_motion.cpp
    src/engine/ps3_natives.cpp
    src/engine/ps3_music_tabs.cpp
    src/engine/ps3_piano_music.cpp
    src/engine/ps3_start_events.cpp
    src/gpu/guest_shaders.cpp
    ${CMAKE_SOURCE_DIR}/ext/KryptonRecomp/guest_shader_pack.cpp
    src/gpu/native_renderer.cpp
    src/gpu/native_renderer_batch.cpp
    src/gpu/native_renderer_d3d.cpp
    src/gpu/native_renderer_deferred.cpp
    src/gpu/native_renderer_draw.cpp
    src/gpu/native_renderer_frame.cpp
    src/gpu/native_renderer_pipeline.cpp
    src/gpu/native_renderer_readback.cpp
    src/gpu/native_renderer_plume.cpp
    src/gpu/native_renderer_overlay.cpp
    src/gpu/native_renderer_shader_debug.cpp
    src/gpu/native_renderer_state.cpp
    src/gpu/native_renderer_texture.cpp
    src/core/settings.cpp
    ${ETERNALSONATA_GUEST_SHADER_PACK_ASM}
    ${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK_ASM}
    ${ETERNALSONATA_GUEST_IMAGE_ASM}
    ${ETERNALSONATA_AREA_NAMES_HEADER}
    ${ETERNALSONATA_SAVE_TEXT_HEADER}
    ${ETERNALSONATA_PS3_TABLES}
    ${ETERNALSONATA_ICON_HEADER}
    ${ETERNALSONATA_XLAST_HEADER}
    ${ETERNALSONATA_ACHIEVEMENT_TEXT_HEADER}
    ${ETERNALSONATA_FONTS_HEADER}
    ${ETERNALSONATA_IMAGES_HEADER}
    ${ETERNALSONATA_BGM_HEADER}
    ${ETERNALSONATA_LANG_HEADER}
)

if(WIN32)
    add_executable(eternalsonata WIN32 ${ETERNALSONATA_SOURCES} ${ETERNALSONATA_ICON_RC})
elseif(ANDROID)
    # Android: build as a shared library so NativeActivity / SDL can dlopen it.
    # Gradle's externalNativeBuild (or a manual jniLibs copy) packages the
    # resulting libeternalsonata.so into the APK.
    add_library(eternalsonata SHARED ${ETERNALSONATA_SOURCES})
    # Everything linked into that .so has to be position independent, and
    # rexglue_setup_target() below puts the recompiled guest code in an OBJECT
    # library, which does not inherit PIC from the target consuming it. Without
    # this, ld.lld rejects the generated objects (R_AARCH64_ADR_PREL_PG_HI21
    # against rex::ppc::VectorMaskL). Must be set before rexglue_setup_target()
    # creates that library.
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    # Plume sets CMAKE_CXX_VISIBILITY_PRESET to hidden globally, which hides
    # SDL_main from the dynamic symbol table. SDLActivity needs to dlsym it,
    # so restore default visibility for this target.
    set_target_properties(eternalsonata PROPERTIES
        CXX_VISIBILITY_PRESET default
        C_VISIBILITY_PRESET default
    )
    # System.loadLibrary opens the library RTLD_LOCAL, and bionic's
    # dlsym(RTLD_DEFAULT) skips local libraries, hiding the mod API from mods.
    # DF_1_GLOBAL makes the linker treat it as RTLD_GLOBAL.
    target_link_options(eternalsonata PRIVATE "LINKER:-z,global")
else()
    add_executable(eternalsonata ${ETERNALSONATA_SOURCES})
    # ELF executables do not auto-export their own symbols, so without this the
    # REX_MOD_PLUGIN_EXPORT mod API is invisible to mods' dlsym(RTLD_DEFAULT).
    set_target_properties(eternalsonata PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
        ENABLE_EXPORTS ON
    )
endif()

rexglue_setup_target(eternalsonata)

if(NOT ANDROID)
    # Preserve SDK platform startup as a fallback after headless dispatch.
    set_property(SOURCE ${REXGLUE_SHARE_DIR}/windowed_app_main_sdl.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS main=EternalSonataWindowedMain wWinMain=EternalSonataWindowedWinMain)
    target_sources(eternalsonata PRIVATE
        src/core/launcher_entry.cpp src/installer/prepare_content.cpp)
endif()

target_link_libraries(eternalsonata PRIVATE plume)

# Companion app client (ext/recomp-companion): progress and screenshots for a
# paired phone. The pack is authoritative, so rcomp_* is not exported to mods.
# On Android there is no libcurl, so the adapter's rex::net transport is what
# reaches the https server.
set(RCOMP_EXPORT_SYMBOLS OFF CACHE BOOL "" FORCE)
set(RCOMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/ext/recomp-companion/adapters/rexglue/CMakeLists.txt")
    message(FATAL_ERROR
        "recomp-companion submodule is missing. Run: git submodule update --init --recursive")
endif()
add_subdirectory(ext/recomp-companion/adapters/rexglue "${CMAKE_BINARY_DIR}/recomp-companion")
target_link_libraries(eternalsonata PRIVATE rcomp::rexglue)

# libadrenotools loads a user supplied Vulkan driver (Turnip) in place of the
# stock one, which on many Adreno phones stops short of what Plume needs. Its
# hook libraries are dlopen'd by name from nativeLibraryDir, so they are built
# next to libeternalsonata.so for staging into jniLibs.
if(ANDROID)
    add_subdirectory(ext/libadrenotools EXCLUDE_FROM_ALL)
    set_target_properties(main_hook file_redirect_hook gsl_alloc_hook hook_impl PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    target_link_libraries(eternalsonata PRIVATE adrenotools)
    add_dependencies(eternalsonata main_hook file_redirect_hook gsl_alloc_hook hook_impl)
endif()

# Discord Rich Presence on Android (src/platform/discord_social_sdk.h): the
# desktop builds use the SDK's IPC client, Android needs Discord's Social SDK.
# Point ES_DISCORD_SOCIAL_SDK_AAR at its discord_partner_sdk.aar
# (DiscordSocialSdk-<version>.zip, lib/release/), the same file the Gradle
# build packages. Empty: no Discord activity on Android.
set(ES_DISCORD_SOCIAL_SDK_AAR "" CACHE FILEPATH
    "Discord Social SDK discord_partner_sdk.aar (Android Rich Presence)")
if(ANDROID AND NOT ES_DISCORD_SOCIAL_SDK_AAR AND EXISTS "${CMAKE_SOURCE_DIR}/android/app/libs/discord_partner_sdk.aar")
    set(ES_DISCORD_SOCIAL_SDK_AAR "${CMAKE_SOURCE_DIR}/android/app/libs/discord_partner_sdk.aar")
endif()
if(ANDROID AND ES_DISCORD_SOCIAL_SDK_AAR)
    if(NOT EXISTS "${ES_DISCORD_SOCIAL_SDK_AAR}")
        message(FATAL_ERROR "ES_DISCORD_SOCIAL_SDK_AAR not found: ${ES_DISCORD_SOCIAL_SDK_AAR}")
    endif()
    set(_discord_dir "${CMAKE_BINARY_DIR}/discord_social_sdk")
    set(_discord_abi "${CMAKE_ANDROID_ARCH_ABI}")
    file(ARCHIVE_EXTRACT INPUT "${ES_DISCORD_SOCIAL_SDK_AAR}"
         DESTINATION "${_discord_dir}"
         PATTERNS "prefab/modules/discord_partner_sdk/include/*"
                  "jni/${_discord_abi}/*")
    add_library(discord_partner_sdk SHARED IMPORTED)
    set_target_properties(discord_partner_sdk PROPERTIES
        IMPORTED_LOCATION "${_discord_dir}/jni/${_discord_abi}/libdiscord_partner_sdk.so"
        INTERFACE_INCLUDE_DIRECTORIES "${_discord_dir}/prefab/modules/discord_partner_sdk/include")
    target_link_libraries(eternalsonata PRIVATE discord_partner_sdk)
    target_compile_definitions(eternalsonata PRIVATE ES_DISCORD_SOCIAL_SDK=1)
    message(STATUS "eternalsonata: Discord Social SDK from ${ES_DISCORD_SOCIAL_SDK_AAR}")
endif()

# Release version the self-updater compares GitHub tags against: an explicit
# override, else the CI tag (ES_VERSION_NAME, also what the Android Gradle build
# stamps), else the newest reachable v* tag, else empty, which leaves the
# updater off. Recomputed on every configure so a new tag reaches an old build dir.
set(ETERNALSONATA_VERSION_OVERRIDE "" CACHE STRING "Version embedded for the self-updater (vX.Y.Z or X.Y.Z); empty to derive it")
set(ETERNALSONATA_VERSION "${ETERNALSONATA_VERSION_OVERRIDE}")
if(ETERNALSONATA_VERSION STREQUAL "")
    set(ETERNALSONATA_VERSION "$ENV{ES_VERSION_NAME}")
endif()
if(ETERNALSONATA_VERSION STREQUAL "")
    execute_process(
        COMMAND git describe --tags --abbrev=0 --match "v*"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE ETERNALSONATA_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
endif()
string(REGEX REPLACE "^v" "" ETERNALSONATA_VERSION "${ETERNALSONATA_VERSION}")
target_compile_definitions(eternalsonata PRIVATE ETERNALSONATA_VERSION="${ETERNALSONATA_VERSION}")

# src/ is split into core/engine/gpu/platform/assets/api subdirectories, but
# translation units still #include each other's headers by flat filename
# (e.g. "settings.h") rather than a path relative to their own subdirectory.
# Adding every subdirectory here keeps that working without rewriting every
# include site across the codebase.
target_include_directories(eternalsonata PRIVATE
    src/core
    src/engine
    src/gpu
    src/platform
    src/assets
    src/api
    src/installer
    # Shared ReXGlue shader tooling (guest_shader_pack.h, xenos_*.py, ...).
    ${CMAKE_SOURCE_DIR}/ext/KryptonRecomp
)

if(WIN32)
    # timeBeginPeriod / timeGetDevCaps, for src/host_timer_resolution.cpp.
    target_link_libraries(eternalsonata PRIVATE winmm)

    # SymFromAddr, for the guest profiler's symbolisation of sampled stacks.
    # The unwinding itself is Rtl* and needs nothing. See src/guest_profiler.h.
    target_link_libraries(eternalsonata PRIVATE dbghelp)

    # Plume's CMake does not link the D3D12 import library itself, leaving
    # D3D12CreateDevice and D3D12SerializeRootSignature to the consumer.
    target_link_libraries(eternalsonata PRIVATE d3d12)
endif()

# Both the guest shader pack and its F2 debugger sidecar are linked in via the
# *_ASM sources above.
add_dependencies(eternalsonata eternalsonata_guest_shaders)
# The .S stubs only name the packs, so their text does not change when the
# pack does; the assembled objects have to depend on the packs themselves.
set_source_files_properties(${ETERNALSONATA_GUEST_SHADER_PACK_ASM}
    PROPERTIES OBJECT_DEPENDS ${ETERNALSONATA_GUEST_SHADER_PACK})
set_source_files_properties(${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK_ASM}
    PROPERTIES OBJECT_DEPENDS ${ETERNALSONATA_GUEST_SHADER_DEBUG_PACK})

# Overlay shaders. Plume compiles nothing at runtime, so these are built ahead
# of time to DXIL and SPIR-V and embedded as byte arrays -- small enough that
# embedding is the simpler answer, unlike the guest's own 260 above. Plume's
# helper (initialised near the top) is reused rather than reimplemented.
plume_compile_vertex_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/imgui.vert.hlsl" "imguiVert" "VSMain")
plume_compile_pixel_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/imgui.frag.hlsl" "imguiFrag" "PSMain")

# The present blit, which scales the guest's image into whatever size the window
# is. Same reasoning as the overlay's: too small to be worth a pack.
plume_compile_vertex_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/blit.vert.hlsl" "blitVert" "VSMain")
plume_compile_pixel_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/blit.frag.hlsl" "blitFrag" "PSMain")
plume_compile_pixel_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/blit_present.frag.hlsl" "blitPresentFrag" "PSMain")

# The depth resolve, which cannot be a copy now that depth carries stencil.
plume_compile_vertex_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/depth_resolve.vert.hlsl" "depthResolveVert" "VSMain")
plume_compile_pixel_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/depth_resolve.frag.hlsl" "depthResolveFrag" "PSMain")
plume_compile_pixel_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/depth_resolve_ms.frag.hlsl" "depthResolveMsFrag" "PSMain")

# FXAA over the finished world image.
plume_compile_pixel_shader(eternalsonata
    "${CMAKE_SOURCE_DIR}/src/shaders/fxaa.frag.hlsl" "fxaaFrag" "PSMain")
