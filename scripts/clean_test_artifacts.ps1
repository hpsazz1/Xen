param(
    [string]$AuxHost = 'xen-aux',
    [switch]$DryRun,
    [switch]$Force,
    [switch]$LocalOnly,
    [switch]$AuxOnly
)

$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
$OutputEncoding = [System.Text.UTF8Encoding]::new($false)

function Format-Size {
    param([int64]$Bytes)
    if ($Bytes -ge 1GB) { return '{0:N2} GB' -f ($Bytes / 1GB) }
    if ($Bytes -ge 1MB) { return '{0:N2} MB' -f ($Bytes / 1MB) }
    if ($Bytes -ge 1KB) { return '{0:N2} KB' -f ($Bytes / 1KB) }
    return "$Bytes B"
}

function Get-DirStats {
    param(
        [string]$Path,
        [string]$ExcludeTopDir = '',
        [string[]]$Extensions = @()
    )
    if (-not (Test-Path -LiteralPath $Path)) {
        return [pscustomobject]@{ Exists = $false; Files = 0; Bytes = [int64]0; Items = @() }
    }
    $items = @()
    foreach ($entry in (Get-ChildItem -LiteralPath $Path -Force -ErrorAction SilentlyContinue)) {
        if ($ExcludeTopDir -and $entry.Name -ieq $ExcludeTopDir) { continue }
        if ($entry.PSIsContainer) {
            $subFiles = Get-ChildItem -LiteralPath $entry.FullName -Recurse -File -Force -ErrorAction SilentlyContinue
            if ($Extensions.Count -gt 0) {
                $subFiles = $subFiles | Where-Object { $Extensions -contains $_.Extension.ToLowerInvariant() }
            }
            foreach ($f in $subFiles) { $items += $f }
        } else {
            if ($Extensions.Count -eq 0 -or $Extensions -contains $entry.Extension.ToLowerInvariant()) {
                $items += $entry
            }
        }
    }
    $bytes = [int64]0
    foreach ($f in $items) { $bytes += $f.Length }
    return [pscustomobject]@{ Exists = $true; Files = $items.Count; Bytes = $bytes; Items = $items }
}

function Clear-LocalTarget {
    param(
        [string]$Label,
        [string]$Path,
        [string]$ExcludeTopDir = '',
        [string[]]$Extensions = @()
    )
    $result = [ordered]@{
        Label        = $Label
        Path         = $Path
        BeforeFiles  = 0
        BeforeBytes  = [int64]0
        RemovedFiles = 0
        FreedBytes   = [int64]0
        SkippedFiles = 0
        SkippedNames = @()
        AfterFiles   = 0
    }
    if (-not (Test-Path -LiteralPath $Path)) {
        return [pscustomobject]$result
    }

    $before = Get-DirStats -Path $Path -ExcludeTopDir $ExcludeTopDir -Extensions $Extensions
    $result.BeforeFiles = $before.Files
    $result.BeforeBytes = $before.Bytes

    foreach ($f in $before.Items) {
        try {
            $size = $f.Length
            Remove-Item -LiteralPath $f.FullName -Force -ErrorAction Stop
            $result.RemovedFiles++
            $result.FreedBytes += $size
        } catch {
            $result.SkippedFiles++
            if ($result.SkippedNames.Count -lt 5) {
                $result.SkippedNames += $f.Name
            }
        }
    }

    # 清理已变空的子目录（跳过 ExcludedTopDir）
    if ($Extensions.Count -eq 0) {
        Get-ChildItem -LiteralPath $Path -Directory -Force -ErrorAction SilentlyContinue | ForEach-Object {
            if ($ExcludeTopDir -and $_.Name -ieq $ExcludeTopDir) { return }
            Get-ChildItem -LiteralPath $_.FullName -Recurse -Directory -Force -ErrorAction SilentlyContinue |
                Sort-Object { $_.FullName.Length } -Descending |
                ForEach-Object {
                    if (-not (Get-ChildItem -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue)) {
                        Remove-Item -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue
                    }
                }
            if (-not (Get-ChildItem -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue)) {
                Remove-Item -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue
            }
        }
    }

    $after = Get-DirStats -Path $Path -ExcludeTopDir $ExcludeTopDir -Extensions $Extensions
    $result.AfterFiles = $after.Files
    return [pscustomobject]$result
}

