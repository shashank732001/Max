# Assembles the self-contained install folder dist\Max from the Release build output.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_dist.ps1 [-NoBuild] [-ModelsSrc <folder>] [-ClaudeSrc <claude.exe>]
# dist\Max gets: MaxApp.exe, max.exe, the runtime DLLs, models\, claude\claude.exe, cache\ (if there is one), config.toml, data\.
# It NEVER overwrites an existing dist\Max\data or dist\Max\config.toml (it prints "skipped" instead): that is the owner's
# encrypted memory and settings.  Everything else is refreshed.  Rollback: delete dist\Max (keep a copy of data\ first).
param(
  [switch]$NoBuild,
  [string]$ModelsSrc = $(if ($env:MAX_MODELS_SRC) { $env:MAX_MODELS_SRC } else { Join-Path (Split-Path -Parent $PSScriptRoot) 'models' }),
  [string]$ClaudeSrc = $env:MAX_CLAUDE_CLI
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $repo 'dist\Max'
$bin = Join-Path $repo 'build\bin'

if (-not $NoBuild) {
  & cmd.exe /c "`"$repo\build.bat`""
  if ($LASTEXITCODE -ne 0) { throw 'build failed' }
}
foreach ($f in 'MaxApp.exe', 'max.exe', 'onnxruntime.dll', 'sherpa-onnx-c-api.dll') {
  if (-not (Test-Path (Join-Path $bin $f))) { throw "missing build output $bin\$f" }
}
New-Item -ItemType Directory -Force $dist | Out-Null
foreach ($f in 'MaxApp.exe', 'max.exe', 'onnxruntime.dll', 'sherpa-onnx-c-api.dll') {
  Copy-Item -LiteralPath (Join-Path $bin $f) -Destination (Join-Path $dist $f) -Force
}
Write-Host "copied MaxApp.exe, max.exe, onnxruntime.dll, sherpa-onnx-c-api.dll"

# models: Moonshine folders + the optional keyword-spotter folder + silero_vad*.onnx (get them with tools\fetch_models.ps1)
$mdst = Join-Path $dist 'models'
New-Item -ItemType Directory -Force $mdst | Out-Null
if ((Test-Path $ModelsSrc) -and ((Resolve-Path $ModelsSrc).Path -ne (Resolve-Path $mdst).Path)) {
  Get-ChildItem $ModelsSrc -Directory -Filter 'sherpa-onnx-kws-*' | ForEach-Object {
    $d = Join-Path $mdst $_.Name
    New-Item -ItemType Directory -Force $d | Out-Null
    Get-ChildItem $_.FullName -File | ForEach-Object { Copy-Item $_.FullName $d -Force }
  }
  Get-ChildItem $ModelsSrc -Directory -Filter 'sherpa-onnx-moonshine-*' | ForEach-Object {
    & robocopy $_.FullName (Join-Path $mdst $_.Name) /E /XD test_wavs /NFL /NDL /NJH /NJS | Out-Null
  }
  Get-ChildItem $ModelsSrc -File -Filter 'silero_vad*.onnx' | ForEach-Object { Copy-Item $_.FullName $mdst -Force }
  Write-Host "models copied from $ModelsSrc"
} elseif (-not (Get-ChildItem $mdst -Filter 'silero_vad*.onnx' -ErrorAction SilentlyContinue)) {
  Write-Warning "no models found: run tools\fetch_models.ps1 (puts them in $ModelsSrc) and run this script again"
}

# Claude Code CLI: -ClaudeSrc / MAX_CLAUDE_CLI, else keep what is there
$cdst = Join-Path $dist 'claude'
New-Item -ItemType Directory -Force $cdst | Out-Null
if ($ClaudeSrc -and (Test-Path $ClaudeSrc)) {
  Copy-Item -LiteralPath $ClaudeSrc -Destination (Join-Path $cdst 'claude.exe') -Force
  Write-Host "claude.exe copied from $ClaudeSrc"
} elseif (-not (Test-Path (Join-Path $cdst 'claude.exe'))) {
  Write-Warning "claude\claude.exe is missing: pass -ClaudeSrc <path to claude.exe> (or set MAX_CLAUDE_CLI), or keep claude.exe on PATH"
}

# the owner's files: never overwritten
$cfg = Join-Path $dist 'config.toml'
if (Test-Path $cfg) { Write-Host 'config.toml exists: skipped (not overwritten)' }
else {
  $ex = Join-Path $repo 'config.example.toml'
  if (Test-Path $ex) { Copy-Item $ex $cfg; Write-Host 'config.toml created from config.example.toml' }
  else { Write-Host 'no config.toml: Max will use its built-in defaults' }
}
$data = Join-Path $dist 'data'
if (Test-Path $data) { Write-Host 'data\ exists: skipped (not overwritten)' }
else { New-Item -ItemType Directory -Force $data | Out-Null; Write-Host 'data\ created (empty: the first run asks you to create the vault)' }
New-Item -ItemType Directory -Force (Join-Path $dist 'cache') | Out-Null

Write-Host "DIST OK: $dist"
