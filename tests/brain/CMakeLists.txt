# max_brain_tests: unit tests for maxmemory and maxbrain (own executable, separate from the shared max_tests).
# max_fake_claude is the scripted stand-in for claude.exe used by the offline protocol tests.
add_executable(max_fake_claude fake_claude.cpp)
max_target(max_fake_claude)
target_link_libraries(max_fake_claude PRIVATE shell32)

add_executable(max_brain_tests test_main.cpp test_speech.cpp test_brain.cpp test_router.cpp)
max_target(max_brain_tests)
add_dependencies(max_brain_tests max_fake_claude)
target_include_directories(max_brain_tests SYSTEM PRIVATE ${TP}/doctest)
target_include_directories(max_brain_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(max_brain_tests PRIVATE maxbrain maxmemory)
target_compile_definitions(max_brain_tests PRIVATE
  MAXCPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}" MAXCPP_BUILD_DIR="${CMAKE_BINARY_DIR}" MAX_MODELS_DIR="${MAX_MODELS_DIR}"
  FAKE_CLAUDE_PATH="$<TARGET_FILE:max_fake_claude>")
