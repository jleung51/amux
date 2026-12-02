# libvterm 0.3.3 (MIT), vendored from https://launchpad.net/libvterm with one
# patch: src/state.c ignores REP (CSI b) when there is no previous glyph,
# which otherwise loops forever (found by fuzz/terminal_fuzz.cpp).
file(GLOB VTERM_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
add_library(vterm STATIC ${VTERM_SOURCES})
target_include_directories(vterm SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(vterm PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(vterm PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
if(AMUX_SANITIZE)
  target_compile_options(vterm PRIVATE -fsanitize=${AMUX_SANITIZE} -fno-omit-frame-pointer)
endif()
if(AMUX_BUILD_FUZZERS)
  target_compile_options(vterm PRIVATE -fsanitize=fuzzer-no-link)
endif()
