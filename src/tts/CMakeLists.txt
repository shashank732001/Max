# maxtts: ElevenLabs streaming TTS + SAPI fallback (port of maxbot/tts.py).  Owned by the voice agent.
add_library(maxtts STATIC
  tts_util.cpp voice.cpp audio_out.cpp sapi_voice.cpp winhttp_transport.cpp)
max_target(maxtts)
target_link_libraries(maxtts PUBLIC maxbargein maxaudio maxcore winhttp sapi bcrypt ole32 oleaut32 uuid)

add_executable(max_say max_say.cpp)
max_target(max_say)
target_link_libraries(max_say PRIVATE maxtts)
foreach(tgt max_say)
  add_custom_command(TARGET ${tgt} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:${tgt}>
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:${tgt}>)
endforeach()
