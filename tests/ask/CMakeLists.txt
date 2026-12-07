# max_ask_tests: request parsing, token handling, the loopback listener (fake AskService) and the ask brain's hardening.
add_executable(max_ask_tests test_main.cpp test_http.cpp test_server.cpp test_lan.cpp test_lan_tls.cpp
  test_phone_pair.cpp test_phone_cert.cpp test_phone_server.cpp test_phone_upload.cpp test_phone_remote_ctl.cpp)
max_target(max_ask_tests)
target_include_directories(max_ask_tests SYSTEM PRIVATE ${TP}/doctest)
target_include_directories(max_ask_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(max_ask_tests PRIVATE maxask)
add_test(NAME max_ask_tests COMMAND max_ask_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
