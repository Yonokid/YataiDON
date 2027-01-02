cmake_minimum_required(VERSION 3.24)
project(YataiDON VERSION 1.1.3 LANGUAGES C CXX)

cmake_policy(SET CMP0002 NEW)  # Logical target names must be globally unique
cmake_policy(SET CMP0079 NEW)  # Allow target_link_libraries() everywhere

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_SUPPRESS_DEVELOPER_WARNINGS ON CACHE INTERNAL "")

# Console SDK toolchains select their platform projects.
# Keep console dependencies out of desktop/mobile configuration.
if(SWITCH OR CMAKE_SYSTEM_NAME STREQUAL "NintendoSwitch")
  add_subdirectory(platform/switch)
  return()
endif()

if(PS5)
  add_subdirectory(platform/ps5)
  return()
endif()


if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

if(EMSCRIPTEN)
  add_compile_options(-pthread)
  add_link_options(-pthread)
endif()

include(FetchContent)
if(IOS OR ANDROID OR EMSCRIPTEN)
  # Cross builds cannot share dependency binaries with the host trees in .cmake-deps.
  set(FETCHCONTENT_BASE_DIR "${CMAKE_BINARY_DIR}/_deps" CACHE PATH "Dependency build directory")
else()
  set(FETCHCONTENT_BASE_DIR "${CMAKE_SOURCE_DIR}/.cmake-deps" CACHE PATH "" FORCE)
endif()

set(CMAKE_SKIP_INSTALL_RULES ON)

set(_env_NETWORK_URL "")
set(_env_NETWORK_AUTH_KEY "")
if(EXISTS "${CMAKE_SOURCE_DIR}/.env")
  file(STRINGS "${CMAKE_SOURCE_DIR}/.env" _env_lines)
  foreach(_env_line ${_env_lines})
    if(_env_line MATCHES "^[ \t]*([A-Za-z_][A-Za-z0-9_]*)[ \t]*=[ \t]*(.*)$")
      set(_env_key "${CMAKE_MATCH_1}")
      string(REGEX REPLACE "^[\"']|[\"']$" "" _env_value "${CMAKE_MATCH_2}")
      set(_env_${_env_key} "${_env_value}")
    endif()
  endforeach()
endif()

set(NETWORK_URL "${_env_NETWORK_URL}" CACHE STRING "Base URL of the server backend")
set(NETWORK_AUTH_KEY "${_env_NETWORK_AUTH_KEY}" CACHE STRING "Auth key for the server backend")
if(NETWORK_URL AND NETWORK_AUTH_KEY AND NOT EMSCRIPTEN)
  set(NETWORK_ENABLED ON)
else()
  set(NETWORK_ENABLED OFF)
endif()

set(DATATABLE_SEED "${_env_DATATABLE_SEED}" CACHE STRING "Decryption seed for the gen 4 datatable")
set(FUMEN_SEED "${_env_FUMEN_SEED}" CACHE STRING "Decryption seed for gen 4 fumen")
if(DATATABLE_SEED AND FUMEN_SEED AND NOT EMSCRIPTEN)  # optional features need FFmpeg etc.
  set(SUPPORT_FUMEN ON)
else()
  set(SUPPORT_FUMEN OFF)
endif()

if(IOS)
  # Xcode upgrades remove versioned SDK directories. Let find_package/find_library
  # rediscover those dependencies instead of retaining paths into the old SDK.
  get_cmake_property(_ios_cache_variables CACHE_VARIABLES)
  foreach(_ios_cache_variable IN LISTS _ios_cache_variables)
    get_property(_ios_cache_type CACHE "${_ios_cache_variable}" PROPERTY TYPE)
    if(_ios_cache_type MATCHES "^(PATH|FILEPATH)$"
        AND "${${_ios_cache_variable}}" MATCHES "/SDKs/[^/]+\\.sdk/"
        AND NOT EXISTS "${${_ios_cache_variable}}")
      message(STATUS "Clearing stale SDK cache entry: ${_ios_cache_variable}")
      unset(${_ios_cache_variable} CACHE)
    endif()
  endforeach()
  if(CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS "16.3")
    message(FATAL_ERROR "YataiDON requires iOS 16.3+ for C++20 floating-point formatting")
  endif()
  # Never resolve macOS Homebrew libraries while cross-compiling.
  set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
  set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
  set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
  set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  if(NETWORK_ENABLED)
    message(STATUS "iOS online services enabled (CPR/curl with Apple native TLS)")
  else()
    message(STATUS "iOS online services disabled: configure NETWORK_URL and NETWORK_AUTH_KEY to enable")
  endif()
