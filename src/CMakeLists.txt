# The shim is built without exceptions or RTTI and links nothing but libc
# (design doc, "Shim restrictions").
add_library(amux_shim STATIC shim/shim.cpp)
target_include_directories(amux_shim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(amux_shim PRIVATE -fno-exceptions -fno-rtti)
target_link_libraries(amux_shim PRIVATE amux_options)

add_library(amux_core STATIC
  common/paths.cpp
  store/store.cpp
  term/terminal.cpp
  acp/acp.cpp
  host/shim_launcher.cpp
  daemon/daemon.cpp
  cli/client.cpp
  cli/support.cpp)
target_include_directories(amux_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(amux_core
  PUBLIC amux_options amux_asio nlohmann_json::nlohmann_json SQLiteCpp spdlog::spdlog amux_vterm)

add_library(amux_tui STATIC tui/tui.cpp)
target_link_libraries(amux_tui PUBLIC amux_core PRIVATE ftxui::component ftxui::dom ftxui::screen)

add_executable(amux cli/main.cpp)
target_link_libraries(amux PRIVATE amux_core amux_tui amux_shim CLI11::CLI11)
install(TARGETS amux RUNTIME DESTINATION bin)
