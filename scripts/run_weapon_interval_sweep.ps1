[CmdletBinding()]
param(
    [string]$TaskId = 'XEN-WEAPON-INTERVAL-20261222-001',
    [string]$AuxHost = 'xen-aux',
    [string]$AuxProbeDir = 'C:\XenLab\temp\XEN-WEAPON-INTERVAL-20261222-001',
    [string]$AuxConfig = 'C:\XenLab\releases\Xen-current\config.ini',
    [string]$RecorderExe = 'E:\Xen\cache\tools\recorder\XenRecorder.exe',
    [string]$PythonExe = 'C:\Program Files\Python312\python.exe',
    [string]$OutputRoot = 'E:\Xen\docs\evidence\XEN-WEAPON-INTERVAL-20261222-001',
    [string[]]$Weapons = @(),
    [string]$IntervalsOverride = '',
    [ValidateRange(1,32)][int]$ShotsPerStep = 6,
    [int]$ShotHoldMs = 0,
    [int]$RecordFps = 120,
    [switch]$AllowPhysicalOutput
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if (-not $AllowPhysicalOutput) {
    throw '需要显式传入 -AllowPhysicalOutput 以执行真实 KMBOX 扫频测录。'
}

$utf8NoBom = New-Object Text.UTF8Encoding($false)
$bridge = Join-Path $PSScriptRoot 'cs2_f8_bridge.py'
$analyzer = Join-Path $PSScriptRoot 'analyze_weapon_intervals.py'
$kmboxClientLocal = Join-Path $PSScriptRoot 'kmbox_net_client.ps1'
$tempRoot = Join-Path 'E:\Xen\temp' $TaskId
New-Item -ItemType Directory -Force -Path $OutputRoot, $tempRoot | Out-Null

# 同步最新 kmbox_net_client.ps1 到辅机探测目录，确保定时修复生效
if ($AuxHost -notmatch '^[A-Za-z0-9_.]+(-[A-Za-z0-9_.]+)*$' -or
    $AuxProbeDir -notmatch '^C:\\XenLab\\temp\\[A-Za-z0-9_-]+$' -or
    $AuxConfig -notmatch '^C:\\XenLab\\releases\\[A-Za-z0-9_-]+\\config\.ini$') { throw '辅机路径无效' }
$guardRoot = Join-Path '\\192.168.3.20\XenLab$\temp' (Split-Path $AuxProbeDir -Leaf)
if (-not (Test-Path -LiteralPath $guardRoot)) { throw '训练场监护共享不可用' }
$opts = @('-o','BatchMode=yes','-o','StrictHostKeyChecking=yes','-o','ConnectTimeout=5')
$staged = Join-Path $guardRoot ("kmbox-" + [guid]::NewGuid().ToString('N') + ".tmp")
Copy-Item -LiteralPath $kmboxClientLocal -Destination $staged -ErrorAction Stop
if ((Get-FileHash -LiteralPath $staged).Hash -ne (Get-FileHash $kmboxClientLocal).Hash) { throw '探针暂存校验失败' }
$target = Join-Path $guardRoot 'kmbox_net_client.ps1'
if (Test-Path -LiteralPath $target) { [IO.File]::Replace($staged, $target, ($staged + '.previous')) }
else { [IO.File]::Move($staged, $target) }
if ((Get-FileHash $target).Hash -ne (Get-FileHash $kmboxClientLocal).Hash) { throw '探针回读失败' }

# 目标 9 把武器与阶梯扫频间隔 (ms)：覆盖理论最小射速下方 -> 临界 -> 稳定点射
$weaponSpecs = [ordered]@{
    weapon_m4a1_silencer = @{ canonical='m4a1_s'; slot='slot1'; intervals=@(85, 95, 100, 105, 115, 135, 180, 260, 340); hold=25 }
    weapon_m4a1          = @{ canonical='m4a4';   slot='slot1'; intervals=@(75, 85, 90, 95, 105, 125, 180, 260, 340); hold=25 }
    weapon_ak47          = @{ canonical='ak47';   slot='slot1'; intervals=@(85, 95, 100, 105, 115, 135, 200, 300, 380); hold=25 }
    weapon_famas         = @{ canonical='famas';  slot='slot1'; intervals=@(75, 85, 90, 95, 105, 125, 180, 260, 340); hold=25 }
    weapon_galilar       = @{ canonical='galil';  slot='slot1'; intervals=@(75, 85, 90, 95, 105, 125, 200, 280, 360); hold=25 }
    weapon_deagle        = @{ canonical='deagle'; slot='slot2'; intervals=@(190, 215, 225, 235, 250, 280, 360, 480, 600); hold=35 }
    weapon_tec9          = @{ canonical='tec9';   slot='slot2'; intervals=@(100, 115, 120, 130, 145, 175, 240, 320); hold=30 }
    weapon_usp_silencer  = @{ canonical='usp_s';  slot='slot2'; intervals=@(150, 165, 170, 180, 200, 240, 320, 420); hold=35 }
    weapon_glock         = @{ canonical='glock';  slot='slot2'; intervals=@(130, 145, 150, 160, 180, 220, 300, 400); hold=30 }
}

if ($Weapons.Count -eq 0) {
    $Weapons = @($weaponSpecs.Keys)
}

function Get-PracticeWeapon {
    # Xen 退出后只监听训练场 GSI，读取目标武器名，不保留原始报文。
    $source = @'
$ErrorActionPreference = 'Stop'
if (Get-Process -Name Xen -ErrorAction SilentlyContinue) { throw 'Xen active' }
$server = [Net.HttpListener]::new()
$server.Prefixes.Add('http://192.168.3.20:5013/')
try {
    $server.Start()
    $until=[DateTime]::UtcNow.AddSeconds(7)
    while ([DateTime]::UtcNow -lt $until) {
        $next=$server.GetContextAsync()
        if (-not $next.Wait(7000)) {break}
        $context=$next.Result
        $request=$context.Request
        $ok=$request.RemoteEndPoint.Address.ToString() -eq '192.168.3.10' -and $request.HttpMethod -eq 'POST' -and $request.ContentLength64 -gt 0 -and $request.ContentLength64 -lt 131072
        if ($ok) {
            $reader=[IO.StreamReader]::new($request.InputStream)
            $body=$reader.ReadToEnd()
            $reader.Dispose()
        }
        $context.Response.StatusCode=200
        $context.Response.Close()
        if (-not $ok) {continue}
        $doc=$body | ConvertFrom-Json
        $active=@($doc.player.weapons.PSObject.Properties.Value | Where-Object {$_.state -eq 'active'})
        if ($active.Count -eq 1 -and $doc.player.state.health -gt 0 -and $doc.map.name -eq 'de_dust2') {
            [ordered]@{valid=$true;map='de_dust2';held_weapon=@{raw=$active[0].name}} | ConvertTo-Json -Compress
            return
        }
    }
    throw 'GSI unavailable'
} finally { $server.Close() }
'@
    $encoded=[Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($source))
    $result=ssh @opts $AuxHost "powershell -NoProfile -NonInteractive -EncodedCommand $encoded" 2>$null
    if ($LASTEXITCODE -ne 0) {throw '未收到单人训练场持枪回执'}
    return ($result | ConvertFrom-Json)
}

function Invoke-Cs2Cmd([string[]]$Cmds) {
    & $PythonExe $bridge --check-private | Out-Null
    if ($LASTEXITCODE -ne 0) { throw '需要私人训练场' }
    & $PythonExe $bridge @Cmds | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "CS2 F8 cmd failed: $($Cmds -join '; ')" }
}