function Invoke-AuxPowerShell {
    param(
        [string]$HostAlias,
        [string]$ScriptText
    )
    $bytes = [System.Text.Encoding]::Unicode.GetBytes($ScriptText)
    $encoded = [Convert]::ToBase64String($bytes)
    $raw = & ssh -o BatchMode=yes -o ConnectTimeout=8 $HostAlias "powershell -NoProfile -NonInteractive -EncodedCommand $encoded" 2>&1
    $code = $LASTEXITCODE
    return [pscustomobject]@{ ExitCode = $code; Output = ($raw -join "`n") }
}

$recorderExts = @('.mkv', '.mp4', '.flv', '.ts', '.mov', '.jsonl', '.json', '.log', '.png')
$localTargets = @(
    @{ Label = '主机 OBS 日志';        Path = (Join-Path $env:APPDATA 'obs-studio\logs');            Exclude = '';              Exts = @() },
    @{ Label = '主机 XenRecorder';     Path = (Join-Path $env:USERPROFILE 'Videos\XenRecorder');     Exclude = 'libobs-config'; Exts = $recorderExts },
    @{ Label = '主机 Xen logs';        Path = 'E:\Xen\logs';                                         Exclude = '';              Exts = @() },
    @{ Label = '主机 Xen temp';        Path = 'E:\Xen\temp';                                         Exclude = '';              Exts = @() }
)

$auxLabels = @{
    aux_xen_logs  = '辅机 Xen logs'
    aux_xen_rt    = '辅机 Xen runtime缓存'
    aux_xen_dbg   = '辅机 Xen debug缓存'
    aux_xen_delta = '辅机历史差量备份(留1)'
    aux_obs_logs  = '辅机 OBS 日志'
    aux_rec       = '辅机 XenRecorder'
}

$auxScanScript = @'
$ErrorActionPreference = 'SilentlyContinue'
$ProgressPreference = 'SilentlyContinue'
$targets = @(
    @{ Key = 'aux_xen_logs'; Path = 'C:\XenLab\releases\Xen-current\logs';                 Exclude = '';              Exts = @() },
    @{ Key = 'aux_xen_rt';   Path = 'C:\XenLab\releases\Xen-current\cache\runtime';        Exclude = '';              Exts = @() },
    @{ Key = 'aux_xen_dbg';  Path = 'C:\XenLab\releases\Xen-current\cache\debug';          Exclude = '';              Exts = @() },
    @{ Key = 'aux_obs_logs'; Path = 'C:\Users\FoxOS_User\AppData\Roaming\obs-studio\logs'; Exclude = '';              Exts = @() },
    @{ Key = 'aux_rec';      Path = 'C:\Users\FoxOS_User\Videos\XenRecorder';              Exclude = 'libobs-config'; Exts = @('.mkv','.mp4','.flv','.ts','.mov','.jsonl','.json','.log','.png') }
)
$procs = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -match '^(Xen|XenRecorder|obs64)' } | ForEach-Object { "$($_.ProcessName)($($_.Id))" })
$rows = @()
foreach ($t in $targets) {
    $files = 0
    $bytes = [int64]0
    $exists = Test-Path -LiteralPath $t.Path
    if ($exists) {
        foreach ($entry in (Get-ChildItem -LiteralPath $t.Path -Force)) {
            if ($t.Exclude -and $entry.Name -ieq $t.Exclude) { continue }
            if ($entry.PSIsContainer) {
                foreach ($f in (Get-ChildItem -LiteralPath $entry.FullName -Recurse -File -Force)) {
                    if ($t.Exts.Count -eq 0 -or $t.Exts -contains $f.Extension.ToLowerInvariant()) {
                        $files++; $bytes += $f.Length
                    }
                }
            } else {
                if ($t.Exts.Count -eq 0 -or $t.Exts -contains $entry.Extension.ToLowerInvariant()) {
                    $files++; $bytes += $entry.Length
                }
            }
        }
    }
    $rows += [pscustomobject]@{ Key = $t.Key; Path = $t.Path; Exists = $exists; Files = $files; Bytes = $bytes }
}
$pkgRoot = 'C:\XenLab\releases\Xen-current'
$deltaFiles = 0; $deltaBytes = [int64]0
if (Test-Path -LiteralPath $pkgRoot) {
    $deltas = @(Get-ChildItem -LiteralPath $pkgRoot -Directory -Force | Where-Object { $_.Name -like '.worker-delta-*' } | Sort-Object LastWriteTime -Descending)
    if ($deltas.Count -gt 1) {
        foreach ($old in ($deltas | Select-Object -Skip 1)) {
            foreach ($f in (Get-ChildItem -LiteralPath $old.FullName -Recurse -File -Force)) {
                $deltaFiles++; $deltaBytes += $f.Length
            }
        }
    }
}
$rows += [pscustomobject]@{ Key = 'aux_xen_delta'; Path = "$pkgRoot\.worker-delta-*"; Exists = (Test-Path -LiteralPath $pkgRoot); Files = $deltaFiles; Bytes = $deltaBytes }
@{ Procs = $procs; Rows = $rows } | ConvertTo-Json -Depth 4 -Compress
'@

