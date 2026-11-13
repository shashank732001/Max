# maxapp: the orchestrator (port of maxbot/app.py), GateAuthorizer, setup/unlock prompts, --check and max.exe.
# Owned by the app agent.
add_library(maxapp STATIC
  commands.cpp app.cpp setup.cpp remember.cpp gate_authorizer.cpp ui_hook.cpp computer_control.cpp adapters.cpp runner.cpp checks.cpp)
max_target(maxapp)
target_include_directories(maxapp PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(maxapp PUBLIC maxears maxtts maxbrain maxmemory maxgate maxdesktop maxbargein maxaudio maxvault maxcore)
target_compile_definitions(maxapp PRIVATE MAX_PY_DIR="${MAX_PY_DIR}")

add_executable(max max_main.cpp)
max_target(max)
target_link_libraries(max PRIVATE maxapp)
set_target_properties(max PROPERTIES OUTPUT_NAME max)
target_compile_definitions(max PRIVATE MAX_PY_DIR="${MAX_PY_DIR}")
add_custom_command(TARGET max POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:max>)
