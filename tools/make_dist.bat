@echo off
rem Build Release and assemble dist\Max (see tools\make_dist.ps1).  Usage: tools\make_dist.bat [-NoBuild] [-ModelsSrc DIR] [-ClaudeSrc FILE]
rem Never overwrites an existing dist\Max\data or dist\Max\config.toml.  Rollback: delete dist\Max (keep data\ safe first).
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0make_dist.ps1" %*
exit /b %errorlevel%
