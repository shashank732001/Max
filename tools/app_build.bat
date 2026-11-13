@echo off
rem Build the app targets (maxears, maxapp, max.exe, max_app_tests) into their own folder "build-app" (Release, MSVC x64).
rem Usage: tools\app_build.bat [target...]   (default: max max_app_tests)
rem Only changes the environment of this process; rollback: delete the build-app folder.
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  echo ERROR: Visual Studio not found
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
cmake -S . -B build-app -G Ninja -DCMAKE_BUILD_TYPE=Release >build-app-configure.log 2>&1 || (type build-app-configure.log & exit /b 1)
if "%~1"=="" (
  cmake --build build-app --target max max_app_tests max_fake_claude || exit /b 1
) else (
  cmake --build build-app --target %* || exit /b 1
)
exit /b 0
