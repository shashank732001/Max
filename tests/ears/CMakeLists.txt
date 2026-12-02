# Test sources of maxears.  They are compiled into the single max_app_tests executable (tests/app/CMakeLists.txt).
set(MAX_EARS_TEST_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/test_fragments.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_ears.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_kws.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_echo.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_aec.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_dsp_aec.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_watchdog.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_speaker_veto.cpp
  PARENT_SCOPE)

# max_ears_tests: the maxears unit tests on their own (no app code), including the echo gate tests.
add_executable(max_ears_tests test_main.cpp test_fragments.cpp test_ears.cpp test_kws.cpp test_echo.cpp test_aec.cpp test_dsp_aec.cpp test_watchdog.cpp test_speaker_veto.cpp)
max_target(max_ears_tests)
target_include_directories(max_ears_tests SYSTEM PRIVATE ${TP}/doctest)
target_include_directories(max_ears_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(max_ears_tests PRIVATE maxears)
target_compile_definitions(max_ears_tests PRIVATE
  MAXCPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}" MAXCPP_BUILD_DIR="${CMAKE_BINARY_DIR}" MAX_MODELS_DIR="${MAX_MODELS_DIR}")
add_custom_command(TARGET max_ears_tests POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_ears_tests>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_ears_tests>)

# max_echo_trial: measurement of the echo layers on this laptop (tools\audio_echo_trial.ps1 drives it; see that script).
add_executable(max_echo_trial echo_trial.cpp)
max_target(max_echo_trial)
target_link_libraries(max_echo_trial PRIVATE maxears winmm)
target_compile_definitions(max_echo_trial PRIVATE MAX_MODELS_DIR="${MAX_MODELS_DIR}")
add_custom_command(TARGET max_echo_trial POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_echo_trial>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_echo_trial>)

# max_barge_trial: barge-in with the real speakers and microphone (tools\barge_trial.ps1 / see the header of barge_trial.cpp).
add_executable(max_barge_trial barge_trial.cpp)
max_target(max_barge_trial)
target_link_libraries(max_barge_trial PRIVATE maxears maxtts winmm)
target_compile_definitions(max_barge_trial PRIVATE MAX_MODELS_DIR="${MAX_MODELS_DIR}")
add_custom_command(TARGET max_barge_trial POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_barge_trial>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_barge_trial>)

# max_aec_replay: the echo canceller on a recording of the real loopback + microphone (max_barge_trial --dump).
add_executable(max_aec_replay aec_replay.cpp)
max_target(max_aec_replay)
target_link_libraries(max_aec_replay PRIVATE maxears)
target_compile_definitions(max_aec_replay PRIVATE MAX_MODELS_DIR="${MAX_MODELS_DIR}")
add_custom_command(TARGET max_aec_replay POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_aec_replay>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_aec_replay>)

# max_echo_rec: records the real microphone and speaker loopback while a WAV plays (the echo bench, tools\echo_bench.ps1).
add_executable(max_echo_rec echo_rec.cpp)
max_target(max_echo_rec)
target_link_libraries(max_echo_rec PRIVATE maxears winmm)
add_custom_command(TARGET max_echo_rec POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_echo_rec>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_echo_rec>)
