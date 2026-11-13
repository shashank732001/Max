# max_tts_tests: unit tests for maxtts and maxbargein (no network, speakers or microphone).  Owned by the voice agent.
add_executable(max_tts_tests
  test_main.cpp test_tts_util.cpp test_voice.cpp test_winhttp.cpp ../bargein/test_bargein.cpp)
max_target(max_tts_tests)
target_include_directories(max_tts_tests SYSTEM PRIVATE ${TP}/doctest)
target_include_directories(max_tts_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(max_tts_tests PRIVATE maxtts maxbargein maxaudio ws2_32)
target_compile_definitions(max_tts_tests PRIVATE
  MAXCPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}" MAXCPP_BUILD_DIR="${CMAKE_BINARY_DIR}" MAX_MODELS_DIR="${MAX_MODELS_DIR}")
add_custom_command(TARGET max_tts_tests POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_tts_tests>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_tts_tests>)
enable_testing()
add_test(NAME max_tts_tests COMMAND max_tts_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
