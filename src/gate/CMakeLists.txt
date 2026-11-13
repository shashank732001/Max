# maxgate: the native port of Max's risk gate (maxbot/riskgate.py).  See docs/PORT_PLAN.md section 6.
# Not wired into anything that executes tool calls until the parity corpus is at 100% (tests/gate).
add_library(maxgate STATIC
  pyunicode.cpp pyalgo.cpp pynet.cpp pyre.cpp vocab.cpp paths.cpp text.cpp tokenizer.cpp scrub.cpp shell.cpp shell_rules.cpp relaxed.cpp assess.cpp gate.cpp)
max_target(maxgate)
target_include_directories(maxgate PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(maxgate PUBLIC maxcore maxvault pcre2_8)