$auxCleanScript = @'
$ErrorActionPreference = 'SilentlyContinue'
$ProgressPreference = 'SilentlyContinue'
$targets = @(
    @{ Key = 'aux_xen_logs'; Path = 'C:\XenLab\releases\Xen-current\logs';                 Exclude = '';              Exts = @() },
    @{ Key = 'aux_xen_rt';   Path = 'C:\XenLab\releases\Xen-current\cache\runtime';        Exclude = '';              Exts = @() },
    @{ Key = 'aux_xen_dbg';  Path = 'C:\XenLab\releases\Xen-current\cache\debug';          Exclude = '';              Exts = @() },
    @{ Key = 'aux_obs_logs'; Path = 'C:\Users\FoxOS_User\AppData\Roaming\obs-studio\logs'; Exclude = '';              Exts = @() },
    @{ Key = 'aux_rec';      Path = 'C:\Users\FoxOS_User\Videos\XenRecorder';              Exclude = 'libobs-config'; Exts = @('.mkv','.mp4','.flv','.ts','.mov','.jsonl','.json','.log','.png') }
)
$rows = @()
foreach ($t in $targets) {
    $beforeFiles = 0; $beforeBytes = [int64]0; $removed = 0; $freed = [int64]0; $skipped = 0; $afterFiles = 0
    if (Test-Path -LiteralPath $t.Path) {
        $items = @()
        foreach ($entry in (Get-ChildItem -LiteralPath $t.Path -Force)) {
            if ($t.Exclude -and $entry.Name -ieq $t.Exclude) { continue }
            if ($entry.PSIsContainer) {
                foreach ($f in (Get-ChildItem -LiteralPath $entry.FullName -Recurse -File -Force)) {
                    if ($t.Exts.Count -eq 0 -or $t.Exts -contains $f.Extension.ToLowerInvariant()) { $items += $f }
                }
            } else {
                if ($t.Exts.Count -eq 0 -or $t.Exts -contains $entry.Extension.ToLowerInvariant()) { $items += $entry }
            }
        }
        $beforeFiles = $items.Count
        foreach ($f in $items) { $beforeBytes += $f.Length }
        foreach ($f in $items) {
            try {
                $sz = $f.Length
                Remove-Item -LiteralPath $f.FullName -Force -ErrorAction Stop
                $removed++; $freed += $sz
            } catch {
                $skipped++
            }
        }
        if ($t.Exts.Count -eq 0) {
            Get-ChildItem -LiteralPath $t.Path -Directory -Force | ForEach-Object {
                if ($t.Exclude -and $_.Name -ieq $t.Exclude) { return }
                Remove-Item -LiteralPath $_.FullName -Recurse -Force -ErrorAction SilentlyContinue
            }
        }
        foreach ($entry in (Get-ChildItem -LiteralPath $t.Path -Force)) {
            if ($t.Exclude -and $entry.Name -ieq $t.Exclude) { continue }
            if ($entry.PSIsContainer) {
                foreach ($f in (Get-ChildItem -LiteralPath $entry.FullName -Recurse -File -Force)) {
                    if ($t.Exts.Count -eq 0 -or $t.Exts -contains $f.Extension.ToLowerInvariant()) { $afterFiles++ }
                }
            } else {
                if ($t.Exts.Count -eq 0 -or $t.Exts -contains $entry.Extension.ToLowerInvariant()) { $afterFiles++ }
            }
        }
    }
    $rows += [pscustomobject]@{
        Key = $t.Key; Path = $t.Path; BeforeFiles = $beforeFiles; BeforeBytes = $beforeBytes
        RemovedFiles = $removed; FreedBytes = $freed; SkippedFiles = $skipped; AfterFiles = $afterFiles
    }
}
$pkgRoot = 'C:\XenLab\releases\Xen-current'
$dBefore = 0; $dBytes = [int64]0; $dRemoved = 0; $dFreed = [int64]0; $dSkipped = 0; $dAfter = 0
if (Test-Path -LiteralPath $pkgRoot) {
    $deltas = @(Get-ChildItem -LiteralPath $pkgRoot -Directory -Force | Where-Object { $_.Name -like '.worker-delta-*' } | Sort-Object LastWriteTime -Descending)
    if ($deltas.Count -gt 1) {
        foreach ($old in ($deltas | Select-Object -Skip 1)) {
            $oldFiles = @(Get-ChildItem -LiteralPath $old.FullName -Recurse -File -Force)
            $dBefore += $oldFiles.Count
            foreach ($f in $oldFiles) { $dBytes += $f.Length }
            try {
                Remove-Item -LiteralPath $old.FullName -Recurse -Force -ErrorAction Stop
                $dRemoved += $oldFiles.Count
                foreach ($f in $oldFiles) { $dFreed += $f.Length }
            } catch {
                $dSkipped += $oldFiles.Count
                $dAfter += $oldFiles.Count
            }
        }
    }
}
$rows += [pscustomobject]@{
    Key = 'aux_xen_delta'; Path = "$pkgRoot\.worker-delta-*"; BeforeFiles = $dBefore; BeforeBytes = $dBytes
    RemovedFiles = $dRemoved; FreedBytes = $dFreed; SkippedFiles = $dSkipped; AfterFiles = $dAfter
}
$rows | ConvertTo-Json -Depth 3 -Compress
'@

