cmake_minimum_required(VERSION 3.24)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../../CMakeLists.txt" _root_project REGEX "^project\\(YataiDON VERSION")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" _root_version "${_root_project}")
project(YataiDON3DS VERSION ${_root_version} LANGUAGES C CXX)
if(NOT NINTENDO_3DS AND NOT CMAKE_SYSTEM_NAME STREQUAL "Nintendo3DS")
  message(FATAL_ERROR "Use devkitPro's 3DS.cmake toolchain (run platform/3ds/build-game.sh)")
endif()
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(YATAIDON_BUILD_NUMBER "0" CACHE STRING "Port build number from dist/.buildnum")
set(YATAIDON_GIT_HASH "unknown" CACHE STRING "Commit the build was made from")
set(YATAIDON_BUILD_DATE "unknown" CACHE STRING "Build date")
string(LENGTH "${YATAIDON_BUILD_NUMBER}" _digits)
set(_padded "${YATAIDON_BUILD_NUMBER}")
if(_digits LESS 3)
  string(SUBSTRING "000${YATAIDON_BUILD_NUMBER}" ${_digits} 3 _padded)
endif()
set(YATAIDON_BUILD_LABEL "YataiDON v${PROJECT_VERSION}-b${_padded}")
file(WRITE "${CMAKE_BINARY_DIR}/build-label.txt" "${YATAIDON_BUILD_LABEL}\n")

set(game_root "${CMAKE_CURRENT_SOURCE_DIR}/../..")
# Without both, the game is built offline.
foreach(name NETWORK_URL NETWORK_AUTH_KEY)
  set(${name} "$ENV{${name}}")
  if(NOT ${name} AND EXISTS "${game_root}/.env")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${game_root}/.env")
    file(STRINGS "${game_root}/.env" line REGEX "^[ \t]*${name}[ \t]*=" LIMIT_COUNT 1)
    string(REGEX REPLACE "^[^=]*=[ \t]*[\"']?([^\"']*)[\"']?[ \t]*$" "\\1" ${name} "${line}")
  endif()
