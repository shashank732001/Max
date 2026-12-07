# max_app_tests: unit tests of maxears and maxapp (state machine with fakes, GateAuthorizer against the fake CLI,
# setup prompts, build switch).  The maxears test sources come from tests/ears (MAX_EARS_TEST_SOURCES).
add_executable(max_app_tests
  test_main.cpp test_commands.cpp test_local_intents.cpp test_app.cpp test_speculative.cpp test_continuation.cpp test_gate_authorizer.cpp test_setup.cpp test_wiring.cpp test_remember.cpp test_duck.cpp test_media_session.cpp test_watch.cpp test_reminders.cpp test_screen_share.cpp test_phone_bridge.cpp test_phone_remote_desk.cpp test_phone_remote_fps.cpp
  ${MAX_EARS_TEST_SOURCES})
max_target(max_app_tests)
add_dependencies(max_app_tests max_fake_claude)
target_include_directories(max_app_tests SYSTEM PRIVATE ${TP}/doctest)
target_include_directories(max_app_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(max_app_tests PRIVATE maxapp)
target_compile_definitions(max_app_tests PRIVATE
  MAXCPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}" MAXCPP_BUILD_DIR="${CMAKE_BINARY_DIR}" MAX_MODELS_DIR="${MAX_MODELS_DIR}"
  FAKE_CLAUDE_PATH="$<TARGET_FILE:max_fake_claude>")
add_custom_command(TARGET max_app_tests POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_app_tests>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_app_tests>)
add_test(NAME max_app_tests COMMAND max_app_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
