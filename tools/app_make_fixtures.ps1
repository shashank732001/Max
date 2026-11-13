# Synthesise the utterances used by the app tests and the live verification with the offline Windows SAPI voice
# (no human, no network, no secrets).  16 kHz mono, as the file-input capture source of maxears expects.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\app_make_fixtures.ps1 -OutDir build\app_wavs
param([Parameter(Mandatory = $true)][string]$OutDir)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $OutDir | Out-Null
Add-Type -AssemblyName System.Speech
$sentences = [ordered]@{
  'app_math'      = "Max, what's two plus two?"
  'app_hey_only'  = 'Hey Max.'
  'app_open'      = 'Max, open'
  'app_calc'      = 'the calculator.'
  'app_followup'  = 'And what about three plus three?'
  'app_stop'      = 'Stop.'
  'app_shutdown'  = 'Shut down Max.'
  'app_remember'  = 'Max, remember that my test word is maple.'
  'app_recall'    = 'Max, what is my test word?'
}
foreach ($k in $sentences.Keys) {
  $path = Join-Path (Resolve-Path $OutDir) "${k}_16k.wav"
  $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
  $s.Rate = 0
  $fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
  $s.SetOutputToWaveFile($path, $fmt)
  $s.Speak($sentences[$k])
  $s.Dispose()
}
"wrote $((Get-ChildItem $OutDir -Filter app_*.wav).Count) wav files to $OutDir"
