# Online services for the console builds: mbedTLS, curl (WebSockets) and cpr.
# Needs game_root, vendor and YATAIDON_CA_BUNDLE (the certificates' path on the console). The platform
# supplies mbedtls_hardware_poll() and mbedtls_ms_time().
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_USER_CONFIG_FILE "${CMAKE_CURRENT_LIST_DIR}/mbedtls-config.h" CACHE FILEPATH "" FORCE)
add_subdirectory("${vendor}/mbedtls-3.6.8" "${CMAKE_BINARY_DIR}/deps/mbedtls" EXCLUDE_FROM_ALL)

set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_LIBCURL_DOCS OFF CACHE BOOL "" FORCE)
set(BUILD_MISC_DOCS OFF CACHE BOOL "" FORCE)
set(ENABLE_CURL_MANUAL OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
set(CURL_USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(CURL_USE_OPENSSL OFF CACHE BOOL "" FORCE)
set(MBEDTLS_INCLUDE_DIR "${vendor}/mbedtls-3.6.8/include" CACHE PATH "" FORCE)
set(MBEDTLS_LIBRARY mbedtls CACHE STRING "" FORCE)
set(MBEDX509_LIBRARY mbedx509 CACHE STRING "" FORCE)
set(MBEDCRYPTO_LIBRARY mbedcrypto CACHE STRING "" FORCE)
foreach(feature CURL_USE_LIBPSL CURL_USE_LIBSSH2 CURL_BROTLI CURL_ZSTD USE_NGHTTP2 USE_LIBIDN2
    ENABLE_UNIX_SOCKETS ENABLE_IPV6)
  set(${feature} OFF CACHE BOOL "" FORCE)
endforeach()
foreach(feature DICT FILE FTP GOPHER IMAP LDAP LDAPS MQTT POP3 RTSP SMTP TELNET TFTP SOCKETPAIR)
  set(CURL_DISABLE_${feature} ON CACHE BOOL "" FORCE)
endforeach()
# Declared by newlib, missing from its library.
set(HAVE_BASENAME OFF CACHE INTERNAL "")
set(ENABLE_WEBSOCKETS ON CACHE BOOL "" FORCE)
set(CURL_CA_BUNDLE "${YATAIDON_CA_BUNDLE}" CACHE STRING "" FORCE)
set(CURL_CA_PATH "none" CACHE STRING "" FORCE)
add_subdirectory("${vendor}/curl-8.21.0" "${CMAKE_BINARY_DIR}/deps/curl" EXCLUDE_FROM_ALL)

file(STRINGS "${vendor}/cpr/CMakeLists.txt" _cpr_project REGEX "^project\\(cpr VERSION")
string(REGEX MATCH "([0-9]+)\\.([0-9]+)\\.([0-9]+)" cpr_VERSION "${_cpr_project}")
set(cpr_VERSION_MAJOR ${CMAKE_MATCH_1})
set(cpr_VERSION_MINOR ${CMAKE_MATCH_2})
set(cpr_VERSION_PATCH ${CMAKE_MATCH_3})
math(EXPR cpr_VERSION_NUM "${cpr_VERSION_MAJOR} * 0x10000 + ${cpr_VERSION_MINOR} * 0x100 + ${cpr_VERSION_PATCH}"
  OUTPUT_FORMAT HEXADECIMAL)
configure_file("${vendor}/cpr/cmake/cprver.h.in" "${CMAKE_BINARY_DIR}/generated/cpr/cprver.h")
file(GLOB _cpr_sources "${vendor}/cpr/cpr/*.cpp")
add_library(cpr STATIC ${_cpr_sources})
target_include_directories(cpr PUBLIC "${vendor}/cpr/include" "${CMAKE_BINARY_DIR}/generated")
target_compile_definitions(cpr PUBLIC _DEFAULT_SOURCE)
target_link_libraries(cpr PUBLIC CURL::libcurl)

set(NETWORK_URL "$ENV{NETWORK_URL}" CACHE STRING "Base URL of the server backend")
set(NETWORK_AUTH_KEY "$ENV{NETWORK_AUTH_KEY}" CACHE STRING "Key that signs requests to the server backend")

file(STRINGS "${game_root}/CMakeLists.txt" _root_project REGEX "^project\\(YataiDON VERSION")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" YATAIDON_CLIENT_VERSION "${_root_project}")

function(yataidon_enable_network target)
  target_sources(${target} PRIVATE "${game_root}/src/libs/network/http_cpr.cpp")
  # devkitPro's include directory, added by the media libraries, holds an older curl.
  target_include_directories(${target} BEFORE PRIVATE "${vendor}/curl-8.21.0/include")
  target_compile_definitions(${target} PRIVATE YATAIDON_HAS_HTTP)
  target_link_libraries(${target} PRIVATE cpr)
  if(NETWORK_URL AND NETWORK_AUTH_KEY)
    target_compile_definitions(${target} PRIVATE NETWORK_URL="${NETWORK_URL}"
      NETWORK_AUTH_KEY="${NETWORK_AUTH_KEY}" CLIENT_VERSION="${YATAIDON_CLIENT_VERSION}")
  else()
    message(STATUS "Online services disabled: set NETWORK_URL and NETWORK_AUTH_KEY to enable")
  endif()
endfunction()
