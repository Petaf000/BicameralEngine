# ビルドの順番待ち(T-1376・2026-12-01): 同じ PC の全部のランナー(本体・各作業ツリー)で、CPU を全部使う重い仕事
# (build の configure + ビルド・tidy)を同時に $BuildSlots 本までにする。CPU だけの試験と GPU の試験はここでは絞らない。
# 測った値(docs/design/25-reset/review-list.md §5.2): ほかと重ならないビルドは中央値 77 秒・2 本以上と重なると 709 秒。
# 形は GPU の順番待ち(_gpulock.ps1)と同じ名前付きミューテックスで、枠の数だけ名前を変えて並べ、空いた枠を 1 つ取る。
# (Semaphore にしないのは、持っていたジョブが殺された時にミューテックスなら OS が放棄として返すが、Semaphore の枠は戻らないため)
# 待った秒は GPU の順番待ちと同じ $env:JOB_GPU_WAIT のファイルに足す(ランナーはジョブの上限からこの分を除く。T-0426)。
. "$PSScriptRoot\_gpulock.ps1"

# ↓ 同時のビルドの上限。変える時はここだけ(全部の作業ツリーが同じ値の版になるまで、枠の名前の数が食い違う点に注意)
$script:BuildSlots = 2
$script:BuildLockPrefix = 'Local\BicameralEngineBuild'
$script:BuildLocks = $null
$script:BuildLockHeld = -1

# 枠のどれか 1 つを $Ms ミリ秒まで待って取る(-1 = 取れるまで)。取れた枠の番号、取れなければ -1
function Wait-BuildSlot([int]$Ms) {
  try {
    $i = [System.Threading.WaitHandle]::WaitAny([System.Threading.WaitHandle[]]$script:BuildLocks, $Ms)
    if ($i -eq [System.Threading.WaitHandle]::WaitTimeout) { return -1 }
    return $i
  } catch {
    $e = $_.Exception
    while ($e -and -not ($e -is [System.Threading.AbandonedMutexException])) { $e = $e.InnerException }
    if (-not $e) { throw }
    Write-Host "[build] 前の持ち主が終わらずに消えた(枠 $($e.MutexIndex)。取れたものとして続ける)"
    return $e.MutexIndex
  }
}

function Enter-BuildLock([string]$What) {
  $script:BuildLocks = @(for ($k = 0; $k -lt $script:BuildSlots; $k++) { New-Object System.Threading.Mutex($false, "$($script:BuildLockPrefix)$k") })
  $start = Get-Date
  $i = Wait-BuildSlot 0
  if ($i -lt 0) {
    Write-Host "[build] ビルドの順番待ち: $What(全部のランナーで同時に $($script:BuildSlots) 本まで)"
    Write-GpuWaitFile ([string][DateTimeOffset]::UtcNow.ToUnixTimeSeconds())
    $i = Wait-BuildSlot -1
    $waited = [int]((Get-Date) - $start).TotalSeconds
    $script:GpuWaitTotalSec += $waited
    Write-GpuWaitFile ''
    Write-Host "[build] 取れた(待った $waited 秒・枠 $i): $What"
  } else {
    Write-Host "[build] 待たずに取れた(枠 $i): $What"
  }
  $script:BuildLockHeld = $i
}

function Exit-BuildLock {
  if ($null -eq $script:BuildLocks) { return }
  if ($script:BuildLockHeld -ge 0) { try { $script:BuildLocks[$script:BuildLockHeld].ReleaseMutex() } catch { } }
  foreach ($m in $script:BuildLocks) { $m.Dispose() }
  $script:BuildLocks = $null
  $script:BuildLockHeld = -1
}
