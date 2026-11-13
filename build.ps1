# Thin wrapper: build.ps1 [-Test] [-Clean]  ->  build.bat (which sets up vcvars64 and runs CMake + Ninja, Release).
param([switch]$Test, [switch]$Clean)
$a = @()
if ($Clean) { $a += 'clean' }
if ($Test) { $a += 'test' }
& "$PSScriptRoot\build.bat" @a
exit $LASTEXITCODE