Write-Host '============================================================' -ForegroundColor Cyan
Write-Host '  Xen 主辅机测试产物一键清理' -ForegroundColor Cyan
if ($DryRun) { Write-Host '  [模式] 仅预览 (DryRun)，不会删除任何文件' -ForegroundColor Yellow }
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host '保留项: human-motion(人手轨迹)、datasets(自动采集素材)、config.ini、settings.json、models、tensorrt、radar、grenade、recoil、最新回滚锚点、libobs-config' -ForegroundColor DarkGray
Write-Host ''

$totalFiles = 0
$totalBytes = [int64]0
$auxReachable = $false

# 1. 扫描主机
if (-not $AuxOnly) {
    $localProcs = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -match '^(Xen|XenRecorder|obs64)' })
    if ($localProcs.Count -gt 0) {
        $procList = ($localProcs | ForEach-Object { "$($_.ProcessName)($($_.Id))" }) -join ', '
        Write-Host "[提示] 主机正在运行: $procList（被占用的当前日志会自动跳过）" -ForegroundColor Yellow
    }
    Write-Host '[主机扫描]' -ForegroundColor White
    foreach ($t in $localTargets) {
        $st = Get-DirStats -Path $t.Path -ExcludeTopDir $t.Exclude -Extensions $t.Exts
        $totalFiles += $st.Files
        $totalBytes += $st.Bytes
        if ($st.Exists) {
            Write-Host ("  {0,-18} {1,7} 个文件  {2,10}  ({3})" -f $t.Label, $st.Files, (Format-Size $st.Bytes), $t.Path)
        } else {
            Write-Host ("  {0,-18}  (目录不存在)  ({1})" -f $t.Label, $t.Path) -ForegroundColor DarkGray
        }
    }
    Write-Host ''
}

