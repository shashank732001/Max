# maxask: the local "ask" endpoint (POST http://127.0.0.1:<port>/ask) that lets another assistant (Triton) ask Max questions.
# Answers come from a separate, tool-less Claude session (maxbrain with DenyAll and no tools).
add_library(maxask STATIC http.cpp server.cpp brain_service.cpp endpoint.cpp lan.cpp tls.cpp lan_server.cpp)
max_target(maxask)
target_link_libraries(maxask PUBLIC maxbrain maxcore ws2_32 bcrypt secur32 crypt32 ncrypt iphlpapi)
