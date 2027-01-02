set(YATAIDON_CA_BUNDLE "romfs:/cacert.pem")
include("${game_root}/platform/network.cmake")
file(COPY "${game_root}/platform/android/app/src/main/assets/cacert.pem" DESTINATION "${CMAKE_BINARY_DIR}/romfs")

function(yataidon_switch_enable_network target)
  yataidon_enable_network(${target})
  target_sources(${target} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/network.c")
  target_link_options(${target} PRIVATE "-Wl,--wrap=_ZNSt13random_device9_M_getvalEv")
endfunction()
