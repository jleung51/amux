add_executable(fake_acp_agent fake_agent/fake_acp_agent.cpp)
target_link_libraries(fake_acp_agent PRIVATE nlohmann_json::nlohmann_json)

add_executable(amux_unit_tests
  unit/wire_test.cpp
  unit/ring_test.cpp
  unit/acp_test.cpp
  unit/terminal_test.cpp
  unit/store_test.cpp)
target_link_libraries(amux_unit_tests PRIVATE amux_core amux_shim GTest::gtest_main)
include(GoogleTest)
gtest_discover_tests(amux_unit_tests)

add_test(NAME integration.restart_survival
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/integration/restart_survival.sh $<TARGET_FILE:amux> $<TARGET_FILE:fake_acp_agent>)
set_tests_properties(integration.restart_survival PROPERTIES TIMEOUT 120)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME integration.tui_smoke
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/tui_smoke.py
            $<TARGET_FILE:amux> $<TARGET_FILE:fake_acp_agent>)
  # Exit code 77 means pyte (the Python terminal emulator) is not installed.
  set_tests_properties(integration.tui_smoke PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
endif()
