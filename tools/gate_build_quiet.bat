@echo off
rem Build gate targets only (no tests run): tools\gate_build_quiet.bat [dir] -- used by the differential harness.
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
cmake -S . -B build-gate -G Ninja -DCMAKE_BUILD_TYPE=Release >nul || exit /b 1
cmake --build build-gate --target max_gate_tests max_gate_parity max_gate_batch || exit /b 1
echo GATE BUILD OK