# 2. 扫描辅机
if (-not $LocalOnly) {
    Write-Host "[辅机扫描 ($AuxHost)]" -ForegroundColor White
    $scanRes = Invoke-AuxPowerShell -HostAlias $AuxHost -ScriptText $auxScanScript
    $jsonLine = ($scanRes.Output -split "`r?`n" | Where-Object { $_.Trim().StartsWith('{') } | Select-Object -Last 1)
    if ($scanRes.ExitCode -eq 0 -and $jsonLine) {
        $auxReachable = $true
        $auxData = $jsonLine | ConvertFrom-Json
        if ($auxData.Procs -and $auxData.Procs.Count -gt 0) {
            Write-Host ("[提示] 辅机正在运行: {0}（被占用的文件会自动跳过）" -f ($auxData.Procs -join ', ')) -ForegroundColor Yellow
        }
        foreach ($row in $auxData.Rows) {
            $lbl = if ($auxLabels.ContainsKey($row.Key)) { $auxLabels[$row.Key] } else { $row.Key }
            $totalFiles += [int]$row.Files
            $totalBytes += [int64]$row.Bytes
            if ($row.Exists) {
                Write-Host ("  {0,-18} {1,7} 个文件  {2,10}  ({3})" -f $lbl, $row.Files, (Format-Size ([int64]$row.Bytes)), $row.Path)
            } else {
                Write-Host ("  {0,-18}  (目录不存在)  ({1})" -f $lbl, $row.Path) -ForegroundColor DarkGray
            }
        }
    } else {
        Write-Host "  [警告] 无法连接辅机 $AuxHost（SSH 返回 $($scanRes.ExitCode)），将跳过辅机清理。" -ForegroundColor Red
    }
    Write-Host ''
}

Write-Host ("合计待清理: {0} 个文件，约 {1}" -f $totalFiles, (Format-Size $totalBytes)) -ForegroundColor Cyan

if ($DryRun) {
    Write-Host '预览完成，未执行删除。' -ForegroundColor Green
    exit 0
}

if ($totalFiles -eq 0) {
    Write-Host '当前没有需要清理的日志或录制文件。' -ForegroundColor Green
    exit 0
}

if (-not $Force) {
    $ans = Read-Host '确认清理以上文件？输入 Y 并回车继续，其他任意键取消'
    if ($ans -notmatch '^[Yy]$') {
        Write-Host '已取消，未删除任何文件。' -ForegroundColor Yellow
        exit 0
    }
}

Write-Host ''
Write-Host '开始清理...' -ForegroundColor Cyan
$totalFreed = [int64]0
$totalRemoved = 0
$totalSkipped = 0

if (-not $AuxOnly) {
    foreach ($t in $localTargets) {
        $r = Clear-LocalTarget -Label $t.Label -Path $t.Path -ExcludeTopDir $t.Exclude -Extensions $t.Exts
        $totalFreed += $r.FreedBytes
        $totalRemoved += $r.RemovedFiles
        $totalSkipped += $r.SkippedFiles
        $skipNote = if ($r.SkippedFiles -gt 0) { " | 跳过 $($r.SkippedFiles) ($($r.SkippedNames -join ', '))" } else { '' }
        Write-Host ("  {0,-18} 移除 {1,6} / 释放 {2,10} / 剩余 {3}{4}" -f $r.Label, $r.RemovedFiles, (Format-Size $r.FreedBytes), $r.AfterFiles, $skipNote)
    }
}

if (-not $LocalOnly -and $auxReachable) {
    $cleanRes = Invoke-AuxPowerShell -HostAlias $AuxHost -ScriptText $auxCleanScript
    $jsonLine = ($cleanRes.Output -split "`r?`n" | Where-Object { $_.Trim().StartsWith('[') -or $_.Trim().StartsWith('{') } | Select-Object -Last 1)
    if ($cleanRes.ExitCode -eq 0 -and $jsonLine) {
        $auxRows = $jsonLine | ConvertFrom-Json
        if ($auxRows -isnot [System.Array]) { $auxRows = @($auxRows) }
        foreach ($r in $auxRows) {
            $lbl = if ($auxLabels.ContainsKey($r.Key)) { $auxLabels[$r.Key] } else { $r.Key }
            $totalFreed += [int64]$r.FreedBytes
            $totalRemoved += [int]$r.RemovedFiles
            $totalSkipped += [int]$r.SkippedFiles
            $skipNote = if ([int]$r.SkippedFiles -gt 0) { " | 跳过 $($r.SkippedFiles)" } else { '' }
            Write-Host ("  {0,-18} 移除 {1,6} / 释放 {2,10} / 剩余 {3}{4}" -f $lbl, $r.RemovedFiles, (Format-Size ([int64]$r.FreedBytes)), $r.AfterFiles, $skipNote)
        }
    } else {
        Write-Host "  [警告] 辅机清理执行失败（SSH 返回 $($cleanRes.ExitCode)）。" -ForegroundColor Red
    }
}

Write-Host ''
Write-Host ("清理完成：移除 {0} 个文件，释放 {1}，跳过 {2} 个占用文件。" -f $totalRemoved, (Format-Size $totalFreed), $totalSkipped) -ForegroundColor Green
