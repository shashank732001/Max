@echo off
rem Sanitizer builds of the risk-gate port (separate build dirs; nothing else is touched).
rem   tools\gate_build_asan.bat asan   -> build-gate-asan : AddressSanitizer (/fsanitize=address), RelWithDebInfo (/MT /O2 /Zi)
rem   tools\gate_build_asan.bat rtc    -> build-gate-rtc  : Debug (/MTd /Od /RTC1 runtime checks: stack frames, uninitialised locals, truncation)
rem MSVC cannot combine /fsanitize=address with /RTC, hence two directories.  Rollback: delete the build-gate-asan / build-gate-rtc folder.
setlocal
set "KIND=%1"
if "%KIND%"=="" set "KIND=asan"
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
if /i "%KIND%"=="asan" (
  set "BD=build-gate-asan"
  cmake -S . -B build-gate-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo "-DCMAKE_CXX_FLAGS=/fsanitize=address /Zi" "-DCMAKE_C_FLAGS=/fsanitize=address /Zi" "-DCMAKE_EXE_LINKER_FLAGS=/INCREMENTAL:NO" >nul || exit /b 1
) else (
  set "BD=build-gate-rtc"
  cmake -S . -B build-gate-rtc -G Ninja -DCMAKE_BUILD_TYPE=Debug >nul || exit /b 1
)
cmake --build %BD% --target max_gate_tests max_gate_parity max_gate_batch || exit /b 1
echo GATE %KIND% BUILD OK: %CD%\%BD%\bin
