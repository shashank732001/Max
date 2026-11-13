# Synthesises the test speech for tools\audio_echo_trial.ps1 with the Windows SAPI voices (System.Speech) as WAV files.
# Usage: powershell -NoProfile -File tools\audio_make_clips.ps1 -OutDir <folder>
# Writes speaker_wake.wav ("Hey Max, open notepad"), speaker_para.wav (a ~10 s paragraph, the laptop's own sound) and
# owner_wake.wav (the same wake phrase in a second voice, used as the simulated owner).  Changes no system setting.
param([Parameter(Mandatory = $true)][string]$OutDir)
Add-Type -AssemblyName System.Speech
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$voices = @($synth.GetInstalledVoices() | Where-Object { $_.Enabled } | ForEach-Object { $_.VoiceInfo.Name })
if ($voices.Count -eq 0) { throw "no SAPI voices installed" }
$speakerVoice = $voices[0]
$ownerVoice = if ($voices.Count -gt 1) { $voices[1] } else { $voices[0] }
Write-Output ("voices: " + ($voices -join ", ") + " (speaker: $speakerVoice, owner: $ownerVoice)")
$format = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
# Cuts the silence before and after the speech (keeps 0.15 s either side) so the clip is only as long as the words.
function TrimWav($path) {
  $bytes = [System.IO.File]::ReadAllBytes($path)
  $data = $bytes[44..($bytes.Length - 1)]
  $n = [int]($data.Length / 2)
  $thr = 0.02 * 32767
  $first = -1; $last = -1
  for ($i = 0; $i -lt $n; $i++) {
    $v = [Math]::Abs([int16]($data[2 * $i] + 256 * $data[2 * $i + 1]))
    if ($v -gt $thr) { if ($first -lt 0) { $first = $i }; $last = $i }
  }
  if ($first -lt 0) { return }
  $pad = 2400
  $from = [Math]::Max(0, $first - $pad); $to = [Math]::Min($n - 1, $last + $pad)
  $pcm = $data[(2 * $from)..(2 * $to + 1)]
  $ms = New-Object System.IO.MemoryStream
  $bw = New-Object System.IO.BinaryWriter($ms)
  $bw.Write([System.Text.Encoding]::ASCII.GetBytes("RIFF")); $bw.Write([int](36 + $pcm.Length)); $bw.Write([System.Text.Encoding]::ASCII.GetBytes("WAVE"))
  $bw.Write([System.Text.Encoding]::ASCII.GetBytes("fmt ")); $bw.Write([int]16); $bw.Write([int16]1); $bw.Write([int16]1)
  $bw.Write([int]16000); $bw.Write([int]32000); $bw.Write([int16]2); $bw.Write([int16]16)
  $bw.Write([System.Text.Encoding]::ASCII.GetBytes("data")); $bw.Write([int]$pcm.Length); $bw.Write([byte[]]$pcm)
  $bw.Flush()
  [System.IO.File]::WriteAllBytes($path, $ms.ToArray())
}
function Make($file, $voice, $text) {
  $synth.SelectVoice($voice)
  $synth.Rate = 0
  $synth.SetOutputToWaveFile((Join-Path $OutDir $file), $format)
  $synth.Speak($text)
  $synth.SetOutputToNull()
  TrimWav (Join-Path $OutDir $file)
  $fi = Get-Item (Join-Path $OutDir $file)
  Write-Output ("{0}: {1:N2} s" -f $file, (($fi.Length - 44) / 32000.0))
}
Make "speaker_wake.wav" $speakerVoice "Hey Max, open notepad."
Make "speaker_para.wav" $speakerVoice "The quarterly report shows steady growth in every region. Sales in the north rose twelve percent. We will review the budget next week."
Make "owner_wake.wav" $ownerVoice "Hey Max, open notepad."
$synth.Dispose()
