# The echo bench: how well Max wakes and understands commands while the laptop's own speakers play loud media, measured on a recording of THIS laptop's
# real echo path (microphone + WASAPI loopback recorded together), with owner utterances mixed in digitally at several SNRs relative to the echo.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\echo_bench.ps1 [-Record] [-Work build\echo_bench] [-Bin build\bin] [-BenchArgs '--front lift --chunk 4']
#
#  1. makes the media (tools\make_echo_media.ps1: SAPI narration incl. "max" / "match" / "months" over music-like tones) and the owner clips
#     (tools\make_echo_owner.ps1: "Max", "Hey Max", commands) when they are missing;
#  2. with -Record: PLAYS the media through the default speakers at the current system volume (never changed; 4 recordings of ~80 s: digital level
#     0, -10, -20 dB and a music-only control) and records microphone + loopback with max_echo_rec (rec_*.dump).  Without -Record the dumps in -Work are reused;
#  3. runs max_wake_bench --ref on the dumps: wake hits, command accuracy (exact / word error), wake delay, false wakes on the media alone, CPU.
# BenchArgs: --snr 6,0,-6,-12,-18  --front none|lift|hp400|...  --chunk S  --carry MS  --crop 0|1  --gain-db X  --quiet-clips 0|1  --verbose  --threads N
param(
  [switch]$Record,
  [string]$Work = 'build\echo_bench',
  [string]$Bin = 'build\bin',
  [string]$BenchArgs = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
if (-not (Test-Path (Join-Path $Work 'media_full.wav'))) { & powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_echo_media.ps1 -OutDir $Work }
if (-not (Test-Path (Join-Path $Work 'owner'))) { & powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_echo_owner.ps1 -OutDir $Work }
$levels = 'full', 'm10', 'm20', 'music_full'
if ($Record) {
  Write-Host 'Playing sound through the speakers for about 5 minutes (system volume is not changed).'
  foreach ($l in $levels) { & "$Bin\max_echo_rec.exe" --play "$Work\media_$l.wav" --out "$Work\rec_$l.dump" }
}
$refs = ($levels | ForEach-Object { "$Work\rec_$_.dump" }) -join ','
$argList = @('--ref', $refs, '--owner', "$Work\owner") + ($BenchArgs -split '\s+' | Where-Object { $_ })
& "$Bin\max_wake_bench.exe" @argList
