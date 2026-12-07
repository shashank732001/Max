# MaxApp: the Windows window of Max (gui agent).  maxgui_logic has no window (unit tested); maxgui_window is the
# Win32 / Direct2D / DirectComposition window; MaxApp.exe is the WIN32 (no console) program that links maxapp.
add_library(maxgui_logic STATIC gui_logic.cpp autostart.cpp)
max_target(maxgui_logic)
target_include_directories(maxgui_logic PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(maxgui_logic PUBLIC maxcore ole32 oleaut32 uuid shell32 advapi32)

add_library(maxgui_window STATIC view.cpp renderer.cpp prompt_dialog.cpp pair_dialog.cpp demo.cpp orb_overlay.cpp remote_banner.cpp max_window.cpp)
max_target(maxgui_window)
target_include_directories(maxgui_window PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(maxgui_window PUBLIC maxgui_logic maxapp
  d2d1 dwrite d3d11 dxgi dcomp dwmapi shcore comctl32 shell32 user32 gdi32 advapi32)

add_executable(MaxApp WIN32 app_main.cpp MaxApp.rc)
max_target(MaxApp)
target_link_libraries(MaxApp PRIVATE maxgui_window)
set_target_properties(MaxApp PROPERTIES OUTPUT_NAME MaxApp ARCHIVE_OUTPUT_NAME MaxAppImport)
add_custom_command(TARGET MaxApp POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ORT_DIR}/lib/onnxruntime.dll $<TARGET_FILE_DIR:MaxApp>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHERPA_DIR}/lib/sherpa-onnx-c-api.dll $<TARGET_FILE_DIR:MaxApp>)

# MaxOrbPreview.exe: a scripted conversation through the orb overlay (development aid; not part of dist).
add_executable(MaxOrbPreview WIN32 orb_preview.cpp)
max_target(MaxOrbPreview)
target_link_libraries(MaxOrbPreview PRIVATE maxgui_window)
