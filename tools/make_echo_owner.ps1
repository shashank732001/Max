# Near-end "owner" utterances for the echo bench: tools\eval\echo_owner.tsv (wake word alone and with commands) synthesised with every installed
# English SAPI voice at two rates (16 kHz mono; no speakers).  Files: <OutDir>\owner\<id>_<voice>_r<rate>.wav
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_echo_owner.ps1 -OutDir build\echo_bench
param([Parameter(Mandatory = $true)][string]$OutDir)
$ErrorActionPreference = 'Stop'
$dir = Join-Path $OutDir 'owner'
New-Item -ItemType Directory -Force $dir | Out-Null
$dir = (Resolve-Path $dir).Path
Add-Type -AssemblyName System.Speech
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$probe = New-Object System.Speech.Synthesis.SpeechSynthesizer
$voices = $probe.GetInstalledVoices() | Where-Object { $_.Enabled -and $_.VoiceInfo.Culture.Name -like 'en*' } | ForEach-Object { $_.VoiceInfo.Name }
$probe.Dispose()
$phrases = Get-Content (Join-Path $PSScriptRoot 'eval\echo_owner.tsv') | Where-Object { $_.Trim() }
foreach ($voice in $voices) {
  $short = ($voice -replace '^Microsoft ', '' -replace ' Desktop$', '').ToLower()
  foreach ($rate in @(-1, 2)) {
    $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
    $s.SelectVoice($voice)
    $s.Rate = $rate
    foreach ($line in $phrases) {
      $id, $text, $cmd = $line -split "`t", 3
      $s.SetOutputToWaveFile((Join-Path $dir "${id}_${short}_r$rate.wav"), $fmt)
      $s.Speak($text)
    }
    $s.Dispose()
  }
}
"wrote owner wavs to $dir (voices: $($voices -join ', '))"
