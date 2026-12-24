<#
.SYNOPSIS
  将 MicInject 采集 APO 安装到指定麦克风端点（需要管理员权限）。

.DESCRIPTION
  1. 复制 MicInjectApo.dll 到 %SystemRoot%\System32 并注册 COM 组件；
  2. 备份目标端点原有的 APO 相关注册表值到 %ProgramData%\MicInject\install-state.json；
  3. 写入目标麦克风 FxProperties 的 SFX（默认）或 MFX 注册项与处理模式；
  4. 指定 -Dev 时设置 DisableProtectedAudioDG=1（本地开发加载未签名 APO 用，卸载时恢复）；
  5. 重启 Windows Audio 服务使 APO 生效。

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\install-apo.ps1 -Target "插孔麦克风 (Realtek(R) Audio)" -Dev

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\install-apo.ps1 -Target "插孔麦克风 (Realtek(R) Audio)" -Effect MFX -Dev
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Target,

    [ValidateSet('SFX', 'MFX')]
    [string]$Effect = 'SFX',

    [string]$BinDir,

    [switch]$Dev,

    [switch]$NoRestart
)

$ErrorActionPreference = 'Stop'

$ApoClsid = '{8F3A6C21-5B47-4D9E-A21C-7D640E9B3F51}'
$FxPkey = '{D04E05A6-594B-4FB6-A80D-01AF5EED7D1D}'
$ModesPkey = '{D3993A3F-99C2-4402-B5EC-A92A0367664B}'
$DisableSysFxPkey = '{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5'
$RawProcessingPkey = '{8943b373-388c-4395-b557-bc6dbaffafdb},2'
$ProcessingModes = @(
    '{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}', # Default
    '{B26FEB0D-EC94-477C-9494-D1AB8E753F6E}', # Movie
    '{98951333-B9CD-48B1-A0A3-FF40682D73F7}', # Communications
    '{FC1CFC9B-B9D6-4CFA-B5E0-4BB2166878B2}'  # Speech
)
$AudioKey = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Audio'
$DisableProtectedName = 'DisableProtectedAudioDG'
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

