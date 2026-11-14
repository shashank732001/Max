# maxbargein: echo reference + barge-in detector (port of maxbot/bargein.py).  Owned by the voice agent.
add_library(maxbargein STATIC bargein.cpp)
max_target(maxbargein)
target_link_libraries(maxbargein PUBLIC maxcore)

add_executable(max_bargein_live max_bargein_live.cpp)
max_target(max_bargein_live)
target_link_libraries(max_bargein_live PRIVATE maxbargein maxtts maxaudio maxears)
target_compile_definitions(max_bargein_live PRIVATE MAX_MODELS_DIR="${MAX_MODELS_DIR}")
add_custom_command(TARGET max_bargein_live POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_bargein_live>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_bargein_live>)
