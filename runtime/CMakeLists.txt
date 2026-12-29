find_package(SDL3 CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(EPOXY REQUIRED IMPORTED_TARGET epoxy)

# Generated code from gsqrecomp. Re-run cmake after regenerating.
file(GLOB GSQUAD_GENERATED CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/generated/*.cpp)
if(NOT GSQUAD_GENERATED)
  message(STATUS "ghostsquad: generated/ is empty — linking stub (run gsqrecomp first)")
  set(GSQUAD_GENERATED src/generated_stub.cpp)
endif()

add_library(gsq_imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer3.cpp)
target_include_directories(gsq_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_link_libraries(gsq_imgui PUBLIC SDL3::SDL3)

add_library(gsq_runtime STATIC
  src/memory.cpp
  src/settings.cpp
  src/launcher.cpp
  src/i18n.cpp
  src/updater.cpp
  src/install.cpp
  src/dispatch.cpp
  src/loader.cpp
  src/scheduler.cpp
  src/det.cpp
  src/netplay.cpp
  src/profiler.cpp
  ${PROJECT_SOURCE_DIR}/games/ghostsquad/hooks.cpp
  ${PROJECT_SOURCE_DIR}/games/ghostsquad/game_state.cpp
  ${PROJECT_SOURCE_DIR}/games/ghostsquad/ninja.cpp
  ${PROJECT_SOURCE_DIR}/games/ghostsquad/training.cpp
  src/mmio.cpp
  src/kernel/kernel.cpp
  src/kernel/objects.cpp
  src/kernel/ps.cpp
  src/kernel/mm.cpp
  src/kernel/ke.cpp
  src/kernel/clock_trace.cpp
  src/kernel/rtl.cpp
  src/kernel/misc.cpp
  src/kernel/io.cpp
  src/gpu/nv2a.cpp
  src/gpu/pgraph.cpp
  src/gpu/gl_backend.cpp
  src/gpu/frame_match.cpp
  src/gpu/gl_device.cpp
  src/io/jvs.cpp
  src/io/input.cpp
  src/io/ohci.cpp
  src/io/usb.cpp
  src/io/baseboard.cpp
  src/io/cards.cpp
  src/io/outputs.cpp
  src/io/reaper.cpp
  src/gpu/timed_device.cpp
  src/io/mediaboard.cpp
  src/audio/apu.cpp
  src/audio/aci.cpp
  src/hwwatch.cpp
  src/platform.cpp
  src/privacy.cpp
  src/log.cpp)
target_include_directories(gsq_runtime PUBLIC include PRIVATE src ${PROJECT_SOURCE_DIR}/games/ghostsquad)
target_compile_definitions(gsq_runtime PRIVATE GSQUAD_VERSION="${PROJECT_VERSION}")
# The Wii version's extras (import of the player's own Wii files; Training, Ninja and Paradise modes): in every build.
option(GSQUAD_WII "Build the Wii extras (Wii file import; Training, Ninja, Paradise)" ON)
if(GSQUAD_WII)
  target_compile_definitions(gsq_runtime PRIVATE GSQUAD_WII=1)
endif()

# Vulkan renderer (GSQUAD_RENDERER=vulkan): needs the Vulkan headers and shaderc (GLSL -> SPIR-V).
find_package(Vulkan QUIET)
# Release builds link shaderc statically (shaderc_combined, GSQUAD_STATIC_SHADERC=ON).
option(GSQUAD_STATIC_SHADERC "Link shaderc statically (shaderc_combined)" OFF)
if(GSQUAD_STATIC_SHADERC)
  pkg_check_modules(SHADERC IMPORTED_TARGET shaderc_combined)
else()
  pkg_check_modules(SHADERC IMPORTED_TARGET shaderc)
endif()
if(Vulkan_FOUND AND SHADERC_FOUND)
  target_sources(gsq_runtime PRIVATE src/gpu/vk_device.cpp src/gpu/vk_present.cpp ${volk_SOURCE_DIR}/volk.c)
  target_include_directories(gsq_runtime PRIVATE ${volk_SOURCE_DIR})
  # Vulkan structs are written as `VkXxx info{sType}` with the rest zero: not a mistake here.
  set_source_files_properties(src/gpu/vk_device.cpp src/gpu/vk_present.cpp PROPERTIES COMPILE_OPTIONS
                              "-Wno-missing-field-initializers")
  # Vulkan functions are volk's pointers, loaded at runtime (no import from the Vulkan loader).
  target_compile_definitions(gsq_runtime PRIVATE GSQUAD_HAVE_VULKAN=1 VK_NO_PROTOTYPES=1)
  target_link_libraries(gsq_runtime PUBLIC Vulkan::Headers PkgConfig::SHADERC ${CMAKE_DL_LIBS})
  message(STATUS "ghostsquad: Vulkan renderer enabled")
else()
  target_sources(gsq_runtime PRIVATE src/gpu/vk_device_stub.cpp)
  message(STATUS "ghostsquad: Vulkan headers or shaderc not found - building without the Vulkan renderer")
endif()
target_link_libraries(gsq_runtime PUBLIC gsq_common SDL3::SDL3 Zydis PkgConfig::EPOXY gsq_imgui miniz chdr-static gsq_portable_libm)

# SMAA: SMAA.hlsl embedded as a string (chunks of adjacent raw literals: MSVC limits each
# literal's length), the lookup tables included from the checkout.
file(READ ${smaa_SOURCE_DIR}/SMAA.hlsl GSQUAD_SMAA_SRC)
string(LENGTH "${GSQUAD_SMAA_SRC}" GSQUAD_SMAA_LEN)
set(GSQUAD_SMAA_INC "// Generated from SMAA.hlsl (runtime/CMakeLists.txt).\nstatic const char kSmaaHlsl[] =\n")
set(GSQUAD_SMAA_POS 0)
while(GSQUAD_SMAA_POS LESS GSQUAD_SMAA_LEN)
  string(SUBSTRING "${GSQUAD_SMAA_SRC}" ${GSQUAD_SMAA_POS} 8000 GSQUAD_SMAA_CHUNK)
  string(APPEND GSQUAD_SMAA_INC "R\"SMAA(${GSQUAD_SMAA_CHUNK})SMAA\"\n")
  math(EXPR GSQUAD_SMAA_POS "${GSQUAD_SMAA_POS} + 8000")
endwhile()
string(APPEND GSQUAD_SMAA_INC ";\n")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/smaa/smaa_hlsl.inc "${GSQUAD_SMAA_INC}")
# Menu languages (i18n.cpp): the Japanese font subset (tools/jp_font_gen.py) embedded as bytes.
set(GSQUAD_JP_FONT ${PROJECT_SOURCE_DIR}/third_party/fonts/NotoSansJP-subset.ttf)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${GSQUAD_JP_FONT})
if(EXISTS ${GSQUAD_JP_FONT})
  file(READ ${GSQUAD_JP_FONT} GSQUAD_JP_HEX HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," GSQUAD_JP_HEX "${GSQUAD_JP_HEX}")
  string(REGEX REPLACE "(0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,)" "\\1\n" GSQUAD_JP_HEX "${GSQUAD_JP_HEX}")
else()
  message(WARNING "ghostsquad: ${GSQUAD_JP_FONT} missing - Japanese menus without their characters")
  set(GSQUAD_JP_HEX "0")
endif()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/i18n/font_jp.inc.new
     "// Generated from third_party/fonts/NotoSansJP-subset.ttf (runtime/CMakeLists.txt).\nalignas(4) const unsigned char kJapaneseFont[] = {\n${GSQUAD_JP_HEX}};\n")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/i18n/font_jp.inc.new ${CMAKE_CURRENT_BINARY_DIR}/i18n/font_jp.inc COPYONLY)  # (unchanged: no rebuild)
set(GSQUAD_SC_FONT ${PROJECT_SOURCE_DIR}/third_party/fonts/NotoSansSC-subset.ttf)  # (the Chinese menus)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${GSQUAD_SC_FONT})
if(EXISTS ${GSQUAD_SC_FONT})
  file(READ ${GSQUAD_SC_FONT} GSQUAD_SC_HEX HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," GSQUAD_SC_HEX "${GSQUAD_SC_HEX}")
  string(REGEX REPLACE "(0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,)" "\\1\n" GSQUAD_SC_HEX "${GSQUAD_SC_HEX}")
else()
  message(WARNING "ghostsquad: ${GSQUAD_SC_FONT} missing - Chinese menus in the Japanese forms")
  set(GSQUAD_SC_HEX "0")
endif()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/i18n/font_sc.inc.new
     "// Generated from third_party/fonts/NotoSansSC-subset.ttf (runtime/CMakeLists.txt).\nalignas(4) const unsigned char kChineseFont[] = {\n${GSQUAD_SC_HEX}};\n")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/i18n/font_sc.inc.new ${CMAKE_CURRENT_BINARY_DIR}/i18n/font_sc.inc COPYONLY)
set(GSQUAD_SUBR_FONT ${PROJECT_SOURCE_DIR}/third_party/fonts/NotoSans-subtitles-regular.ttf)  # (translated subtitles)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${GSQUAD_SUBR_FONT})
if(EXISTS ${GSQUAD_SUBR_FONT})
  file(READ ${GSQUAD_SUBR_FONT} GSQUAD_SUBR_HEX HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," GSQUAD_SUBR_HEX "${GSQUAD_SUBR_HEX}")
  string(REGEX REPLACE "(0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,)" "\\1\n" GSQUAD_SUBR_HEX "${GSQUAD_SUBR_HEX}")
else()
  message(WARNING "ghostsquad: ${GSQUAD_SUBR_FONT} missing - translated subtitles in the menus' font")
  set(GSQUAD_SUBR_HEX "0")
endif()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/i18n/font_subr.inc.new
     "// Generated from third_party/fonts/NotoSans-subtitles-regular.ttf (runtime/CMakeLists.txt).\nalignas(4) const unsigned char kSubtitleFontRegular[] = {\n${GSQUAD_SUBR_HEX}};\n")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/i18n/font_subr.inc.new ${CMAKE_CURRENT_BINARY_DIR}/i18n/font_subr.inc COPYONLY)
# The translated words' fonts (subtitles.cpp): one array each.
set(GSQUAD_WORDS_INC "// Generated from third_party/fonts/Noto*-words-*.ttf (runtime/CMakeLists.txt).\n")
foreach(pair "kWordsFontBold:NotoSans-words-bold" "kWordsFontBlack:NotoSans-words-black" "kWordsFontSerif:NotoSerif-words-bold" "kWordsFontSerifItalic:NotoSerif-words-bolditalic")
  string(REPLACE ":" ";" pair "${pair}")
  list(GET pair 0 var)
  list(GET pair 1 file)
  set(path ${PROJECT_SOURCE_DIR}/third_party/fonts/${file}.ttf)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${path})
  if(EXISTS ${path})
    file(READ ${path} hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," hex "${hex}")
    string(REGEX REPLACE "(0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,)" "\\1\n" hex "${hex}")
  else()
    message(WARNING "ghostsquad: ${path} missing - translated words in the subtitles' font")
    set(hex "0")
  endif()
  string(APPEND GSQUAD_WORDS_INC "alignas(4) const unsigned char ${var}[] = {\n${hex}};\n")
endforeach()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/i18n/font_words.inc.new "${GSQUAD_WORDS_INC}")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/i18n/font_words.inc.new ${CMAKE_CURRENT_BINARY_DIR}/i18n/font_words.inc COPYONLY)
target_include_directories(gsq_runtime PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/i18n)
target_sources(gsq_runtime PRIVATE src/subtitles.cpp)
target_sources(gsq_runtime PRIVATE src/gpu/smaa.cpp src/gpu/grade.cpp src/gpu/crosshair_image.cpp src/pause.cpp src/pause_menu.cpp src/game_overlay.cpp)
target_include_directories(gsq_runtime PRIVATE ${stb_SOURCE_DIR})
target_include_directories(gsq_runtime PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/smaa ${smaa_SOURCE_DIR}/Textures)
target_compile_options(gsq_runtime PRIVATE -Wall -Wextra)

# Generated code is huge and machine-written: build it separately, without warnings.
add_library(gsq_generated OBJECT ${GSQUAD_GENERATED})
target_include_directories(gsq_generated PRIVATE include ${PROJECT_SOURCE_DIR}/generated ${PROJECT_SOURCE_DIR}/third_party/portable_libm)
target_compile_options(gsq_generated PRIVATE -w)

add_executable(ghostsquad src/main.cpp $<TARGET_OBJECTS:gsq_generated>)
target_include_directories(ghostsquad PRIVATE src)
# Kernel exports self-register via static objects; keep them all.
target_link_libraries(ghostsquad PRIVATE $<LINK_LIBRARY:WHOLE_ARCHIVE,gsq_runtime>)
target_compile_options(ghostsquad PRIVATE -Wall -Wextra)
if(WIN32)
  # The program's icon (Explorer, the taskbar): the AppImage icon, made into an .ico at build time.
  enable_language(RC)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(GSQUAD_ICO ${CMAKE_CURRENT_BINARY_DIR}/ghostsquad.ico)
  set(GSQUAD_PNG ${PROJECT_SOURCE_DIR}/tools/appimage/ghostsquad-recomp.png)
  add_custom_command(OUTPUT ${GSQUAD_ICO}
                     COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/windows/make_ico.py ${GSQUAD_PNG} ${GSQUAD_ICO}
                     DEPENDS ${GSQUAD_PNG} ${PROJECT_SOURCE_DIR}/tools/windows/make_ico.py)
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/ghostsquad.rc "1 ICON \"${GSQUAD_ICO}\"\n")
  set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/ghostsquad.rc PROPERTIES OBJECT_DEPENDS ${GSQUAD_ICO})
  target_sources(ghostsquad PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/ghostsquad.rc)
  # A windowed program (no console; output goes to ghostsquad.log), a 64 MiB stack for every thread
  # (the recompiled code nests deeply; Windows' default is 1 MiB), and the MinGW runtime linked
  # in, so the .exe needs only SDL3.dll and the system's Vulkan loader.
  target_link_options(ghostsquad PRIVATE -mwindows -Wl,--stack,67108864 -static-libgcc -static-libstdc++
                      -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
  target_link_libraries(ghostsquad PRIVATE winmm hid winhttp ws2_32 setupapi)  # timeBeginPeriod; HidD_GetProductString (device names); outputs (TCP); Reaper COM ports
else()
  target_link_options(ghostsquad PRIVATE -rdynamic)  # lets crash reports name the lifted function (dladdr)
endif()

# The software rasteriser is the hot path: let the compiler vectorise it.
# GSQUAD_NATIVE=OFF (release builds) targets x86-64-v2 instead of this machine's CPU.
option(GSQUAD_NATIVE "Optimise the software rasteriser for this machine's CPU" ON)
if(GSQUAD_NATIVE)
  set_source_files_properties(src/gpu/pgraph.cpp PROPERTIES COMPILE_OPTIONS "-O3;-march=native")
else()
  set_source_files_properties(src/gpu/pgraph.cpp PROPERTIES COMPILE_OPTIONS "-O3;-march=x86-64-v2")
endif()