function Resolve-BinDir {
    param([string]$Override)
    if ($Override) {
        if (-not (Test-Path -LiteralPath $Override)) { throw "指定的 -BinDir 不存在: $Override" }
        return (Resolve-Path -LiteralPath $Override).Path
    }
    $default = Join-Path (Split-Path -Parent $PSScriptRoot) 'build\x64-release\bin'
    if (Test-Path -LiteralPath $default) { return $default }
    throw "未找到编译产物目录 $default。请先执行: cmake --preset x64-release; cmake --build --preset x64-release（或用 -BinDir 指定目录）"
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
    if ($null -eq $Backup) {
        Set-RegValue -SubKey $SubKey -Name $Name -Value $null -Kind String
        return
    }
    $present = $false
    if ($Backup.PSObject.Properties['Present']) { $present = [bool]$Backup.Present }
    if (-not $present) {
        Set-RegValue -SubKey $SubKey -Name $Name -Value $null -Kind String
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
    Set-RegValue -SubKey $SubKey -Name $Name -Value $data -Kind $kind
}

function Resolve-Endpoint {
    param([string]$InjectorExe, [string]$Spec)
    $tmp = Join-Path $env:TEMP ("micinject-endpoints-" + [guid]::NewGuid().ToString('N') + ".json")
    try {
        & $InjectorExe --list-json $tmp | Out-Null
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $tmp)) {
            throw "MicInjector --list-json 执行失败 (exit $LASTEXITCODE)"
        }
        # Windows PowerShell 5.1 returns a JSON array as a single nested object from
        # ConvertFrom-Json, so unwrap the elements explicitly.
        $parsed = Get-Content -Raw -Encoding UTF8 -LiteralPath $tmp | ConvertFrom-Json
        $list = @()
        foreach ($item in $parsed) { $list += $item }
    } finally {
        Remove-Item -LiteralPath $tmp -ErrorAction SilentlyContinue
    }
    if ($list.Count -eq 0) { throw '未找到任何活动采集端点（麦克风）。' }
    if ($Spec -match '^\d+$') {
        $byIndex = @($list | Where-Object { $_.index -eq [int]$Spec })
        if ($byIndex.Count -eq 1) { return $byIndex[0] }
    }
    $exact = @($list | Where-Object { $_.name -ieq $Spec -or $_.endpointGuid -ieq $Spec -or $_.id -ieq $Spec })
    if ($exact.Count -eq 1) { return $exact[0] }
    if ($exact.Count -gt 1) { throw "匹配到多个同名麦克风: `"$Spec`"，请改用序号。可用设备:`n$(Format-EndpointList $list)" }
    $partial = @($list | Where-Object { $_.name -like "*$Spec*" })
    if ($partial.Count -eq 1) { return $partial[0] }
    if ($partial.Count -eq 0) { throw "未找到匹配的麦克风: `"$Spec`"。可用设备:`n$(Format-EndpointList $list)" }
    throw "匹配到多个麦克风: `"$Spec`"，请写完整名称或序号。可用设备:`n$(Format-EndpointList $list)"
}

function Format-EndpointList {
    param($List)
    return (($List | ForEach-Object { "  [" + $_.index + "] " + $_.name }) -join "`n")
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

function Stop-AudioService {
    try {
        Stop-Service -Name Audiosrv -Force -ErrorAction Stop
    } catch {
        Write-Warning "停止 Audiosrv 失败: $($_.Exception.Message)"
    }
    # Wait for audiodg.exe to release MicInjectApo.dll before overwriting it.
    for ($i = 0; $i -lt 25; $i++) {
        if (-not (Get-Process -Name audiodg -ErrorAction SilentlyContinue)) { break }
        Start-Sleep -Milliseconds 200
    }
    Start-Sleep -Milliseconds 200
}

function Restart-AudioService {
    if ($NoRestart) {
        Write-Host '已指定 -NoRestart：请稍后执行 Restart-Service Audiosrv -Force 或重启系统使 APO 生效。'
        return
    }
    try {
        Restart-Service -Name Audiosrv -Force -ErrorAction Stop
    } catch {
        Write-Warning "重启 Audiosrv 失败: $($_.Exception.Message)，请重启系统使 APO 生效。"
    }
}

# ---------------------------------------------------------------------------

Assert-Admin

$bin = Resolve-BinDir -Override $BinDir
$dllSrc = Join-Path $bin 'MicInjectApo.dll'
$injectorExe = Join-Path $bin 'MicInjector.exe'
if (-not (Test-Path -LiteralPath $dllSrc)) { throw "找不到 $dllSrc，请先构建工程。" }
if (-not (Test-Path -LiteralPath $injectorExe)) { throw "找不到 $injectorExe，请先构建工程。" }

$ep = Resolve-Endpoint -InjectorExe $injectorExe -Spec $Target
$guid = [string]$ep.endpointGuid
if ($guid -notmatch '^\{[0-9a-fA-F\-]{36}\}$') { throw "端点解析异常（GUID 无效）: $guid" }

$epKey = "SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Capture\$guid"
$fxKey = "$epKey\FxProperties"
$propsKey = "$epKey\Properties"
$valueName = if ($Effect -eq 'MFX') { "$FxPkey,6" } else { "$FxPkey,5" }
$modesName = if ($Effect -eq 'MFX') { "$ModesPkey,6" } else { "$ModesPkey,5" }

Write-Host "目标麦克风: [$($ep.index)] $($ep.name)"
Write-Host "端点 GUID : $guid"
Write-Host "效果类型  : $Effect"

New-Item -ItemType Directory -Force -Path $DataDir | Out-Null

$state = Load-State
$existingKey = $null
foreach ($k in @($state.endpoints.Keys)) {
    if ($k -ieq $guid) { $existingKey = $k }
}

if ($existingKey) {
    $backup = $state.endpoints[$existingKey]
    if ($backup.effect -ne $Effect) {
        # Switching SFX <-> MFX: restore the previously touched slot, then back up the new one.
        Restore-RegValue -SubKey $fxKey -Name ([string]$backup.valueName) -Backup $backup.previousClsid
        Restore-RegValue -SubKey $fxKey -Name ([string]$backup.modesName) -Backup $backup.previousModes
        $backup.effect = $Effect
        $backup.valueName = $valueName
        $backup.modesName = $modesName
        $backup.previousClsid = (Get-RegValue -SubKey $fxKey -Name $valueName)
        $backup.previousModes = (Get-RegValue -SubKey $fxKey -Name $modesName)
    }
    $backup.name = $ep.name
    $backup.endpointId = $ep.id
    if (-not $backup.PSObject.Properties['previousFxDisableSysFx']) {
        $backup | Add-Member -NotePropertyName previousFxDisableSysFx `
            -NotePropertyValue (Get-RegValue -SubKey $fxKey -Name $DisableSysFxPkey)
    }
    if (-not $backup.PSObject.Properties['previousRawProcessingSupported']) {
        $backup | Add-Member -NotePropertyName previousRawProcessingSupported `
            -NotePropertyValue (Get-RegValue -SubKey $propsKey -Name $RawProcessingPkey)
    }
} else {
    $backup = [pscustomobject]@{
        name                        = $ep.name
        endpointId                  = $ep.id
        effect                      = $Effect
        valueName                   = $valueName
        modesName                   = $modesName
        previousClsid               = (Get-RegValue -SubKey $fxKey -Name $valueName)
        previousModes               = (Get-RegValue -SubKey $fxKey -Name $modesName)
        previousDisableSysFx        = (Get-RegValue -SubKey $propsKey -Name $DisableSysFxPkey)
        previousFxDisableSysFx      = (Get-RegValue -SubKey $fxKey -Name $DisableSysFxPkey)
        previousRawProcessingSupported = (Get-RegValue -SubKey $propsKey -Name $RawProcessingPkey)
    }
    $state.endpoints[$guid] = $backup
}

if ($Dev -and $null -eq $state.devProtectedKey) {
    $state.devProtectedKey = [pscustomobject]@{
        previous = (Get-RegValue -SubKey $AudioKey -Name $DisableProtectedName)
    }
}

Save-State -State $state

# 1. Stop audio engine, copy and register the APO DLL.
try {
Stop-AudioService
for ($i = 0; $i -lt 15; $i++) {
    try {
        Copy-Item -LiteralPath $dllSrc -Destination $SystemDll -Force -ErrorAction Stop
        break
    } catch {
        if ($i -eq 14) { throw "复制 MicInjectApo.dll 失败（文件可能被 audiodg 占用）: $($_.Exception.Message)" }
        Start-Sleep -Milliseconds 300
    }
}
$regsvr = Start-Process -FilePath (Join-Path $env:SystemRoot 'System32\regsvr32.exe') `
    -ArgumentList @('/s', "`"$SystemDll`"") -Wait -PassThru
if ($regsvr.ExitCode -ne 0) { throw "regsvr32 注册 APO 失败 (exit $($regsvr.ExitCode))" }
if (-not (Test-Path "HKLM:\SOFTWARE\Classes\CLSID\$ApoClsid\InprocServer32")) {
    throw 'regsvr32 完成但未找到 COM 注册表项，注册失败。'
}

# 2. Attach the APO to the target capture endpoint.
Set-RegValue -SubKey $fxKey -Name $valueName -Value $ApoClsid -Kind String
Set-RegValue -SubKey $fxKey -Name $modesName -Value $ProcessingModes -Kind MultiString

# Windows 11 stores the "Audio enhancements disabled" switch on the endpoint's
# FxProperties key ({1da5d803-...},5 = 1 means disabled). While it is set, the audio
# engine skips capture SFX/MFX APOs, so clear it (backup is in install-state.json).
$fxDisable = Get-RegValue -SubKey $fxKey -Name $DisableSysFxPkey
if ($fxDisable -and $fxDisable.Present -and ([int]$fxDisable.Data -ne 0)) {
    try {
        Set-RegValue -SubKey $fxKey -Name $DisableSysFxPkey -Value $null -Kind DWord
        Write-Host '已清除端点音频增强禁用标记（FxProperties，原值已备份）。'
    } catch {
        Write-Warning "无法清除端点音频增强禁用标记（FxProperties）: $($_.Exception.Message)"
    }
}

$disableSysFx = Get-RegValue -SubKey $propsKey -Name $DisableSysFxPkey
if ($disableSysFx -and $disableSysFx.Present -and ([int]$disableSysFx.Data -ne 0)) {
    try {
        Set-RegValue -SubKey $propsKey -Name $DisableSysFxPkey -Value $null -Kind DWord
        Write-Host '已清除端点 PKEY_Endpoint_Disable_SysFx 标记（原值已备份）。'
    } catch {
        Write-Warning "无法清除端点 PKEY_Endpoint_Disable_SysFx（可能权限不足）: $($_.Exception.Message)"
    }
}

# Chrome/Edge WebRTC opens microphones with AUDCLNT_STREAMOPTIONS_RAW when the endpoint
# advertises RawProcessingSupported, which bypasses capture APOs. Clear that flag so browser
# capture goes through MicInject (original value is in install-state.json, restored on uninstall).
$rawProc = Get-RegValue -SubKey $propsKey -Name $RawProcessingPkey
if ($rawProc -and $rawProc.Present -and $rawProc.Kind -eq 'Binary') {
    $rawBytes = [byte[]]@($rawProc.Data)
    if ($rawBytes.Length -ge 10 -and $rawBytes[0] -eq 0x0B -and ($rawBytes[8] -ne 0 -or $rawBytes[9] -ne 0)) {
        $rawBytes[8] = 0
        $rawBytes[9] = 0
        try {
            Set-RegValue -SubKey $propsKey -Name $RawProcessingPkey -Value $rawBytes -Kind Binary
            Write-Host '已关闭端点 RAW 采集支持标记（Chrome/Edge WebRTC 将走 APO 处理，原值已备份）。'
        } catch {
            Write-Warning "无法关闭端点 RAW 采集支持标记: $($_.Exception.Message)"
        }
    }
}

# 3. Local development switch for unsigned APOs.
if ($Dev) {
    Set-RegValue -SubKey $AudioKey -Name $DisableProtectedName -Value 1 -Kind DWord
}
} catch {
    Write-Warning "安装失败: $($_.Exception.Message)"
    try { Restart-Service -Name Audiosrv -Force -ErrorAction SilentlyContinue } catch { }
    throw
}

# 4. Restart audio service so audiodg reloads APOs.
Restart-AudioService

Write-Host ''
Write-Host '安装完成。'
Write-Host "  APO DLL   : $SystemDll"
Write-Host "  原值备份  : $StatePath（卸载时恢复）"
if ($Dev) { Write-Host "  开发模式  : DisableProtectedAudioDG=1（卸载时自动恢复）" }
if ($backup.previousClsid -and $backup.previousClsid.Present) {
    Write-Host "  提示      : 该端点原有 $Effect APO ($($backup.previousClsid.Data)) 在安装期间被替换，卸载后会恢复。"
}
Write-Host ''
Write-Host '下一步：'
Write-Host "  1) 运行采集注入器：`"$injectorExe`" --source `"<源麦克风>`" --target `"$($ep.name)`" --verbose"
Write-Host "  2) 打开使用目标麦克风的应用验证；APO 日志：$(Join-Path $DataDir 'apo.log')"
Write-Host '  3) 卸载：powershell -ExecutionPolicy Bypass -File scripts\uninstall-apo.ps1'
