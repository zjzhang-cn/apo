<#
.SYNOPSIS
  卸载 MicInject 采集 APO 并恢复安装前的注册表状态（需要管理员权限）。

.DESCRIPTION
  - 不带参数：清理所有已安装的端点以及注册表中指向本 APO 的采集端点；
  - -Target "<名称或序号>"：只卸载指定端点；
  - 恢复 FxProperties 原值（来自 %ProgramData%\MicInject\install-state.json）、
    注销 COM 组件、删除 System32\MicInjectApo.dll、恢复 DisableProtectedAudioDG、
    重启 Windows Audio 服务；
  - -Purge：同时删除 %ProgramData%\MicInject 目录（环缓冲、日志）。

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\uninstall-apo.ps1

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\uninstall-apo.ps1 -Target "插孔麦克风 (Realtek(R) Audio)"
#>
[CmdletBinding()]
param(
    [string]$Target,
    [string]$BinDir,
    [switch]$NoRestart,
    [switch]$Purge
)

$ErrorActionPreference = 'Stop'

$ApoClsid = '{8F3A6C21-5B47-4D9E-A21C-7D640E9B3F51}'
$FxPkey = '{D04E05A6-594B-4FB6-A80D-01AF5EED7D1D}'
$ModesPkey = '{D3993A3F-99C2-4402-B5EC-A92A0367664B}'
$DisableSysFxPkey = '{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5'
$RawProcessingPkey = '{8943b373-388c-4395-b557-bc6dbaffafdb},2'
$ProcessingModes = @(
    '{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}',
    '{B26FEB0D-EC94-477C-9494-D1AB8E753F6E}',
    '{98951333-B9CD-48B1-A0A3-FF40682D73F7}',
    '{FC1CFC9B-B9D6-4CFA-B5E0-4BB2166878B2}'
)
$AudioKey = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Audio'
$DisableProtectedName = 'DisableProtectedAudioDG'
$CaptureRoot = 'SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Capture'
$DataDir = Join-Path $env:ProgramData 'MicInject'
$StatePath = Join-Path $DataDir 'install-state.json'
$SystemDll = Join-Path $env:SystemRoot 'System32\MicInjectApo.dll'

function Assert-Admin {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw '需要管理员权限：请用“以管理员身份运行”打开 PowerShell 后重试。'
    }
}

function Normalize-Guid {
    param($Text)
    if ($null -eq $Text) { return '' }
    return ([string]$Text -replace '[{}\s]', '').ToUpperInvariant()
}

function Test-IsOurClsid {
    param($Text)
    return (Normalize-Guid $Text) -eq (Normalize-Guid $ApoClsid)
}

function Test-IsOurModes {
    param($Data)
    $arr = @($Data)
    if ($arr.Count -ne $ProcessingModes.Count) { return $false }
    foreach ($mode in $ProcessingModes) {
        $norm = Normalize-Guid $mode
        $found = $false
        foreach ($item in $arr) {
            if ((Normalize-Guid $item) -eq $norm) { $found = $true; break }
        }
        if (-not $found) { return $false }
    }
    return $true
}

