# maxears: microphone layer, wake + listen composition, barge-in monitor (port of maxbot/ears.py).  Owned by the app agent.
add_library(maxears STATIC mic.cpp fragments.cpp ears.cpp factory.cpp echo.cpp)
max_target(maxears)
target_link_libraries(maxears PUBLIC maxaudio maxwake maxbargein maxcore ole32 avrt)
target_compile_definitions(maxears PRIVATE MAX_PY_DIR="${MAX_PY_DIR}")
