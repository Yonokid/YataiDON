if(WIN32)
  target_link_libraries(${PROJECT_NAME} PRIVATE
        opengl32
        gdi32
        winmm
        setupapi
        ole32
        avrt
        ksuser
        vorbisenc
        vorbis
        FLAC
        opus
        ogg
        mp3lame
        mpg123
        shlwapi
        bcrypt
        secur32
        ws2_32
        msvcrt
        dbghelp
        psapi
    )
  if(TARGET SDL3::SDL3-static)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3-static)
  elseif(TARGET SDL3::SDL3)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3)
  endif()
  if(MINGW)
    target_link_libraries(${PROJECT_NAME} PRIVATE stdc++exp)

    target_link_options(${PROJECT_NAME} PRIVATE
          -static
          -static-libgcc
          -static-libstdc++
      )
  endif()
  set_target_properties(${PROJECT_NAME} PROPERTIES
        LINK_FLAGS "-Wl,--allow-multiple-definition"
    )
elseif(IOS)
  include(${CMAKE_CURRENT_LIST_DIR}/ios.cmake)
elseif(APPLE)
  target_link_libraries(${PROJECT_NAME} PRIVATE
        "-framework CoreVideo"
        "-framework IOKit"
        "-framework Cocoa"
        "-framework GLUT"
        "-framework OpenGL"
        "-framework CoreAudio"
        "-framework AudioToolbox"
        "-framework AudioUnit"
        "-framework VideoToolbox"
        "-framework CoreFoundation"
        "-framework CoreMedia"
    )
  if(TARGET SDL3::SDL3-static)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3-static)
  elseif(TARGET SDL3::SDL3)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3)
  endif()
elseif(ANDROID)
  target_link_libraries(${PROJECT_NAME} PRIVATE
        log
        android
        EGL
        GLESv3
        z
        aaudio
        OpenSLES
        vorbis
        vorbisfile
        ogg
    )
  if(TARGET SDL3::SDL3-static)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3-static)
  elseif(TARGET SDL3::SDL3)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3)
  endif()
  target_compile_definitions(${PROJECT_NAME} PRIVATE PLATFORM_ANDROID)
  # FFmpeg's NEON code reads its tables directly, which a shared library allows only with -Bsymbolic
  target_link_options(${PROJECT_NAME} PRIVATE -Wl,-z,max-page-size=16384 -Wl,-Bsymbolic)
elseif(EMSCRIPTEN)
  set_target_properties(${PROJECT_NAME} PROPERTIES SUFFIX ".html" LINK_DEPENDS
    "${CMAKE_SOURCE_DIR}/platform/web/worklet_env.js;${CMAKE_SOURCE_DIR}/platform/web/persist.js;${CMAKE_SOURCE_DIR}/platform/web/replay.js;${CMAKE_SOURCE_DIR}/platform/web/shell.html")
  target_compile_definitions(${PROJECT_NAME} PRIVATE PLATFORM_WEB)
  if(TARGET SDL3::SDL3-static)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3-static)
  elseif(TARGET SDL3::SDL3)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3)
  endif()
  # catch blocks are dead code on wasm unless compiled with -fexceptions too
  target_compile_options(${PROJECT_NAME} PRIVATE -fexceptions)
  # A thread that finds no idle worker starts only once the main thread returns to the browser, so the page
  # hangs when the main thread waits for it. Some loaders use one thread per CPU thread, and two can overlap.
  target_link_options(${PROJECT_NAME} PRIVATE
    -sUSE_SDL=3
    -sAUDIO_WORKLET=1
    -sWASM_WORKERS=1
    -sFETCH=1
    -sMAX_WEBGL_VERSION=2
    -sALLOW_MEMORY_GROWTH=1
    "-sPTHREAD_POOL_SIZE=Math.max(32,2*navigator.hardwareConcurrency+8)"
    -sINITIAL_MEMORY=134217728
    $<$<CONFIG:Debug>:-sASSERTIONS=1>
    -sNO_DISABLE_EXCEPTION_CATCHING
    -lidbfs.js
    "SHELL:--pre-js ${CMAKE_SOURCE_DIR}/platform/web/worklet_env.js"
    "SHELL:--pre-js ${CMAKE_SOURCE_DIR}/platform/web/persist.js"
    "SHELL:--pre-js ${CMAKE_SOURCE_DIR}/platform/web/replay.js"
    "SHELL:--shell-file ${CMAKE_SOURCE_DIR}/platform/web/shell.html"
    -sFORCE_FILESYSTEM=1
  )
