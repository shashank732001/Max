# maxdesktop: the desktop tools (port of maxbot/desktop.py).  Windows SDK only; registers into max::brain::SimpleToolRegistry.
add_library(maxdesktop STATIC logic.cpp tools.cpp win32.cpp capture.cpp ui_logic.cpp ui_win32.cpp sysinfo.cpp remote.cpp)
max_target(maxdesktop)
target_include_directories(maxdesktop PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(maxdesktop PUBLIC maxbrain maxcore user32 gdi32 dwmapi ole32 oleaut32 uuid windowscodecs shell32 propsys uiautomationcore)

add_executable(max_desktop max_desktop.cpp)
max_target(max_desktop)
target_link_libraries(max_desktop PRIVATE maxdesktop psapi)