endif()

set(YATAIDON_GFX_BACKEND "raylib" CACHE STRING "Graphics backend: raylib or bgfx")
set_property(CACHE YATAIDON_GFX_BACKEND PROPERTY STRINGS raylib bgfx)
if(NOT YATAIDON_GFX_BACKEND MATCHES "^(raylib|bgfx)$")
  message(FATAL_ERROR "YATAIDON_GFX_BACKEND must be raylib or bgfx")
endif()
message(STATUS "Graphics backend: ${YATAIDON_GFX_BACKEND}")

include(cmake/deps.cmake)

### Source files

# Main source files (excluding platform-specific and optional)
file(GLOB_RECURSE CppFiles CONFIGURE_DEPENDS src/*.cpp)
file(GLOB_RECURSE HeaderFiles CONFIGURE_DEPENDS
    src/*.h
    src/*.hpp
)

# Exclude platform-specific and optional sources from main glob
list(FILTER CppFiles EXCLUDE REGEX "/src/libs/optional/")
list(FILTER CppFiles EXCLUDE REGEX "/src/platform/")
# One graphics backend (src/libs/gfx_<backend>.cpp and gfx_<backend>/) implements src/libs/gfx.h
list(FILTER CppFiles EXCLUDE REGEX "/src/libs/gfx_[a-z0-9]+(/|\\.cpp$)")
file(GLOB _gfx_sources CONFIGURE_DEPENDS src/libs/gfx_${YATAIDON_GFX_BACKEND}/*.cpp)
list(APPEND CppFiles ${CMAKE_SOURCE_DIR}/src/libs/gfx_${YATAIDON_GFX_BACKEND}.cpp ${_gfx_sources})

list(FILTER CppFiles EXCLUDE REGEX "/src/libs/network/http_[a-z]+\\.cpp$")
if(EMSCRIPTEN)
  list(APPEND CppFiles ${CMAKE_SOURCE_DIR}/src/libs/network/http_fetch.cpp)
else()
  list(APPEND CppFiles ${CMAKE_SOURCE_DIR}/src/libs/network/http_cpr.cpp)
endif()

# Platform-specific sources; each set implements src/platform/platform.h
if(WIN32)
    file(GLOB PLATFORM_SOURCES src/platform/*_windows.cpp src/platform/platform_desktop.cpp)
elseif(ANDROID)
    file(GLOB PLATFORM_SOURCES src/platform/*_android.cpp src/platform/platform_mobile.cpp)
elseif(APPLE AND NOT IOS)
    file(GLOB PLATFORM_SOURCES src/platform/*_macos.cpp src/platform/platform_posix.cpp
        src/platform/platform_desktop.cpp)
elseif(IOS)
    file(GLOB PLATFORM_SOURCES src/platform/*_ios.mm src/platform/*_ios.cpp src/platform/platform_mobile.cpp)
elseif(EMSCRIPTEN)
    file(GLOB PLATFORM_SOURCES src/platform/*_emscripten.cpp)
elseif(UNIX)
    file(GLOB PLATFORM_SOURCES src/platform/*_linux.cpp src/platform/platform_posix.cpp
        src/platform/platform_desktop.cpp)
endif()
list(APPEND PLATFORM_SOURCES src/platform/platform_defaults.cpp src/platform/platform_shared_defaults.cpp)

if(SUPPORT_FUMEN)
  file(GLOB Gen4CppFiles src/libs/optional/*.cpp)
  list(APPEND CppFiles ${Gen4CppFiles})
endif()

# Card reader
set(YATAIDON_LIBNFC "AUTO" CACHE STRING "libnfc reader support: AUTO, ON, or OFF")
set_property(CACHE YATAIDON_LIBNFC PROPERTY STRINGS AUTO ON OFF)
if(NOT YATAIDON_LIBNFC MATCHES "^(AUTO|ON|OFF)$")
  message(FATAL_ERROR "YATAIDON_LIBNFC must be AUTO, ON, or OFF")
endif()
if(NETWORK_ENABLED AND ((UNIX AND NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN) OR WIN32))
  file(GLOB CARD_READER_SOURCES src/libs/optional/card_reader.cpp)
  list(APPEND CppFiles ${CARD_READER_SOURCES})
  set(CARD_READER_ENABLED ON)
  message(STATUS "Card reader enabled")
  if(NOT YATAIDON_LIBNFC STREQUAL "OFF")
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(LIBNFC QUIET IMPORTED_TARGET libnfc)
    endif()
    if(TARGET PkgConfig::LIBNFC)
      set(YATAIDON_LIBNFC_TARGET PkgConfig::LIBNFC)
    else()
      find_path(LIBNFC_INCLUDE_DIR nfc/nfc.h)
      find_library(LIBNFC_LIBRARY NAMES nfc libnfc)
      if(LIBNFC_INCLUDE_DIR AND LIBNFC_LIBRARY)
        add_library(yataidon_libnfc UNKNOWN IMPORTED)
        set_target_properties(yataidon_libnfc PROPERTIES
          IMPORTED_LOCATION "${LIBNFC_LIBRARY}"
          INTERFACE_INCLUDE_DIRECTORIES "${LIBNFC_INCLUDE_DIR}")
        set(YATAIDON_LIBNFC_TARGET yataidon_libnfc)
      endif()
    endif()
    if(YATAIDON_LIBNFC_TARGET)
      list(APPEND CppFiles src/libs/optional/libnfc/reader.cpp)
      message(STATUS "libnfc card reader enabled")
    elseif(YATAIDON_LIBNFC STREQUAL "ON")
      message(FATAL_ERROR "libnfc requested but not found; install its development package")
    else()
      message(STATUS "libnfc not found; building serial card reader only")
    endif()
  endif()
elseif(NETWORK_ENABLED)
  message(STATUS "Card reader not available on this platform (requires POSIX or Windows)")
endif()

if(YATAIDON_LIBNFC STREQUAL "ON" AND NOT CARD_READER_ENABLED)
  message(FATAL_ERROR "libnfc requires networking and a supported desktop platform")
endif()

# Discord Rich Presence talks to the desktop client over local IPC
if(WIN32 OR (UNIX AND NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN))
  set(DISCORD_ENABLED ON)
  file(GLOB DISCORD_SOURCES src/libs/optional/discord_rpc.cpp)
  list(APPEND CppFiles ${DISCORD_SOURCES})
endif()

list(APPEND CppFiles ${PLATFORM_SOURCES})

message(STATUS "C++ files found: ${CppFiles}")

if(ANDROID)
  add_library(${PROJECT_NAME} SHARED ${CppFiles} ${HeaderFiles})
else()
  add_executable(${PROJECT_NAME} ${CppFiles} ${HeaderFiles})
endif()

if(MINGW)
  target_link_options(${PROJECT_NAME} PRIVATE -static-libgcc -static-libstdc++ -static)
endif()

if(WIN32)
  foreach(_lib avformat avcodec avutil swscale swresample)
    file(GLOB _dll "${FFMPEG_LIB_DIR}/../bin/${_lib}*.dll")
    if(_dll)
      add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${_dll}
                    "$<TARGET_FILE_DIR:${PROJECT_NAME}>"
            )
    else()
      message(WARNING "FFmpeg DLL not found for ${_lib}")
    endif()
  endforeach()

  get_filename_component(_mingw_bin_dir ${CMAKE_CXX_COMPILER} DIRECTORY)
  set(_runtime_dlls libstdc++-6.dll libwinpthread-1.dll libgcc_s_seh-1.dll libsamplerate-0.dll libiconv-2.dll)
  foreach(_rtdll ${_runtime_dlls})
    if(EXISTS "${_mingw_bin_dir}/${_rtdll}")
      add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${_mingw_bin_dir}/${_rtdll}"
                    "$<TARGET_FILE_DIR:${PROJECT_NAME}>"
            )
    else()
      message(WARNING "Runtime DLL not found: ${_rtdll}")
    endif()
  endforeach()
endif()

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}/generated
)
if(ANDROID AND DEFINED ANDROID_OPENSSL_PREFIX)
    target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE
        ${ANDROID_OPENSSL_PREFIX}/include
    )
endif()
target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE
    ${raylib_SOURCE_DIR}/src/external
    ${rapidjson_SOURCE_DIR}/include
    ${tomlplusplus_SOURCE_DIR}/include
)

# Built-in default font
set(_default_font ${CMAKE_SOURCE_DIR}/src/libs/gfx/default.ttf)
set(_default_font_cpp ${CMAKE_BINARY_DIR}/generated/default_font_ttf.cpp)
add_custom_command(
  OUTPUT ${_default_font_cpp}
  COMMAND ${CMAKE_COMMAND} -DIN=${_default_font} -DOUT=${_default_font_cpp} -DNAME=default_font_ttf_data
          -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
  DEPENDS ${_default_font} ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
  VERBATIM
)
target_sources(${PROJECT_NAME} PRIVATE ${_default_font_cpp})

# Executable icon: Windows embeds it in the .exe; Linux/macOS binaries cannot, so the window sets it
if(WIN32)
  enable_language(RC)
  configure_file(platform/desktop/version.rc.in generated/version.rc @ONLY)
  target_sources(${PROJECT_NAME} PRIVATE platform/desktop/icon.rc ${CMAKE_CURRENT_BINARY_DIR}/generated/version.rc)
elseif(UNIX AND NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN AND NOT YATAIDON_USE_SDL2)
  set(_icon ${CMAKE_SOURCE_DIR}/platform/desktop/icon.png)
  set(_icon_cpp ${CMAKE_BINARY_DIR}/generated/window_icon_png.cpp)
  add_custom_command(
    OUTPUT ${_icon_cpp}
    COMMAND ${CMAKE_COMMAND} -DIN=${_icon} -DOUT=${_icon_cpp} -DNAME=window_icon_png
            -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
    DEPENDS ${_icon} ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
    VERBATIM
  )
  target_sources(${PROJECT_NAME} PRIVATE ${_icon_cpp})
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_WINDOW_ICON)
endif()

if(YATAIDON_GFX_BACKEND STREQUAL "raylib")
  target_link_libraries(${PROJECT_NAME} PRIVATE raylib)
else()
  target_link_libraries(${PROJECT_NAME} PRIVATE bgfx bx)
  # Shaders compile to SPIR-V / GLSL / ESSL headers embedded by src/libs/gfx_bgfx/shaders.cpp
  include(${bgfx_SOURCE_DIR}/cmake/bgfxToolUtils.cmake)
  FetchContent_GetProperties(bgfx_source SOURCE_DIR _bgfx_src)
  set(_shader_dir ${CMAKE_SOURCE_DIR}/shader/bgfx)
  file(GLOB _shader_includes CONFIGURE_DEPENDS ${_shader_dir}/*.sh)
  set(_shader_profiles spirv 430 300_es)
  if(WIN32)
    list(APPEND _shader_profiles s_5_0) # Direct3D 11 and 12 both load DXBC
  endif()
  if(APPLE)
    list(APPEND _shader_profiles metal)
  endif()
  foreach(_type VERTEX FRAGMENT)
    string(SUBSTRING ${_type} 0 1 _prefix)
    string(TOLOWER ${_prefix} _prefix)
    file(GLOB _shaders CONFIGURE_DEPENDS ${_shader_dir}/${_prefix}s_*.sc)
    bgfx_compile_shaders(
      TYPE ${_type}
      SHADERS ${_shaders}
      VARYING_DEF ${_shader_dir}/varying.def.sc
      OUTPUT_DIR ${CMAKE_BINARY_DIR}/generated/shaders
      INCLUDE_DIRS ${_bgfx_src}/src
      PROFILES ${_shader_profiles}
      AS_HEADERS
      OUT_FILES_VAR _shader_headers
    )
    foreach(_shader_header IN LISTS _shader_headers)
      add_custom_command(OUTPUT ${_shader_header} APPEND DEPENDS ${_shader_includes})
    endforeach()
    target_sources(${PROJECT_NAME} PRIVATE ${_shader_headers})
  endforeach()
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE
    qrcodegen
    tomlplusplus::tomlplusplus
    spdlog::spdlog
    lua::lua
    sol2::sol2
    SQLite3_lib
    miniz
)

if(TARGET facedetection)
  target_link_libraries(${PROJECT_NAME} PRIVATE facedetection)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_FACE_DETECTION)
endif()

# Optional libraries: shared code checks these YATAIDON_HAS_* macros, never platform names.
# (platform/ps5/game.cmake builds without any of them.)
# SDL text input / IME; consoles use their own keyboards.
target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_SDL_TEXT_INPUT)
if(NOT EMSCRIPTEN)
  target_link_libraries(${PROJECT_NAME} PRIVATE cpr::cpr)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_HTTP)
endif()

if(YATAIDON_PROFILER)
  target_link_libraries(${PROJECT_NAME} PRIVATE Tracy::TracyClient)
endif()

if(YATAIDON_LIBNFC_TARGET)
  target_link_libraries(${PROJECT_NAME} PRIVATE ${YATAIDON_LIBNFC_TARGET})
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_LIBNFC)
endif()

if(DISCORD_ENABLED)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_DISCORD)
endif()

if(CARD_READER_ENABLED)
  target_compile_definitions(${PROJECT_NAME} PRIVATE CARD_READER_ENABLED)
endif()

# Shift-JIS charts and box.def files are converted with iconv outside Windows (src/libs/encoding.cpp)
if(NOT WIN32 AND NOT EMSCRIPTEN)
  find_package(Iconv)
  if(Iconv_FOUND)
    target_link_libraries(${PROJECT_NAME} PRIVATE Iconv::Iconv)
    target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAVE_ICONV)
  endif()
endif()

if(NETWORK_ENABLED)
  target_compile_definitions(${PROJECT_NAME} PRIVATE
    NETWORK_ENABLED
    NETWORK_URL="${NETWORK_URL}"
    NETWORK_AUTH_KEY="${NETWORK_AUTH_KEY}"
    CLIENT_VERSION="${PROJECT_VERSION}"
  )
endif()

option(YATAIDON_UPDATE_CHECK "Update the game from the updater release at startup; overwrites this build (release CI only)" OFF)
if(YATAIDON_UPDATE_CHECK AND NETWORK_ENABLED)
  if(WIN32)
    set(YATAIDON_UPDATE_OS windows)
  elseif(APPLE)
    set(YATAIDON_UPDATE_OS macos)
  else()
    set(YATAIDON_UPDATE_OS linux)
  endif()
  target_compile_definitions(${PROJECT_NAME} PRIVATE
    YATAIDON_UPDATE_CHECKSUMS="checksums-${YATAIDON_UPDATE_OS}.sha256"
    YATAIDON_UPDATE_BINARY="$<TARGET_FILE_NAME:${PROJECT_NAME}>"
  )
endif()

if(NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN)
  target_link_libraries(${PROJECT_NAME} PRIVATE cpptrace::cpptrace)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_CPPTRACE)
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::swscale
    FFmpeg::avutil
    FFmpeg::swresample
)
if(NOT EMSCRIPTEN)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_FFMPEG)
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE sndfile samplerate)

target_link_libraries(${PROJECT_NAME} PRIVATE yataidon_ebur128)

if(NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN)
  target_link_libraries(${PROJECT_NAME} PRIVATE rtaudio)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_RTAUDIO)
endif()
if(NOT EMSCRIPTEN)
  target_link_libraries(${PROJECT_NAME} PRIVATE libremidi::libremidi)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_HAS_MIDI)
endif()
# iOS and web drive their own main loop and poll input once per frame instead.
if(NOT IOS AND NOT EMSCRIPTEN)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_INPUT_THREAD)
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE portaudio)

if(SUPPORT_FUMEN)
  target_link_libraries(${PROJECT_NAME} PRIVATE g719)
  target_compile_definitions(${PROJECT_NAME} PRIVATE
    SUPPORT_FUMEN
    DATATABLE_SEED="${DATATABLE_SEED}"
    FUMEN_SEED="${FUMEN_SEED}"
  )
endif()

include(cmake/platform.cmake)

set_target_properties(${PROJECT_NAME} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

add_custom_target(run
    COMMAND ${PROJECT_NAME}
    DEPENDS ${PROJECT_NAME}
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    COMMENT "Running ${PROJECT_NAME}..."
)

message(STATUS "")
message(STATUS "===============================================================")
message(STATUS "Project: ${PROJECT_NAME}")
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "C++ Standard: ${CMAKE_CXX_STANDARD}")
message(STATUS "Platform: ${CMAKE_SYSTEM_NAME}")
message(STATUS "Network: ${NETWORK_ENABLED}")
if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT WIN32 AND NOT ANDROID AND NOT IOS)
  message(STATUS "Sanitizers: AddressSanitizer, LeakSanitizer, UndefinedBehaviorSanitizer")
endif()
message(STATUS "===============================================================")
message(STATUS "")
