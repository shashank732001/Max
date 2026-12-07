# max_desktop_tests: fixtures-based parity tests (Python-made JSON) with a fake backend, plus opt-in live checks
# (set MAX_DESKTOP_LIVE=1; they launch and close their own Notepad).
add_executable(max_desktop_tests test_main.cpp test_parity.cpp test_live.cpp test_ui.cpp test_ui_live.cpp test_sysinfo.cpp test_remote.cpp)
max_target(max_desktop_tests)
target_include_directories(max_desktop_tests SYSTEM PRIVATE ${TP}/doctest)
target_link_libraries(max_desktop_tests PRIVATE maxdesktop)
target_compile_definitions(max_desktop_tests PRIVATE MAXCPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
