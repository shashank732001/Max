# Fetches the pinned third-party dependencies from their official release pages, verifies SHA-256,
# and unpacks each archive into its own directory under third_party\.  Nothing downloaded is executed.
# Idempotent: a verified download is reused, an existing unpack directory is left alone.
# Rollback: delete third_party\downloads and the unpacked directories (onnxruntime, sherpa-onnx, ...).
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$dl = Join-Path $root 'downloads'
New-Item -ItemType Directory -Force $dl | Out-Null

$deps = @(
  @{ File='onnxruntime-win-x64-1.28.2.zip'; Sha='c4eedd29489d5feca21866d054638416f3655bf6b18851b3b6b85c8313e95c35'
     Url='https://github.com/microsoft/onnxruntime/releases/download/v1.28.2/onnxruntime-win-x64-1.28.2.zip'; Unpack='onnxruntime' },
  @{ File='sherpa-onnx-v2.0.1-win-x64-shared-MT-Release-no-tts.tar.bz2'; Sha='a644dfe2f7944afec9a356d2557c0452380f20ffcf2f8c704653cfce37558596'
     Url='https://github.com/k2-fsa/sherpa-onnx/releases/download/v2.0.1/sherpa-onnx-v2.0.1-win-x64-shared-MT-Release-no-tts.tar.bz2'; Unpack='sherpa-onnx' },
  @{ File='doctest-v2.5.3.tar.gz'; Sha='eb4a39729d091e43d4d593888bf4d145ee9a0f0e13f7404484b6f2fb60d5d50f'
     Url='https://github.com/doctest/doctest/releases/download/v2.5.3/doctest-v2.5.3.tar.gz'; Unpack='doctest' },
  @{ File='json-v3.12.0.hpp'; Sha='aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63'
     Url='https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp'; Copy='include\nlohmann\json.hpp' },
  @{ File='tomlplusplus-v3.4.0-toml.hpp'; Sha='6b5172ad4dd6519aec67b919181fa7a38a2234131e5b2afa232dfe444819783e'
     Url='https://raw.githubusercontent.com/marzer/tomlplusplus/v3.4.0/toml.hpp'; Copy='include\toml++\toml.hpp' },
  @{ File='miniz-3.1.2.zip'; Sha='f0446d863f9c19926ad9483c523fdc42e42b8d4a6a431d27e09d49c79a140d9a'
     Url='https://github.com/richgel999/miniz/releases/download/3.1.2/miniz-3.1.2.zip'; Unpack='miniz' },
  @{ File='argon2-20190702.tar.gz'; Sha='daf972a89577f8772602bf2eb38b6a3dd3d922bf5724d45e7f9589b5e830442c'
     Url='https://github.com/P-H-C/phc-winner-argon2/archive/refs/tags/20190702.tar.gz'; Unpack='argon2' },
  @{ File='pcre2-10.49.tar.gz'; Sha='929f0b20e62879252a15886b06c89f1edef61a363cbd5826fb041080a5e557ae'
     Url='https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.49/pcre2-10.49.tar.gz'; Unpack='pcre2\src' }
)

foreach ($d in $deps) {
  $f = Join-Path $dl $d.File
  if (-not (Test-Path $f)) { Write-Host "downloading $($d.File)"; Invoke-WebRequest -Uri $d.Url -OutFile $f -UseBasicParsing }
  $h = (Get-FileHash $f -Algorithm SHA256).Hash.ToLower()
  if ($h -ne $d.Sha) { throw "SHA-256 mismatch for $($d.File): expected $($d.Sha) got $h" }
  Write-Host "ok  $($d.File)"
  if ($d.Unpack) {
    $out = Join-Path $root $d.Unpack
    if (-not (Test-Path $out)) {
      New-Item -ItemType Directory $out | Out-Null
      if ($f.EndsWith('.zip')) { Expand-Archive -LiteralPath $f -DestinationPath $out }
      else { & tar.exe -xf $f -C $out; if ($LASTEXITCODE -ne 0) { throw "tar failed for $($d.File)" } }
    }
  }
  if ($d.Copy) {
    $dest = Join-Path $root $d.Copy
    New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
    Copy-Item $f $dest -Force
  }
}
Write-Host 'third_party ready'
