@echo off
rem Build the brain/memory targets into their own folder "build-brain" (Release, MSVC x64, CMake + Ninja).
rem Usage: tools\brain_build.bat [target...]   (default: max_brain_tests max_chat max_memory_tool max_fake_claude)
rem Set BRAIN_TEST=1 to also regenerate the Python-made corpora/fixtures, run max_brain_tests and run the two-way
rem memory cross-check (all throwaway vaults in build-brain).
rem Only changes the environment of this process; rollback: delete the build-brain folder.
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  echo ERROR: Visual Studio not found
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
cmake -S . -B build-brain -G Ninja -DCMAKE_BUILD_TYPE=Release >build-brain-configure.log 2>&1 || (type build-brain-configure.log & exit /b 1)
if "%~1"=="" (
  cmake --build build-brain --target max_brain_tests max_chat max_memory_tool max_fake_claude || exit /b 1
) else (
  cmake --build build-brain --target %* || exit /b 1
)
if not "%BRAIN_TEST%"=="1" exit /b 0
set "MAXPY=C:\Users\shash\playground\max"
"%MAXPY%\.venv\Scripts\python.exe" -B -I tools\brain_export_speech.py "%MAXPY%" || exit /b 1
"%MAXPY%\.venv\Scripts\python.exe" -B -I tools\brain_memory_crosscheck.py fixtures build-brain\fixtures-memory "%MAXPY%" || exit /b 1
build-brain\bin\max_brain_tests.exe || exit /b 1
"%MAXPY%\.venv\Scripts\python.exe" -B -I tools\brain_memory_crosscheck.py cross "%CD%\build-brain\bin\max_memory_tool.exe" "%CD%\build-brain\memcross" "%MAXPY%" || exit /b 1
exit /b 0
