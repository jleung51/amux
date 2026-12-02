# Warnings, hardening flags and sanitizers applied to every amux target.
add_library(amux_options INTERFACE)
target_compile_options(amux_options INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion
  -Wnon-virtual-dtor -Wold-style-cast -Wcast-align
  $<$<CXX_COMPILER_ID:Clang>:-Wnull-dereference>  # GCC reports false positives inside Asio
  -Wdouble-promotion -Wformat=2 -Wimplicit-fallthrough)
if(AMUX_WERROR)
  target_compile_options(amux_options INTERFACE -Werror)
endif()

# Hardening (design doc, "C++ engineering practices").
target_compile_options(amux_options INTERFACE
  -fstack-protector-strong -fstack-clash-protection
  $<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3>)
target_compile_definitions(amux_options INTERFACE _GLIBCXX_ASSERTIONS)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  target_compile_options(amux_options INTERFACE -fcf-protection=full)
endif()
target_link_options(amux_options INTERFACE -Wl,-z,relro,-z,now -Wl,-z,noexecstack)
# Position-independent executables in both cases. A static build uses
# -static-pie alone: adding -static makes GCC pick the non-PIE crtbeginT.o.
target_compile_options(amux_options INTERFACE -fPIE)
if(NOT AMUX_STATIC)
  target_link_options(amux_options INTERFACE -pie)
else()
  target_link_options(amux_options INTERFACE -static-pie)
endif()

if(AMUX_SANITIZE)
  target_compile_options(amux_options INTERFACE -fsanitize=${AMUX_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  target_link_options(amux_options INTERFACE -fsanitize=${AMUX_SANITIZE})
endif()
