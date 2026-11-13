@echo off
rem Build the desktop targets into their own folder "build-desktop" (Release, MSVC x64, CMake + Ninja).
rem Usage: tools\desktop_build.bat [target...]   (default: max_desktop_tests max_desktop)
rem Set DESKTOP_TEST=1 to regenerate the Python fixtures first and run max_desktop_tests afterwards;
rem additionally MAX_DESKTOP_LIVE=1 enables the live checks (they launch and close their own Notepad).
rem Only changes the environment of this process; rollback: delete the build-desktop folder.
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  echo ERROR: Visual Studio not found
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
cmake -S . -B build-desktop -G Ninja -DCMAKE_BUILD_TYPE=Release >build-desktop-configure.log 2>&1 || (type build-desktop-configure.log & exit /b 1)
if "%~1"=="" (
  cmake --build build-desktop --target max_desktop_tests max_desktop || exit /b 1
) else (
  cmake --build build-desktop --target %* || exit /b 1
)
if not "%DESKTOP_TEST%"=="1" exit /b 0
set "MAXPY=C:\Users\shash\playground\max"
"%MAXPY%\.venv\Scripts\python.exe" -B tools\desktop_export.py "%MAXPY%" tests\desktop\fixtures\desktop_cases.json || exit /b 1
build-desktop\bin\max_desktop_tests.exe || exit /b 1
exit /b 0
