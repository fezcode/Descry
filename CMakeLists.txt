cmake_minimum_required(VERSION 3.20)
project(descry C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

# --- version ------------------------------------------------------------
# src/version.h owns the version string (it is what the title bar, the About box
# and the Lua `descry.version` field read). Parse it back out here instead of
# writing it down a second time, so the Windows VERSIONINFO resource cannot
# drift from the running app. CMAKE_CONFIGURE_DEPENDS re-runs configure when the
# header changes, so bumping the version regenerates the resource.
set(DESCRY_VERSION_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/src/version.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${DESCRY_VERSION_HEADER}")
file(STRINGS "${DESCRY_VERSION_HEADER}" _descry_version_line
     REGEX "^#define[ \t]+DESCRY_VERSION[ \t]+\"[0-9]+\\.[0-9]+\\.[0-9]+\"")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" DESCRY_VERSION "${_descry_version_line}")
if(NOT DESCRY_VERSION)
  message(FATAL_ERROR "could not parse DESCRY_VERSION out of ${DESCRY_VERSION_HEADER}")
endif()
string(REPLACE "." ";" _descry_version_parts "${DESCRY_VERSION}")
list(GET _descry_version_parts 0 DESCRY_VERSION_MAJOR)
list(GET _descry_version_parts 1 DESCRY_VERSION_MINOR)
list(GET _descry_version_parts 2 DESCRY_VERSION_PATCH)
message(STATUS "Descry version: ${DESCRY_VERSION}")

# --- vendored Lua 5.4 (no upstream CMake; we ship our own next to it) ----
add_subdirectory(vendor/lua)

# --- vendored md4c (CommonMark parser; ships its own CMakeLists) ---------
set(BUILD_MD2HTML_EXECUTABLE OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS        OFF CACHE BOOL "" FORCE)
add_subdirectory(vendor/md4c)

# --- system libs via MSYS2 mingw64 pkg-config ----------------------------
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2     REQUIRED IMPORTED_TARGET sdl2)
pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(HARFBUZZ REQUIRED IMPORTED_TARGET harfbuzz)
pkg_check_modules(LIBPNG   REQUIRED IMPORTED_TARGET libpng)
pkg_check_modules(LIBJPEG  REQUIRED IMPORTED_TARGET libjpeg)
pkg_check_modules(LIBWEBP  REQUIRED IMPORTED_TARGET libwebpdemux libwebp)

# --- the binary -----------------------------------------------------------
add_executable(descry
  src/main.c
  src/anim.c
  src/buffer.c
  src/lineops.c
  src/decor.c
  src/font.c
  src/graph.c
  src/icon_raster.c
  src/icons.c
  src/image.c
  src/inputfield.c
  src/knit.c
  src/lua_host.c
  src/markdown.c
  src/mermaid.c
  src/regex.c
  src/clipimage.c
  src/dirwatch.c
  src/pathsafe.c
  src/pdfexport.c
  src/reveal.c
  src/scriptorium.c
  src/scriptorium_core.c
  src/spell.c
  src/svg_extra.c
  src/tabs.c
  src/vault.c
  src/mathtex.c
  src/codehl.c
)

# The math font (Latin Modern Math, GUST Font License) rides inside the
# executable, so every package -- installer, portable zip, AppImage, .app --
# renders $math$ without shipping or locating a separate font file.
set(MATH_FONT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/resources/fonts/latinmodern-math.otf")
set(MATH_FONT_C   "${CMAKE_CURRENT_BINARY_DIR}/math_font.c")
add_custom_command(
  OUTPUT  "${MATH_FONT_C}"
  COMMAND ${CMAKE_COMMAND} -DIN=${MATH_FONT_SRC} -DOUT=${MATH_FONT_C}
          -DSYM=descry_math_font -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake"
  DEPENDS "${MATH_FONT_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake"
  COMMENT "Embedding the math font"
  VERBATIM)
target_sources(descry PRIVATE "${MATH_FONT_C}")
if(APPLE)
  # The native menu bar and the window-corner clip are the only Objective-C
  # in the tree; ARC keeps their Cocoa objects alive without hand-written
  # retains.
  enable_language(OBJC)
  target_sources(descry PRIVATE src/macos_menu.m src/macos_window.m
                                src/clipimage_mac.m)
  set_source_files_properties(src/macos_menu.m src/macos_window.m
                              src/clipimage_mac.m
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()

target_include_directories(descry PRIVATE src vendor/nanosvg)

# Compiler hardening on every platform: stack canaries on functions with
# arrays or address-taken locals, and glibc/mingw-w64 bounds-checked
# variants of memcpy/snprintf/... where the size is known at compile time
# (_FORTIFY_SOURCE needs optimisation, hence Release only). On Linux, also
# a position-independent executable with a read-only GOT after startup.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(descry PRIVATE -fstack-protector-strong)
  target_link_options(descry PRIVATE -fstack-protector-strong)
  target_compile_definitions(descry PRIVATE
    $<$<NOT:$<CONFIG:Debug>>:_FORTIFY_SOURCE=2>)
  if(UNIX AND NOT APPLE)
    set_target_properties(descry PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(descry PRIVATE -fPIE)
    target_link_options(descry PRIVATE -pie -Wl,-z,relro -Wl,-z,now)
  endif()
endif()
target_link_libraries(descry PRIVATE
  PkgConfig::SDL2
  PkgConfig::FREETYPE
  PkgConfig::HARFBUZZ
  PkgConfig::LIBPNG
  PkgConfig::LIBJPEG
  PkgConfig::LIBWEBP
  lua_static
  md4c
  md4c-html
)
if(APPLE)
  # QuartzCore: CALayer, for the rounded-corner clip in macos_window.m.
  # CoreServices: FSEvents, for the vault watcher (dirwatch.c).
  target_link_libraries(descry PRIVATE "-framework Cocoa" "-framework QuartzCore"
                        "-framework CoreServices")
endif()
if(UNIX AND NOT APPLE)
  # glibc keeps libm separate, and modern ld won't pick it up transitively.
  target_link_libraries(descry PRIVATE m)
endif()
if(WIN32)
  # comdlg32: native file dialogs.  wininet: GET remote images in preview.
  target_link_libraries(descry PRIVATE comdlg32 wininet)
  # Pin the Windows API level for every header, ours and SDL's alike. The
  # toolchain default used to cover it, but with MSYS2's sdl2-compat headers
  # something lowers _WIN32_WINNT before <windows.h>, and the Vista+ calls
  # (GetNamedPipeServerProcessId, SetDefaultDllDirectories, ...) vanish.
  # 0x0601 = Windows 7, MSYS2's long-standing default.
  target_compile_definitions(descry PRIVATE _WIN32_WINNT=0x0601 WINVER=0x0601)
  # Embed the multi-size .ico, the manifest and a VERSIONINFO block into the
  # exe. CMake's RC language drives windres on MinGW. The .rc is generated
  # from resources/descry.rc.in so VERSIONINFO tracks DESCRY_VERSION; because
  # the generated file lands in the build tree, the template names the .ico
  # and .manifest by absolute path via DESCRY_RES_DIR.
  enable_language(RC)
  set(DESCRY_RES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/resources")
  configure_file(resources/descry.rc.in "${CMAKE_CURRENT_BINARY_DIR}/descry.rc" @ONLY)
  target_sources(descry PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/descry.rc")
  set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/descry.rc" PROPERTIES
    OBJECT_DEPENDS "${DESCRY_RES_DIR}/descry.ico;${DESCRY_RES_DIR}/descry.manifest")

  # PE hardening. MinGW's ld leaves DEP/ASLR off by default, which is both a
  # real weakness and a feature Defender's ML classifier reads as "not built
  # like modern software" -- a bare descry.exe was being quarantined as
  # Trojan:Win32/Bearfoos.A!ml. --dynamicbase keeps the base relocation table
  # so the loader can actually rebase us, --high-entropy-va opts into the full
  # 64-bit address space, --nxcompat marks the image DEP-compatible.
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(descry PRIVATE
      -Wl,--dynamicbase -Wl,--high-entropy-va -Wl,--nxcompat)
  endif()

  # Bundle the MinGW64 runtime DLLs (SDL2, freetype, harfbuzz, etc. and
  # all their transitive deps) next to the exe so the build dir is
  # self-contained — no PATH dependency on D:/Apps/msys64/mingw64/bin.
  # See cmake/CopyRuntimeDeps.cmake for the actual copy.
  get_filename_component(MINGW_BIN_DIR "${CMAKE_C_COMPILER}" DIRECTORY)
  add_custom_command(TARGET descry POST_BUILD
    COMMAND ${CMAKE_COMMAND}
      "-DEXE=$<TARGET_FILE:descry>"
      "-DOUT_DIR=$<TARGET_FILE_DIR:descry>"
      "-DMINGW_BIN=${MINGW_BIN_DIR}"
      -P "${CMAKE_SOURCE_DIR}/cmake/CopyRuntimeDeps.cmake"
    COMMENT "Bundling MinGW runtime DLLs"
    VERBATIM)
endif()

# --- unit tests (opt-in: -DDESCRY_TESTS=ON, or build.ps1 -Tests) --------
# Pure-C tests with no SDL/window dependency: tabs.c/buffer.c round-trips and
# tab-strip scroll math, the hoswl.h (Hisashi menubar client) DSL compiler /
# click parser, the mermaid.c flowchart/sequence parser + layout, the
# icon_raster.c SVG -> RGBA pipeline (supersampling, knockouts), the reveal.c file-manager command builders, and the svg_extra.c
# harvest of the <text>/<image>/<clipPath> elements nanosvg ignores.
option(DESCRY_TESTS "Build unit tests" OFF)
if(DESCRY_TESTS)
  enable_testing()
  add_executable(test_tabs tests/test_tabs.c src/tabs.c src/buffer.c)
  add_executable(test_lineops tests/test_lineops.c src/lineops.c src/buffer.c)
  add_executable(test_hoswl tests/test_hoswl.c)
  add_executable(test_icons tests/test_icons.c src/icon_raster.c)
  add_executable(test_reveal tests/test_reveal.c src/reveal.c)
  add_executable(test_markdown tests/test_markdown.c src/markdown.c src/codehl.c)
  add_executable(test_mathtex tests/test_mathtex.c src/mathtex.c)
  add_executable(test_codehl tests/test_codehl.c src/codehl.c)
  add_executable(test_graph tests/test_graph.c src/graph.c)
  add_executable(test_mermaid tests/test_mermaid.c src/mermaid.c)
  add_executable(test_inputfield tests/test_inputfield.c src/inputfield.c)
  add_executable(test_lua_sandbox tests/test_lua_sandbox.c src/lua_host.c src/pathsafe.c)
  # svg_extra.c carries the renderer as well as the parser under test, so it
  # needs the font stack and the nanosvg implementation (in icon_raster.c) to
  # link even though these tests only exercise the pure parsing half.
  add_executable(test_svg_extra tests/test_svg_extra.c src/svg_extra.c
                 src/icon_raster.c)
  add_executable(test_scriptorium tests/test_scriptorium.c
                 src/scriptorium_core.c)
  # vault.c also carries the native file dialogs, hence SDL.
  add_executable(test_vault tests/test_vault.c src/vault.c src/pathsafe.c)
  target_link_libraries(test_vault PRIVATE PkgConfig::SDL2)
  target_link_libraries(test_icons PRIVATE m)
  target_link_libraries(test_svg_extra PRIVATE
                        PkgConfig::FREETYPE PkgConfig::HARFBUZZ m)
  target_link_libraries(test_markdown PRIVATE md4c)
  target_link_libraries(test_graph PRIVATE m)
  target_link_libraries(test_mathtex PRIVATE m)
  target_link_libraries(test_lua_sandbox PRIVATE lua_static m)
  # Clipboard images: DIB parsing + PNG encoding (pure); PDF: the browser
  # command line. The OS clipboard and the browser itself are not touched.
  add_executable(test_export tests/test_export.c src/clipimage.c src/pdfexport.c src/pathsafe.c)
  target_link_libraries(test_export PRIVATE PkgConfig::LIBPNG)
  add_executable(test_anim tests/test_anim.c src/anim.c)
  target_link_libraries(test_anim PRIVATE PkgConfig::LIBWEBP)
  foreach(t test_tabs test_hoswl test_icons test_reveal test_markdown test_graph
            test_mermaid test_inputfield test_lua_sandbox test_svg_extra
            test_scriptorium test_vault test_export test_lineops
            test_mathtex test_codehl test_anim)
    target_include_directories(${t} PRIVATE src vendor/nanosvg)
    # The tests are written with assert(); Release adds -DNDEBUG, which would
    # compile every check out and leave a test that passes by doing nothing.
    # -U comes after the config flags on the command line, so it wins.
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(${t} PRIVATE -UNDEBUG)
    endif()
  endforeach()
  add_test(NAME tabs COMMAND test_tabs)
  add_test(NAME hoswl COMMAND test_hoswl)
  add_test(NAME icons COMMAND test_icons)
  add_test(NAME reveal COMMAND test_reveal)
  add_test(NAME markdown COMMAND test_markdown)
  add_test(NAME mathtex COMMAND test_mathtex)
  add_test(NAME codehl COMMAND test_codehl)
  add_test(NAME graph COMMAND test_graph)
  add_test(NAME mermaid COMMAND test_mermaid)
  add_test(NAME inputfield COMMAND test_inputfield)
  add_test(NAME lua_sandbox COMMAND test_lua_sandbox)
  add_test(NAME svg_extra COMMAND test_svg_extra)
  add_test(NAME scriptorium COMMAND test_scriptorium)
  add_test(NAME vault COMMAND test_vault)
  add_test(NAME export COMMAND test_export)
  add_test(NAME lineops COMMAND test_lineops)
  add_test(NAME anim COMMAND test_anim)
endif()
