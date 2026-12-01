# timeout: 2400
# ビルド: CMakePresets.json のプリセットで configure + build。
#   job.py build                   → debug
#   job.py build -Preset release
#   job.py build -Clean            → ビルドフォルダを消してから
# configure + ビルドは、全部のランナーで同時に 2 本まで(_buildlock.ps1。T-1376)。空くまで「ビルドの順番待ち」と出して待つ。
param(
  [ValidateSet('debug', 'release', 'profile')][string]$Preset = 'debug',
  [switch]$Clean,
  [string]$Target = ''
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\_vsenv.ps1"
. "$PSScriptRoot\_buildlock.ps1"
# 以降の外部コマンド(cmake/ctest/exe)は終了コードで判定する。PS 5.1 は 'Stop' だと stderr への警告だけで止まる
$ErrorActionPreference = 'Continue'

$bin = Join-Path (Get-Location) "out\build\$Preset"
if ($Clean -and (Test-Path $bin)) { Remove-Item -Recurse -Force $bin }

# configure も枠の中に入れる(vcpkg の「Detecting compiler hash」が並走の時だけ 10〜30 分止まった。review-list §5.2)
Enter-BuildLock "build $Preset"
$code = 0
try {
  cmake --preset $Preset
  if ($LASTEXITCODE) {
    $code = $LASTEXITCODE; Write-Host "CONFIGURE FAILED ($code)"
  } else {
    $args2 = @('--build', '--preset', $Preset)
    if ($Target) { $args2 += @('--target', $Target) }
    cmake @args2
    if ($LASTEXITCODE) { $code = $LASTEXITCODE; Write-Host "BUILD FAILED ($code)" } else { Write-Host "BUILD OK ($Preset)" }
  }
} finally { Exit-BuildLock }
exit $code
