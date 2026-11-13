@echo off
rem Build max-cpp into its own folder "build-tts" (voice agent), Release, MSVC x64, CMake + Ninja.
rem Usage: tools\tts_build.bat [target...] ; env TTS_RUN=1 runs max_tts_tests afterwards.
rem Only changes the environment of this process; rollback: delete the build-tts folder.
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  echo ERROR: Visual Studio not found
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
cmake -S . -B build-tts -G Ninja -DCMAKE_BUILD_TYPE=Release >build-tts-configure.log 2>&1 || (type build-tts-configure.log & exit /b 1)
if "%~1"=="" (
  cmake --build build-tts --target maxbargein maxtts max_tts_tests max_say max_bargein_live || exit /b 1
) else (
  cmake --build build-tts --target %* || exit /b 1
)
if "%TTS_RUN%"=="1" ( build-tts\bin\max_tts_tests.exe || exit /b 1 )
exit /b 0