function Get-RegValue {
    param([string]$SubKey, [string]$Name)
    $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($SubKey, $false)
    if (-not $key) { return $null }
    try {
        $actual = $key.GetValueNames() | Where-Object { $_ -ieq $Name } | Select-Object -First 1
        if (-not $actual) { return $null }
        $kind = $key.GetValueKind($actual)
        $data = $key.GetValue($actual, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        return [pscustomobject]@{
            Present = $true
            Kind    = $kind.ToString()
            Data    = $data
        }
    } finally {
        $key.Close()
    }
}

function Set-RegValue {
    param([string]$SubKey, [string]$Name, $Value, [Microsoft.Win32.RegistryValueKind]$Kind)
    # Endpoint keys under MMDevices\...\Capture only grant SetValue to Users/Administrators
    # (no CreateSubKey), so open existing keys with the minimal SetValue right.
    $setRights = [System.Security.AccessControl.RegistryRights]::SetValue -bor [System.Security.AccessControl.RegistryRights]::QueryValues
    $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($SubKey, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, $setRights)
    if (-not $key) {
        $key = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey($SubKey)
    }
    if (-not $key) { throw "无法创建/打开注册表键 HKLM\$SubKey" }
    try {
        $actual = $key.GetValueNames() | Where-Object { $_ -ieq $Name } | Select-Object -First 1
        if ($null -eq $Value) {
            if ($actual) { $key.DeleteValue($actual, $false) }
            return
        }
        if ($Kind -eq [Microsoft.Win32.RegistryValueKind]::MultiString) {
            $Value = [string[]]@($Value)
        }
        $key.SetValue($Name, $Value, $Kind)
    } finally {
        $key.Close()
    }
}

function Restore-RegValue {
    param([string]$SubKey, [string]$Name, $Backup)
    $present = $false
    if ($null -ne $Backup -and $Backup.PSObject.Properties['Present']) { $present = [bool]$Backup.Present }
    if (-not $present) {
        # Nothing to restore: only delete if a leftover value actually exists.
        # (Avoid opening protected endpoint keys for write when there is nothing to do.)
        $cur = Get-RegValue -SubKey $SubKey -Name $Name
        if (-not $cur) { return }
        try {
            Set-RegValue -SubKey $SubKey -Name $Name -Value $null -Kind String
        } catch {
            Write-Warning "跳过清理 HKLM\${SubKey}\${Name}: $($_.Exception.Message)"
        }
        return
    }
    $kind = [Microsoft.Win32.RegistryValueKind]$Backup.Kind
    $data = $Backup.Data
    if ($kind -eq [Microsoft.Win32.RegistryValueKind]::MultiString) {
        $data = [string[]]@($data)
    } elseif ($kind -eq [Microsoft.Win32.RegistryValueKind]::DWord) {
        $data = [int]$data
    } elseif ($kind -eq [Microsoft.Win32.RegistryValueKind]::String) {
        $data = [string]$data
    } elseif ($kind -eq [Microsoft.Win32.RegistryValueKind]::Binary) {
        $data = [byte[]]@($data)
    }
    try {
        Set-RegValue -SubKey $SubKey -Name $Name -Value $data -Kind $kind
    } catch {
        Write-Warning "无法恢复 HKLM\${SubKey}\${Name}: $($_.Exception.Message)"
    }
}

function Load-State {
    $state = @{ version = 1; devProtectedKey = $null; endpoints = @{} }
    if (-not (Test-Path -LiteralPath $StatePath)) { return $state }
    $obj = Get-Content -Raw -Encoding UTF8 -LiteralPath $StatePath | ConvertFrom-Json
    if ($obj.PSObject.Properties['devProtectedKey'] -and $obj.devProtectedKey) {
        $state.devProtectedKey = $obj.devProtectedKey
    }
    if ($obj.PSObject.Properties['endpoints'] -and $obj.endpoints) {
        foreach ($prop in $obj.endpoints.PSObject.Properties) {
            $state.endpoints[$prop.Name] = $prop.Value
        }
    }
    return $state
}

function Save-State {
    param($State)
    $json = $State | ConvertTo-Json -Depth 10
    Set-Content -LiteralPath $StatePath -Value $json -Encoding UTF8
}

function Resolve-Injector {
    param([string]$Override)
    if ($Override) {
        $candidate = Join-Path $Override 'MicInjector.exe'
        if (Test-Path -LiteralPath $candidate) { return $candidate }
    }
    $default = Join-Path (Split-Path -Parent $PSScriptRoot) 'build\x64-release\bin\MicInjector.exe'
    if (Test-Path -LiteralPath $default) { return $default }
    return $null
}

function Resolve-TargetGuid {
    param([string]$Spec, [string]$InjectorExe)
    if ($Spec -match '^\{[0-9a-fA-F\-]{36}\}$') { return $Spec }
    if (-not $InjectorExe) { throw '找不到 MicInjector.exe 无法按名称解析 -Target，请用 -BinDir 指定构建目录，或直接传端点 GUID。' }
    $tmp = Join-Path $env:TEMP ("micinject-endpoints-" + [guid]::NewGuid().ToString('N') + ".json")
    try {
        & $InjectorExe --list-json $tmp | Out-Null
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $tmp)) { throw 'MicInjector --list-json 执行失败' }
        # Windows PowerShell 5.1 returns a JSON array as a single nested object from
        # ConvertFrom-Json, so unwrap the elements explicitly.
        $parsed = Get-Content -Raw -Encoding UTF8 -LiteralPath $tmp | ConvertFrom-Json
        $list = @()
        foreach ($item in $parsed) { $list += $item }
    } finally {
        Remove-Item -LiteralPath $tmp -ErrorAction SilentlyContinue
    }
    if ($Spec -match '^\d+$') {
        $byIndex = @($list | Where-Object { $_.index -eq [int]$Spec })
        if ($byIndex.Count -eq 1) { return $byIndex[0].endpointGuid }
    }
    $exact = @($list | Where-Object { $_.name -ieq $Spec -or $_.endpointGuid -ieq $Spec -or $_.id -ieq $Spec })
    if ($exact.Count -eq 1) { return $exact[0].endpointGuid }
    $partial = @($list | Where-Object { $_.name -like "*$Spec*" })
    if ($partial.Count -eq 1) { return $partial[0].endpointGuid }
    $names = ($list | ForEach-Object { "  [" + $_.index + "] " + $_.name }) -join "`n"
    throw "无法唯一解析目标麦克风 `"$Spec`"。可用设备:`n$names"
}

