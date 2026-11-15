# Downloads the speech models Max needs into a models\ folder (default: <repo>\models) and verifies every file by SHA-256.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\fetch_models.ps1 [-Dest <folder>] [-Force]
# Models (never committed to git; they are inputs, not code):
#   sherpa-onnx-moonshine-base-en-quantized-2026-02-27   Moonshine speech-to-text, base   (~135 MB)  Moonshine Licence, see LICENSE in the folder
#   sherpa-onnx-moonshine-tiny-en-quantized-2026-02-27   Moonshine speech-to-text, tiny   (~43 MB)
#   silero_vad_v6.onnx                                   Silero voice-activity detector   (~1.2 MB)
#   sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01 Acoustic wake-word spotter (streaming zipformer, BPE) (~6 MB installed; archive 17.6 MB)
#                                                        Apache License 2.0 (stated in the model's README.md); optional: without it [wake] kws falls back to the transcript only
# Sources: the k2-fsa/sherpa-onnx GitHub release tags "asr-models" and "kws-models", and the snakers4/silero-vad repository (all official).
# Nothing downloaded is executed.  A file whose hash does not match the value below (computed from the copies this
# project was verified with) is rejected and not installed.  Rollback: delete the models folder.
param(
  [string]$Dest = (Join-Path (Split-Path -Parent $PSScriptRoot) 'models'),
  [switch]$Force
)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$base = 'https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models'
$moon = @{
  'sherpa-onnx-moonshine-base-en-quantized-2026-02-27' = @{
    'LICENSE'                  = '6148d7574a6554b7379b633cfd4c4fe5840c3f548d13bc83e00b52dc6fa00abd'
    'decoder_model_merged.ort' = 'd9d7b333af34bc552580576ddcf248a1c6c839e0d3b43b09afb9376ed009899d'
    'encoder_model.ort'        = '7c66495948d0d08ec1af454cd4b5514862ae6511e94712a60e6d83eaec8dc8cf'
    'tokens.txt'               = '2870d843e14c1e187bf1913a521562a63b53933814bd7f2145120468f494a049'
  }
  'sherpa-onnx-moonshine-tiny-en-quantized-2026-02-27' = @{
    'LICENSE'                  = '6148d7574a6554b7379b633cfd4c4fe5840c3f548d13bc83e00b52dc6fa00abd'
    'decoder_model_merged.ort' = 'cf524c4862d36e9e5ab032eddc73637efd822d70e868ac575cf1a46e1e4708a0'
    'encoder_model.ort'        = '94e90a4654fc45cdfedb77c4c08e1739f48862998e58fada384b25118134f221'
    'tokens.txt'               = '2870d843e14c1e187bf1913a521562a63b53933814bd7f2145120468f494a049'
  }
}
# Keyword spotter: archive SHA-256 is the value published in the release's checksum.txt; the files below are the ones Max loads (int8 encoder / joiner, float decoder).
$kwsBase = 'https://github.com/k2-fsa/sherpa-onnx/releases/download/kws-models'
$kwsName = 'sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01'
$kwsArchiveHash = 'f170013b4716e41b62b9bfd809687c207cef798ef9bc6534d524e17af9b6561a'
$kwsFiles = @{
  'README.md'                                          = '74e42d37d63acd2366b042151d576fcc0c4917a41de339414a37f1e79f4e80e2'
  'tokens.txt'                                         = 'fd2ded4050a55d2b1578870ba8697d02371980217806b7558bd0a5cc60f3ba53'
  'encoder-epoch-12-avg-2-chunk-16-left-64.int8.onnx'  = '1e721676515bcd42a186979733981213c66c80db680e1cc582dfedf3be76e678'
  'decoder-epoch-12-avg-2-chunk-16-left-64.onnx'       = 'f61ebd3eed3773a44d088d53dfae92dbb6aec4839f4dcaee2d402414741663a3'
  'joiner-epoch-12-avg-2-chunk-16-left-64.int8.onnx'   = 'eae9da0c7e1e6c6a3f4cc42d167899c388f6c6701b94cb96320e4f55df79624c'
}
$sileroUrl = 'https://raw.githubusercontent.com/snakers4/silero-vad/v6.0/src/silero_vad/data/silero_vad.onnx'
$sileroName = 'silero_vad_v6.onnx'
$sileroHash = '4cbf549b8326f60f80f2536d9eefeb450a9abe83365a098031c89719f1be17d2'

