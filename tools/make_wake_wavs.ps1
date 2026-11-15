# Synthesise the wake-word test sets with every installed offline SAPI voice at 3 rates (16 kHz mono; speakers are not used).
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_wake_wavs.ps1 -OutDir build\wake_wavs
# Writes <OutDir>\pos\<id>_<voice>_r<rate>.wav from tools\eval\wake_pos.tsv (bare "Max", "Hey Max", ...) and <OutDir>\neg\... from
# tools\eval\wake_neg.tsv (near misses and ordinary speech).  Used by max_wake_bench.
param([Parameter(Mandatory = $true)][string]$OutDir)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Speech
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$probe = New-Object System.Speech.Synthesis.SpeechSynthesizer
$voices = $probe.GetInstalledVoices() | Where-Object { $_.Enabled -and $_.VoiceInfo.Culture.Name -like 'en*' } | ForEach-Object { $_.VoiceInfo.Name }
$probe.Dispose()
foreach ($set in @('pos', 'neg')) {
  $dir = Join-Path $OutDir $set
  New-Item -ItemType Directory -Force $dir | Out-Null
  $dir = (Resolve-Path $dir).Path
  $phrases = Get-Content (Join-Path $PSScriptRoot "eval\wake_$set.tsv") | Where-Object { $_.Trim() }
  foreach ($voice in $voices) {
    $short = ($voice -replace '^Microsoft ', '' -replace ' Desktop$', '').ToLower()
    foreach ($rate in @(-2, 0, 3)) {
      $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
      $s.SelectVoice($voice)
      $s.Rate = $rate
      foreach ($line in $phrases) {
        $id, $text = $line -split "`t", 2
        $s.SetOutputToWaveFile((Join-Path $dir "${id}_${short}_r$rate.wav"), $fmt)
        $s.Speak($text)
      }
      $s.Dispose()
    }
  }
}
"wrote wavs to $OutDir (voices: $($voices -join ', '))"
