@echo off
rem Build max-cpp (Release, MSVC x64, CMake + Ninja).  Usage: build.bat [test] [clean]
rem Only changes the environment of this process (vcvars64 + VS-bundled CMake/Ninja); nothing is installed
rem or written outside this folder.  Rollback: delete the "build" folder.
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
)
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  echo ERROR: no Visual Studio with the "Desktop development with C++" workload found
  exit /b 1
)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0"

echo %* | find /i "clean" >nul && (if exist build rmdir /s /q build)

if not exist third_party\sherpa-onnx (
  powershell -NoProfile -ExecutionPolicy Bypass -File third_party\fetch.ps1 || exit /b 1
)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
cmake --build build || exit /b 1
echo %* | find /i "test" >nul
if errorlevel 1 goto done
rem Test inputs made by the PYTHON Max (read only): throwaway vaults in build\fixtures, SAPI speech in build\wavs.
set "MAXPY=C:\Users\shash\playground\max"
"%MAXPY%\.venv\Scripts\python.exe" -B -I tools\gen_vault_fixtures.py build\fixtures "%MAXPY%" || exit /b 1
if not exist build\wavs\01_weather_16k.wav powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_test_wavs.ps1 -OutDir build\wavs
rem SAPI speech for the app tests (maxears / maxapp): build\app_wavs.
if not exist build\app_wavs\app_math_16k.wav powershell -NoProfile -ExecutionPolicy Bypass -File tools\app_make_fixtures.ps1 -OutDir build\app_wavs
ctest --test-dir build --output-on-failure || exit /b 1
"%MAXPY%\.venv\Scripts\python.exe" -B -I tools\vault_crosscheck.py build\bin\max_vault_tool.exe build\crosscheck "%MAXPY%" || exit /b 1
:done
echo BUILD OK: %~dp0build\bin  (max.exe is the assistant; the *_tests.exe and tool executables are next to it)
exit /b 0