function Stop-AudioService {
    try {
        Stop-Service -Name Audiosrv -Force -ErrorAction Stop
    } catch {
        Write-Warning "停止 Audiosrv 失败: $($_.Exception.Message)"
    }
    # Wait for audiodg.exe to release MicInjectApo.dll before deleting it.
    for ($i = 0; $i -lt 25; $i++) {
        if (-not (Get-Process -Name audiodg -ErrorAction SilentlyContinue)) { break }
        Start-Sleep -Milliseconds 200
    }
    Start-Sleep -Milliseconds 200
}

function Restart-AudioService {
    if ($NoRestart) {
        Write-Host '已指定 -NoRestart：请稍后执行 Restart-Service Audiosrv -Force 或重启系统。'
        return
    }
    try {
        Restart-Service -Name Audiosrv -Force -ErrorAction Stop
    } catch {
        Write-Warning "重启 Audiosrv 失败: $($_.Exception.Message)，请重启系统。"
    }
}

# ---------------------------------------------------------------------------

Assert-Admin

$state = Load-State
$targets = @{}  # guid -> backup record or $null
$injector = Resolve-Injector -Override $BinDir

if ($Target) {
    $guid = [string](Resolve-TargetGuid -Spec $Target -InjectorExe $injector)
    if ($guid -notmatch '^\{[0-9a-fA-F\-]{36}\}$') { throw "端点解析异常（GUID 无效）: $guid" }
    $record = $null
    foreach ($k in @($state.endpoints.Keys)) {
        if ($k -ieq $guid) { $record = $state.endpoints[$k]; $guid = $k; break }
    }
    $targets[$guid] = $record
}

# Endpoints known to the install state (only when no explicit -Target).
if (-not $Target) {
    foreach ($k in @($state.endpoints.Keys)) { $targets[$k] = $state.endpoints[$k] }
}

# Scan all capture endpoints: also clean entries pointing at our CLSID that are not in state.
$captureKey = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($CaptureRoot, $false)
if ($captureKey) {
    try {
        foreach ($sub in $captureKey.GetSubKeyNames()) {
            $fxSub = "$CaptureRoot\$sub\FxProperties"
            $fx = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($fxSub, $false)
            if (-not $fx) { continue }
            try {
                $names = $fx.GetValueNames()
                $hit = $false
                foreach ($n in $names) {
                    if ($n -ieq "$FxPkey,5" -or $n -ieq "$FxPkey,6") {
                        $v = $fx.GetValue($n)
                        if (Test-IsOurClsid $v) { $hit = $true; break }
                    }
                }
                if ($hit) {
                    $found = $false
                    foreach ($k in @($targets.Keys)) { if ($k -ieq $sub) { $found = $true; break } }
                    if (-not $found) { $targets[$sub] = $null }
                }
            } finally {
                $fx.Close()
            }
        }
    } finally {
        $captureKey.Close()
    }
}

if ($targets.Count -eq 0 -and -not (Test-Path -LiteralPath $SystemDll) -and -not (Test-Path $StatePath)) {
    Write-Host '未发现 MicInject APO 的安装记录或端点注册，无需卸载。'
    exit 0
}

Stop-AudioService

