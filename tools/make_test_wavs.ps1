# Synthesise test utterances with the offline Windows SAPI voice (no human, no network).
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_test_wavs.ps1 -OutDir build\wavs
# Writes NN_name_16k.wav (16 kHz mono, as the Python tests do) and NN_name_22k.wav (22.05 kHz, exercises resampling).
param([Parameter(Mandatory = $true)][string]$OutDir)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $OutDir | Out-Null
Add-Type -AssemblyName System.Speech
$sentences = [ordered]@{
  '01_weather'  = 'Hey Max, what is the weather like today?'
  '02_chrome'   = 'Max, open Chrome.'
  '03_time'     = 'What time is it, Max?'
  '04_timer'    = 'Set a timer for five minutes.'
  '05_volume'   = 'Turn the volume down a little bit please.'
  '06_reminder' = 'Hey Max, remind me to call the dentist tomorrow at three thirty in the afternoon.'
  '07_search'   = 'Okay Max. Search the web for the best pizza places near me, and then read me the top three results.'
}
foreach ($rate in @(16000, 22050)) {
  $tag = if ($rate -eq 16000) { '16k' } else { '22k' }
  foreach ($k in $sentences.Keys) {
    $path = Join-Path (Resolve-Path $OutDir) "${k}_${tag}.wav"
    $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
    $s.Rate = 0
    $fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo($rate, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
    $s.SetOutputToWaveFile($path, $fmt)
    $s.Speak($sentences[$k])
    $s.Dispose()
  }
}
"wrote $((Get-ChildItem $OutDir -Filter *.wav).Count) wav files to $OutDir"