function Test-Hash([string]$path, [string]$want) {
  (Test-Path -LiteralPath $path) -and ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLower() -eq $want)
}

New-Item -ItemType Directory -Force $Dest | Out-Null
$tmp = Join-Path ([IO.Path]::GetTempPath()) ('max_models_' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force $tmp | Out-Null
try {
  foreach ($name in $moon.Keys) {
    $dir = Join-Path $Dest $name
    $ok = -not $Force
    foreach ($f in $moon[$name].Keys) { if (-not (Test-Hash (Join-Path $dir $f) $moon[$name][$f])) { $ok = $false } }
    if ($ok) { Write-Host "ok       $name (already present, hashes match)"; continue }
    $arc = Join-Path $tmp "$name.tar.bz2"
    Write-Host "download $base/$name.tar.bz2"
    Invoke-WebRequest -Uri "$base/$name.tar.bz2" -OutFile $arc -UseBasicParsing
    $x = Join-Path $tmp "x_$name"
    New-Item -ItemType Directory -Force $x | Out-Null
    & tar.exe -xjf $arc -C $x
    if ($LASTEXITCODE -ne 0) { throw "tar failed on $name" }
    $src = Join-Path $x $name
    foreach ($f in $moon[$name].Keys) {
      if (-not (Test-Hash (Join-Path $src $f) $moon[$name][$f])) { throw "SHA-256 mismatch for $name\$f: not installing" }
    }
    New-Item -ItemType Directory -Force $dir | Out-Null
    foreach ($f in $moon[$name].Keys) { Copy-Item -LiteralPath (Join-Path $src $f) -Destination (Join-Path $dir $f) -Force }
    Write-Host "installed $name"
  }
  # acoustic wake-word spotter
  $kdir = Join-Path $Dest $kwsName
  $kok = -not $Force
  foreach ($f in $kwsFiles.Keys) { if (-not (Test-Hash (Join-Path $kdir $f) $kwsFiles[$f])) { $kok = $false } }
  if ($kok) {
    Write-Host "ok       $kwsName (already present, hashes match)"
  } else {
    $karc = Join-Path $tmp "$kwsName.tar.bz2"
    Write-Host "download $kwsBase/$kwsName.tar.bz2"
    Invoke-WebRequest -Uri "$kwsBase/$kwsName.tar.bz2" -OutFile $karc -UseBasicParsing
    if (-not (Test-Hash $karc $kwsArchiveHash)) { throw "SHA-256 mismatch for $kwsName.tar.bz2: not installing" }
    $kx = Join-Path $tmp "x_$kwsName"
    New-Item -ItemType Directory -Force $kx | Out-Null
    & tar.exe -xjf $karc -C $kx
    if ($LASTEXITCODE -ne 0) { throw "tar failed on $kwsName" }
    $ksrc = Join-Path $kx $kwsName
    foreach ($f in $kwsFiles.Keys) {
      if (-not (Test-Hash (Join-Path $ksrc $f) $kwsFiles[$f])) { throw "SHA-256 mismatch for $kwsName\$f: not installing" }
    }
    New-Item -ItemType Directory -Force $kdir | Out-Null
    foreach ($f in $kwsFiles.Keys) { Copy-Item -LiteralPath (Join-Path $ksrc $f) -Destination (Join-Path $kdir $f) -Force }
    Write-Host "installed $kwsName"
  }
  $sv = Join-Path $Dest $sileroName
  if ((-not $Force) -and (Test-Hash $sv $sileroHash)) {
    Write-Host "ok       $sileroName (already present, hash matches)"
  } else {
    $t = Join-Path $tmp $sileroName
    Write-Host "download $sileroUrl"
    Invoke-WebRequest -Uri $sileroUrl -OutFile $t -UseBasicParsing
    if (-not (Test-Hash $t $sileroHash)) { throw "SHA-256 mismatch for $sileroName: not installing" }
    Copy-Item -LiteralPath $t -Destination $sv -Force
    Write-Host "installed $sileroName"
  }
  Write-Host "Models are in $Dest"
} finally {
  Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
