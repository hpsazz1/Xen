[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$ConfigPath,
    [Parameter(Mandatory)][string]$OutputPath,
    [Parameter(Mandatory)][ValidateSet('tap','strafe_fire','spray','cycle_fire','calibrate_move','grenade_throw')][string]$Mode,
    [int]$Shots = 8,
    [int]$IntervalMs = 300,
    [int]$HoldMs = 35,
    [ValidateSet('A','D')][string]$Direction = 'D',
    [int]$MoveMs = 300,
    [int]$CounterHoldMs = 0,
    [int]$ShotDelayMs = 0,
    [ValidateRange(0,730)][int]$RecoveryWaitMs = 0,
    [int]$CycleMoveMs = 30,
    [int]$FirstCounterHoldMs = -1,
    [int]$FirstShotDelayMs = -1,
    [switch]$ReleaseBeforeShot,
    [int]$DurationMs = 3000,
    [string]$EventsJson = '',
    [switch]$AllowPhysicalOutput,
    [Parameter(Mandatory)][string]$GuardFile
)

$ErrorActionPreference = 'Stop'
if (-not $AllowPhysicalOutput) { throw '需要显式传入 -AllowPhysicalOutput' }

if ($Shots -lt 1 -or $Shots -gt 32 -or $IntervalMs -lt 50 -or $IntervalMs -gt 2000 -or
    $HoldMs -lt 5 -or $HoldMs -gt 120 -or $HoldMs -ge $IntervalMs -or
    $MoveMs -lt 0 -or $MoveMs -gt 800 -or $CounterHoldMs -lt 0 -or $CounterHoldMs -gt 250 -or
    $ShotDelayMs -lt 0 -or $ShotDelayMs -gt 400 -or $DurationMs -lt 10 -or $DurationMs -gt 4500 -or
    ($Mode -notin @('spray','calibrate_move','grenade_throw') -and (($Shots-1)*$IntervalMs + $HoldMs + $MoveMs + $CounterHoldMs + $ShotDelayMs) -gt 8500)) {
    throw '超出训练批次上限'
}
if ((Test-Path -LiteralPath $OutputPath) -or (Get-Process -Name Xen -ErrorAction SilentlyContinue)) {
    throw '批次已存在或 Xen 正在占用设备'
}
$guard = [IO.Path]::GetFullPath($GuardFile)
$deadline = [DateTime]::UtcNow.AddSeconds(10)
$script:cleanupMode = $false
$script:lastBeat = 0
$script:heartbeat = [Diagnostics.Stopwatch]::StartNew()
$script:guardProbeSw = [Diagnostics.Stopwatch]::StartNew()
$script:guardProbedOnce = $false
function Assert-Guard([int]$MaxSilenceMs = 180, [switch]$Force) {
    if ($script:cleanupMode) { return }
    $now = [DateTime]::UtcNow
    if ($now -gt $deadline -or
        ($env:XEN_AUXILIARY_STOP_FILE -and [IO.File]::Exists($env:XEN_AUXILIARY_STOP_FILE))) {
        throw '训练场监护中断或超时'
    }
    $urgentThresholdMs = [Math]::Max(20, ($MaxSilenceMs - 35))
    if (-not $Force -and $script:guardProbedOnce -and
        $script:guardProbeSw.ElapsedMilliseconds -lt 30 -and
        $script:heartbeat.ElapsedMilliseconds -lt $urgentThresholdMs) {
        return
    }
    $exists = [IO.File]::Exists($guard)
    $script:guardProbeSw.Restart()
    $script:guardProbedOnce = $true
    if (-not $exists) {
        throw '训练场监护中断或超时'
    }
    $beat = [IO.File]::GetLastWriteTimeUtc($guard).Ticks
    if ($beat -ne $script:lastBeat) { $script:lastBeat = $beat; $script:heartbeat.Restart() }
    if ($script:heartbeat.ElapsedMilliseconds -gt $MaxSilenceMs) {
        throw '训练场监护中断或超时'
    }
}
Assert-Guard 600 -Force
$firstBeat = $script:lastBeat
while ($script:lastBeat -eq $firstBeat) { [Threading.Thread]::Sleep(8); Assert-Guard 600 -Force }
$lockFile = 'C:\XenLab\temp\kmbox-practice.lock'
$lock = [IO.File]::Open($lockFile, 'OpenOrCreate', 'ReadWrite', 'None')
try {
# 读取 [mouse] kmbox_ip / kmbox_port / kmbox_uuid，绝不输出 UUID
$inMouse = $false
$kmIp = ''; $kmPort = 0; $kmUuidHex = ''
foreach ($rawLine in [IO.File]::ReadAllLines($ConfigPath, [Text.Encoding]::UTF8)) {
    $line = $rawLine.Trim().TrimStart([char]0xFEFF)
    if ($line -eq '' -or $line.StartsWith('#') -or $line.StartsWith(';')) { continue }
    if ($line.StartsWith('[')) { $inMouse = ($line -eq '[mouse]'); continue }
    if (-not $inMouse) { continue }
    $idx = $line.IndexOf('=')
    if ($idx -lt 0) { continue }
    $k = $line.Substring(0, $idx).Trim()
    $v = $line.Substring($idx + 1).Trim()
    if ($k -eq 'kmbox_ip') { $kmIp = $v }
    elseif ($k -eq 'kmbox_port') { $kmPort = [int]$v }
    elseif ($k -eq 'kmbox_uuid') { $kmUuidHex = $v }
}
if (-not $kmIp -or $kmPort -le 0 -or $kmUuidHex.Length -ne 8) {
    throw 'config.ini 缺少有效 kmbox 配置'
}
[uint32]$script:Uuid = [Convert]::ToUInt32($kmUuidHex, 16)
[uint32]$script:Seq = 0
$script:Rng = New-Object Random
[uint32]$script:Buttons = 0

$CMD_CONNECT      = [Convert]::ToUInt32('AF3C2828', 16)
$CMD_MOUSE_MOVE   = [Convert]::ToUInt32('AEDE7345', 16)
$CMD_MOUSE_LEFT   = [Convert]::ToUInt32('9823AE8D', 16)
$CMD_MOUSE_RIGHT  = [Convert]::ToUInt32('238D8212', 16)
$CMD_KEYBOARD_ALL = [Convert]::ToUInt32('123C2C2F', 16)

$WASD_HID = @{ 1 = [byte]0x1A; 2 = [byte]0x04; 4 = [byte]0x16; 8 = [byte]0x07 }

$sw = [Diagnostics.Stopwatch]::StartNew()
$tickToNs = 1000000000.0 / [Diagnostics.Stopwatch]::Frequency
function Get-NowNs { return [int64]([Math]::Round($sw.ElapsedTicks * $tickToNs)) }
function Wait-UntilNs([int64]$TargetNs) {
    while ($true) {
        $rem = $TargetNs - (Get-NowNs)
        if ($rem -ge 22000000 -and $script:guardProbeSw.ElapsedMilliseconds -ge 10) {
            Assert-Guard -Force
            $rem = $TargetNs - (Get-NowNs)
        } else {
            Assert-Guard
            $rem = $TargetNs - (Get-NowNs)
        }
        if ($rem -le 0) { return }
        if ($rem -gt 2500000) {
            [Threading.Thread]::Sleep([Math]::Min(8, [int](($rem - 1500000) / 1000000)))
        }
    }
}
function Next-Rand {
    return [uint32]$script:Rng.Next(1, [int]::MaxValue)
}
function Write-U32LE([byte[]]$Buf, [int]$Offset, [uint32]$Val) {
    $b = [BitConverter]::GetBytes($Val)
    [Buffer]::BlockCopy($b, 0, $Buf, $Offset, 4)
}
function Write-I32LE([byte[]]$Buf, [int]$Offset, [int32]$Val) {
    $b = [BitConverter]::GetBytes($Val)
    [Buffer]::BlockCopy($b, 0, $Buf, $Offset, 4)
}
function Write-Header([byte[]]$Buf, [uint32]$Cmd) {
    $script:Seq = [uint32](($script:Seq + 1) -band 0xFFFFFFFF)
    Write-U32LE $Buf 0 $script:Uuid
    Write-U32LE $Buf 4 (Next-Rand)
    Write-U32LE $Buf 8 $script:Seq
    Write-U32LE $Buf 12 $Cmd
}

$udp = New-Object Net.Sockets.UdpClient
$udp.Client.ReceiveTimeout = 250
$udp.Connect($kmIp, $kmPort)
$remoteEp = New-Object Net.IPEndPoint([Net.IPAddress]::Any, 0)

function Send-WaitAck([byte[]]$Pkt, [uint32]$Cmd, [uint32]$Seq) {
    Assert-Guard
    $subNs = Get-NowNs
    $null = $udp.Send($Pkt, $Pkt.Length)
    $ok = $false
    $ackNs = $subNs
    $deadlineNs = $subNs + 250000000
    while ((Get-NowNs) -lt $deadlineNs) {
        try {
            $resp = $udp.Receive([ref]$remoteEp)
            if ($resp.Length -ge 16) {
                $rSeq = [BitConverter]::ToUInt32($resp, 8)
                $rCmd = [BitConverter]::ToUInt32($resp, 12)
                if ($rCmd -eq $Cmd -and $rSeq -eq $Seq) {
                    $ackNs = Get-NowNs
                    $ok = $true
                    break
                }
            }
        } catch [Net.Sockets.SocketException] {
            break
        }
    }
    if (-not $ok -and -not $script:cleanupMode) { throw 'KMBOX_ACK_UNKNOWN' }
    $retNs = Get-NowNs
    return @{ ack_ok=$ok; submit_ns=$subNs; ack_received_ns=$ackNs; returned_ns=$retNs }
}

$script:LeftPacket = [byte[]]::new(72)
function Set-Left([bool]$Down) {
    if ($Down) { $script:Buttons = $script:Buttons -bor 1 }
    else { $script:Buttons = $script:Buttons -band (-bnot 1) }
    $pkt = $script:LeftPacket
    Write-Header $pkt $CMD_MOUSE_LEFT
    Write-U32LE $pkt 16 $script:Buttons
    $r = Send-WaitAck $pkt $CMD_MOUSE_LEFT $script:Seq
    return [ordered]@{ kind='left_button'; value=$(if ($Down) {1} else {0}); ack_ok=$r.ack_ok; submit_ns=$r.submit_ns; ack_received_ns=$r.ack_received_ns; returned_ns=$r.returned_ns }
}
$script:RightPacket = [byte[]]::new(72)
function Set-Right([bool]$Down) {
    if ($Down) { $script:Buttons = $script:Buttons -bor 2 }
    else { $script:Buttons = $script:Buttons -band (-bnot 2) }
    $pkt = $script:RightPacket
    Write-Header $pkt $CMD_MOUSE_RIGHT
    Write-U32LE $pkt 16 $script:Buttons
    $r = Send-WaitAck $pkt $CMD_MOUSE_RIGHT $script:Seq
    return [ordered]@{ kind='right_button'; value=$(if ($Down) {1} else {0}); ack_ok=$r.ack_ok; submit_ns=$r.submit_ns; ack_received_ns=$r.ack_received_ns; returned_ns=$r.returned_ns }
}
function Set-Keys([int]$WasdMask, [bool]$Space, [bool]$Ctrl, [bool]$Shift) {
    $pkt = New-Object byte[] 28
    Write-Header $pkt $CMD_KEYBOARD_ALL
    $mod = 0
    if ($Ctrl) { $mod = $mod -bor 1 }
    if ($Shift) { $mod = $mod -bor 2 }
    $pkt[16] = [byte]$mod
    $idx = 18
    foreach ($bit in @(1,2,4,8)) {
        if ($WasdMask -band $bit) { $pkt[$idx] = $WASD_HID[$bit]; $idx++ }
    }
    if ($Space) { $pkt[$idx] = [byte]0x2C }
    $r = Send-WaitAck $pkt $CMD_KEYBOARD_ALL $script:Seq
    return [ordered]@{ kind='keys'; wasd=$WasdMask; space=$Space; ctrl=$Ctrl; shift=$Shift; ack_ok=$r.ack_ok; submit_ns=$r.submit_ns; ack_received_ns=$r.ack_received_ns; returned_ns=$r.returned_ns }
}
function Set-Wasd([int]$Mask) {
    return Set-Keys $Mask $false $false $false
}
function Move-Rel([int]$Dx, [int]$Dy) {
    $pkt = New-Object byte[] 72
    Write-Header $pkt $CMD_MOUSE_MOVE
    Write-U32LE $pkt 16 $script:Buttons
    Write-I32LE $pkt 20 $Dx
    Write-I32LE $pkt 24 $Dy
    $r = Send-WaitAck $pkt $CMD_MOUSE_MOVE $script:Seq
    return [ordered]@{ kind='mouse_move'; dx=$Dx; dy=$Dy; ack_ok=$r.ack_ok; submit_ns=$r.submit_ns; ack_received_ns=$r.ack_received_ns; returned_ns=$r.returned_ns }
}

$report = [ordered]@{ success=$false; mode=$Mode; commands=@(); cleanup=$null }
try {
    $conn = New-Object byte[] 16
    Write-Header $conn $CMD_CONNECT
    $cr = Send-WaitAck $conn $CMD_CONNECT $script:Seq
    if (-not $cr.ack_ok) { throw 'KMBOX_CONNECT_FAILED' }
    $cmds = New-Object Collections.ArrayList

    $report.commands = $cmds
    if ($Mode -eq 'tap') {
        # 第 1 发直接触发并以其 submit_ns 作为时间基准，消除首轮 PowerShell JIT/UDP 冷启动导致的首间隔缩水 (~18ms)
        $d0 = Set-Left $true
        $d0.shot_index = 1
        $null = $cmds.Add($d0)
        $t0 = $d0.submit_ns
        Wait-UntilNs ($t0 + ([int64]$HoldMs * 1000000))
        $u0 = Set-Left $false
        $u0.shot_index = 1
        $null = $cmds.Add($u0)
        for ($i = 1; $i -lt $Shots; $i++) {
            Wait-UntilNs ($t0 + ([int64]$i * $IntervalMs * 1000000))
            $d = Set-Left $true
            $d.shot_index = $i + 1
            $null = $cmds.Add($d)
            Wait-UntilNs ($d.submit_ns + ([int64]$HoldMs * 1000000))
            $u = Set-Left $false
            $u.shot_index = $i + 1
            $null = $cmds.Add($u)
        }
    } elseif ($Mode -eq 'strafe_fire') {
        $dirMask = if ($Direction -eq 'A') { 2 } else { 8 }
        $oppMask = if ($Direction -eq 'A') { 8 } else { 2 }
        $t0 = Get-NowNs
        $null = $cmds.Add((Set-Wasd $dirMask))
        if ($MoveMs -gt 0) { Wait-UntilNs ($t0 + ([int64]$MoveMs * 1000000)) }
        if ($CounterHoldMs -gt 0) {
            $cd = Set-Wasd $oppMask
            $null = $cmds.Add($cd)
            Wait-UntilNs ($cd.submit_ns + ([int64]$CounterHoldMs * 1000000))
            $null = $cmds.Add((Set-Wasd 0))
        } elseif ($ReleaseBeforeShot) {
            $null = $cmds.Add((Set-Wasd 0))
        }
        if ($ShotDelayMs -gt 0) { Wait-UntilNs ((Get-NowNs) + ([int64]$ShotDelayMs * 1000000)) }
        $st0 = Get-NowNs
        for ($i = 0; $i -lt $Shots; $i++) {
            Wait-UntilNs ($st0 + ([int64]$i * $IntervalMs * 1000000))
            $d = Set-Left $true
            $d.shot_index = $i + 1
            $null = $cmds.Add($d)
            Wait-UntilNs ($d.submit_ns + ([int64]$HoldMs * 1000000))
            $u = Set-Left $false
            $u.shot_index = $i + 1
            $null = $cmds.Add($u)
        }
        $null = $cmds.Add((Set-Wasd 0))
    } elseif ($Mode -eq 'cycle_fire') {
        # 一轮：移动前先站定单发，再按方向持续移动；首次急停与后续按武器间隔急停分别使用各自时长。
        $dirMask = if ($Direction -eq 'A') { 2 } else { 8 }
        $oppMask = if ($Direction -eq 'A') { 8 } else { 2 }
        if ($Shots -lt 2 -or $Shots -gt 8) { throw 'cycle_fire 发数越界' }
        if ($CycleMoveMs -lt 0 -or $CycleMoveMs -gt 220) { throw 'cycle_fire 移动时长越界' }
        $firstHold = if ($FirstCounterHoldMs -ge 0) { $FirstCounterHoldMs } else { $CounterHoldMs }
        $firstDelay = if ($FirstShotDelayMs -ge 0) { $FirstShotDelayMs } else { $ShotDelayMs }
        if ($firstHold -lt 0 -or $firstHold -gt 250 -or $firstDelay -lt 0 -or $firstDelay -gt 400) { throw '首次急停/延迟越界' }
        $d0 = Set-Left $true
        $d0.shot_index = 1
        $null = $cmds.Add($d0)
        Wait-UntilNs ($d0.submit_ns + ([int64]$HoldMs * 1000000))
        $u0 = Set-Left $false
        $u0.shot_index = 1
        $null = $cmds.Add($u0)
        $prevDown = [int64]$d0.submit_ns
        for ($i = 2; $i -le $Shots; $i++) {
            if ($RecoveryWaitMs) { Wait-UntilNs ((Get-NowNs) + [int64]$RecoveryWaitMs * 1000000) }
            $isFirst = ($i -eq 2)
            $mv = Set-Wasd $dirMask
            $null = $cmds.Add($mv)
            $moveNs = if ($isFirst) { [int64]$MoveMs } else { [int64]$CycleMoveMs }
            Wait-UntilNs ($mv.submit_ns + $moveNs * 1000000)
            $holdNs = if ($isFirst) { [int64]$firstHold } else { [int64]$CounterHoldMs }
            $delayNs = if ($isFirst) { [int64]$firstDelay } else { [int64]$ShotDelayMs }
            if ($holdNs -gt 0) {
                $opp = Set-Wasd $oppMask
                $null = $cmds.Add($opp)
                Wait-UntilNs ($opp.submit_ns + $holdNs * 1000000)
                $null = $cmds.Add((Set-Wasd 0))
            } else {
                $null = $cmds.Add((Set-Wasd 0))
            }
            if ($delayNs -gt 0) { Wait-UntilNs ((Get-NowNs) + $delayNs * 1000000) }
            $target = $prevDown + ([int64]$IntervalMs * 1000000)
            $entry = Get-NowNs
            Wait-UntilNs $target
            $wake = Get-NowNs
            $d = Set-Left $true
            $d.shot_index = $i
            $d.target_ns = $target
            $d.entry_ns = $entry
            $d.wake_ns = $wake
            $null = $cmds.Add($d)
            Wait-UntilNs ($d.submit_ns + ([int64]$HoldMs * 1000000))
            $u = Set-Left $false
            $u.shot_index = $i
            $null = $cmds.Add($u)
            $prevDown = [int64]$d.submit_ns
        }
        $null = $cmds.Add((Set-Wasd 0))
    } elseif ($Mode -eq 'spray') {
        $events = @()
        if ($EventsJson) {
            $eventsPath = if ([IO.Path]::IsPathRooted($EventsJson)) { $EventsJson } else {
                if ([IO.Path]::GetFileName($EventsJson) -ne $EventsJson) { throw 'EventsJson 相对文件名非法' }
                Join-Path (Split-Path -Parent $OutputPath) $EventsJson
            }
            $doc = Get-Content -LiteralPath $eventsPath -Raw -Encoding UTF8 | ConvertFrom-Json
            $events = @($doc.events)
            if ($events.Count -lt 1 -or $events.Count -gt 1024) { throw '无效位移条数' }
            $prev = -1.0
            foreach ($ev in $events) {
                $at = [double]$ev.at_ms
                if ($null -eq $ev.at_ms -or $null -eq $ev.dx -or $null -eq $ev.dy -or
                    -not ($at -ge 0 -and $at -ge $prev -and $at -lt $DurationMs) -or
                    -not ([Math]::Abs([double]$ev.dx) -le 180 -and [Math]::Abs([double]$ev.dy) -le 180)) {
                    throw '位移或时序越界'
                }
                $prev = $at
            }
        }
        $td = Set-Left $true
        $null = $cmds.Add($td)
        $t0 = $td.submit_ns
        $remX = 0.0
        $remY = 0.0
        foreach ($ev in $events) {
            $atMs = [double]$ev.at_ms
            $tx = [double]$ev.dx + $remX
            $ty = [double]$ev.dy + $remY
            $dx = [int][Math]::Truncate($tx)
            $dy = [int][Math]::Truncate($ty)
            $remX = $tx - $dx
            $remY = $ty - $dy
            Wait-UntilNs ($t0 + [int64]($atMs * 1000000))
            if ($dx -ne 0 -and $dy -ne 0) {
                # 拆分为纯单轴包，规避 KMBOX NET 固件同包斜向位移时 dy 延迟到下一包的问题
                $null = $cmds.Add((Move-Rel $dx 0))
                $null = $cmds.Add((Move-Rel 0 $dy))
            } elseif ($dx -ne 0 -or $dy -ne 0) {
                $null = $cmds.Add((Move-Rel $dx $dy))
            }
        }
        Wait-UntilNs ($t0 + ([int64]$DurationMs * 1000000))
        $null = $cmds.Add((Set-Left $false))
    } elseif ($Mode -eq 'calibrate_move') {
        if (-not $EventsJson) { throw 'calibrate_move 需要 EventsJson' }
        $eventsPath = if ([IO.Path]::IsPathRooted($EventsJson)) { $EventsJson } else {
            if ([IO.Path]::GetFileName($EventsJson) -ne $EventsJson) { throw 'EventsJson 相对文件名非法' }
            Join-Path (Split-Path -Parent $OutputPath) $EventsJson
        }
        $doc = Get-Content -LiteralPath $eventsPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $events = @($doc.events)
        if ($events.Count -lt 1 -or $events.Count -gt 128) { throw '无效位移条数' }
        $prev = -1.0
        foreach ($ev in $events) {
            $at = [double]$ev.at_ms
            if ($null -eq $ev.at_ms -or $null -eq $ev.dx -or $null -eq $ev.dy -or
                -not ($at -ge 0 -and $at -ge $prev -and $at -lt $DurationMs) -or
                -not ([Math]::Abs([double]$ev.dx) -le 500 -and [Math]::Abs([double]$ev.dy) -le 500)) {
                throw '标定位移或时序越界'
            }
            $prev = $at
        }
        $t0 = Get-NowNs
        $evIdx = 0
        foreach ($ev in $events) {
            $evIdx++
            $atMs = [double]$ev.at_ms
            $dx = [int][Math]::Round([double]$ev.dx)
            $dy = [int][Math]::Round([double]$ev.dy)
            Wait-UntilNs ($t0 + [int64]($atMs * 1000000))
            $mv = Move-Rel $dx $dy
            $mv.event_index = $evIdx
            $null = $cmds.Add($mv)
        }
        Wait-UntilNs ($t0 + ([int64]$DurationMs * 1000000))
    } elseif ($Mode -eq 'grenade_throw') {
        if (-not $EventsJson) { throw 'grenade_throw 需要 EventsJson' }
        if ($DurationMs -gt 3500) { throw 'grenade_throw DurationMs 越界' }
        $eventsPath = if ([IO.Path]::IsPathRooted($EventsJson)) { $EventsJson } else {
            if ([IO.Path]::GetFileName($EventsJson) -ne $EventsJson) { throw 'EventsJson 相对文件名非法' }
            Join-Path (Split-Path -Parent $OutputPath) $EventsJson
        }
        $doc = Get-Content -LiteralPath $eventsPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $events = @($doc.events)
        if ($events.Count -lt 1 -or $events.Count -gt 32) { throw '无效道具事件条数' }
        $prev = -1.0
        foreach ($ev in $events) {
            $at = [double]$ev.at_ms
            $wasdVal = [int]$ev.wasd
            if ($null -eq $ev.at_ms -or -not ($at -ge 0 -and $at -ge $prev -and $at -le $DurationMs) -or
                $wasdVal -lt 0 -or $wasdVal -gt 15) {
                throw '道具事件时序或键位越界'
            }
            $prev = $at
        }
        $curLeft = $false
        $curRight = $false
        $curWasd = 0
        $curSpace = $false
        $curCtrl = $false
        $curShift = $false
        $t0 = Get-NowNs
        foreach ($ev in $events) {
            $atMs = [double]$ev.at_ms
            Wait-UntilNs ($t0 + [int64]([Math]::Round($atMs * 1000000.0)))
            $nLeft = [bool]$ev.left
            $nRight = [bool]$ev.right
            $nWasd = [int]$ev.wasd
            $nSpace = [bool]$ev.space
            $nCtrl = [bool]$ev.ctrl
            $nShift = [bool]$ev.shift
            if ($nWasd -ne $curWasd -or $nSpace -ne $curSpace -or $nCtrl -ne $curCtrl -or $nShift -ne $curShift) {
                $null = $cmds.Add((Set-Keys $nWasd $nSpace $nCtrl $nShift))
                $curWasd = $nWasd; $curSpace = $nSpace; $curCtrl = $nCtrl; $curShift = $nShift
            }
            if ($nLeft -ne $curLeft) {
                $null = $cmds.Add((Set-Left $nLeft))
                $curLeft = $nLeft
            }
            if ($nRight -ne $curRight) {
                $null = $cmds.Add((Set-Right $nRight))
                $curRight = $nRight
            }
        }
        Wait-UntilNs ($t0 + [int64]($DurationMs * 1000000))
    }
    $report.commands = $cmds
    $report.success = $true
} catch {
    $report.error = '批次停止或命令回执未知'
} finally {
    try {
        $script:cleanupMode = $true
        $cl = $cr = $ck = $null
        try { $cl = Set-Left $false } catch {}
        if ($Mode -eq 'grenade_throw') {
            try { $cr = Set-Right $false } catch {}
            try { $ck = Set-Keys 0 $false $false $false } catch {}
            $report.cleanup_unknown = -not ($cl.ack_ok -and $cr.ack_ok -and $ck.ack_ok)
            $report.cleanup = [ordered]@{ left=$cl; right=$cr; keys=$ck }
        } else {
            try { $ck = Set-Wasd 0 } catch {}
            $report.cleanup_unknown = -not ($cl.ack_ok -and $ck.ack_ok)
            $report.cleanup = [ordered]@{ left=$cl; wasd=$ck }
        }
        if ($report.cleanup_unknown) { $report.success = $false }
    } finally {
        $udp.Close()
    }
}

$outDir = Split-Path -Parent $OutputPath
if ($outDir) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
[IO.File]::WriteAllText($OutputPath, ($report | ConvertTo-Json -Depth 6), (New-Object Text.UTF8Encoding($false)))
Write-Output ("{`"success`":$($report.success.ToString().ToLower()),`"mode`":`"$Mode`",`"commands`":$($report.commands.Count)}")
if (-not $report.success) { exit 2 }
} finally { $lock.Dispose() }
