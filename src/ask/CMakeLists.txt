# maxask: the local "ask" endpoint (POST http://127.0.0.1:<port>/ask) that lets another assistant (Triton) ask Max questions.
# Answers come from a separate, tool-less Claude session (maxbrain with DenyAll and no tools).
# Also the phone remote (https://<pc>:8780/, docs/PHONE_PLAN.md): server, pairing store, local CA; web/phone/* is embedded.
set(PHONE_WEB ${CMAKE_SOURCE_DIR}/web/phone)
file(GLOB PHONE_WEB_FILES CONFIGURE_DEPENDS ${PHONE_WEB}/*)
set(PHONE_ASSETS_CPP ${CMAKE_CURRENT_BINARY_DIR}/phone_assets_gen.cpp)
add_custom_command(OUTPUT ${PHONE_ASSETS_CPP}
  COMMAND ${CMAKE_COMMAND} -DWEB_DIR=${PHONE_WEB} -DOUT=${PHONE_ASSETS_CPP} -P ${CMAKE_CURRENT_SOURCE_DIR}/gen_phone_assets.cmake
  DEPENDS ${PHONE_WEB_FILES} ${CMAKE_CURRENT_SOURCE_DIR}/gen_phone_assets.cmake
  COMMENT "Embedding web/phone")
add_library(maxask STATIC http.cpp server.cpp brain_service.cpp endpoint.cpp lan.cpp tls.cpp lan_server.cpp
  phone_pair.cpp phone_cert.cpp phone_assets.cpp phone_upload.cpp phone_remote_ctl.cpp phone_server.cpp ${PHONE_ASSETS_CPP})
max_target(maxask)
target_link_libraries(maxask PUBLIC maxbrain maxcore ws2_32 bcrypt secur32 crypt32 ncrypt iphlpapi shell32 ole32)
