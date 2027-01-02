# Some of the pinned libraries still declare a CMake older than the oldest one CMake 4 accepts.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_CPACK OFF CACHE BOOL "" FORCE)
set(ENABLE_EXTERNAL_LIBS OFF CACHE BOOL "" FORCE)
set(ENABLE_MPEG OFF CACHE BOOL "" FORCE)
set(LIBSAMPLERATE_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LIBSAMPLERATE_INSTALL OFF CACHE BOOL "" FORCE)
set(CPU_CLIPS_POSITIVE FALSE CACHE BOOL "" FORCE)
set(CPU_CLIPS_NEGATIVE FALSE CACHE BOOL "" FORCE)
# The game uses only SRC_SINC_FASTEST and SRC_LINEAR; the better converters' tables would cost 1.45 MB of heap.
set(LIBSAMPLERATE_ENABLE_SINC_BEST_CONVERTER OFF CACHE BOOL "" FORCE)
set(LIBSAMPLERATE_ENABLE_SINC_MEDIUM_CONVERTER OFF CACHE BOOL "" FORCE)
add_subdirectory(${vendor}/libsamplerate ${CMAKE_BINARY_DIR}/deps/samplerate EXCLUDE_FROM_ALL)
add_subdirectory(${vendor}/libsndfile ${CMAKE_BINARY_DIR}/deps/sndfile EXCLUDE_FROM_ALL)
# int32_t is long on this target and libsndfile's ALAC code mixes it with int: same size, different name.
target_compile_options(sndfile PRIVATE -Wno-incompatible-pointer-types)
add_subdirectory(${vendor}/miniz ${CMAKE_BINARY_DIR}/deps/miniz EXCLUDE_FROM_ALL)
set(ENABLE_INTERNAL_QUEUE_H ON)
set(ENABLE_TESTS OFF)
add_subdirectory(${vendor}/libebur128 ${CMAKE_BINARY_DIR}/deps/ebur128 EXCLUDE_FROM_ALL)
target_include_directories(ebur128 INTERFACE "${vendor}/libebur128/ebur128")

file(GLOB lua_sources ${vendor}/lua/src/*.c)
list(FILTER lua_sources EXCLUDE REGEX "/lua(c)?\\.c$")
add_library(yataidon_lua STATIC ${lua_sources} lua/lua_numbers.c)
# Keep each opcode's computed-goto dispatch separate for branch prediction.
set_property(SOURCE ${vendor}/lua/src/lvm.c APPEND PROPERTY
             COMPILE_OPTIONS "$<$<CONFIG:Release>:-fno-crossjumping>")
set_property(SOURCE ${vendor}/lua/src/lobject.c APPEND PROPERTY
             COMPILE_DEFINITIONS "snprintf=yataidon_3ds_lua_snprintf")
target_include_directories(yataidon_lua PUBLIC ${vendor}/lua/src)
foreach(header lua.h lauxlib.h lualib.h lua.hpp luaconf.h)
  file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/generated/lua/${header}"
       CONTENT "#ifdef __cplusplus\n#include <climits>\n#endif\n#include \"${vendor}/lua/src/${header}\"\n")
endforeach()

add_library(yataidon_sqlite STATIC ${vendor}/sqlite/sqlite3.c)
target_include_directories(yataidon_sqlite PUBLIC ${vendor}/sqlite PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/files)
target_compile_definitions(yataidon_sqlite PRIVATE SQLITE_THREADSAFE=1 SQLITE_CUSTOM_INCLUDE=sqlite-config.h)

add_library(yataidon_qrcodegen STATIC ${vendor}/qrcodegen/cpp/qrcodegen.cpp)
target_include_directories(yataidon_qrcodegen PUBLIC ${vendor}/qrcodegen/cpp)

# Only for input and events: the port draws and plays sound itself.
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_JOYSTICK ON CACHE BOOL "" FORCE)
foreach(feature AUDIO VIDEO GPU RENDER CAMERA HAPTIC HIDAPI POWER SENSOR DIALOG TRAY)
  set(SDL_${feature} OFF CACHE BOOL "" FORCE)
endforeach()
add_subdirectory("${vendor}/SDL" "${CMAKE_BINARY_DIR}/deps/sdl" EXCLUDE_FROM_ALL)
