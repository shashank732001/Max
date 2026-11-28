# Memory tests are compiled into max_brain_tests (defined in tests/brain).
target_sources(max_brain_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/test_memory.cpp ${CMAKE_CURRENT_SOURCE_DIR}/test_pin.cpp)
