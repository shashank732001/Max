# max_e2e: TEST-ONLY end-to-end driver for computer control (real Claude CLI, real gate, real desktop tools, scripted speech).
# EXCLUDE_FROM_ALL: never built by the default build; build it with tools\e2e_build.bat (target max_e2e).  It is not part of
# max.exe / MaxApp.exe and no installer or script copies it anywhere.
add_executable(max_e2e EXCLUDE_FROM_ALL max_e2e.cpp)
max_target(max_e2e)
target_link_libraries(max_e2e PRIVATE maxapp)
target_compile_definitions(max_e2e PRIVATE MAX_MODELS_DIR="${MAX_MODELS_DIR}")
add_custom_command(TARGET max_e2e POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_e2e>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max_e2e>)