endforeach()
set(vendor "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
if(NOT EXISTS "${vendor}/sqlite/sqlite3.c")
  message(FATAL_ERROR "Run python3 platform/3ds/prepare-game.py first")
endif()
add_compile_options(-Wno-psabi)
include(deps.cmake)

file(GLOB_RECURSE game_sources CONFIGURE_DEPENDS "${game_root}/src/*.cpp")
list(FILTER game_sources EXCLUDE REGEX "/src/platform/|/src/libs/optional/|/src/libs/gfx_[a-z0-9]+(/|\\.cpp$)")
list(FILTER game_sources EXCLUDE REGEX "/src/libs/network/http_[a-z]+\\.cpp$")
add_executable(YataiDON ${game_sources} "${game_root}/src/platform/platform_3ds.cpp"
  gfx/gfx_citro3d.cpp gfx/baked.cpp files/picture_names.cpp gfx/font_metrics.cpp audio/audio_ndsp.cpp gfx/camera.cpp network/http_connection.cpp network/http_client.cpp network/http_pieces.cpp network/http_3ds.cpp network/web_socket.cpp network/online_socket_3ds.cpp skin/setup_screen.cpp skin/skin_image.cpp skin/skin_install.cpp skin/skin_unpack.cpp gfx/text_canvas.cpp network/sockets.cpp network/socket_poll.c audio/drum_sound.cpp input/keyboard.cpp audio/sound_files.cpp audio/vorbis_decoder.c audio/mp3_file.cpp system/overlay.cpp files/card_log.cpp files/card_rest.cpp files/datafs.cpp system/threads.c files/sqlite-vfs.c lua/lua_pacing.cpp lua/lua_calls.cpp lua/lua_heap.c lua/lua_files.c system/run_heap.c system/iconv_cp932.c system/heap_count.c gfx/model_gltf.cpp)
# _DEFAULT_SOURCE: with compiler extensions off, newlib hides the POSIX calls spdlog and the game use.
target_compile_definitions(YataiDON PRIVATE _DEFAULT_SOURCE)
# On the two files that show them, so that a commit or a new build number does not recompile the game.
set_property(SOURCE "${game_root}/src/platform/platform_3ds.cpp" system/overlay.cpp APPEND PROPERTY COMPILE_DEFINITIONS
  YATAIDON_BUILD_LABEL="${YATAIDON_BUILD_LABEL}" YATAIDON_GIT_HASH="${YATAIDON_GIT_HASH}"
  YATAIDON_BUILD_DATE="${YATAIDON_BUILD_DATE}")
# cpr.h there stands in for the cpr library.
target_include_directories(YataiDON PRIVATE network/include)
set_source_files_properties(network/http_connection.cpp network/http_client.cpp network/http_pieces.cpp network/web_socket.cpp PROPERTIES
  INCLUDE_DIRECTORIES "${DEVKITPRO}/portlibs/3ds/include")
target_link_libraries(YataiDON PRIVATE "${DEVKITPRO}/portlibs/3ds/lib/libcurl.a"
  "${DEVKITPRO}/portlibs/3ds/lib/libmbedtls.a" "${DEVKITPRO}/portlibs/3ds/lib/libmbedx509.a"
  "${DEVKITPRO}/portlibs/3ds/lib/libmbedcrypto.a" "${DEVKITPRO}/portlibs/3ds/lib/libz.a")
if(NETWORK_URL AND NETWORK_AUTH_KEY)
  target_compile_definitions(YataiDON PRIVATE NETWORK_ENABLED NETWORK_URL="${NETWORK_URL}"
    NETWORK_AUTH_KEY="${NETWORK_AUTH_KEY}" CLIENT_VERSION="${PROJECT_VERSION}")
  message(STATUS "Online client: on")
else()
  message(STATUS "Online client: off (no NETWORK_URL and NETWORK_AUTH_KEY in .env)")
endif()
set(skin_package "${CMAKE_CURRENT_SOURCE_DIR}/skin-package.json")
if(YATAIDON_SKIN_PACKAGE)
  set(skin_package "${YATAIDON_SKIN_PACKAGE}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${skin_package}")
file(READ "${skin_package}" skin_json)
foreach(key format revision megabytes url)
  string(JSON skin_${key} GET "${skin_json}" ${key})
endforeach()
set_property(SOURCE skin/skin_image.cpp skin/setup_screen.cpp APPEND PROPERTY COMPILE_DEFINITIONS
  YATAIDON_SKIN_FORMAT=${skin_format} YATAIDON_SKIN_REVISION=${skin_revision}
  YATAIDON_SKIN_MEGABYTES=${skin_megabytes} YATAIDON_SKIN_URL="${skin_url}")
target_compile_definitions(YataiDON PRIVATE YATAIDON_HAVE_ICONV)
set_property(SOURCE "${game_root}/src/platform/platform_3ds.cpp" gfx/gfx_citro3d.cpp gfx/baked.cpp files/picture_names.cpp system/overlay.cpp files/datafs.cpp lua/lua_pacing.cpp lua/lua_calls.cpp skin/setup_screen.cpp skin/skin_image.cpp skin/skin_install.cpp
  skin/skin_unpack.cpp gfx/text_canvas.cpp network/http_connection.cpp network/http_client.cpp network/http_pieces.cpp network/web_socket.cpp network/online_socket_3ds.cpp
  APPEND PROPERTY COMPILE_OPTIONS -Wall -Wextra)
target_include_directories(YataiDON PRIVATE
  "${game_root}/src" "${CMAKE_BINARY_DIR}/generated"
  "${vendor}/rapidjson/include" "${vendor}/tomlplusplus/include"
  "${vendor}/spdlog/include" "${vendor}/sol2/include")
# The stb headers. Searched last: the same folder holds a Windows <dirent.h> that must not shadow the real one.
target_compile_options(YataiDON PRIVATE "SHELL:-idirafter ${vendor}/raylib/src/external")
add_library(yataidon_lz4 STATIC "${vendor}/lz4/lib/lz4.c")
target_include_directories(yataidon_lz4 PUBLIC "${vendor}/lz4/lib")
target_link_libraries(YataiDON PRIVATE yataidon_lua yataidon_sqlite yataidon_qrcodegen yataidon_lz4
  sndfile samplerate miniz ebur128 SDL3::SDL3-static citro3d)
target_link_options(YataiDON PRIVATE "-Wl,--wrap=__syscall_thread_create" "-Wl,--wrap=hidKeysDown" "-Wl,--wrap=hidKeysUp")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=LightLock_Lock" "-Wl,--wrap=LightLock_TryLock"
  "-Wl,--wrap=LightLock_Unlock" "-Wl,--wrap=RecursiveLock_Lock" "-Wl,--wrap=RecursiveLock_TryLock"
  "-Wl,--wrap=RecursiveLock_Unlock" "-Wl,--wrap=CondVar_Wait" "-Wl,--wrap=CondVar_WaitTimeout"
  "-Wl,--wrap=LightEvent_Wait" "-Wl,--wrap=threadJoin" "-Wl,--wrap=svcSendSyncRequest")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=poll")
