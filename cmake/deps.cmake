# Sqlite3
if(NOT WIN32 AND NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(SQLITE3 QUIET sqlite3)
  endif()
endif()

option(YATAIDON_USE_SDL2 "Build against SDL2 instead of SDL3" OFF)

# Portable Linux release: SDL3 and the audio codecs are built from source and
# linked statically instead of relying on whatever the distro ships.
option(YATAIDON_STATIC_DEPS "Link SDL3 and audio codecs statically (portable releases)" OFF)

if(YATAIDON_USE_SDL2)
  if(ANDROID OR IOS OR EMSCRIPTEN)
    message(FATAL_ERROR "YATAIDON_USE_SDL2 is not supported for Android, iOS or Emscripten")
  endif()
  find_package(SDL2 QUIET CONFIG)
  if(NOT TARGET SDL2::SDL2)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SDL2_PC REQUIRED IMPORTED_TARGET sdl2)
    add_library(SDL2::SDL2 INTERFACE IMPORTED)
    target_link_libraries(SDL2::SDL2 INTERFACE PkgConfig::SDL2_PC)
  endif()
  message(STATUS "Using SDL2")
elseif(ANDROID OR IOS OR EMSCRIPTEN OR YATAIDON_STATIC_DEPS)
  if(YATAIDON_STATIC_DEPS AND NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN)
    # SDL aborts configure when these optional X11 extensions are missing.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      foreach(_pc xscrnsaver xtst)
        pkg_check_modules(_SDL_${_pc} QUIET ${_pc})
      endforeach()
    endif()
    if(NOT _SDL_xscrnsaver_FOUND)
      set(SDL_X11_XSCRNSAVER OFF CACHE BOOL "" FORCE)
    endif()
    if(NOT _SDL_xtst_FOUND)
      set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)
    endif()
  endif()
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST   OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG        release-3.4.4
    GIT_SHALLOW    TRUE
  )
  FetchContent_MakeAvailable(SDL3)
  if(IOS)
    include(${CMAKE_CURRENT_LIST_DIR}/ios_audio.cmake)
  endif()
else()
  find_package(SDL3 QUIET CONFIG)
  if(SDL3_FOUND)
    message(STATUS "Using system SDL3")
  else()
    message(STATUS "Fetching SDL3 from source")
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST   OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
      SDL3
      GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
      GIT_TAG        release-3.4.4
      GIT_SHALLOW    TRUE
      OVERRIDE_FIND_PACKAGE
    )
    FetchContent_MakeAvailable(SDL3)
  endif()
endif()

if(SQLITE3_FOUND)
  message(STATUS "Using system SQLite3")
  add_library(SQLite3_lib INTERFACE IMPORTED)
  target_include_directories(SQLite3_lib INTERFACE ${SQLITE3_INCLUDE_DIRS})
  target_link_libraries(SQLite3_lib INTERFACE ${SQLITE3_LINK_LIBRARIES})
else()
  message(STATUS "System SQLite3 not found, fetching amalgamation")
  FetchContent_Declare(
      sqlite3
      URL https://www.sqlite.org/2024/sqlite-amalgamation-3460100.zip
      URL_HASH SHA256=77823cb110929c2bcb0f5d48e4833b5c59a8a6e40cdea3936b99e199dbbe5784
  )
  FetchContent_MakeAvailable(sqlite3)

  add_library(SQLite3_lib STATIC ${sqlite3_SOURCE_DIR}/sqlite3.c)
  target_include_directories(SQLite3_lib PUBLIC ${sqlite3_SOURCE_DIR})
endif()

# raylib (the bgfx backend only uses the stb/cgltf headers in its src/external)
if(YATAIDON_GFX_BACKEND STREQUAL "raylib")
  set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BUILD_GAMES OFF CACHE BOOL "" FORCE)
  set(PLATFORM "SDL" CACHE STRING "" FORCE)
  set(CUSTOMIZE_BUILD ON CACHE BOOL "" FORCE)
  set(SUPPORT_MODULE_RAUDIO OFF CACHE BOOL "" FORCE)
  set(SUPPORT_CUSTOM_FRAME_CONTROL ON CACHE BOOL "" FORCE)
  set(SUPPORT_FILEFORMAT_JPG ON CACHE BOOL "" FORCE)
  set(SUPPORT_SCREEN_CAPTURE OFF CACHE BOOL "" FORCE)
  if(ANDROID OR IOS OR EMSCRIPTEN)
    set(OPENGL_VERSION "ES 3.0" CACHE STRING "" FORCE)
  endif()
  message(STATUS "Fetching raylib...")
  # Release archive: 51 MB instead of a 360 MB clone
  FetchContent_Declare(
    raylib
    URL      https://github.com/raysan5/raylib/archive/refs/tags/6.2.tar.gz
    URL_HASH SHA256=df7a13129b1bec9e73a6962efff170beba310ee6eab8f94cd000b7316b4db5ee
    PATCH_COMMAND ${CMAKE_COMMAND} -DPATCH_FILE=${CMAKE_SOURCE_DIR}/cmake/patches/raylib-animation-cursor.patch
        -P ${CMAKE_CURRENT_LIST_DIR}/apply_git_patch.cmake
  )
  FetchContent_GetProperties(raylib)
  FetchContent_MakeAvailable(raylib)
  if(IOS)
    target_include_directories(raylib PUBLIC "${CMAKE_SOURCE_DIR}/platform/ios/compat")
    target_link_libraries(raylib PUBLIC "-framework OpenGLES")
  endif()
  # A ring of vertex buffers: with raylib's single set the driver has to wait for the GPU at each flush.
  # 32 sets of 1024 quads take 5.5 MB; a larger batch is split.
  target_compile_definitions(raylib PRIVATE RL_DEFAULT_BATCH_BUFFERS=32 RL_DEFAULT_BATCH_BUFFER_ELEMENTS=1024)
