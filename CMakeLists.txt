cmake_minimum_required(VERSION 3.24)
project(max_cpp VERSION 0.1.0 LANGUAGES C CXX)

if(NOT MSVC)
  message(FATAL_ERROR "max-cpp targets MSVC x64 on Windows 11 only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
# Static CRT everywhere (no vcruntime DLL needed on the target machine).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Where tests and development tools look for the speech models when MAX_MODELS_DIR (environment) is not set and there is no models folder next to the exe.
# The shipped executables (max.exe, MaxApp.exe) do not use this: they read <config root>models.
set(MAX_MODELS_DIR "${CMAKE_SOURCE_DIR}/dist/Max/models" CACHE PATH "Models folder for tests and tools (Moonshine folders + silero_vad_v6.onnx); see tools/fetch_models.ps1")

set(TP ${CMAKE_SOURCE_DIR}/third_party)
set(ORT_DIR ${TP}/onnxruntime/onnxruntime-win-x64-1.28.2)
set(SHERPA_DIR ${TP}/sherpa-onnx/sherpa-onnx-v2.0.1-win-x64-shared-MT-Release-no-tts)
foreach(p ${ORT_DIR} ${SHERPA_DIR} ${TP}/include/nlohmann/json.hpp ${TP}/doctest/doctest/doctest.h)
  if(NOT EXISTS ${p})
    message(FATAL_ERROR "Missing ${p}: run third_party\\fetch.ps1 (build.bat does it for you)")
  endif()
endforeach()

# ---------------------------------------------------------------- vendored C libraries (not subject to /WX)
set(A2 ${TP}/argon2/phc-winner-argon2-20190702)
add_library(argon2 STATIC
  ${A2}/src/argon2.c ${A2}/src/core.c ${A2}/src/blake2/blake2b.c ${A2}/src/thread.c ${A2}/src/ref.c ${A2}/src/encoding.c)
target_include_directories(argon2 PUBLIC ${A2}/include PRIVATE ${A2}/src)
target_compile_options(argon2 PRIVATE /W2 /wd4244 /wd4267)

add_library(miniz STATIC ${TP}/miniz/miniz.c)
target_include_directories(miniz PUBLIC ${TP}/miniz)
target_compile_definitions(miniz PRIVATE MINIZ_NO_ARCHIVE_APIS _CRT_SECURE_NO_WARNINGS)
target_compile_options(miniz PRIVATE /W2 /wd4244 /wd4267)

# ---------------------------------------------------------------- our code: /W4 /WX
function(max_target tgt)
  target_compile_options(${tgt} PRIVATE /W4 /WX /permissive- /utf-8 /EHsc /Zc:__cplusplus)
  target_compile_definitions(${tgt} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
  target_include_directories(${tgt} SYSTEM PRIVATE ${TP}/include)
  target_include_directories(${tgt} PRIVATE ${CMAKE_SOURCE_DIR}/src)
endfunction()

add_library(maxcore STATIC src/core/util.cpp src/core/scrub.cpp src/core/log.cpp src/core/wake_log.cpp src/core/config.cpp src/core/text.cpp)
max_target(maxcore)
target_include_directories(maxcore PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_include_directories(maxcore SYSTEM PUBLIC ${TP}/include)
target_link_libraries(maxcore PUBLIC shell32 ole32 advapi32)

add_library(maxvault STATIC src/vault/crypto.cpp src/vault/vault.cpp)
max_target(maxvault)
target_link_libraries(maxvault PUBLIC maxcore argon2 miniz bcrypt crypt32 normaliz)

add_library(maxwake STATIC src/wake/wake.cpp src/wake/kws_policy.cpp)
max_target(maxwake)
target_link_libraries(maxwake PUBLIC maxcore)

add_library(maxaudio STATIC
  src/audio/resampler.cpp src/audio/wav.cpp src/audio/wasapi.cpp src/audio/capture.cpp src/audio/playback.cpp
  src/audio/vad.cpp src/audio/segmenter.cpp src/audio/clip.cpp src/audio/stt.cpp src/audio/kws.cpp src/audio/duck.cpp src/audio/media_session.cpp)
max_target(maxaudio)
target_include_directories(maxaudio SYSTEM PUBLIC ${ORT_DIR}/include ${SHERPA_DIR}/include)
target_link_libraries(maxaudio PUBLIC maxcore maxwake ${ORT_DIR}/lib/onnxruntime.lib
  ${SHERPA_DIR}/lib/sherpa-onnx-c-api.lib ole32 oleaut32 uuid avrt psapi windowsapp)

# ---------------------------------------------------------------- programs
add_executable(max_listen src/apps/max_listen.cpp)
max_target(max_listen)
target_link_libraries(max_listen PRIVATE maxaudio)
target_compile_definitions(max_listen PRIVATE MAX_MODELS_DIR="${MAX_MODELS_DIR}")

add_executable(max_duck_probe src/apps/max_duck_probe.cpp)
max_target(max_duck_probe)
target_link_libraries(max_duck_probe PRIVATE maxaudio)

add_executable(max_vault_tool src/apps/max_vault_tool.cpp)
max_target(max_vault_tool)
target_link_libraries(max_vault_tool PRIVATE maxvault)

add_executable(max_wake_check src/apps/max_wake_check.cpp)
max_target(max_wake_check)
target_link_libraries(max_wake_check PRIVATE maxwake)

add_executable(max_stt_eval src/apps/max_stt_eval.cpp)
max_target(max_stt_eval)
target_link_libraries(max_stt_eval PRIVATE maxaudio)
target_compile_definitions(max_stt_eval PRIVATE MAX_MODELS_DIR="${MAX_MODELS_DIR}")

add_executable(max_wake_bench src/apps/max_wake_bench.cpp)
max_target(max_wake_bench)
target_link_libraries(max_wake_bench PRIVATE maxaudio maxears)
target_compile_definitions(max_wake_bench PRIVATE MAX_MODELS_DIR="${MAX_MODELS_DIR}" MAXCPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# ---------------------------------------------------------------- tests
add_executable(max_tests
  tests/test_main.cpp tests/test_core.cpp tests/test_vault.cpp tests/test_wake.cpp tests/test_audio.cpp)
max_target(max_tests)
target_include_directories(max_tests SYSTEM PRIVATE ${TP}/doctest)
target_link_libraries(max_tests PRIVATE maxvault maxwake maxaudio)
target_compile_definitions(max_tests PRIVATE
  MAXCPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}" MAXCPP_BUILD_DIR="${CMAKE_BINARY_DIR}" MAX_MODELS_DIR="${MAX_MODELS_DIR}")

# Runtime DLLs next to the executables (copies of the pinned, hash-verified official binaries).
foreach(tgt max_listen max_tests max_stt_eval max_wake_bench)
  add_custom_command(TARGET ${tgt} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:${tgt}>
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:${tgt}>)
endforeach()

add_subdirectory(src/bargein)
add_subdirectory(src/tts)
add_subdirectory(tests/tts)
add_subdirectory(src/memory)
add_subdirectory(src/brain)
add_subdirectory(tests/brain)
add_subdirectory(tests/memory)

add_subdirectory(third_party/pcre2)
add_subdirectory(src/gate)
add_subdirectory(tests/gate)

add_subdirectory(src/desktop)
add_subdirectory(tests/desktop)

add_subdirectory(src/ears)
add_subdirectory(src/ask)
add_subdirectory(src/app)
add_subdirectory(tests/ears)
add_subdirectory(tests/ask)
add_subdirectory(tests/app)
add_subdirectory(tests/e2e EXCLUDE_FROM_ALL)

add_subdirectory(src/gui)
add_subdirectory(tests/gui)

enable_testing()
add_test(NAME max_tests COMMAND max_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# ---------------------------------------------------------------- openWakeWord runtime (standalone; not wired into ears yet)
add_library(maxoww STATIC src/wake/oww.cpp src/wake/oww_policy.cpp)
max_target(maxoww)
target_include_directories(maxoww SYSTEM PUBLIC ${ORT_DIR}/include)
target_link_libraries(maxoww PUBLIC maxcore ${ORT_DIR}/lib/onnxruntime.lib)
add_executable(max_oww_probe src/apps/max_oww_probe.cpp)
max_target(max_oww_probe)
target_link_libraries(max_oww_probe PRIVATE maxoww maxaudio)
add_subdirectory(tests/wake_oww)