# threads.c replaces libctru's condition variables, which can lose a wake-up: all three functions or none.
target_link_options(YataiDON PRIVATE "-Wl,--wrap=CondVar_WakeUp")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=_malloc_r" "-Wl,--wrap=_free_r" "-Wl,--wrap=_realloc_r"
  "-Wl,--wrap=_memalign_r" "-Wl,--wrap=_calloc_r")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=linearAlloc" "-Wl,--wrap=linearMemAlign" "-Wl,--wrap=linearFree"
  "-Wl,--wrap=linearSpaceFree")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=GX_BindQueue" "-Wl,--wrap=gfxScreenSwapBuffers"
  "-Wl,--wrap=gspPresentBuffer" "-Wl,--wrap=gspSetEventCallback")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=lua_pcallk" "-Wl,--wrap=lua_callk" "-Wl,--wrap=lua_resume")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=lua_gc" "-Wl,--wrap=lua_close" "-Wl,--wrap=luaL_newstate")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=luaT_callTMres")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=luaL_loadfilex")
# operator new and new[]
target_link_options(YataiDON PRIVATE "-Wl,--wrap=_Znwj" "-Wl,--wrap=_Znaj")
# load_image, load_texture, load_texture_mipmapped, get_image_alpha_border, unload_image
target_link_options(YataiDON PRIVATE "-Wl,--wrap=_Z10load_imagePKc" "-Wl,--wrap=_Z12load_texturePKc"
  "-Wl,--wrap=_Z22load_texture_mipmappedPKci" "-Wl,--wrap=_Z22get_image_alpha_border5Imagef"
  "-Wl,--wrap=_Z12unload_image5Image")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=SDL_HasScreenKeyboardSupport" "-Wl,--wrap=SDL_ScreenKeyboardShown"
  "-Wl,--wrap=SDL_StartTextInput" "-Wl,--wrap=SDL_StopTextInput" "-Wl,--wrap=SDL_GetWindowSize"
  "-Wl,--wrap=SDL_GetWindowSizeInPixels")
target_link_options(YataiDON PRIVATE "-Wl,--wrap=sf_open" "-Wl,--wrap=sf_close" "-Wl,--wrap=sf_readf_float"
  "-Wl,--wrap=sf_seek" "-Wl,--wrap=sf_error" "-Wl,--wrap=sf_strerror")
# std::random_device::_M_getval
target_sources(YataiDON PRIVATE system/random_seed.cpp)
target_link_options(YataiDON PRIVATE "-Wl,--wrap=_ZNSt13random_device9_M_getvalEv")

