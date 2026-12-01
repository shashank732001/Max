# max_gui_tests: unit tests of the MaxApp logic (no display): state mapping, queue, command line, secret wiping, the
# single-instance mutex and Start with Windows (shortcut written to a temp folder only).
add_executable(max_gui_tests test_main.cpp test_logic.cpp test_autostart.cpp test_palette.cpp)
max_target(max_gui_tests)
target_include_directories(max_gui_tests SYSTEM PRIVATE ${TP}/doctest)
target_link_libraries(max_gui_tests PRIVATE maxgui_logic)
add_test(NAME max_gui_tests COMMAND max_gui_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
