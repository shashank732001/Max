# maxears: microphone layer, wake + listen composition, barge-in monitor (port of maxbot/ears.py).  Owned by the app agent.
add_library(maxears STATIC mic.cpp fragments.cpp ears.cpp factory.cpp echo.cpp aec.cpp near_end.cpp dsp_aec.cpp speaker_veto.cpp)
max_target(maxears)
target_link_libraries(maxears PUBLIC maxaudio maxwake maxbargein maxcore ole32 avrt wmcodecdspuuid strmiids dmoguids msdmo propsys)

# max_echo_probe: measures speaker-echo reduction of the Windows capture categories, the Voice Capture DSP and EchoCanceller (docs/ECHO_NOISE_PLAN.md).
add_executable(max_echo_probe ${CMAKE_SOURCE_DIR}/src/apps/max_echo_probe.cpp)
max_target(max_echo_probe)
target_link_libraries(max_echo_probe PRIVATE maxears wmcodecdspuuid strmiids dmoguids msdmo propsys)