# The built-in font is cut down because the program's size is taken off the heap.
set(font_subset "${CMAKE_BINARY_DIR}/generated/default_font.ttf")
set(font_output "${CMAKE_BINARY_DIR}/generated/default_font.cpp")
set(font_tool "${CMAKE_CURRENT_SOURCE_DIR}/tools/subset_font.py")
add_custom_command(OUTPUT "${font_output}" BYPRODUCTS "${font_subset}"
  COMMAND python3 "${font_tool}" "${game_root}/src/libs/gfx/default.ttf" "${font_subset}"
    "${game_root}/src/scenes/onboarding.cpp"
  COMMAND ${CMAKE_COMMAND} -DIN=${font_subset} -DOUT=${font_output} -DNAME=default_font_ttf_data
    -P ${game_root}/cmake/embed.cmake
  DEPENDS "${font_tool}" "${game_root}/src/libs/gfx/default.ttf" "${game_root}/src/scenes/onboarding.cpp"
    "${game_root}/cmake/embed.cmake" VERBATIM)
target_sources(YataiDON PRIVATE "${font_output}")

set(roots_output "${CMAKE_BINARY_DIR}/generated/server_roots.cpp")
add_custom_command(OUTPUT "${roots_output}"
  COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/network/server_roots.pem -DOUT=${roots_output}
    -DNAME=server_roots_pem_data -P ${game_root}/cmake/embed.cmake
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/network/server_roots.pem" "${game_root}/cmake/embed.cmake" VERBATIM)
target_sources(YataiDON PRIVATE "${roots_output}")

set(shader_binary "${CMAKE_BINARY_DIR}/generated/sprite.shbin")
set(shader_output "${CMAKE_BINARY_DIR}/generated/sprite_shbin.cpp")
add_custom_command(OUTPUT "${shader_output}"
  COMMAND "${CTR_PICASSO_EXE}" -o "${shader_binary}" "${CMAKE_CURRENT_SOURCE_DIR}/gfx/sprite.v.pica"
  COMMAND ${CMAKE_COMMAND} -DIN=${shader_binary} -DOUT=${shader_output} -DNAME=sprite_shbin_data
    -P ${game_root}/cmake/embed.cmake
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/gfx/sprite.v.pica" "${game_root}/cmake/embed.cmake" VERBATIM)
target_sources(YataiDON PRIVATE "${shader_output}")
set(chara_binary "${CMAKE_BINARY_DIR}/generated/chara.shbin")
set(chara_output "${CMAKE_BINARY_DIR}/generated/chara_shbin.cpp")
add_custom_command(OUTPUT "${chara_output}"
  COMMAND "${CTR_PICASSO_EXE}" -o "${chara_binary}" "${CMAKE_CURRENT_SOURCE_DIR}/gfx/chara.v.pica"
  COMMAND ${CMAKE_COMMAND} -DIN=${chara_binary} -DOUT=${chara_output} -DNAME=chara_shbin_data
    -P ${game_root}/cmake/embed.cmake
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/gfx/chara.v.pica" "${game_root}/cmake/embed.cmake" VERBATIM)
target_sources(YataiDON PRIVATE "${chara_output}")
set(outline_binary "${CMAKE_BINARY_DIR}/generated/outline.shbin")
set(outline_output "${CMAKE_BINARY_DIR}/generated/outline_shbin.cpp")
add_custom_command(OUTPUT "${outline_output}"
  COMMAND "${CTR_PICASSO_EXE}" -o "${outline_binary}" "${CMAKE_CURRENT_SOURCE_DIR}/gfx/outline.v.pica"
  COMMAND ${CMAKE_COMMAND} -DIN=${outline_binary} -DOUT=${outline_output} -DNAME=outline_shbin_data
    -P ${game_root}/cmake/embed.cmake
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/gfx/outline.v.pica" "${game_root}/cmake/embed.cmake" VERBATIM)
target_sources(YataiDON PRIVATE "${outline_output}")

set(YATAIDON_ROMFS_DIR "${CMAKE_BINARY_DIR}/romfs")
file(REMOVE_RECURSE "${YATAIDON_ROMFS_DIR}")
file(MAKE_DIRECTORY "${YATAIDON_ROMFS_DIR}")
file(WRITE "${YATAIDON_ROMFS_DIR}/build.txt" "ok, ${YATAIDON_BUILD_LABEL}\n")
