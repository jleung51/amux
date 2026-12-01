# Dependencies resolve through vcpkg (manifest mode) when the vcpkg toolchain is
# active, and through distribution packages otherwise (the "system-*" presets).
find_package(nlohmann_json CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(SQLiteCpp CONFIG REQUIRED)
find_package(CLI11 CONFIG REQUIRED)

find_package(asio CONFIG QUIET)
if(NOT TARGET asio::asio)
  find_path(ASIO_INCLUDE_DIR asio.hpp REQUIRED)
  add_library(asio::asio INTERFACE IMPORTED)
  set_target_properties(asio::asio PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${ASIO_INCLUDE_DIR}")
endif()
add_library(amux_asio INTERFACE)
target_link_libraries(amux_asio INTERFACE asio::asio)
target_compile_definitions(amux_asio INTERFACE ASIO_STANDALONE ASIO_NO_DEPRECATED)

# libvterm is vendored with a fix for an infinite loop; see third_party/libvterm.
add_subdirectory(${PROJECT_SOURCE_DIR}/third_party/libvterm ${PROJECT_BINARY_DIR}/third_party/libvterm)
add_library(amux_vterm ALIAS vterm)

if(AMUX_BUILD_TESTS)
  find_package(GTest CONFIG QUIET)
  if(NOT TARGET GTest::gtest_main)
    find_package(GTest REQUIRED)
  endif()
endif()
