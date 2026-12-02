add_executable(max_oww_tests test_oww.cpp)
max_target(max_oww_tests)
target_include_directories(max_oww_tests SYSTEM PRIVATE ${TP}/doctest)
target_link_libraries(max_oww_tests PRIVATE maxoww)
target_compile_definitions(max_oww_tests PRIVATE MAXCPP_BUILD_DIR="${CMAKE_BINARY_DIR}")
add_custom_command(TARGET max_oww_tests POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:max_oww_tests>)
add_test(NAME max_oww_tests COMMAND max_oww_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
