# Synthesise the continuous-speech negative set: every sentence of tools\eval\wake_stream_text.txt with every installed offline SAPI voice at 2 rates
# (16 kHz mono; speakers are not used).  max_wake_bench --stream DIR MINUTES joins random sentences with random gaps.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_wake_stream.ps1 -OutDir build\wake_stream
param([Parameter(Mandatory = $true)][string]$OutDir)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Speech
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$probe = New-Object System.Speech.Synthesis.SpeechSynthesizer
$voices = $probe.GetInstalledVoices() | Where-Object { $_.Enabled -and $_.VoiceInfo.Culture.Name -like 'en*' } | ForEach-Object { $_.VoiceInfo.Name }
$probe.Dispose()
New-Item -ItemType Directory -Force $OutDir | Out-Null
$dir = (Resolve-Path $OutDir).Path
$lines = Get-Content (Join-Path $PSScriptRoot 'eval\wake_stream_text.txt') | Where-Object { $_.Trim() }
foreach ($voice in $voices) {
  $short = ($voice -replace '^Microsoft ', '' -replace ' Desktop$', '').ToLower()
  foreach ($rate in @(-1, 2)) {
    $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
    $s.SelectVoice($voice)
    $s.Rate = $rate
    $i = 0
    foreach ($line in $lines) {
      $i++
      $s.SetOutputToWaveFile((Join-Path $dir ('s{0:000}_{1}_r{2}.wav' -f $i, $short, $rate)), $fmt)
      $s.Speak($line)
    }
    $s.Dispose()
  }
}
"wrote $($lines.Count) sentences x $($voices.Count) voices x 2 rates to $OutDir"