# 初始化训练场视角与弹孔显示：de_dust2 T出生点面向干净平坦墙面（抬高视角避开栏杆与门铃），使用 sv_infinite_ammo 2 使弹匣数字真实逐发递减
Write-Host "[SWEEP] 初始化 CS2 训练场环境..."
Invoke-Cs2Cmd @(
    'sv_cheats 1',
    'bot_kick',
    'mp_give_player_c4 0',
    'mp_roundtime_defuse 60',
    'mp_freezetime 0',
    'sv_infinite_ammo 2',
    'sv_showimpacts 2',
    'sv_showimpacts_time 8',
    'mp_buy_anywhere 1',
    'mp_drop_knife_enable 0',
    'cl_autowepswitch 0',
    'setpos -493 -808 169.938',
    'setang -12 -90 0',
    'r_cleardecals'
)
Start-Sleep -Milliseconds 350

$summaryRows = @()

$overrideList = @()
if ($IntervalsOverride) {
    $overrideList = @($IntervalsOverride -split '[,\s]+' | Where-Object { $_ -match '^\d+$' } | ForEach-Object { [int]$_ })
}

foreach ($gsiName in $Weapons) {
    if (-not $weaponSpecs.Contains($gsiName)) { throw "未知武器: $gsiName" }
    $spec = $weaponSpecs[$gsiName]
    $canonical = $spec.canonical
    $slotCmd = $spec.slot
    $intervals = if ($overrideList.Count -gt 0) { $overrideList } else { $spec.intervals }
    $wDir = Join-Path $OutputRoot $canonical
    New-Item -ItemType Directory -Force -Path $wDir | Out-Null

    Write-Host "`n[SWEEP] === 武器: $gsiName ($canonical, $slotCmd) ==="

    foreach ($intervalMs in $intervals) {
        $holdMs = [Math]::Min($spec.hold, [Math]::Max(15, $intervalMs - 25))
        if ($ShotHoldMs -gt 0) { $holdMs = $ShotHoldMs }
        $stepName = "${canonical}_${intervalMs}ms"
        $stepDir = Join-Path $wDir "${intervalMs}ms"
        if (Test-Path -LiteralPath $stepDir) {
            throw '该档已有证据，请选择新输出目录'
        }
        New-Item -ItemType Directory -Force -Path $stepDir | Out-Null

        # 每一步开始前先移至远点双槽扔掉旧武器（防止捡起旧枪或弹匣未满），再回基准位 give 新枪并等拔枪动画完成
        Invoke-Cs2Cmd @('setpos -880 -808 169.938', 'setang 0 180 0', 'slot1', 'drop')
        Start-Sleep -Milliseconds 120
        Invoke-Cs2Cmd @('slot2', 'drop')
        Start-Sleep -Milliseconds 150
        Invoke-Cs2Cmd @('setpos -493 -808 169.938', 'setang -12 -90 0', 'sv_infinite_ammo 2', "give $gsiName")
        Start-Sleep -Milliseconds 250
        Invoke-Cs2Cmd @($slotCmd, 'r_cleardecals')
        Start-Sleep -Milliseconds 850

        # 核验辅机 GSI 当前持枪与目标武器严格一致，杜绝错枪/匕首空录
        $heldRaw = ''
        for ($tryIdx = 0; $tryIdx -lt 2; $tryIdx++) {
            $ctx = $null
            try {
                $ctx = Get-PracticeWeapon
                $heldRaw = [string]$ctx.held_weapon.raw
            } catch {
                $heldRaw = ''
            }
            if (-not $ctx -or -not $ctx.valid -or $ctx.map -ne 'de_dust2') { throw '地图或 GSI 状态无效' }
            if ($heldRaw -eq $gsiName) { break }
            Write-Warning "  [RETRY] GSI 持枪不匹配 (got='$heldRaw', expect='$gsiName')，重试切枪..."
            Invoke-Cs2Cmd @('setpos -493 -808 169.938', 'setang -12 -90 0', "give $gsiName", $slotCmd)
            Start-Sleep -Milliseconds 650
        }
        if ($heldRaw -ne $gsiName) {
            throw "GSI 持枪校验失败: expected=$gsiName, actual=$heldRaw"
        }

        $auxRunId = "${stepName}_$(Get-Date -Format 'yyyyMMddHHmmssfff')"
        $auxOutJson = "$AuxProbeDir\run_${auxRunId}.json"

        # 估计录制时长 (最低 7 秒，含 SSH/PowerShell 启动 ~2s 与 1.4s 预热)
        $burstSec = [Math]::Ceiling(($ShotsPerStep * $intervalMs) / 1000.0)
        $recSec = [Math]::Max(7, $burstSec + 5)

        $recDir = Join-Path $stepDir 'rec'
        New-Item -ItemType Directory -Force -Path $recDir | Out-Null

        # 聚焦 CS2 后启动 XenRecorder
        & $PythonExe $bridge --check-private | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "未确认私人训练场" }
        $recProc = Start-Process -FilePath $RecorderExe -ArgumentList @(
            '--no-audio',
            '--fps', "$RecordFps",
            '--duration', "$recSec",
            '--aux-url', 'none',
            '--output', $recDir
        ) -PassThru -WindowStyle Hidden

        # 等待录制器预热首帧稳定
        Start-Sleep -Milliseconds 1600
        & $PythonExe $bridge --check-private | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "未确认私人训练场" }
        Start-Sleep -Milliseconds 120

        # 在辅机执行 KMBOX 真实左键射击序列（kmbox_net_client.ps1）
        Write-Host "  -> 扫频 ${intervalMs}ms (hold=${holdMs}ms, shots=$ShotsPerStep, rec=${recSec}s)"
        & $PythonExe $bridge --allow-physical-output --guard-root $guardRoot --aux-host $AuxHost --aux-directory $AuxProbeDir --aux-config $AuxConfig --run-id $auxRunId --guard-weapon $gsiName --tap $ShotsPerStep $intervalMs $holdMs
        if ($LASTEXITCODE -ne 0) { throw "批次停止，核对辅机 $auxOutJson 后再运行" }

        # 等待录像封尾结束
        if (-not $recProc.WaitForExit(($recSec + 10) * 1000) -or $recProc.ExitCode -ne 0) { throw '录像未正常完成' }

        # 回收辅机探针结果 JSON
        $localProbeDir = Join-Path $stepDir 'probe'
        New-Item -ItemType Directory -Force -Path $localProbeDir | Out-Null
        scp @opts -q "${AuxHost}:$($auxOutJson.Replace('\','/'))" (Join-Path $localProbeDir 'result.json') 2>$null

        if ($LASTEXITCODE -ne 0) { throw '回收失败' }
        $mkv = Get-ChildItem -Path $recDir -Filter '*.mkv' -ErrorAction SilentlyContinue | Select-Object -First 1
        $rep = Get-ChildItem -Path $localProbeDir -Filter 'result.json' -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1
        if (-not $rep) {
            $rep = Get-ChildItem -Path $localProbeDir -Filter '*.json' -Recurse -ErrorAction SilentlyContinue | Where-Object { $_.Name -notin @('startup.json','plan.json') } | Select-Object -First 1
        }
        if ($mkv -and $rep) {
            $anaJson = Join-Path $stepDir 'analysis.json'
            $anaCsv = Join-Path $stepDir 'analysis.csv'
            $anaOut = & $PythonExe $analyzer --video $mkv.FullName --probe-report $rep.FullName --weapon $gsiName --interval-ms $intervalMs --out-json $anaJson --out-csv $anaCsv
            if ($LASTEXITCODE -ne 0) { throw '分析失败' }
            Write-Host "     分析: $anaOut"
            $summaryRows += ($anaOut | ConvertFrom-Json)
        } else {
            throw "     缺失视频或探针报告 (mkv=$([bool]$mkv), rep=$([bool]$rep))"
        }
    }
}

$summaryPath = Join-Path $OutputRoot 'sweep_summary.json'
[IO.File]::WriteAllText($summaryPath, ($summaryRows | ConvertTo-Json -Depth 5), $utf8NoBom)
Write-Host "`n[SWEEP] 全部完成！汇总已写入: $summaryPath"
