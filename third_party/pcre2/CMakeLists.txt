# PCRE2 10.49 (BSD-3-Clause), 8-bit library only, static, UTF + Unicode properties, no JIT.
# Built from the unmodified official release source (third_party/fetch.ps1 unpacks it into pcre2/pcre2-10.49).
# Generated at configure time (copies, no code changes): pcre2.h, config.h, pcre2_chartables.c (the "C" locale tables).
set(PCRE2_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/pcre2-10.49/src)
if(NOT EXISTS ${PCRE2_SRC}/pcre2_compile.c)
  message(FATAL_ERROR "PCRE2 sources missing: run third_party\\fetch.ps1")
endif()
set(PCRE2_GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${PCRE2_GEN})
configure_file(${PCRE2_SRC}/pcre2.h.generic ${PCRE2_GEN}/pcre2.h COPYONLY)
configure_file(${PCRE2_SRC}/config.h.generic ${PCRE2_GEN}/config.h COPYONLY)
configure_file(${PCRE2_SRC}/pcre2_chartables.c.dist ${PCRE2_GEN}/pcre2_chartables.c COPYONLY)

set(PCRE2_FILES
  pcre2_auto_possess pcre2_chkdint pcre2_compile pcre2_compile_cgroup pcre2_compile_class pcre2_config pcre2_context
  pcre2_convert pcre2_dfa_match pcre2_error pcre2_extuni pcre2_find_bracket pcre2_maketables pcre2_match pcre2_match_data
  pcre2_match_next pcre2_newline pcre2_ord2utf pcre2_pattern_info pcre2_script_run pcre2_serialize pcre2_string_utils
  pcre2_study pcre2_substitute pcre2_substring pcre2_tables pcre2_ucd pcre2_valid_utf pcre2_xclass)
set(PCRE2_SOURCES ${PCRE2_GEN}/pcre2_chartables.c)
foreach(f ${PCRE2_FILES})
  list(APPEND PCRE2_SOURCES ${PCRE2_SRC}/${f}.c)
endforeach()

add_library(pcre2_8 STATIC ${PCRE2_SOURCES})
target_include_directories(pcre2_8 PUBLIC ${PCRE2_GEN} PRIVATE ${PCRE2_SRC})
target_compile_definitions(pcre2_8 PUBLIC PCRE2_CODE_UNIT_WIDTH=8 PCRE2_STATIC
  PRIVATE HAVE_CONFIG_H SUPPORT_PCRE2_8 SUPPORT_UNICODE LINK_SIZE=3 _CRT_SECURE_NO_WARNINGS)
target_compile_options(pcre2_8 PRIVATE /W2 /wd4244 /wd4267 /wd4018)