else()
  FetchContent_Declare(
    raylib
    URL      https://github.com/raysan5/raylib/archive/refs/tags/6.2.tar.gz
    URL_HASH SHA256=df7a13129b1bec9e73a6962efff170beba310ee6eab8f94cd000b7316b4db5ee
    SOURCE_SUBDIR  headers-only # no CMakeLists there: populate without building
  )
  FetchContent_MakeAvailable(raylib)

  set(BGFX_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BGFX_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(BGFX_BUILD_TOOLS ON CACHE BOOL "" FORCE)
  set(BGFX_BUILD_TOOLS_SHADER ON CACHE BOOL "" FORCE)
  set(BGFX_BUILD_TOOLS_TEXTURE OFF CACHE BOOL "" FORCE)
  set(BGFX_BUILD_TOOLS_GEOMETRY OFF CACHE BOOL "" FORCE)
  set(BGFX_BUILD_TOOLS_BIN2C OFF CACHE BOOL "" FORCE)
  set(BGFX_INSTALL OFF CACHE BOOL "" FORCE)
  set(BGFX_CUSTOM_TARGETS OFF CACHE BOOL "" FORCE)
  message(STATUS "Fetching bgfx...")
  FetchContent_Declare(
    bgfx
    URL      https://github.com/bkaradzic/bgfx.cmake/archive/refs/tags/v1.167.9590-598.tar.gz
    URL_HASH SHA256=fe62a3b5fb2b7b8fd712cf88413f8734aeb8656c7a0e507add0cdd61fb318bb1
  )
  # bgfx.cmake clones bx, bimg and bgfx with full history (~670 MB). The first declaration of a
  # name wins, so these archives of the same commits (~120 MB) are used instead. They must match
  # BX/BIMG/BGFX_GIT_TAG in bgfx.cmake's cmake/dependencies.cmake (checked after the fetch).
  set(_yataidon_bx_commit   b366b69f741853d54bb2ad55838573390f771d4a)
  set(_yataidon_bimg_commit 9bfbd6493b48a15238f2d1374a718ec026524515)
  set(_yataidon_bgfx_commit 0c595f8e12c1f0db0653922c8c838ad74976af0f)
  FetchContent_Declare(
    bx_source
    URL      https://github.com/bkaradzic/bx/archive/${_yataidon_bx_commit}.tar.gz
    URL_HASH SHA256=90262f21be35a766ea5e1ecd4e4dbd2b5b75ae5a3c83b45fbfa7b037a7457e6b
    SOURCE_SUBDIR bgfx-cmake-no-subproject
  )
  FetchContent_Declare(
    bimg_source
    URL      https://github.com/bkaradzic/bimg/archive/${_yataidon_bimg_commit}.tar.gz
    URL_HASH SHA256=b531e97fa5db1060a11b9831dedc7c9a5190eab4fcf3b3c9553b64d0f66596b0
    SOURCE_SUBDIR bgfx-cmake-no-subproject
  )
  FetchContent_Declare(
    bgfx_source
    URL      https://github.com/bkaradzic/bgfx/archive/${_yataidon_bgfx_commit}.tar.gz
    URL_HASH SHA256=e773463b2c24189a56de592f47aecfe409e45f65a195363b5c4da87d3c916186
    SOURCE_SUBDIR bgfx-cmake-no-subproject
  )
  if(CMAKE_CROSSCOMPILING)
    # shaderc must run on the host: reuse the one a desktop bgfx tree built
    set(BGFX_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  elseif(YATAIDON_HOST_SHADERC)
    # A shaderc built earlier from the same bgfx (CI caches one): bgfx's tools are most of a bgfx
    # build and only run at build time
    if(NOT EXISTS "${YATAIDON_HOST_SHADERC}")
      message(FATAL_ERROR "YATAIDON_HOST_SHADERC does not exist: ${YATAIDON_HOST_SHADERC}")
    endif()
    message(STATUS "Using prebuilt shaderc ${YATAIDON_HOST_SHADERC}")
    set(BGFX_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  endif()
  FetchContent_MakeAvailable(bgfx)
  foreach(_dep bx bimg bgfx)
    string(TOUPPER ${_dep} _DEP)
    get_directory_property(_tag DIRECTORY "${bgfx_SOURCE_DIR}" DEFINITION ${_DEP}_GIT_TAG)
    if(NOT _tag)
      message(WARNING "Cannot read ${_DEP}_GIT_TAG from bgfx.cmake; check the ${_dep}_source archive "
        "in cmake/deps.cmake against its pin")
    elseif(NOT _tag STREQUAL _yataidon_${_dep}_commit)
      message(FATAL_ERROR "bgfx.cmake wants ${_dep} ${_tag}, but cmake/deps.cmake fetches "
        "${_yataidon_${_dep}_commit}: update the ${_dep}_source archive and its hash")
    endif()
  endforeach()
  FetchContent_GetProperties(bgfx_source SOURCE_DIR _bgfx_patch_dir)
  execute_process(COMMAND ${CMAKE_COMMAND} -DPATCH_FILE=${CMAKE_SOURCE_DIR}/cmake/patches/bgfx.patch
                          -DSOURCE_DIR=${_bgfx_patch_dir} -P ${CMAKE_CURRENT_LIST_DIR}/apply_git_patch.cmake)
  if(CMAKE_CROSSCOMPILING)
    set(YATAIDON_HOST_SHADERC "${CMAKE_SOURCE_DIR}/.cmake-deps/bgfx-build/cmake/bgfx/shaderc"
        CACHE FILEPATH "Host shaderc")
    if(NOT EXISTS "${YATAIDON_HOST_SHADERC}")
      # No desktop bgfx tree (e.g. a Mac whose desktop build uses raylib): build shaderc for the
      # host from the sources just fetched. Runs at configure time, outside Xcode's target SDK env.
      set(_host_dir "${CMAKE_SOURCE_DIR}/.cmake-deps/bgfx-host")
      set(_host_shaderc "${_host_dir}/cmake/bgfx/shaderc")
      if(NOT EXISTS "${_host_shaderc}")
        message(STATUS "Building host shaderc in ${_host_dir}...")
        FetchContent_GetProperties(bx_source SOURCE_DIR _bx_dir)
        FetchContent_GetProperties(bimg_source SOURCE_DIR _bimg_dir)
        find_program(_host_ninja ninja)
        set(_host_generator "Unix Makefiles")
        if(_host_ninja)
          set(_host_generator Ninja)
        endif()
        execute_process(
          COMMAND ${CMAKE_COMMAND} -E env --unset=SDKROOT --unset=IPHONEOS_DEPLOYMENT_TARGET
                  ${CMAKE_COMMAND} -S ${bgfx_SOURCE_DIR} -B ${_host_dir}
                  -G "${_host_generator}" -DCMAKE_BUILD_TYPE=Release
                  -DBX_DIR=${_bx_dir} -DBIMG_DIR=${_bimg_dir} -DBGFX_DIR=${_bgfx_patch_dir}
                  -DBGFX_BUILD_EXAMPLES=OFF -DBGFX_BUILD_TESTS=OFF -DBGFX_BUILD_TOOLS=ON
                  -DBGFX_BUILD_TOOLS_SHADER=ON -DBGFX_BUILD_TOOLS_TEXTURE=OFF
                  -DBGFX_BUILD_TOOLS_GEOMETRY=OFF -DBGFX_BUILD_TOOLS_BIN2C=OFF -DBGFX_INSTALL=OFF
          RESULT_VARIABLE _host_result)
        if(_host_result EQUAL 0)
          execute_process(
            COMMAND ${CMAKE_COMMAND} -E env --unset=SDKROOT --unset=IPHONEOS_DEPLOYMENT_TARGET
                    ${CMAKE_COMMAND} --build ${_host_dir} --target shaderc --parallel
            RESULT_VARIABLE _host_result)
        endif()
      endif()
      if(EXISTS "${_host_shaderc}")
        set(YATAIDON_HOST_SHADERC "${_host_shaderc}" CACHE FILEPATH "Host shaderc" FORCE)
      else()
        message(FATAL_ERROR "Host shaderc not found at ${YATAIDON_HOST_SHADERC} and building it in "
          "${_host_dir} failed: build a desktop bgfx tree first or set YATAIDON_HOST_SHADERC")
      endif()
    endif()
    add_executable(bgfx::shaderc IMPORTED GLOBAL)
    set_target_properties(bgfx::shaderc PROPERTIES IMPORTED_LOCATION "${YATAIDON_HOST_SHADERC}")
  elseif(YATAIDON_HOST_SHADERC)
    add_executable(bgfx::shaderc IMPORTED GLOBAL)
    set_target_properties(bgfx::shaderc PROPERTIES IMPORTED_LOCATION "${YATAIDON_HOST_SHADERC}")
  endif()
endif()

# RapidJSON
set(RAPIDJSON_BUILD_DOC OFF CACHE BOOL "" FORCE)
set(RAPIDJSON_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(RAPIDJSON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
message(STATUS "Fetching RapidJSON...")
# master has no release since 2016; pinned to the master commit it resolved to (2026-12-20)
FetchContent_Declare(
    rapidjson
    URL https://github.com/Tencent/rapidjson/archive/297637bc0a0f00dc504dbc1a47ebdaa577f8ae19.tar.gz
    URL_HASH SHA256=104f57d1512da80740a3eca7d7b2acee7f749d79dbf15328ad1869c5c962011b
)
FetchContent_MakeAvailable(rapidjson)

# tomlplusplus
message(STATUS "Fetching tomlplusplus...")
FetchContent_Declare(
    tomlplusplus
    URL https://github.com/marzer/tomlplusplus/archive/refs/tags/v3.4.0.tar.gz
    URL_HASH SHA256=8517f65938a4faae9ccf8ebb36631a38c1cadfb5efa85d9a72e15b9e97d25155
)
FetchContent_MakeAvailable(tomlplusplus)

# Nayuki QR Code generator
message(STATUS "Fetching QR-Code-generator...")
FetchContent_Declare(
    qrcodegen
    URL https://github.com/nayuki/QR-Code-generator/archive/refs/tags/v1.8.0.tar.gz
    URL_HASH SHA256=2ec0a4d33d6f521c942eeaf473d42d5fe139abcfa57d2beffe10c5cf7d34ae60
)
FetchContent_MakeAvailable(qrcodegen)
add_library(qrcodegen STATIC ${qrcodegen_SOURCE_DIR}/cpp/qrcodegen.cpp)
target_include_directories(qrcodegen SYSTEM PUBLIC ${qrcodegen_SOURCE_DIR}/cpp)

# spdlog
message(STATUS "Fetching spdlog...")
FetchContent_Declare(
    spdlog
    URL https://github.com/gabime/spdlog/archive/refs/tags/v1.15.1.tar.gz
    URL_HASH SHA256=25c843860f039a1600f232c6eb9e01e6627f7d030a2ae5e232bdd3c9205d26cc
)
FetchContent_MakeAvailable(spdlog)

# Lua
message(STATUS "Fetching Lua...")
FetchContent_Declare(
    lua
    URL https://github.com/marovira/lua/archive/refs/tags/5.4.8.tar.gz
    URL_HASH SHA256=83e0b39c41dac91390fc600984c49391db84d5c94ccf46172d2e1006315ff561
    PATCH_COMMAND
      ${CMAKE_COMMAND} -DPATCH_FILE=CMakeLists.txt -DOLD_VERSION=3.30
      -P ${CMAKE_CURRENT_LIST_DIR}/patch_min_cmake_version.cmake
)
FetchContent_MakeAvailable(lua)
if(IOS)
  target_compile_definitions(liblua PRIVATE LUA_USE_IOS)
endif()
# sol2 prefers <lua/lua.h> over <lua.h>, so a system Lua under e.g.
# /opt/homebrew/include/lua would shadow the bundled one. Forward those
# paths to the bundled headers via a dir that precedes system includes.
foreach(_lua_hdr lua.h lauxlib.h lualib.h lua.hpp luaconf.h)
  file(WRITE "${CMAKE_BINARY_DIR}/generated/lua/${_lua_hdr}"
       "#include \"${lua_SOURCE_DIR}/src/${_lua_hdr}\"\n")
endforeach()

# Sol2
message(STATUS "Fetching sol2...")
FetchContent_Declare(
    sol2
    URL https://github.com/ThePhD/sol2/archive/refs/tags/v3.5.0.tar.gz
    URL_HASH SHA256=86c0f6d2836b184a250fc2907091c076bf53c9603dd291eaebade36cc342e13c
    PATCH_COMMAND ${CMAKE_COMMAND} -DPATCH_FILE=${CMAKE_SOURCE_DIR}/cmake/patches/sol2-android-noexcept.patch
        -P ${CMAKE_CURRENT_LIST_DIR}/apply_git_patch.cmake
    COMMAND ${CMAKE_COMMAND} -DPATCH_FILE=CMakeLists.txt -DOLD_VERSION=3.26.0
        -P ${CMAKE_CURRENT_LIST_DIR}/patch_min_cmake_version.cmake
)
FetchContent_MakeAvailable(sol2)

message(STATUS "Fetching libfacedetection...")
FetchContent_Declare(
    libfacedetection
    URL https://github.com/ShiqiYu/libfacedetection/archive/acf7b254121927e7dced30e233a2e03119f28ea2.tar.gz
    URL_HASH SHA256=54542c28d52a08dfec193ae3caacf0fb121eccc9a0b34d7fba4a2f930d8d0474
    SOURCE_SUBDIR no-cmake
)
FetchContent_MakeAvailable(libfacedetection)
file(WRITE "${CMAKE_BINARY_DIR}/generated/facedetection/facedetection_export.h"
     "#pragma once\n#define FACEDETECTION_EXPORT\n")
add_library(facedetection STATIC
    ${libfacedetection_SOURCE_DIR}/src/facedetectcnn.cpp
    ${libfacedetection_SOURCE_DIR}/src/facedetectcnn-data.cpp
    ${libfacedetection_SOURCE_DIR}/src/facedetectcnn-model.cpp)
target_include_directories(facedetection SYSTEM PUBLIC
    ${libfacedetection_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/generated/facedetection)
# CMAKE_SYSTEM_PROCESSOR is empty when building for iOS
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" OR (IOS AND CMAKE_OSX_ARCHITECTURES STREQUAL "arm64"))
  target_compile_definitions(facedetection PUBLIC _ENABLE_NEON)
endif()

if(NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN)
  set(ZLIB_USE_STATIC_LIBS ON)
  if(WIN32)
    set(CPPTRACE_GET_SYMBOLS_WITH_ADDR2LINE OFF CACHE BOOL "" FORCE)
    set(CPPTRACE_GET_SYMBOLS_WITH_LIBDWARF  ON  CACHE BOOL "" FORCE)
    set(CPPTRACE_GET_SYMBOLS_WITH_DBGHELP   ON  CACHE BOOL "" FORCE)
    set(CPPTRACE_UNWIND_WITH_DBGHELP        ON  CACHE BOOL "" FORCE)
  elseif(UNIX AND NOT APPLE)
    find_program(_yataidon_addr2line addr2line)
    if(_yataidon_addr2line)
      set(CPPTRACE_GET_SYMBOLS_WITH_ADDR2LINE ON  CACHE BOOL "" FORCE)
      set(CPPTRACE_GET_SYMBOLS_WITH_LIBDWARF  OFF CACHE BOOL "" FORCE)
    endif()
  endif()
  # pinned to the main commit it resolved to (2026-12-20)
  FetchContent_Declare(
      cpptrace
      URL https://github.com/jeremy-rifkin/cpptrace/archive/91b6b78e408a8b1c0b7146c9034a03156c082da2.tar.gz
      URL_HASH SHA256=5cb597799c7ebedd422f9e2bd83c84046b9ddc65d04e0724b6332a6cf6fb4e02
  )
  FetchContent_MakeAvailable(cpptrace)
endif()

# libsndfile
if(ANDROID OR APPLE OR EMSCRIPTEN OR WIN32 OR YATAIDON_STATIC_DEPS)
  message(STATUS "Fetching libogg + libvorbis for ${CMAKE_SYSTEM_NAME} (needed by libsndfile)")
  FetchContent_Declare(
      ogg
      URL https://github.com/xiph/ogg/archive/refs/tags/v1.3.5.tar.gz
      URL_HASH SHA256=f6f1b04cfa4e98b70ffe775d5e302d9c6b98541f05159af6de2d6617817ed7d6
      PATCH_COMMAND
        ${CMAKE_COMMAND} -DPATCH_FILE=CMakeLists.txt -DOLD_VERSION=2.8.12
        -P ${CMAKE_CURRENT_LIST_DIR}/patch_min_cmake_version.cmake
  )
  FetchContent_MakeAvailable(ogg)
  set(OGG_INCLUDE_DIR "${ogg_SOURCE_DIR}/include" CACHE PATH "" FORCE)
  set(OGG_LIBRARY "ogg" CACHE STRING "" FORCE)

  FetchContent_Declare(
      vorbis
      URL https://github.com/xiph/vorbis/archive/refs/tags/v1.3.7.tar.gz
      URL_HASH SHA256=270c76933d0934e42c5ee0a54a36280e2d87af1de3cc3e584806357e237afd13
      PATCH_COMMAND
        ${CMAKE_COMMAND} -DPATCH_FILE=CMakeLists.txt -DOLD_VERSION=2.8.12
        -P ${CMAKE_CURRENT_LIST_DIR}/patch_min_cmake_version.cmake
  )
  FetchContent_MakeAvailable(vorbis)
  set(Vorbis_Vorbis_INCLUDE_DIR "${vorbis_SOURCE_DIR}/include" CACHE PATH "" FORCE)
  set(Vorbis_Vorbis_LIBRARY "vorbis" CACHE STRING "" FORCE)
  set(Vorbis_File_INCLUDE_DIR "${vorbis_SOURCE_DIR}/include" CACHE PATH "" FORCE)
  set(Vorbis_File_LIBRARY "vorbisfile" CACHE STRING "" FORCE)
  set(Vorbis_Enc_INCLUDE_DIR "${vorbis_SOURCE_DIR}/include" CACHE PATH "" FORCE)
  set(Vorbis_Enc_LIBRARY "vorbisenc" CACHE STRING "" FORCE)
  if(NOT TARGET Vorbis::vorbis)
    add_library(Vorbis::vorbis ALIAS vorbis)
  endif()
  if(NOT TARGET Vorbis::vorbisenc)
    add_library(Vorbis::vorbisenc ALIAS vorbisenc)
  endif()
  if(NOT TARGET Vorbis::vorbisfile)
    add_library(Vorbis::vorbisfile ALIAS vorbisfile)
  endif()

  message(STATUS "Fetching libflac for ${CMAKE_SYSTEM_NAME} (needed by libsndfile)")
  set(BUILD_CXXLIBS OFF CACHE BOOL "" FORCE)
  set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(INSTALL_MANPAGES OFF CACHE BOOL "" FORCE)
  set(WITH_OGG ON CACHE BOOL "" FORCE)
  FetchContent_Declare(
      flac
      GIT_REPOSITORY https://github.com/xiph/flac.git
      GIT_TAG 1.4.3
      GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(flac)
  set(FLAC_INCLUDE_DIR "${flac_SOURCE_DIR}/include" CACHE PATH "" FORCE)
  set(FLAC_LIBRARY "FLAC" CACHE STRING "" FORCE)

  message(STATUS "Fetching libopus for ${CMAKE_SYSTEM_NAME} (needed by libsndfile)")
  FetchContent_Declare(
      opus
      GIT_REPOSITORY https://github.com/xiph/opus.git
      GIT_TAG v1.5.2
      GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(opus)
  set(OPUS_INCLUDE_SHIM_DIR "${CMAKE_BINARY_DIR}/opus_include_shim")
  file(MAKE_DIRECTORY "${OPUS_INCLUDE_SHIM_DIR}")
  if(NOT EXISTS "${OPUS_INCLUDE_SHIM_DIR}/opus")
    if (WIN32)
      #file(MAKE_DIRECTORY "${OPUS_INCLUDE_SHIM_DIR}/opus")
      file(COPY "${opus_SOURCE_DIR}/include" DESTINATION "${OPUS_INCLUDE_SHIM_DIR}/opus")
    else()
      file(CREATE_LINK "${opus_SOURCE_DIR}/include" "${OPUS_INCLUDE_SHIM_DIR}/opus" SYMBOLIC)
    endif()
  endif()
  target_include_directories(opus INTERFACE "$<BUILD_INTERFACE:${OPUS_INCLUDE_SHIM_DIR}>")
  set(OPUS_INCLUDE_DIR "${OPUS_INCLUDE_SHIM_DIR}" CACHE PATH "" FORCE)
  set(OPUS_LIBRARY "opus" CACHE STRING "" FORCE)

  message(STATUS "Fetching libsndfile from source (${CMAKE_SYSTEM_NAME}, OGG/Vorbis/FLAC/Opus)")
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(ENABLE_EXTERNAL_LIBS ON CACHE BOOL "" FORCE)
  set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  if(YATAIDON_STATIC_DEPS)
    set(ENABLE_MPEG OFF CACHE BOOL "" FORCE)
  else()
    set(ENABLE_MPEG ON CACHE BOOL "" FORCE)
  endif()
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  # pinned to the master commit it resolved to (2026-12-20)
  FetchContent_Declare(
      libsndfile
      URL https://github.com/libsndfile/libsndfile/archive/9d22c2a71d06a2d23c6c2e1bf55a4b806368f25a.tar.gz
      URL_HASH SHA256=3784a6f97411cef36883a7f9533a881d79523f9efe359e11f1a913813350ac92
      PATCH_COMMAND ${CMAKE_COMMAND} -DPATCH_FILE=${CMAKE_SOURCE_DIR}/cmake/patches/libsndfile-mp3-length.patch
          -P ${CMAKE_CURRENT_LIST_DIR}/apply_git_patch.cmake
    )
  FetchContent_MakeAvailable(libsndfile)
else()
  message(STATUS "Fetching libsndfile from source")
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(ENABLE_EXTERNAL_LIBS ON CACHE BOOL "" FORCE)
  set(ENABLE_MPEG ON CACHE BOOL "" FORCE)
  set(ENABLE_OPUS ON CACHE BOOL "" FORCE)
  set(ENABLE_FLAC ON CACHE BOOL "" FORCE)
  set(ENABLE_VORBIS ON CACHE BOOL "" FORCE)
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  # pinned to the master commit it resolved to (2026-12-20)
  FetchContent_Declare(
      libsndfile
      URL https://github.com/libsndfile/libsndfile/archive/9d22c2a71d06a2d23c6c2e1bf55a4b806368f25a.tar.gz
      URL_HASH SHA256=3784a6f97411cef36883a7f9533a881d79523f9efe359e11f1a913813350ac92
      PATCH_COMMAND ${CMAKE_COMMAND} -DPATCH_FILE=${CMAKE_SOURCE_DIR}/cmake/patches/libsndfile-mp3-length.patch
          -P ${CMAKE_CURRENT_LIST_DIR}/apply_git_patch.cmake
    )
  FetchContent_MakeAvailable(libsndfile)
endif()

# libsamplerate
if(ANDROID OR IOS OR EMSCRIPTEN OR YATAIDON_STATIC_DEPS)
  message(STATUS "Fetching libsamplerate from source (${CMAKE_SYSTEM_NAME})")
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(LIBSAMPLERATE_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(LIBSAMPLERATE_INSTALL OFF CACHE BOOL "" FORCE)
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  # pinned to the master commit it resolved to (2026-12-20)
  FetchContent_Declare(
      libsamplerate
      URL https://github.com/libsndfile/libsamplerate/archive/0844c208f683527c08ea8a80acc13b398aa9c8bf.tar.gz
      URL_HASH SHA256=c5b976c99196df8247dd429fcaa05f44e281ec15b48f185c9b60c979c468d4c6
  )
  FetchContent_MakeAvailable(libsamplerate)
else()
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(SAMPLERATE QUIET samplerate)
  endif()

  if(SAMPLERATE_FOUND)
    message(STATUS "Using system libsamplerate")
    add_library(samplerate INTERFACE IMPORTED)
    target_include_directories(samplerate INTERFACE ${SAMPLERATE_INCLUDE_DIRS})
    target_link_libraries(samplerate INTERFACE ${SAMPLERATE_LINK_LIBRARIES})
    target_link_directories(samplerate INTERFACE ${SAMPLERATE_LIBRARY_DIRS})
  else()
    message(STATUS "System libsamplerate not found, fetching from source")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(LIBSAMPLERATE_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(LIBSAMPLERATE_INSTALL OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    # pinned to the master commit it resolved to (2026-12-20)
    FetchContent_Declare(
              libsamplerate
              URL https://github.com/libsndfile/libsamplerate/archive/0844c208f683527c08ea8a80acc13b398aa9c8bf.tar.gz
              URL_HASH SHA256=c5b976c99196df8247dd429fcaa05f44e281ec15b48f185c9b60c979c468d4c6
          )
    FetchContent_MakeAvailable(libsamplerate)
  endif()
endif()

# libebur128
if(NOT ANDROID AND NOT IOS AND NOT EMSCRIPTEN AND PkgConfig_FOUND)
  pkg_check_modules(EBUR128 QUIET IMPORTED_TARGET libebur128)
endif()

if(TARGET PkgConfig::EBUR128)
  add_library(yataidon_ebur128 ALIAS PkgConfig::EBUR128)
else()
  function(yataidon_fetch_ebur128)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(ENABLE_INTERNAL_QUEUE_H ON)
    set(BUILD_SHARED_LIBS OFF)
    set(ENABLE_TESTS OFF)

    FetchContent_Declare(libebur128
      URL https://github.com/jiixyj/libebur128/archive/refs/tags/v1.2.6.tar.gz
      URL_HASH SHA256=baa7fc293a3d4651e244d8022ad03ab797ca3c2ad8442c43199afe8059faa613
    )

    FetchContent_MakeAvailable(libebur128)
    target_include_directories(ebur128 INTERFACE "${libebur128_SOURCE_DIR}/ebur128")
    add_library(yataidon_ebur128 ALIAS ebur128)
  endfunction()

  yataidon_fetch_ebur128()
endif()

# FFmpeg
if(WIN32)
  FetchContent_Declare(
        ffmpeg_prebuilt
        URL https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl-shared.zip
    )
  FetchContent_MakeAvailable(ffmpeg_prebuilt)

  file(GLOB_RECURSE FFMPEG_LIBS "${ffmpeg_prebuilt_SOURCE_DIR}/*.lib")
  message(STATUS "FFmpeg prebuilt source dir: ${ffmpeg_prebuilt_SOURCE_DIR}")
  message(STATUS "FFmpeg libs found: ${FFMPEG_LIBS}")

  set(FFMPEG_INCLUDE_DIR "${ffmpeg_prebuilt_SOURCE_DIR}/include")
  set(FFMPEG_LIB_DIR     "${ffmpeg_prebuilt_SOURCE_DIR}/lib")

  foreach(_lib avformat avcodec avutil swscale swresample)
    set(_libfile "${FFMPEG_LIB_DIR}/lib${_lib}.dll.a")
    if(NOT EXISTS "${_libfile}")
      set(_libfile "${FFMPEG_LIB_DIR}/${_lib}.lib")
    endif()
    add_library(FFmpeg::${_lib} SHARED IMPORTED)
    set_target_properties(FFmpeg::${_lib} PROPERTIES
            IMPORTED_LOCATION             "${FFMPEG_LIB_DIR}/../bin/${_lib}.dll"
            IMPORTED_IMPLIB               "${_libfile}"
            INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
        )
  endforeach()
elseif(EMSCRIPTEN)
  message(STATUS "FFmpeg disabled on Emscripten -- video/av features unavailable until ported")
  foreach(_lib avformat avcodec avutil swscale swresample)
    add_library(FFmpeg::${_lib} INTERFACE IMPORTED)
  endforeach()
elseif(IOS)
  set(IOS_FFMPEG_PREFIX "" CACHE PATH "iOS FFmpeg prefix from tools/build_ffmpeg_ios.sh")
  foreach(_lib avformat avcodec avutil swscale swresample)
    set(_libfile "${IOS_FFMPEG_PREFIX}/lib/lib${_lib}.a")
    if(NOT EXISTS "${_libfile}")
      message(FATAL_ERROR "Missing ${_libfile}. Run tools/build_ffmpeg_ios.sh for the target SDK "
        "and set IOS_FFMPEG_PREFIX.")
    endif()
    add_library(FFmpeg::${_lib} STATIC IMPORTED)
    set_target_properties(FFmpeg::${_lib} PROPERTIES
      IMPORTED_LOCATION "${_libfile}"
      INTERFACE_INCLUDE_DIRECTORIES "${IOS_FFMPEG_PREFIX}/include")
  endforeach()
  set_property(TARGET FFmpeg::avformat APPEND PROPERTY INTERFACE_LINK_LIBRARIES
    FFmpeg::avcodec FFmpeg::avutil z bz2 iconv)
  set_property(TARGET FFmpeg::avcodec APPEND PROPERTY INTERFACE_LINK_LIBRARIES FFmpeg::swresample FFmpeg::avutil)
  set_property(TARGET FFmpeg::swresample APPEND PROPERTY INTERFACE_LINK_LIBRARIES FFmpeg::avutil)
  set_property(TARGET FFmpeg::swscale APPEND PROPERTY INTERFACE_LINK_LIBRARIES FFmpeg::avutil)
elseif(ANDROID)
  # FFmpeg must be cross-compiled for Android separately.
  # Set ANDROID_FFMPEG_PREFIX to a directory containing:
  #   <prefix>/include/  (libavformat/, libavcodec/, ...)
  #   <prefix>/lib/      (libavformat.a, libavcodec.a, ...)
  # Build with: https://github.com/arthenica/ffmpeg-kit or compile manually with NDK.
  if(NOT DEFINED ANDROID_FFMPEG_PREFIX)
    if(DEFINED ENV{ANDROID_FFMPEG_PREFIX})
      set(ANDROID_FFMPEG_PREFIX "$ENV{ANDROID_FFMPEG_PREFIX}")
    else()
      message(FATAL_ERROR
        "ANDROID_FFMPEG_PREFIX must point to a prebuilt FFmpeg directory for Android arm64-v8a.\n"
        "Expected layout:\n"
        "  <prefix>/include/  (libavformat, libavcodec, libavutil, libswscale, libswresample headers)\n"
        "  <prefix>/lib/      (libavformat.a, libavcodec.a, libavutil.a, libswscale.a, libswresample.a)\n"
        "Pass it as: cmake -DANDROID_FFMPEG_PREFIX=/path/to/ffmpeg ...")
    endif()
  endif()

  set(_ffmpeg_inc "${ANDROID_FFMPEG_PREFIX}/include")
  set(_ffmpeg_lib "${ANDROID_FFMPEG_PREFIX}/lib")
  message(STATUS "Using Android FFmpeg from ${ANDROID_FFMPEG_PREFIX}")

  foreach(_lib avformat avcodec avutil swscale swresample)
    set(_libfile "${_ffmpeg_lib}/lib${_lib}.a")
    if(NOT EXISTS "${_libfile}")
      message(FATAL_ERROR "FFmpeg lib not found: ${_libfile}")
    endif()
    add_library(FFmpeg::${_lib} STATIC IMPORTED)
    set_target_properties(FFmpeg::${_lib} PROPERTIES
      IMPORTED_LOCATION             "${_libfile}"
      INTERFACE_INCLUDE_DIRECTORIES "${_ffmpeg_inc}"
    )
  endforeach()
  set_property(TARGET FFmpeg::avcodec APPEND PROPERTY INTERFACE_LINK_LIBRARIES mediandk android)
else()
  set(YATAIDON_FFMPEG_PREFIX "" CACHE PATH "Static FFmpeg prefix from tools/build_ffmpeg_linux.sh")
  if(YATAIDON_FFMPEG_PREFIX)
    foreach(_lib avformat avcodec avutil swscale swresample)
      set(_libfile "${YATAIDON_FFMPEG_PREFIX}/lib/lib${_lib}.a")
      if(NOT EXISTS "${_libfile}")
        message(FATAL_ERROR "Missing ${_libfile}. Run tools/build_ffmpeg_linux.sh and set YATAIDON_FFMPEG_PREFIX.")
      endif()
      add_library(FFmpeg::${_lib} STATIC IMPORTED)
      set_target_properties(FFmpeg::${_lib} PROPERTIES
        IMPORTED_LOCATION             "${_libfile}"
        INTERFACE_INCLUDE_DIRECTORIES "${YATAIDON_FFMPEG_PREFIX}/include"
      )
    endforeach()
    set_property(TARGET FFmpeg::avformat APPEND PROPERTY INTERFACE_LINK_LIBRARIES FFmpeg::avcodec FFmpeg::avutil)
    set_property(TARGET FFmpeg::avcodec APPEND PROPERTY INTERFACE_LINK_LIBRARIES FFmpeg::swresample FFmpeg::avutil)
    set_property(TARGET FFmpeg::swresample APPEND PROPERTY INTERFACE_LINK_LIBRARIES FFmpeg::avutil)
    set_property(TARGET FFmpeg::swscale APPEND PROPERTY INTERFACE_LINK_LIBRARIES FFmpeg::avutil)
    set_property(TARGET FFmpeg::avutil APPEND PROPERTY INTERFACE_LINK_LIBRARIES m pthread dl)
    message(STATUS "Using static FFmpeg from ${YATAIDON_FFMPEG_PREFIX}")
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(AVFORMAT REQUIRED libavformat)
    pkg_check_modules(AVCODEC  REQUIRED libavcodec)
    pkg_check_modules(AVUTIL   REQUIRED libavutil)
    pkg_check_modules(SWSCALE  REQUIRED libswscale)
    pkg_check_modules(SWRESAMPLE REQUIRED libswresample)

    foreach(_lib avformat avcodec avutil swscale swresample)
      string(TOUPPER ${_lib} _LIB)
      add_library(FFmpeg::${_lib} INTERFACE IMPORTED)
      target_include_directories(FFmpeg::${_lib} INTERFACE ${${_LIB}_INCLUDE_DIRS})
      target_link_libraries(FFmpeg::${_lib}      INTERFACE ${${_LIB}_LINK_LIBRARIES})
      target_link_directories(FFmpeg::${_lib}    INTERFACE ${${_LIB}_LIBRARY_DIRS})
    endforeach()

    message(STATUS "Using system FFmpeg")
    message(STATUS "  libavformat ${AVFORMAT_VERSION}")
    message(STATUS "  libavcodec  ${AVCODEC_VERSION}")
    message(STATUS "  libavutil   ${AVUTIL_VERSION}")
    message(STATUS "  libswscale  ${SWSCALE_VERSION}")
    message(STATUS "  libswresample ${SWRESAMPLE_VERSION}")
  endif()
endif()

# Prebuilt OpenSSL for Android -- needed by libgit2 and CPR/curl.
# Set up once, shared by both.
if(ANDROID AND NOT EMSCRIPTEN)
  set(ANDROID_OPENSSL_PREFIX ""
    CACHE PATH "Prebuilt OpenSSL for Android (include/ + lib/), see tools/build_openssl_android.sh")
  if(NOT ANDROID_OPENSSL_PREFIX)
    message(FATAL_ERROR "Android builds require -DANDROID_OPENSSL_PREFIX=<path> (used by libgit2 and "
      "CPR/curl). Run tools/build_openssl_android.sh first.")
  endif()
  set(OPENSSL_ROOT_DIR "${ANDROID_OPENSSL_PREFIX}" CACHE PATH "" FORCE)
  set(OPENSSL_USE_STATIC_LIBS ON CACHE BOOL "" FORCE)
  list(APPEND CMAKE_FIND_ROOT_PATH "${ANDROID_OPENSSL_PREFIX}")
  set(ENV{PKG_CONFIG_LIBDIR} "${ANDROID_OPENSSL_PREFIX}/lib/pkgconfig")
  set(ENV{PKG_CONFIG_PATH} "")
endif()

if(IOS)
  # Build CPR's pinned curl for the selected iOS SDK. Secure Transport uses
  # Apple's system trust store; do not discover host OpenSSL or CA file paths.
  set(CPR_USE_SYSTEM_CURL OFF CACHE BOOL "" FORCE)
  set(CPR_ENABLE_SSL ON CACHE BOOL "" FORCE)
  set(CPR_FORCE_DARWINSSL_BACKEND ON CACHE BOOL "" FORCE)
  set(CPR_FORCE_OPENSSL_BACKEND OFF CACHE BOOL "" FORCE)
  set(CPR_FORCE_WINSSL_BACKEND OFF CACHE BOOL "" FORCE)
  set(CPR_FORCE_MBEDTLS_BACKEND OFF CACHE BOOL "" FORCE)
  set(CPR_SKIP_CA_BUNDLE_SEARCH ON CACHE BOOL "" FORCE)
  set(CURL_CA_BUNDLE "none" CACHE STRING "" FORCE)
  set(CURL_CA_PATH "none" CACHE STRING "" FORCE)
  set(CURL_USE_OPENSSL OFF CACHE BOOL "" FORCE)
  set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
  set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)
  set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
  set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
  set(CURL_ZLIB OFF CACHE BOOL "" FORCE)
  set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
endif()

if(WIN32)
  set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
  set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)
  set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
  set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
endif()

if(ANDROID)
  set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
  set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
  set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)
  set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
  set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
  set(CURL_ZLIB OFF CACHE BOOL "" FORCE)
  set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
endif()

if(APPLE AND NOT IOS)
  # curl auto-detects Homebrew's libidn2 but its lib dir never reaches our
  # link line ("ld: library 'idn2' not found"); use macOS's built-in IDN.
  set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
  set(USE_APPLE_IDN ON CACHE BOOL "" FORCE)
endif()

if(NOT EMSCRIPTEN)  # no curl/SSL on web; browser build has no cpr users
  if(NOT YATAIDON_STATIC_DEPS AND UNIX AND NOT APPLE AND NOT ANDROID)
    option(YATAIDON_USE_SYSTEM_CURL "Use the system libcurl for CPR instead of building one" ON)
    if(YATAIDON_USE_SYSTEM_CURL)
      find_package(CURL QUIET COMPONENTS HTTP HTTPS)
      if(CURL_FOUND)
        set(CPR_USE_SYSTEM_CURL ON CACHE BOOL "" FORCE)
        message(STATUS "Using system libcurl ${CURL_VERSION_STRING} for CPR")
      endif()
    else()
      set(CPR_USE_SYSTEM_CURL OFF CACHE BOOL "" FORCE)
    endif()
  endif()

  set(ENABLE_WEBSOCKETS ON CACHE BOOL "" FORCE)
  # cpr pins curl 8.10.1, whose curl_ws_send corrupts frames when the socket buffer fills, and which
  # cannot build against OpenSSL 4. iOS keeps it: Secure Transport is gone from newer curl.
  if(NOT IOS)
    set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
    # HTTP_ONLY also disables WebSockets in newer curl, so list the protocols to drop instead
    set(CPR_ENABLE_CURL_HTTP_ONLY OFF CACHE BOOL "" FORCE)
    set(HTTP_ONLY OFF CACHE INTERNAL "" FORCE) # cpr caches it ON in build trees configured before this
    foreach(proto DICT FILE FTP GOPHER IMAP LDAP LDAPS MQTT POP3 RTSP SMTP TELNET TFTP)
      set(CURL_DISABLE_${proto} ON CACHE BOOL "" FORCE)
    endforeach()
    FetchContent_Declare(curl
        URL        https://github.com/curl/curl/releases/download/curl-8_21_0/curl-8.21.0.tar.xz
        URL_HASH   SHA256=aa1b66a70eace83dc624508745646c08ae561de512ab403adffb93ac87fc72e6
        USES_TERMINAL_DOWNLOAD TRUE
    )
  endif()
  FetchContent_Declare(
      cpr
      URL      https://github.com/libcpr/cpr/archive/refs/tags/1.11.2.tar.gz
      URL_HASH SHA256=3795a3581109a9ba5e48fbb50f9efe3399a3ede22f2ab606b71059a615cd6084
  )
  FetchContent_MakeAvailable(cpr)
endif()

# miniz (ZIP reading, used for .osz extraction)
message(STATUS "Fetching miniz...")
FetchContent_Declare(
    miniz
    URL      https://github.com/richgel999/miniz/archive/refs/tags/3.0.0.tar.gz
    URL_HASH SHA256=780af251182b583e74688c0ff46a85e1568db7178a201e9291750ee73d7e21c9
    PATCH_COMMAND
      ${CMAKE_COMMAND} -DPATCH_FILE=CMakeLists.txt -DOLD_VERSION=3.0
      -P ${CMAKE_CURRENT_LIST_DIR}/patch_min_cmake_version.cmake
)
FetchContent_MakeAvailable(miniz)

# RtAudio
if(EMSCRIPTEN)
  add_library(rtaudio INTERFACE IMPORTED)
elseif(ANDROID OR IOS)
  # Mobile platforms use SDL audio; desktop RtAudio is not needed.
  add_library(rtaudio INTERFACE IMPORTED)
else()
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(RTAUDIO_BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(RTAUDIO_TARGETNAME_UNINSTALL "rtaudio_uninstall" CACHE STRING "" FORCE)
  if(WIN32)
    set(RTAUDIO_API_WASAPI ON CACHE BOOL "" FORCE)
    set(RTAUDIO_API_DS ON CACHE BOOL "" FORCE)
    set(RTAUDIO_API_ASIO ON CACHE BOOL "" FORCE)
  elseif(UNIX AND NOT APPLE)
    # ALSA/PulseAudio/JACK are auto-detected by RtAudio's own CMakeLists;
    # OSS defaults off outside BSD, so force it on explicitly for Linux --
    # but only where the OSS4 ioctls RtAudio needs are actually present,
    # since many modern distros ship a trimmed ALSA-compat soundcard.h.
    include(CheckSymbolExists)
    check_symbol_exists(SNDCTL_DSP_HALT "sys/soundcard.h" HAVE_OSS4_HEADERS)
    if(HAVE_OSS4_HEADERS)
      set(RTAUDIO_API_OSS ON CACHE BOOL "" FORCE)
    else()
      set(RTAUDIO_API_OSS OFF CACHE BOOL "" FORCE)
      message(STATUS "OSS4 headers not found (sys/soundcard.h missing SNDCTL_DSP_HALT) -- RtAudio OSS backend disabled")
    endif()
  endif()
  FetchContent_Declare(
    rtaudio
    URL https://github.com/thestk/rtaudio/archive/refs/tags/6.0.1.tar.gz
    URL_HASH SHA256=7206c8b6cee43b474f43d64988fefaadfdcfc4264ed38d8de5f5d0e6ddb0a123
  )
  FetchContent_MakeAvailable(rtaudio)
endif()

if(NOT EMSCRIPTEN)
  set(LIBREMIDI_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(LIBREMIDI_TESTS OFF CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_JACK ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_PIPEWIRE ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_WINMM ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_WINMIDI ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_NETWORK ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_KEYBOARD ON CACHE BOOL "" FORCE)

  FetchContent_Declare(
    libremidi
    URL https://github.com/celtera/libremidi/archive/refs/tags/v5.4.3.tar.gz
    URL_HASH SHA256=a1c369c6aab01c80f1506345d1c099a167b330d1d59159aa7583f7b0b9f966b9
  )

  FetchContent_MakeAvailable(libremidi)
endif()

# PortAudio (Windows only -- WDM-KS / MME backends; the other Windows APIs
# -- DirectSound/ASIO/WASAPI -- are handled by RtAudio above)
if(WIN32)
  message(STATUS "Fetching PortAudio from source (WMME + WDM-KS only)")
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(PA_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(PA_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(PA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(PA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(PA_USE_WMME ON CACHE BOOL "" FORCE)
  set(PA_USE_WDMKS ON CACHE BOOL "" FORCE)
  set(PA_USE_DS OFF CACHE BOOL "" FORCE)
  set(PA_USE_WASAPI OFF CACHE BOOL "" FORCE)
  set(PA_USE_ASIO OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    portaudio
    URL https://github.com/PortAudio/portaudio/archive/b0fe9de7ec86ebe5a26086f1d662ab74d7ebfae4.tar.gz
    URL_HASH SHA256=b64ebc99216f260f035e010d4f8812a8646f82cb906bc5ff0850c8cb88c9f1e0
  )
  FetchContent_MakeAvailable(portaudio)
else()
  add_library(portaudio INTERFACE IMPORTED)
endif()

# G.719 (Siren 22) -- decoded from gen 4 nus3bank, so only with Fumen support
if(SUPPORT_FUMEN)
  # pinned to the master commit it resolved to (2026-12-20)
  FetchContent_Declare(
    libg719
    URL https://github.com/kode54/libg719_decode/archive/da90ad8a676876c6c47889bcea6a753f9bbf7a73.tar.gz
    URL_HASH SHA256=63b66f155f7bc31d62e9d3f9712ea691c74fc6a448bbab07661f842e545e9944
  )
  FetchContent_Populate(libg719)

  file(GLOB G719_SOURCES
       ${libg719_SOURCE_DIR}/g719.c
       ${libg719_SOURCE_DIR}/reference_code/common/*.c
       ${libg719_SOURCE_DIR}/reference_code/decoder/*.c)

  add_library(g719 STATIC ${G719_SOURCES})
  target_include_directories(g719 PUBLIC
                             ${libg719_SOURCE_DIR}
                             ${libg719_SOURCE_DIR}/reference_code/include)
  set_target_properties(g719 PROPERTIES C_STANDARD 99)
  target_compile_definitions(g719 PRIVATE VAR_ARRAYS)
endif()

option(YATAIDON_PROFILER "Build with the Tracy profiler client (see src/libs/profiler.h)" OFF)
if(YATAIDON_PROFILER)
  # On demand: nothing is collected until the Tracy profiler GUI connects
  set(TRACY_ENABLE ON CACHE BOOL "" FORCE)
  set(TRACY_ON_DEMAND ON CACHE BOOL "" FORCE)
  set(TRACY_ONLY_LOCALHOST ON CACHE BOOL "")
  FetchContent_Declare(
    tracy
    URL      https://github.com/wolfpld/tracy/archive/refs/tags/v0.14.1.tar.gz
    URL_HASH SHA256=bf4af567e9c7524d07f3caa745fad02fb33bd5694f11910750382d1efbb251c1
  )
  FetchContent_MakeAvailable(tracy)
endif()

function(_yataidon_collect_targets outvar dir)
  set(_result "")
  get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(_subdir ${_subdirs})
    _yataidon_collect_targets(_subresult "${_subdir}")
    list(APPEND _result ${_subresult})
  endforeach()
  get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
  list(APPEND _result ${_targets})
  set(${outvar} ${_result} PARENT_SCOPE)
endfunction()

_yataidon_collect_targets(_dep_targets "${CMAKE_SOURCE_DIR}")
foreach(_tgt ${_dep_targets})
  get_target_property(_tgt_type ${_tgt} TYPE)
  if(_tgt_type STREQUAL "INTERFACE_LIBRARY" OR _tgt_type STREQUAL "UTILITY")
    continue()
  endif()
  if(MSVC)
    target_compile_options(${_tgt} PRIVATE /w)
  else()
    target_compile_options(${_tgt} PRIVATE -w)
  endif()
endforeach()
