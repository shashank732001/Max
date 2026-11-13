@echo off
rem Build the audio and ears targets (maxaudio, maxears, max_ears_tests, max_echo_trial) into their own folder "build-audio"
rem (Release, MSVC x64, CMake + Ninja).  Usage: tools\audio_build.bat [target...]   (default: max_ears_tests max_echo_trial)
rem Run the tests with build-audio\bin\max_ears_tests.exe.  Only changes the environment of this process; rollback: delete
rem the build-audio folder.
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  echo ERROR: Visual Studio not found
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
cmake -S . -B build-audio -G Ninja -DCMAKE_BUILD_TYPE=Release >build-audio-configure.log 2>&1 || (type build-audio-configure.log & exit /b 1)
if "%~1"=="" (
  cmake --build build-audio --target max_ears_tests max_echo_trial || exit /b 1
) else (
  cmake --build build-audio --target %* || exit /b 1
)
exit /b 0
