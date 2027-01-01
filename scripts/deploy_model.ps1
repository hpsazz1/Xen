param(
    [Parameter(Mandatory = $true)][string]$SourceModel,
    [string]$TargetFileName = '',
    [string]$HostPackageRoot = '',
    [string]$AuxDestinationRoot = '\\192.168.3.20\XenLab$\releases\Xen-current',
    [string]$RemotePackageRoot = 'C:\XenLab\releases\Xen-current',
    [string]$HostBackupRoot = '',
    [string]$RemoteBackupRoot = 'C:\XenLab\temp',
    [string]$PythonExecutable = '',
    [int]$InputSize = 320,
    [string[]]$ExpectedClasses = @(),
    [string]$SshIdentityFile = (Join-Path $env:USERPROFILE '.ssh\xen_foxos_ed25519'),
    [string]$KnownHostsFile = (Join-Path $env:USERPROFILE '.ssh\known_hosts'),
    [string]$SshUser = 'XenDeploy',
    [string]$SshHost = '192.168.3.20',
    [switch]$SkipAux,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$XenScriptDir = if (-not [string]::IsNullOrWhiteSpace($PSScriptRoot)) {
    $PSScriptRoot
} elseif ($MyInvocation.MyCommand.Path) {
    Split-Path -Parent $MyInvocation.MyCommand.Path
} else {
    $cwd = (Get-Location).Path
    if (Test-Path -LiteralPath (Join-Path $cwd 'scripts\path_safety.psm1') -PathType Leaf) {
        Join-Path $cwd 'scripts'
    } else {
        $cwd
    }
}
$XenRepoRoot = Split-Path -Parent $XenScriptDir
if ([string]::IsNullOrWhiteSpace($HostPackageRoot)) {
    $HostPackageRoot = Join-Path $XenRepoRoot 'cache\releases\Xen-current'
}
if ([string]::IsNullOrWhiteSpace($HostBackupRoot)) {
    $HostBackupRoot = Join-Path $XenRepoRoot 'temp\model-deploy-backups'
}

Import-Module (Join-Path $XenScriptDir 'path_safety.psm1') -Force

function Get-LowerSha256([string]$Path) {
    Assert-XenNoReparsePathChain $Path '哈希校验目标' -RequireExistingLeaf
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Resolve-OnnxPython([string]$Requested) {
    $candidates = [Collections.Generic.List[string]]::new()
    if (-not [string]::IsNullOrWhiteSpace($Requested)) {
        $candidates.Add($Requested)
    } else {
        foreach ($path in @(
            'C:\Program Files\Python312\python.exe',
            'C:\Python312\python.exe'
        )) {
            if (Test-Path -LiteralPath $path -PathType Leaf) { $candidates.Add($path) }
        }
        $pyLauncher = Get-Command py -ErrorAction SilentlyContinue
        if ($pyLauncher) {
            $detected = & $pyLauncher.Source -3.12 -c 'import sys; print(sys.executable)' 2>$null
            if ($LASTEXITCODE -eq 0 -and -not [string]::IsNullOrWhiteSpace($detected)) {
                $trimmed = ($detected | Select-Object -First 1).Trim()
                if ((Test-Path -LiteralPath $trimmed -PathType Leaf) -and -not $candidates.Contains($trimmed)) {
                    $candidates.Add($trimmed)
                }
            }
        }
        $defaultPython = Get-Command python -ErrorAction SilentlyContinue
        if ($defaultPython -and -not $candidates.Contains($defaultPython.Source)) {
            $candidates.Add($defaultPython.Source)
        }
    }

    foreach ($exe in $candidates) {
        if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { continue }
        & $exe -c 'import onnx, onnxruntime' 2>$null
        if ($LASTEXITCODE -eq 0) { return $exe }
    }
    throw '未找到同时安装 onnx 与 onnxruntime 的 Python 解释器；请通过 -PythonExecutable 指定。'
}

function Invoke-OnnxContractCheck([string]$PythonExe, [string]$ModelPath, [int]$ImgSize) {
    $script = @'
import ast, hashlib, json, sys
from pathlib import Path
import onnx
import onnxruntime as ort

path = Path(sys.argv[1]).resolve()
imgsz = int(sys.argv[2])
raw = path.read_bytes()
sha = hashlib.sha256(raw).hexdigest().lower()

graph = onnx.load_model_from_string(raw)

def check_no_external(container):
    for field, value in container.ListFields():
        if field.type != field.TYPE_MESSAGE:
            continue
        is_repeated = getattr(field, "is_repeated", getattr(field, "label", None) == getattr(field, "LABEL_REPEATED", -1))
        items = value if is_repeated else (value,)
        for item in items:
            if isinstance(item, onnx.TensorProto):
                if item.data_location == onnx.TensorProto.EXTERNAL or len(item.external_data) > 0:
                    raise ValueError("ONNX 包含外置张量权重，禁止单文件部署")
            else:
                check_no_external(item)

check_no_external(graph)
onnx.checker.check_model(graph)

if len(graph.graph.input) != 1:
    raise ValueError(f"ONNX 必须为单输入，实际 {len(graph.graph.input)}")
inp = graph.graph.input[0]
inp_dims = [d.dim_value for d in inp.type.tensor_type.shape.dim]
if inp_dims != [1, 3, imgsz, imgsz] or inp.type.tensor_type.elem_type != onnx.TensorProto.FLOAT:
    raise ValueError(f"ONNX 输入契约不符：shape={inp_dims}, elem_type={inp.type.tensor_type.elem_type}")

if len(graph.graph.output) != 1:
    raise ValueError(f"ONNX 必须为单输出，实际 {len(graph.graph.output)}")
out = graph.graph.output[0]
out_dims = [d.dim_value for d in out.type.tensor_type.shape.dim]
is_channel_first = (len(out_dims) == 3 and out_dims[0] == 1 and out_dims[1] == 8 and out_dims[2] > 8)
is_end_to_end = (len(out_dims) == 3 and out_dims[0] == 1 and out_dims[2] == 6 and out_dims[1] > 0)
if not (is_channel_first or is_end_to_end):
    raise ValueError(f"ONNX 输出不是 [1,8,N] 或 END_TO_END [1,N,6] 四类检测契约：shape={out_dims}")
output_contract = "END_TO_END" if is_end_to_end else "CHANNEL_FIRST"
if is_channel_first and any(node.op_type == "NonMaxSuppression" for node in graph.graph.node):
    raise ValueError("CHANNEL_FIRST ONNX 包含内置 NonMaxSuppression 节点，不符合外部 NMS 契约")

session = ort.InferenceSession(raw, providers=["CPUExecutionProvider"])
meta = session.get_modelmeta().custom_metadata_map

def _parse_bool_meta(val):
    if val is None:
        return None
    norm = str(val).strip().lower()
    if norm in ("true", "1"):
        return True
    if norm in ("false", "0"):
        return False
    return None

import re
e2e_meta = _parse_bool_meta(meta.get("end2end"))
nms_direct = _parse_bool_meta(meta.get("nms"))
args_val = meta.get("args", "") or ""
graph_nms_meta = bool(nms_direct is True or re.search(r"[\x27\x22]nms[\x27\x22]\s*:\s*(True|true|1)\b", args_val))
if is_end_to_end and not (e2e_meta is True or graph_nms_meta):
    raise ValueError(
        "END_TO_END [1,N,6] 模型缺少 end2end=true 或 nms=true 元数据，C++ Detector(output_format=auto) 将失败关闭拒绝加载"
    )

encoded = meta.get("names", "")
if not encoded:
    raise ValueError("ONNX 缺少 names 类别元数据")

try:
    parsed = json.loads(encoded)
except json.JSONDecodeError:
    parsed = ast.literal_eval(encoded)

if isinstance(parsed, dict):
    if set(parsed.keys()) == set(range(len(parsed))):
        names = [parsed[i] for i in range(len(parsed))]
    elif set(parsed.keys()) == {str(i) for i in range(len(parsed))}:
        names = [parsed[str(i)] for i in range(len(parsed))]
    else:
        raise ValueError(f"names 字典键不连续：{parsed!r}")
elif isinstance(parsed, list):
    names = list(parsed)
else:
    raise ValueError(f"names 格式不受支持：{encoded!r}")

if len(names) != 4 or any((not isinstance(n, str)) or (not n.strip()) or ("," in n) for n in names):
    raise ValueError(f"names 必须为 4 个非空且不含逗号的类别名：{names!r}")
if len(set(names)) != 4:
    raise ValueError(f"names 存在重复类别：{names!r}")

print(json.dumps({
    "sha256": sha,
    "input_shape": inp_dims,
    "output_shape": out_dims,
    "output_contract": output_contract,
    "end2end_meta": e2e_meta,
    "graph_nms_meta": graph_nms_meta,
    "names": names,
    "raw_names": encoded,
}, ensure_ascii=False))
'@
    $scriptB64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($script))
    $loader = 'import base64,sys; exec(base64.b64decode(sys.argv.pop(1)).decode())'
    $output = & $PythonExe -c $loader $scriptB64 $ModelPath $ImgSize 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "ONNX 契约校验失败：`n$($output -join "`n")"
    }
    return ($output -join "`n" | ConvertFrom-Json)
}

function Assert-ExpectedClassOrder([string[]]$ActualNames, [string[]]$RequestedExpected) {
    if ($ActualNames.Count -ne 4) {
        throw "模型类别数必须为 4，实际 $($ActualNames.Count)：$($ActualNames -join ',')"
    }
    if ($RequestedExpected.Count -gt 0) {
        if ($RequestedExpected.Count -ne 4) {
            throw '-ExpectedClasses 必须提供 4 个类别名。'
        }
        for ($i = 0; $i -lt 4; $i++) {
            if ($ActualNames[$i] -cne $RequestedExpected[$i]) {
                throw "第 $i 类名称不匹配：期望 '$($RequestedExpected[$i])'，实际 '$($ActualNames[$i])'"
            }
        }
        return
    }
    $patterns = @('^CT-bo[bd]y$', '^CT-head$', '^T-bo[bd]y$', '^T-head$')
    for ($i = 0; $i -lt 4; $i++) {
        if ($ActualNames[$i] -cnotmatch $patterns[$i]) {
            throw "ONNX names 第 $i 类不符合 4 类顺序（CT-body, CT-head, T-body, T-head）：实际 '$($ActualNames[$i])'（完整：$($ActualNames -join ',')）"
        }
    }
}

function Assert-PackageStopped([string]$PackageRoot) {
    foreach ($proc in @(Get-Process -Name @('Xen', 'XenLauncher') -ErrorAction SilentlyContinue)) {
        $procPath = $proc.Path
        if (-not $procPath -or $procPath.StartsWith($PackageRoot + '\', [StringComparison]::OrdinalIgnoreCase)) {
            throw "目标目录存在运行中的 Xen/XenLauncher 进程（PID=$($proc.Id)），请先退出后再部署模型；不会强杀进程。"
        }
    }
}

function Write-BytesAtomically([string]$TargetPath, [byte[]]$Bytes) {
    $dir = Split-Path -Parent $TargetPath
    if (-not (Test-Path -LiteralPath $dir -PathType Container)) {
        New-Item -ItemType Directory -Path $dir -Force | Out-Null
    }
    $tempPath = Join-Path $dir (".$(Split-Path -Leaf $TargetPath).tmp-$([guid]::NewGuid().ToString('N'))")
    try {
        [IO.File]::WriteAllBytes($tempPath, $Bytes)
        if (Test-Path -LiteralPath $TargetPath -PathType Leaf) {
            [IO.File]::Replace($tempPath, $TargetPath, [NullString]::Value, $true)
        } else {
            [IO.File]::Move($tempPath, $TargetPath)
        }
    } finally {
        if (Test-Path -LiteralPath $tempPath -PathType Leaf) {
            Remove-Item -LiteralPath $tempPath -Force -ErrorAction SilentlyContinue
        }
    }
}

# 主辅机使用相同的替换逻辑。备份可能位于不同卷，独占写入并核对旧字节后才允许替换。
function Publish-XenStagedModel {
    param([string]$StagePath, [string]$TargetPath, [string]$BackupPath)
    if (Test-Path -LiteralPath $TargetPath -PathType Leaf) {
        if ((Get-Item -LiteralPath $TargetPath -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw '目标模型不能是重解析点。'
        }
        [IO.File]::Copy($TargetPath, $BackupPath, $false)
        $saved = (Get-FileHash -LiteralPath $BackupPath -Algorithm SHA256 -ErrorAction Stop).Hash
        if ($saved -cne (Get-FileHash -LiteralPath $TargetPath -Algorithm SHA256 -ErrorAction Stop).Hash) {
            throw '旧模型备份与替换前的文件不一致，已停止换版。'
        }
        [IO.File]::Replace($StagePath, $TargetPath, [NullString]::Value, $true)
    } else {
        [IO.File]::Move($StagePath, $TargetPath)
    }
}

function Copy-FileAtomically([string]$SourcePath, [string]$TargetPath, [string]$BackupPath) {
    $dir = Split-Path -Parent $TargetPath
    if (-not (Test-Path -LiteralPath $dir -PathType Container)) {
        New-Item -ItemType Directory -Path $dir -Force | Out-Null
    }
    $tempPath = Join-Path $dir (".$(Split-Path -Leaf $TargetPath).tmp-$([guid]::NewGuid().ToString('N'))")
    try {
        Copy-Item -LiteralPath $SourcePath -Destination $tempPath -Force
        Publish-XenStagedModel $tempPath $TargetPath $BackupPath
    } finally {
        if (Test-Path -LiteralPath $tempPath -PathType Leaf) {
            Remove-Item -LiteralPath $tempPath -Force -ErrorAction SilentlyContinue
        }
    }
}

function Update-DetectorModelPathInConfig([string]$ConfigPath, [string]$ModelFileName, [string]$PackageRoot) {
    $rawBytes = [IO.File]::ReadAllBytes($ConfigPath)
    $hasBom = ($rawBytes.Length -ge 3 -and $rawBytes[0] -eq 0xEF -and $rawBytes[1] -eq 0xBB -and $rawBytes[2] -eq 0xBF)
    $utf8 = [Text.UTF8Encoding]::new($hasBom, $true)
    $text = [Text.UTF8Encoding]::new($false).GetString($rawBytes, $(if ($hasBom) { 3 } else { 0 }), $rawBytes.Length - $(if ($hasBom) { 3 } else { 0 }))
    $eol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $lines = [Collections.Generic.List[string]]::new()
    foreach ($line in ($text -split "\r?\n")) { $lines.Add($line) }

    $inDetector = $false
    $updatedValue = ''
    $found = $false
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $trimmed = $lines[$i].Trim()
        if ($trimmed -match '^\[(.+)\]$') {
            $inDetector = ($Matches[1].Trim() -ieq 'detector')
            continue
        }
        if ($inDetector -and $lines[$i] -match '^(\s*model_path\s*=\s*)(.*)$') {
            $prefix = $Matches[1]
            $oldVal = $Matches[2].Trim()
            if ($oldVal -match '^[A-Za-z]:\\') {
                $updatedValue = Join-Path (Join-Path $PackageRoot 'models') $ModelFileName
            } elseif ($oldVal -match '^models/') {
                $updatedValue = "models/$ModelFileName"
            } elseif ($oldVal -match '^models\\') {
                $updatedValue = "models\$ModelFileName"
            } else {
                $updatedValue = $ModelFileName
            }
            $lines[$i] = "$prefix$updatedValue"
            $found = $true
            break
        }
    }
    if (-not $found) {
        throw "未在 $ConfigPath 的 [detector] 节找到 model_path 键。"
    }
    $newText = ($lines -join $eol)
    $outBytes = $utf8.GetBytes($newText)
    if ($hasBom) {
        $bom = [byte[]]@(0xEF, 0xBB, 0xBF)
        $combined = New-Object byte[] ($bom.Length + $outBytes.Length)
        [Array]::Copy($bom, 0, $combined, 0, $bom.Length)
        [Array]::Copy($outBytes, 0, $combined, $bom.Length, $outBytes.Length)
        $outBytes = $combined
    }
    Write-BytesAtomically $ConfigPath $outBytes
    return $updatedValue
}

function Update-WorkspaceSettings([string]$SettingsPath, [string]$FullModelPath, [string]$Sha256Lower, [string]$ClassNamesCsv) {
    $obj = [ordered]@{ schema_version = 1 }
    if (Test-Path -LiteralPath $SettingsPath -PathType Leaf) {
        $existing = Get-Content -LiteralPath $SettingsPath -Raw -Encoding UTF8 | ConvertFrom-Json
        foreach ($prop in $existing.PSObject.Properties) {
            $obj[$prop.Name] = $prop.Value
        }
    }
    $obj['schema_model_path'] = $FullModelPath
    $obj['schema_model_sha256'] = $Sha256Lower
    $obj['class_names'] = $ClassNamesCsv
    $obj['class_schema_confirmed'] = $true
    $jsonText = ($obj | ConvertTo-Json -Depth 10) + "`n"
    $bytes = [Text.UTF8Encoding]::new($false).GetBytes($jsonText)
    Write-BytesAtomically $SettingsPath $bytes
}

function Extract-XenJsonFromSshOutput([string]$RawOutput) {
    if ([string]::IsNullOrWhiteSpace($RawOutput)) {
        throw 'SSH 回读输出为空。'
    }
    $clean = $RawOutput.TrimStart([char]0xFEFF)
    $clean = [regex]::Replace($clean, '\x1B(?:\[[0-9;?]*[ -/]*[@-~]|\][^\x07\x1B]*(?:\x07|\x1B\\))', '')
    $clean = [regex]::Replace($clean, '[\x00-\x08\x0B\x0C\x0E-\x1F]', '')
    $m = [regex]::Match($clean, 'XEN_READBACK_JSON_BEGIN\s*(\{[\s\S]*?\})\s*XEN_READBACK_JSON_END')
    if ($m.Success) {
        return $m.Groups[1].Value.Trim()
    }
    $lines = $clean -split "\r?\n"
    for ($i = $lines.Count - 1; $i -ge 0; $i--) {
        $t = $lines[$i].Trim()
        if ($t.StartsWith('{') -and $t.EndsWith('}')) {
            return $t
        }
    }
    throw "未能在 SSH 回读输出中提取有效 JSON：$clean"
}

function Invoke-AuxSsh([string]$Command) {
    $wrapped = "`$ProgressPreference = 'SilentlyContinue'`n$Command"
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($wrapped))
    $out = & ssh -i $SshIdentityFile -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=yes `
        -o "UserKnownHostsFile=$KnownHostsFile" "$SshUser@$SshHost" `
        powershell.exe -NoProfile -NonInteractive -OutputFormat Text -EncodedCommand $encoded 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "辅机 SSH 命令执行失败（退出码 $LASTEXITCODE）：`n$($out -join "`n")"
    }
    return ($out -join "`n")
}

# 1. 输入路径与 ONNX 契约校验
$resolvedSource = (Resolve-Path -LiteralPath $SourceModel).ProviderPath
Assert-XenNoReparsePathChain $resolvedSource '源模型文件' -RequireExistingLeaf
if ([IO.Path]::GetExtension($resolvedSource) -ine '.onnx') {
    throw "源模型必须是 .onnx 文件：$resolvedSource"
}
if ([string]::IsNullOrWhiteSpace($TargetFileName)) {
    $TargetFileName = Split-Path -Leaf $resolvedSource
}
if ($TargetFileName -notmatch '^[A-Za-z0-9._-]+\.onnx$') {
    throw "目标模型文件名非法（仅允许字母/数字/._- 且以 .onnx 结尾）：$TargetFileName"
}
if ($InputSize -le 0) { throw "InputSize 必须为正整数：$InputSize" }

$pythonExe = Resolve-OnnxPython $PythonExecutable
$contract = Invoke-OnnxContractCheck -PythonExe $pythonExe -ModelPath $resolvedSource -ImgSize $InputSize
$actualNames = @($contract.names)
Assert-ExpectedClassOrder -ActualNames $actualNames -RequestedExpected $ExpectedClasses
$sourceSha256 = Get-LowerSha256 $resolvedSource
if ($sourceSha256 -cne ([string]$contract.sha256).ToLowerInvariant()) {
    throw '源模型文件在契约校验前后发生字节变化，终止部署。'
}
$classNamesCsv = ($actualNames -join ',')

$hostRoot = (Resolve-Path -LiteralPath $HostPackageRoot).ProviderPath.TrimEnd('\')
Assert-XenNoReparsePathChain $hostRoot '主机发布目录' -RequireExistingLeaf
$hostModelTarget = Join-Path (Join-Path $hostRoot 'models') $TargetFileName
$hostConfigPath = Join-Path $hostRoot 'config.ini'
$hostSettingsPath = Join-Path $hostRoot 'cache\model-workspace\settings.json'

Write-Host "ONNX 契约校验通过："
Write-Host "  源模型: $resolvedSource"
Write-Host "  目标名: $TargetFileName"
Write-Host "  SHA-256: $sourceSha256"
Write-Host "  输入/输出: [$($contract.input_shape -join ',')] -> [$($contract.output_shape -join ',')] ($($contract.output_contract))"
Write-Host "  类别(0..3): $classNamesCsv"

if ($DryRun) {
    Write-Host "DryRun 模式：未修改主机或辅机任何文件。"
    Write-Host "  计划主机模型: $hostModelTarget"
    if (-not $SkipAux) {
        Write-Host "  计划辅机模型: $(Join-Path (Join-Path $RemotePackageRoot 'models') $TargetFileName)"
    }
    return
}

$stamp = (Get-Date).ToString('yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N')

# 2. 主机原子同步、备份并更新 config.ini 与 settings.json
Assert-PackageStopped $hostRoot
if (-not (Test-Path -LiteralPath $HostBackupRoot -PathType Container)) {
    New-Item -ItemType Directory -Path $HostBackupRoot -Force | Out-Null
}
if (Test-Path -LiteralPath $hostConfigPath -PathType Leaf) {
    Copy-Item -LiteralPath $hostConfigPath -Destination (Join-Path $HostBackupRoot "config.ini.bak-$stamp") -Force
}
if (Test-Path -LiteralPath $hostSettingsPath -PathType Leaf) {
    Copy-Item -LiteralPath $hostSettingsPath -Destination (Join-Path $HostBackupRoot "settings.json.bak-$stamp") -Force
}
$hostModelBackup = Join-Path $HostBackupRoot "$TargetFileName.bak-$stamp"
Copy-FileAtomically -SourcePath $resolvedSource -TargetPath $hostModelTarget -BackupPath $hostModelBackup
$hostActualSha = Get-LowerSha256 $hostModelTarget
if ($hostActualSha -cne $sourceSha256) {
    throw "主机模型回读 SHA-256 不一致：expected=$sourceSha256 actual=$hostActualSha"
}
$hostConfigModelValue = Update-DetectorModelPathInConfig -ConfigPath $hostConfigPath -ModelFileName $TargetFileName -PackageRoot $hostRoot
Update-WorkspaceSettings -SettingsPath $hostSettingsPath -FullModelPath $hostModelTarget -Sha256Lower $sourceSha256 -ClassNamesCsv $classNamesCsv
$hostSettingsReadback = Get-Content -LiteralPath $hostSettingsPath -Raw -Encoding UTF8 | ConvertFrom-Json
if ($hostSettingsReadback.schema_model_path -cne $hostModelTarget -or
    ([string]$hostSettingsReadback.schema_model_sha256).ToLowerInvariant() -cne $sourceSha256 -or
    $hostSettingsReadback.class_names -cne $classNamesCsv -or
    -not [bool]$hostSettingsReadback.class_schema_confirmed) {
    throw '主机 settings.json 回读校验失败。'
}
Write-Host "主机部署完成：model=$hostModelTarget config.model_path=$hostConfigModelValue"

if ($SkipAux) {
    Write-Host '已按 -SkipAux 跳过辅机部署。'
    return
}

# 3. 辅机边界检查、SMB 暂存、SSH 原子应用与独立 SSH 回读
$remoteUncRoot = (Resolve-Path -LiteralPath $AuxDestinationRoot).ProviderPath.TrimEnd('\')
$packageName = Split-Path -Leaf $hostRoot
if ($SshHost -notmatch '^[a-zA-Z0-9.-]+$' -or $SshUser -notmatch '^[a-zA-Z0-9_-]+$' -or
    $remoteUncRoot -ine "\\$SshHost\XenLab`$\releases\$packageName" -or
    [IO.Path]::GetFullPath($RemotePackageRoot).TrimEnd('\') -ine "C:\XenLab\releases\$packageName") {
    throw '辅机部署路径与主机包名映射不一致，拒绝写入。'
}
foreach ($p in @($remoteUncRoot, $SshIdentityFile, $KnownHostsFile)) {
    Assert-XenNoReparsePathChain $p '辅机部署输入' -RequireExistingLeaf
}

$remoteRootEsc = $RemotePackageRoot.TrimEnd('\').Replace("'", "''")
$remoteBackupEsc = $RemoteBackupRoot.TrimEnd('\').Replace("'", "''")
$targetNameEsc = $TargetFileName.Replace("'", "''")
$classCsvEsc = $classNamesCsv.Replace("'", "''")

# 3.1 SSH 前置检查：确认辅机 Xen/XenLauncher 已退出
$precheckCmd = @"
`$ErrorActionPreference = 'Stop'
`$root = '$remoteRootEsc'
foreach (`$p in @(Get-Process -Name @('Xen', 'XenLauncher') -ErrorAction SilentlyContinue)) {
    if (-not `$p.Path -or `$p.Path.StartsWith(`$root + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw "AUX_XEN_RUNNING: PID=`$(`$p.Id)"
    }
}
Write-Output 'AUX_STOPPED_OK'
"@
$precheckOut = Invoke-AuxSsh $precheckCmd
if ($precheckOut -notmatch 'AUX_STOPPED_OK') {
    throw "辅机进程状态前置检查异常：$precheckOut"
}

# 3.2 通过 SMB 暂存模型并回读校验
$stageFileName = ".$TargetFileName.stage-$([guid]::NewGuid().ToString('N'))"
$remoteModelsUnc = Join-Path $remoteUncRoot 'models'
if (-not (Test-Path -LiteralPath $remoteModelsUnc -PathType Container)) {
    New-Item -ItemType Directory -Path $remoteModelsUnc -Force | Out-Null
}
$smbStagePath = Join-Path $remoteModelsUnc $stageFileName
Assert-XenNoReparsePathChain $smbStagePath '辅机 SMB 模型暂存'
Copy-Item -LiteralPath $resolvedSource -Destination $smbStagePath -Force
$smbStageSha = Get-LowerSha256 $smbStagePath
if ($smbStageSha -cne $sourceSha256) {
    Remove-Item -LiteralPath $smbStagePath -Force -ErrorAction SilentlyContinue
    throw "SMB 暂存模型回读 SHA-256 不一致：expected=$sourceSha256 actual=$smbStageSha"
}

# 3.3 通过 SMB 写入临时辅助脚本并由 SSH 短命令原子执行，规避 Windows sshd 命令行长度上限
$stageNameEsc = $stageFileName.Replace("'", "''")
$applyScriptName = ".deploy-apply-$([guid]::NewGuid().ToString('N')).ps1"
$smbApplyScriptPath = Join-Path $remoteModelsUnc $applyScriptName
$remoteApplyScriptPath = Join-Path (Join-Path $RemotePackageRoot.TrimEnd('\') 'models') $applyScriptName
$applyCmd = @"
`$ErrorActionPreference = 'Stop'
`$ProgressPreference = 'SilentlyContinue'
Set-StrictMode -Version Latest
`$root = '$remoteRootEsc'
`$backupRoot = '$remoteBackupEsc'
`$targetName = '$targetNameEsc'
`$stageName = '$stageNameEsc'
`$expectedSha = '$sourceSha256'
`$classCsv = '$classCsvEsc'
`$stamp = '$stamp'

foreach (`$p in @(Get-Process -Name @('Xen', 'XenLauncher') -ErrorAction SilentlyContinue)) {
    if (-not `$p.Path -or `$p.Path.StartsWith(`$root + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw "AUX_XEN_RUNNING: PID=`$(`$p.Id)"
    }
}

`$modelsDir = Join-Path `$root 'models'
`$stagePath = Join-Path `$modelsDir `$stageName
`$modelPath = Join-Path `$modelsDir `$targetName
`$actualSha = (Get-FileHash -LiteralPath `$stagePath -Algorithm SHA256).Hash.ToLowerInvariant()
if (`$actualSha -cne `$expectedSha) {
    Remove-Item -LiteralPath `$stagePath -Force -ErrorAction SilentlyContinue
    throw "辅机本地暂存 SHA-256 不一致：`$actualSha"
}

if (-not (Test-Path -LiteralPath `$backupRoot -PathType Container)) {
    New-Item -ItemType Directory -Path `$backupRoot -Force | Out-Null
}

function Publish-XenStagedModel {
${function:Publish-XenStagedModel}
}
`$modelBackup = Join-Path `$backupRoot "`$targetName.bak-model-`$stamp"
Publish-XenStagedModel `$stagePath `$modelPath `$modelBackup

function Write-AtomicBytes([string]`$Target, [byte[]]`$Bytes) {
    `$dir = Split-Path -Parent `$Target
    if (-not (Test-Path -LiteralPath `$dir -PathType Container)) { New-Item -ItemType Directory -Path `$dir -Force | Out-Null }
    `$tmp = Join-Path `$dir ('.' + (Split-Path -Leaf `$Target) + '.tmp-' + [guid]::NewGuid().ToString('N'))
    try {
        [IO.File]::WriteAllBytes(`$tmp, `$Bytes)
        if (Test-Path -LiteralPath `$Target -PathType Leaf) { [IO.File]::Replace(`$tmp, `$Target, [NullString]::Value, `$true) }
        else { [IO.File]::Move(`$tmp, `$Target) }
    } finally {
        if (Test-Path -LiteralPath `$tmp -PathType Leaf) { Remove-Item -LiteralPath `$tmp -Force -ErrorAction SilentlyContinue }
    }
}

`$configPath = Join-Path `$root 'config.ini'
if (Test-Path -LiteralPath `$configPath -PathType Leaf) {
    Copy-Item -LiteralPath `$configPath -Destination (Join-Path `$backupRoot "config.ini.bak-model-`$stamp") -Force
    `$rawBytes = [IO.File]::ReadAllBytes(`$configPath)
    `$hasBom = (`$rawBytes.Length -ge 3 -and `$rawBytes[0] -eq 0xEF -and `$rawBytes[1] -eq 0xBB -and `$rawBytes[2] -eq 0xBF)
    `$text = [Text.UTF8Encoding]::new(`$false).GetString(`$rawBytes, `$(if (`$hasBom) { 3 } else { 0 }), `$rawBytes.Length - `$(if (`$hasBom) { 3 } else { 0 }))
    `$eol = if (`$text.Contains("`r`n")) { "`r`n" } else { "`n" }
    `$lines = [Collections.Generic.List[string]]::new()
    foreach (`$line in (`$text -split "\r?\n")) { `$lines.Add([string]`$line) }
    `$inDet = `$false; `$found = `$false
    for (`$i = 0; `$i -lt `$lines.Count; `$i++) {
        `$tr = `$lines[`$i].Trim()
        if (`$tr -match '^\[(.+)\]$') { `$inDet = (`$Matches[1].Trim() -ieq 'detector'); continue }
        if (`$inDet -and `$lines[`$i] -match '^(\s*model_path\s*=\s*)(.*)$') {
            `$oldVal = `$Matches[2].Trim()
            `$newVal = if (`$oldVal -match '^[A-Za-z]:\\') { `$modelPath }
                elseif (`$oldVal -match '^models/') { "models/`$targetName" }
                elseif (`$oldVal -match '^models\\') { "models\`$targetName" }
                else { `$targetName }
            `$lines[`$i] = `$Matches[1] + `$newVal
            `$found = `$true
            break
        }
    }
    if (-not `$found) { throw '辅机 config.ini [detector] 缺少 model_path。' }
    `$bodyBytes = [Text.UTF8Encoding]::new(`$false).GetBytes((`$lines -join `$eol))
    if (`$hasBom) {
        `$bom = [byte[]]@(0xEF, 0xBB, 0xBF)
        `$out = New-Object byte[] (`$bom.Length + `$bodyBytes.Length)
        [Array]::Copy(`$bom, 0, `$out, 0, `$bom.Length)
        [Array]::Copy(`$bodyBytes, 0, `$out, `$bom.Length, `$bodyBytes.Length)
        `$bodyBytes = `$out
    }
    Write-AtomicBytes `$configPath `$bodyBytes
}

`$settingsPath = Join-Path `$root 'cache\model-workspace\settings.json'
`$settingsObj = [ordered]@{ schema_version = 1 }
if (Test-Path -LiteralPath `$settingsPath -PathType Leaf) {
    Copy-Item -LiteralPath `$settingsPath -Destination (Join-Path `$backupRoot "settings.json.bak-model-`$stamp") -Force
    `$existing = Get-Content -LiteralPath `$settingsPath -Raw -Encoding UTF8 | ConvertFrom-Json
    foreach (`$prop in `$existing.PSObject.Properties) { `$settingsObj[`$prop.Name] = `$prop.Value }
}
`$settingsObj['schema_model_path'] = `$modelPath
`$settingsObj['schema_model_sha256'] = `$expectedSha
`$settingsObj['class_names'] = `$classCsv
`$settingsObj['class_schema_confirmed'] = `$true
`$jsonBytes = [Text.UTF8Encoding]::new(`$false).GetBytes(((`$settingsObj | ConvertTo-Json -Depth 10) + "`n"))
Write-AtomicBytes `$settingsPath `$jsonBytes
Write-Output 'AUX_APPLY_OK'
"@
[IO.File]::WriteAllText($smbApplyScriptPath, $applyCmd, [Text.UTF8Encoding]::new($true))
try {
    $remoteScriptEsc = $remoteApplyScriptPath.Replace("'", "''")
    $applyOut = Invoke-AuxSsh "& '$remoteScriptEsc'"
    if ($applyOut -notmatch 'AUX_APPLY_OK') {
        throw "辅机原子应用模型失败：$applyOut"
    }
} finally {
    Remove-Item -LiteralPath $smbApplyScriptPath -Force -ErrorAction SilentlyContinue
}

# 3.4 独立 SSH 回读核验（模型哈希、config.ini model_path、settings.json 三字段 + 类别）
$readbackCmd = @"
`$ErrorActionPreference = 'Stop'
`$root = '$remoteRootEsc'
`$modelPath = Join-Path (Join-Path `$root 'models') '$targetNameEsc'
`$configPath = Join-Path `$root 'config.ini'
`$settingsPath = Join-Path `$root 'cache\model-workspace\settings.json'
`$modelSha = (Get-FileHash -LiteralPath `$modelPath -Algorithm SHA256).Hash.ToLowerInvariant()
`$inDet = `$false; `$cfgModel = ''
foreach (`$line in (Get-Content -LiteralPath `$configPath -Encoding UTF8)) {
    `$t = `$line.Trim()
    if (`$t -match '^\[(.+)\]$') { `$inDet = (`$Matches[1].Trim() -ieq 'detector'); continue }
    if (`$inDet -and `$line -match '^\s*model_path\s*=\s*(.*)$') { `$cfgModel = `$Matches[1].Trim(); break }
}
`$settings = Get-Content -LiteralPath `$settingsPath -Raw -Encoding UTF8 | ConvertFrom-Json
`$jsonPayload = [ordered]@{
    model_path = `$modelPath
    model_sha256 = `$modelSha
    config_model_path = `$cfgModel
    schema_model_path = [string]`$settings.schema_model_path
    schema_model_sha256 = [string]`$settings.schema_model_sha256
    class_names = [string]`$settings.class_names
    class_schema_confirmed = [bool]`$settings.class_schema_confirmed
} | ConvertTo-Json -Compress
Write-Output 'XEN_READBACK_JSON_BEGIN'
Write-Output `$jsonPayload
Write-Output 'XEN_READBACK_JSON_END'
"@
$readbackRaw = Invoke-AuxSsh $readbackCmd
$readbackJson = Extract-XenJsonFromSshOutput $readbackRaw
$rb = $readbackJson | ConvertFrom-Json
$expectedRemoteModelPath = Join-Path (Join-Path $RemotePackageRoot.TrimEnd('\') 'models') $TargetFileName
if ($rb.model_sha256 -cne $sourceSha256 -or
    $rb.schema_model_path -cne $expectedRemoteModelPath -or
    $rb.schema_model_sha256 -cne $sourceSha256 -or
    $rb.class_names -cne $classNamesCsv -or
    -not $rb.class_schema_confirmed -or
    ([IO.Path]::GetFileName($rb.config_model_path) -ine $TargetFileName)) {
    throw "辅机独立 SSH 回读校验失败：$readbackJson"
}

Write-Host "辅机部署及独立 SSH 回读全部通过："
Write-Host "  model_path=$($rb.model_path)"
Write-Host "  model_sha256=$($rb.model_sha256)"
Write-Host "  config_model_path=$($rb.config_model_path)"
Write-Host "  schema_model_path=$($rb.schema_model_path)"
Write-Host "  class_names=$($rb.class_names) confirmed=$($rb.class_schema_confirmed)"
