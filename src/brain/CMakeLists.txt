# maxbrain: Claude Code CLI driver (speech splitter, process, control protocol, brain).
add_library(maxbrain STATIC
  speech.cpp persona.cpp messages.cpp authorizer.cpp tools.cpp process.cpp session.cpp brain.cpp)
max_target(maxbrain)
target_link_libraries(maxbrain PUBLIC maxmemory psapi)

# Console chat with the Claude CLI (throwaway memory vault; DenyAll / memory-tools-only authorizer).
add_executable(max_chat max_chat.cpp)
max_target(max_chat)
target_link_libraries(max_chat PRIVATE maxbrain)
target_compile_definitions(max_chat PRIVATE MAX_PY_DIR="${MAX_PY_DIR}")
