param([string]$RepositoryRoot = (Split-Path -Parent $PSScriptRoot))
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $RepositoryRoot 'scripts/path_safety.psm1') -Force
function Import-Functions([string]$Path) {
    $tokens = $null; $errors = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($Path, [ref]$tokens, [ref]$errors)
    if ($errors.Count) { throw ($errors | Out-String) }
    foreach ($function in $ast.FindAll({ param($node) $node -is [Management.Automation.Language.FunctionDefinitionAst] }, $false)) {
        . ([scriptblock]::Create($function.Extent.Text.Replace('function ', 'function global:')))
    }
}
Import-Functions (Join-Path $RepositoryRoot 'scripts/benchmark_runtime.ps1')
$root = Join-Path ([IO.Path]::GetTempPath()) ('xen-publication-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $root | Out-Null
try {
    # 使用真实替换函数，避免依赖 ONNX 环境或连接辅机。
    Import-Functions (Join-Path $RepositoryRoot 'scripts/deploy_model.ps1')
    $incoming = Join-Path $root 'incoming.onnx'
    $deployed = Join-Path $root 'active.onnx'
    $previous = Join-Path $root 'active.onnx.bak'
    [IO.File]::WriteAllText($incoming, 'model-b')
    [IO.File]::WriteAllText($deployed, 'model-a')
    Copy-FileAtomically -SourcePath $incoming -TargetPath $deployed -BackupPath $previous
    if (-not (Test-Path -LiteralPath $previous -PathType Leaf) -or
        [IO.File]::ReadAllText($previous) -cne 'model-a' -or
        [IO.File]::ReadAllText($deployed) -cne 'model-b') {
        throw '同名换版必须保留被替换的模型字节'
    }
    [IO.File]::WriteAllText($incoming, 'model-c')
    $refused = $false
    try {
        Copy-FileAtomically -SourcePath $incoming -TargetPath $deployed -BackupPath $previous
    } catch { $refused = $true }
    if (-not $refused -or [IO.File]::ReadAllText($previous) -cne 'model-a' -or
        [IO.File]::ReadAllText($deployed) -cne 'model-b') {
        throw '备份冲突必须拒绝替换并保留现有模型和原备份'
    }
    Write-Host '同名模型换版与备份冲突保护通过'

    $ort = Join-Path $root 'ort'; $opencv = Join-Path $root 'opencv/build/x64/vc16/lib'
    $crt = Join-Path $root 'VS/VC/Redist/MSVC/14.44/x64/Microsoft.VC143.CRT'
    foreach ($directory in @($ort, $opencv, $crt)) { New-Item -ItemType Directory -Path $directory -Force | Out-Null }
    $dll = Join-Path $crt 'vcruntime140.dll'; [IO.File]::WriteAllText($dll, 'official-crt')
    $cache = Join-Path $root 'CMakeCache.txt'
    @("ONNXRUNTIME_ROOT:PATH=$ort", "OpenCV_DIR:PATH=$opencv", "XEN_MSVC_REDIST_ROOT:PATH=$crt") | Set-Content $cache
    $files = @{ 'vcruntime140.dll' = @{ sha256 = (Get-FileHash $dll).Hash } }
    Assert-RuntimeDllOrigins $files $cache 'cpu' | Out-Null
    $files['vcruntime140.dll'].sha256 = ('0' * 64)
    $rejected = $false
    try { Assert-RuntimeDllOrigins $files $cache 'cpu' | Out-Null } catch { $rejected = $true }
    if (-not $rejected) { throw 'Changed CRT must be rejected' }
    Write-Host 'F17 official CRT origin PASS'
    Import-Functions (Join-Path $RepositoryRoot 'scripts/benchmark_detector_videos.ps1')
    $csv = Join-Path $root 'report.csv'; $json = Join-Path $root 'report.json'
    $pending = Join-Path $root 'new.csv'
    [IO.File]::WriteAllText($csv, 'old-csv'); [IO.File]::WriteAllText($json, 'old-json')
    [IO.File]::WriteAllText($pending, 'new-csv')
    $script:failTarget = $json
    $script:jsonRenameReached = $false
    function global:Publish-ExistingFileAtomically([string]$Source, [string]$Destination) {
        if ($Destination -eq $script:failTarget) {
            $script:jsonRenameReached = $true
            if ($script:parallelCsvChange) { [IO.File]::WriteAllText($script:csvTarget, 'parallel-csv') }
            throw 'injected JSON rename failure'
        }
        if (Test-Path -LiteralPath $Destination) {
            $backup = $Destination + '.mock-backup-' + [guid]::NewGuid().ToString('N')
            [IO.File]::Replace($Source, $Destination, $backup)
            Remove-Item -LiteralPath $backup -Force
        }
        else { [IO.File]::Move($Source, $Destination) }
    }
    function global:Publish-JsonAtomically($Value, [string]$Path) {
        if ($Path -eq $script:failTarget) { throw 'injected JSON publication failure' }
        [IO.File]::WriteAllText($Path, ($Value | ConvertTo-Json -Depth 8))
    }
    try {
        if (Get-Command Publish-BenchmarkReport -ErrorAction SilentlyContinue) {
            Publish-BenchmarkReport $pending $csv @{ report = @{} } $json
        } else {
            Publish-ExistingFileAtomically $pending $csv
            Publish-JsonAtomically @{ report = @{} } $json
        }
        throw 'Expected publication failure'
    } catch { if ($_.Exception.Message -eq 'Expected publication failure') { throw } }
    if (-not $script:jsonRenameReached -or [IO.File]::ReadAllText($csv) -ne 'old-csv' -or [IO.File]::ReadAllText($json) -ne 'old-json') {
        throw 'F18 failed JSON publication left CSV/JSON from different runs'
    }
    Write-Host 'F18 paired publication rollback PASS'
    [IO.File]::WriteAllText($pending, 'new-csv')
    $script:parallelCsvChange = $true; $script:csvTarget = $csv
    $rejected = $false
    try { Publish-BenchmarkReport $pending $csv @{ report = @{} } $json } catch { $rejected = $true; $csvFailure = $_.Exception.Message }
    if (-not $rejected -or [IO.File]::ReadAllText($csv) -ne 'parallel-csv' -or
        @(Get-ChildItem $root -Filter 'report.csv.backup-*').Count -ne 1) {
        throw "F18 recovery must preserve concurrent CSV changes and recovery backup: content=$([IO.File]::ReadAllText($csv)); backups=$(@(Get-ChildItem $root -Filter 'report.csv.backup-*').Count); error=$csvFailure"
    }
    $script:parallelCsvChange = $false
    Write-Host 'F18 recovery preserves concurrent CSV change PASS'
    $applyScript = Join-Path $RepositoryRoot 'scripts/apply_worker_delta.ps1'
    $tools = @('tools/aim_report.ps1',
        'tools/aim_control_diagnostics.ps1', 'tools/aim_fixed_scene_analysis.ps1')
    function New-DeltaFixture([string]$Name) {
        $package = Join-Path $root $Name
        $stageName = '.worker-delta-' + [guid]::NewGuid().ToString('N')
        $stage = Join-Path $package $stageName
        $records = @(); $files = @()
        foreach ($relative in $tools) {
            foreach ($base in @($package, $stage)) {
                $path = Join-Path $base $relative
                New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
                [IO.File]::WriteAllText($path, $(if ($base -eq $package) { "old-$relative" } else { "new-$relative" }))
            }
            $new = Join-Path $stage $relative
            $newHash = (Get-FileHash $new).Hash.ToLowerInvariant()
            $records += @{ path = $relative; sha256 = $newHash; size = (Get-Item $new).Length; runtime = ''; source = 'fixture' }
            $files += @{ path = $relative; old_sha256 = (Get-FileHash (Join-Path $package $relative)).Hash.ToLowerInvariant(); new_sha256 = $newHash }
        }
        [IO.File]::WriteAllText((Join-Path $package 'manifest.json'), 'old-manifest')
        $manifest = @{ schema = 1; product = 'Xen'; git_commit = ('a' * 40); runtimes = @(); files = $records }
        [IO.File]::WriteAllText((Join-Path $stage 'manifest.json'), ($manifest | ConvertTo-Json -Depth 8))
        $files += @{ path = 'manifest.json'; old_sha256 = (Get-FileHash (Join-Path $package 'manifest.json')).Hash.ToLowerInvariant();
            new_sha256 = (Get-FileHash (Join-Path $stage 'manifest.json')).Hash.ToLowerInvariant() }
        $protected = @()
        foreach ($relative in @('config.ini', 'cache/model-workspace/settings.json')) {
            $path = Join-Path $package $relative
            New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
            [IO.File]::WriteAllText($path, 'preserved')
            $protected += @{ path = $relative; sha256 = (Get-FileHash $path).Hash.ToLowerInvariant() }
        }
        @{ schema = 1; runtime = 'nvidia'; aim_tools_only = $true; files = $files; protected_files = $protected } |
            ConvertTo-Json -Depth 8 | Set-Content (Join-Path $stage 'delta.json')
        return @{ PackageRoot = $package; StageName = $stageName }
    }
    function Assert-DeltaRestored($Parameters) {
        foreach ($relative in $tools) {
            if ([IO.File]::ReadAllText((Join-Path $Parameters.PackageRoot $relative)) -ne "old-$relative") {
                throw "F15 rollback failed for $relative"
            }
        }
        if ([IO.File]::ReadAllText((Join-Path $Parameters.PackageRoot 'manifest.json')) -ne 'old-manifest') {
            throw 'F15 manifest rollback failed'
        }
    }
    $parameters = New-DeltaFixture 'lost-ssh-receipt'
    & $applyScript @parameters
    # 远端完成后回执丢失：恢复依赖落盘意图及实际哈希，不能把未知解释为成功。
    & $applyScript @parameters -Rollback
    Assert-DeltaRestored $parameters
    & $applyScript @parameters -Rollback
    Assert-DeltaRestored $parameters
    Write-Host 'F15 lost-receipt recovery and idempotent rollback PASS'
    $parameters = New-DeltaFixture 'manifest-locked'
    $handle = [IO.File]::Open((Join-Path $parameters.PackageRoot 'manifest.json'), [IO.FileMode]::Open,
        [IO.FileAccess]::Read, [IO.FileShare]::Read)
    $rejected = $false
    try { & $applyScript @parameters } catch { $rejected = $true } finally { $handle.Dispose() }
    if (-not $rejected) { throw 'Expected locked manifest rejection' }
    $journal = Get-Content (Join-Path $parameters.PackageRoot "$($parameters.StageName)/rollback.json") -Raw | ConvertFrom-Json
    if (@($journal.entries).Count -ne 4) { throw 'Manifest failure must occur after all three tool replacements' }
    Assert-DeltaRestored $parameters
    Write-Host 'F15 locked manifest rolls back already replaced tools PASS'
    $parameters = New-DeltaFixture 'concurrent-publisher'
    $handle = [IO.File]::Open((Join-Path $parameters.PackageRoot '.worker-delta.lock'), [IO.FileMode]::OpenOrCreate,
        [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
    $rejected = $false
    try { & $applyScript @parameters } catch { $rejected = $true } finally { $handle.Dispose() }
    if (-not $rejected) { throw 'Expected concurrent publisher rejection' }
    Assert-DeltaRestored $parameters
    Write-Host 'F15 concurrent publisher lock PASS'
    $parameters = New-DeltaFixture 'reparse-lock'
    $outside = Join-Path $root 'outside-lock-target'
    New-Item -ItemType Directory -Path $outside | Out-Null
    $lockPath = Join-Path $parameters.PackageRoot '.worker-delta.lock'
    New-Item -ItemType Junction -Path $lockPath -Target $outside | Out-Null
    $rejection = ''
    try { & $applyScript @parameters } catch { $rejection = $_.Exception.Message }
    if ($rejection -notmatch 'reparse point') { throw 'F15 lock reparse leaf must be rejected by path contract' }
    # 只删除本测试创建的junction本身，保留目标目录供后续核对。
    [IO.Directory]::Delete($lockPath)
    Assert-DeltaRestored $parameters
    $lockPath = "$csv.publish.lock"
    Remove-Item -LiteralPath $lockPath -Force
    New-Item -ItemType Junction -Path $lockPath -Target $outside | Out-Null
    [IO.File]::WriteAllText($pending, 'new-csv')
    $rejection = ''
    try { Publish-BenchmarkReport $pending $csv @{ report = @{} } $json } catch { $rejection = $_.Exception.Message }
    if ($rejection -notmatch 'reparse point') { throw 'F18 lock reparse leaf must be rejected by path contract' }
    [IO.Directory]::Delete($lockPath)
    Write-Host 'F15/F18 lock reparse leaf rejection PASS'
    $parameters = New-DeltaFixture 'changed-after-apply'
    & $applyScript @parameters
    $changed = Join-Path $parameters.PackageRoot $tools[0]
    [IO.File]::WriteAllText($changed, 'parallel-user-change')
    $rejected = $false
    try { & $applyScript @parameters -Rollback } catch { $rejected = $true }
    if (-not $rejected -or [IO.File]::ReadAllText($changed) -ne 'parallel-user-change') {
        throw 'F15 recovery must preserve concurrent user changes'
    }
    Write-Host 'F15 recovery preserves concurrent user changes PASS'
} finally { Remove-Item -LiteralPath $root -Recurse -Force }
