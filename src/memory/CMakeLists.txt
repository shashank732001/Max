# maxmemory: port of maxbot/memory.py on top of maxvault.  Owned by the brain/memory work.
add_library(maxmemory STATIC memory.cpp memory_script.cpp)
max_target(maxmemory)
target_link_libraries(maxmemory PUBLIC maxvault)

# Scripted driver used by tools/brain_memory_crosscheck.py to prove two-way parity with the Python memory.py.
add_executable(max_memory_tool memory_tool.cpp)
max_target(max_memory_tool)
target_link_libraries(max_memory_tool PRIVATE maxmemory)
