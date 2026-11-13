@echo off
rem Build the TEST-ONLY computer-control driver max_e2e.exe (build-app\bin\max_e2e.exe).  It is excluded from the default build.
rem Rollback: delete build-app\bin\max_e2e.exe (and the tests\e2e folder).
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
cmake -S . -B build-app -G Ninja -DCMAKE_BUILD_TYPE=Release >build-app-configure.log 2>&1 || (type build-app-configure.log & exit /b 1)
cmake --build build-app --target max_e2e || exit /b 1
echo E2E BUILD OK: %CD%\build-app\bin\max_e2e.exe
exit /b 0