elseif(UNIX)
  target_link_libraries(${PROJECT_NAME} PRIVATE
        GL
        m
        pthread
        dl
        rt
        X11
        asound
    )
  if(TARGET SDL3::SDL3-static)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3-static)
  elseif(TARGET SDL3::SDL3)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL3::SDL3)
  endif()
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_BUILD_TYPE STREQUAL "Release" AND EXISTS "/usr/bin/ld.lld")
    target_link_options(${PROJECT_NAME} PRIVATE -fuse-ld=lld)
  elseif(EXISTS "/usr/bin/mold")
    target_link_options(${PROJECT_NAME} PRIVATE -fuse-ld=mold)
  endif()
  find_library(JACK_LIB jack)
  if(JACK_LIB)
    target_link_libraries(${PROJECT_NAME} PUBLIC ${JACK_LIB})
    target_compile_definitions(${PROJECT_NAME} PRIVATE HAVE_JACK)
  endif()
  find_library(PULSE_LIB pulse)
  if(PULSE_LIB)
    target_link_libraries(${PROJECT_NAME} PUBLIC ${PULSE_LIB})
    target_compile_definitions(${PROJECT_NAME} PRIVATE HAVE_PULSE)
  endif()
  target_compile_definitions(${PROJECT_NAME} PRIVATE SDL_MAIN_HANDLED)
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  if(ANDROID OR IOS OR EMSCRIPTEN)
    target_compile_options(${PROJECT_NAME} PRIVATE
            -O0
            -g
            $<$<CXX_COMPILER_ID:GNU>:-fmax-errors=0>
            -fno-omit-frame-pointer
        )
  elseif(NOT WIN32)
    target_compile_options(${PROJECT_NAME} PRIVATE
            -O0
            -g
            $<$<CXX_COMPILER_ID:GNU>:-fmax-errors=0>
            -fsanitize=address
            $<$<NOT:$<PLATFORM_ID:Darwin>>:-fsanitize=leak>
            -fsanitize=undefined
            -fno-omit-frame-pointer
        )
    target_link_options(${PROJECT_NAME} PRIVATE
            -fsanitize=address
            $<$<NOT:$<PLATFORM_ID:Darwin>>:-fsanitize=leak>
            -fsanitize=undefined
        )
    message(STATUS "AddressSanitizer enabled for Debug build")
  else()
    target_compile_options(${PROJECT_NAME} PRIVATE
            -O0
            -g
            -gdwarf-4
            $<$<CXX_COMPILER_ID:GNU>:-fmax-errors=0>
            -fno-omit-frame-pointer
        )
  endif()
elseif(CMAKE_BUILD_TYPE STREQUAL "Profiling")
  target_compile_options(${PROJECT_NAME} PRIVATE
        -O2
        -g
        -fno-omit-frame-pointer
        -DNDEBUG
    )
  message(STATUS "Profiler build")
else()
  if(WIN32)
    target_compile_options(${PROJECT_NAME} PRIVATE
          -O2
          -march=x86-64
          -DNDEBUG
          -flto=auto
      )
    target_link_options(${PROJECT_NAME} PRIVATE -flto=auto)
  elseif(IOS)
    target_compile_options(${PROJECT_NAME} PRIVATE -O2 -DNDEBUG -flto=thin)
    target_link_options(${PROJECT_NAME} PRIVATE -flto=thin)
  elseif(APPLE)
    target_compile_options(${PROJECT_NAME} PRIVATE
          -O2
          -DNDEBUG
          -flto=auto
      )
  elseif(ANDROID)
    target_compile_options(${PROJECT_NAME} PRIVATE
          -O2
          -DNDEBUG
          -flto=thin
      )
    target_link_options(${PROJECT_NAME} PRIVATE -flto=thin)
  elseif(EMSCRIPTEN)
    target_compile_options(${PROJECT_NAME} PRIVATE
          -O2
          -DNDEBUG
      )
  else()
    target_compile_options(${PROJECT_NAME} PRIVATE
          -O2
          -march=x86-64
          -DNDEBUG
          $<IF:$<CXX_COMPILER_ID:Clang>,-flto=thin,-flto=auto>
      )
    target_link_options(${PROJECT_NAME} PRIVATE $<IF:$<CXX_COMPILER_ID:Clang>,-flto=thin,-flto=auto>)
  endif()
endif()

if(YATAIDON_USE_SDL2)
  target_compile_definitions(${PROJECT_NAME} PRIVATE YATAIDON_USE_SDL2=1)
  target_link_libraries(${PROJECT_NAME} PRIVATE SDL2::SDL2)
endif()
