@echo off
rem Build only the risk-gate port into build-gate (Release, MSVC x64, CMake + Ninja).
rem Usage: tools\gate_build.bat [test] [clean]   (test = run max_gate_tests and max_gate_parity)
rem Only changes the environment of this process; nothing is installed.  Rollback: delete the build-gate folder.
setlocal
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0.."
echo %* | find /i "clean" >nul && (if exist build-gate rmdir /s /q build-gate)
cmake -S . -B build-gate -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
cmake --build build-gate --target max_gate_tests max_gate_parity max_gate_batch || exit /b 1
echo %* | find /i "test" >nul
if errorlevel 1 goto done
build-gate\bin\max_gate_tests.exe || exit /b 1
build-gate\bin\max_gate_parity.exe --corpus all --first 5 || exit /b 1
:done
echo GATE BUILD OK: %CD%\build-gate\bin
exit /b 0
