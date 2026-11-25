# Build the media for the echo bench: SAPI narration (David / Zira, including sentences with "max", "match", "months") plus synthesised
# music-like tones, mixed into media_full.wav / media_m10.wav / media_m20.wav (16 kHz mono, ~75 s, peak -1 / -11 / -21 dBFS).
# Nothing is played here; tools\echo_bench.ps1 plays and records them.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_echo_media.ps1 -OutDir build\echo_bench
param([Parameter(Mandatory = $true)][string]$OutDir)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $OutDir | Out-Null
$out = (Resolve-Path $OutDir).Path
$speech = Join-Path $out 'speech'
New-Item -ItemType Directory -Force $speech | Out-Null
Add-Type -AssemblyName System.Speech
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$lines = Get-Content (Join-Path $PSScriptRoot 'eval\echo_media_text.txt') | Where-Object { $_.Trim() }
$i = 0
foreach ($line in $lines) {
  $voice = if ($i % 2 -eq 0) { 'Microsoft Zira Desktop' } else { 'Microsoft David Desktop' }
  $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
  $s.SelectVoice($voice)
  $s.Rate = if ($i % 3 -eq 0) { 1 } else { 0 }
  $s.SetOutputToWaveFile((Join-Path $speech ('s{0:D2}.wav' -f $i)), $fmt)
  $s.Speak($line)
  $s.Dispose()
  $i++
}
python -I (Join-Path $PSScriptRoot 'make_echo_media.py') $out