try {
$cleaned = @()
foreach ($guid in @($targets.Keys)) {
    $record = $targets[$guid]
    $fxKey = "$CaptureRoot\$guid\FxProperties"
    $propsKey = "$CaptureRoot\$guid\Properties"
    $handledNames = @{}

    if ($record) {
        $vName = [string]$record.valueName
        $cur = Get-RegValue -SubKey $fxKey -Name $vName
        if ($cur -and $cur.Present) {
            if (Test-IsOurClsid $cur.Data) {
                Restore-RegValue -SubKey $fxKey -Name $vName -Backup $record.previousClsid
            } else {
                Write-Warning "端点 $guid 的 $vName 当前值不是 MicInject ($($cur.Data))，跳过该键。"
            }
        }
        $handledNames[$vName.ToLowerInvariant()] = $true

        $mName = [string]$record.modesName
        $curModes = Get-RegValue -SubKey $fxKey -Name $mName
        if ($curModes -and $curModes.Present) {
            if (Test-IsOurModes $curModes.Data) {
                Restore-RegValue -SubKey $fxKey -Name $mName -Backup $record.previousModes
            }
        }
        $handledNames[$mName.ToLowerInvariant()] = $true

        Restore-RegValue -SubKey $propsKey -Name $DisableSysFxPkey -Backup $record.previousDisableSysFx
        if ($record.PSObject.Properties['previousFxDisableSysFx'] -and
            $null -ne $record.previousFxDisableSysFx) {
            Restore-RegValue -SubKey $fxKey -Name $DisableSysFxPkey -Backup $record.previousFxDisableSysFx
        }
        if ($record.PSObject.Properties['previousRawProcessingSupported'] -and
            $null -ne $record.previousRawProcessingSupported -and
            $record.previousRawProcessingSupported.Present) {
            Restore-RegValue -SubKey $propsKey -Name $RawProcessingPkey -Backup $record.previousRawProcessingSupported
        }
    }

    # Clean any leftover SFX/MFX value written by us (even without a state record).
    foreach ($name in @("$FxPkey,5", "$FxPkey,6")) {
        if ($handledNames.ContainsKey($name.ToLowerInvariant())) { continue }
        $cur = Get-RegValue -SubKey $fxKey -Name $name
        if ($cur -and $cur.Present -and (Test-IsOurClsid $cur.Data)) {
            Set-RegValue -SubKey $fxKey -Name $name -Value $null -Kind String
        }
    }
    foreach ($name in @("$ModesPkey,5", "$ModesPkey,6")) {
        if ($handledNames.ContainsKey($name.ToLowerInvariant())) { continue }
        $cur = Get-RegValue -SubKey $fxKey -Name $name
        if ($cur -and $cur.Present -and (Test-IsOurModes $cur.Data)) {
            Set-RegValue -SubKey $fxKey -Name $name -Value $null -Kind MultiString
        }
    }
    $cleaned += $guid
}

# Remove COM registration and the installed DLL.
if (Test-Path -LiteralPath $SystemDll) {
    $regsvr = Start-Process -FilePath (Join-Path $env:SystemRoot 'System32\regsvr32.exe') `
        -ArgumentList @('/s', '/u', "`"$SystemDll`"") -Wait -PassThru
    if ($regsvr.ExitCode -ne 0) {
        Write-Warning "regsvr32 /u 返回 $($regsvr.ExitCode)，将继续清理注册表。"
    }
    for ($i = 0; $i -lt 15; $i++) {
        Remove-Item -LiteralPath $SystemDll -Force -ErrorAction SilentlyContinue
        if (-not (Test-Path -LiteralPath $SystemDll)) { break }
        Start-Sleep -Milliseconds 300
    }
    if (Test-Path -LiteralPath $SystemDll) {
        Write-Warning "无法删除 $SystemDll（可能仍被 audiodg 占用），请重启后再执行一次卸载。"
    }
}
foreach ($regPath in @(
    "HKLM:\SOFTWARE\Classes\CLSID\$ApoClsid",
    "HKLM:\SOFTWARE\Classes\AudioEngine\AudioProcessingObjects\$ApoClsid"
)) {
    if (Test-Path -LiteralPath $regPath) {
        Remove-Item -LiteralPath $regPath -Recurse -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path -LiteralPath $regPath) {
        Write-Warning "无法删除注册表项 $regPath"
    }
}

# Update state: drop cleaned endpoints; restore dev key when nothing remains installed.
foreach ($guid in $cleaned) {
    foreach ($k in @($state.endpoints.Keys)) {
        if ($k -ieq $guid) { $state.endpoints.Remove($k) }
    }
}

if ($state.endpoints.Count -eq 0) {
    if ($state.devProtectedKey) {
        Restore-RegValue -SubKey $AudioKey -Name $DisableProtectedName -Backup $state.devProtectedKey.previous
    }
    Remove-Item -LiteralPath $StatePath -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath (Join-Path $DataDir 'ring.bin') -Force -ErrorAction SilentlyContinue
    if (-not $Purge) {
        Write-Host '已恢复 DisableProtectedAudioDG 并清理环缓冲文件。'
    }
} else {
    Save-State -State $state
}

if ($Purge) {
    Remove-Item -LiteralPath $DataDir -Recurse -Force -ErrorAction SilentlyContinue
    Write-Host "已删除目录: $DataDir"
}
} catch {
    Write-Warning "卸载失败: $($_.Exception.Message)"
    try { Restart-Service -Name Audiosrv -Force -ErrorAction SilentlyContinue } catch { }
    throw
}

Restart-AudioService

Write-Host ''
Write-Host '卸载完成。'
if ($cleaned.Count -gt 0) {
    foreach ($guid in $cleaned) { Write-Host "  已清理端点: $guid" }
}
Write-Host "  已删除 DLL: $SystemDll（若存在）"
Write-Host '  已注销 COM 与 AudioEngine\AudioProcessingObjects 注册项'
