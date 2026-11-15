# Synthesise the fixed STT evaluation set with the offline Windows SAPI voices (2 voices x 3 rates x 25 phrases, 16 kHz mono).
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_eval_wavs.ps1 -OutDir build\eval_wavs
# Noise and quiet variants are made by max_stt_eval itself (deterministic), so only the clean clips are written here.
param([Parameter(Mandatory = $true)][string]$OutDir)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $OutDir | Out-Null
$out = (Resolve-Path $OutDir).Path
Add-Type -AssemblyName System.Speech
$phrases = Get-Content (Join-Path $PSScriptRoot 'eval\phrases.tsv') | Where-Object { $_.Trim() }
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
foreach ($voice in @('David', 'Zira')) {
  foreach ($rate in @(-2, 0, 3)) {
    $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
    $s.SelectVoice("Microsoft $voice Desktop")
    $s.Rate = $rate
    foreach ($line in $phrases) {
      $id, $text = $line -split "`t", 2
      $s.SetOutputToWaveFile((Join-Path $out "${id}_$($voice.ToLower())_r$rate.wav"), $fmt)
      $s.Speak($text)
    }
    $s.Dispose()
  }
}
"wrote $((Get-ChildItem $out -Filter *.wav).Count) wav files to $out"
