param(
    [ValidateRange(0, 3600)][int]$TimeoutSeconds = 120,
    [ValidateSet('daplink', 'uart', 'rs485', 'aice')][string]$Mode,
    [switch]$DetectOnly,
    [switch]$DryRun,
    [switch]$ImageOnly,
    [switch]$ValidateOnly,
    [ValidateSet('CH570', 'CH32X033')][string]$TargetMcu = 'CH570',
    [switch]$Gpio,
    [ValidateRange(1, 255)][int]$HubPort,
    [ValidatePattern('^VID_[0-9A-F]{4}&PID_[0-9A-F]{4}$')][string]$HubHardwareId
)

$ErrorActionPreference = 'Stop'
$userDirectory = Split-Path $PSScriptRoot -Parent
$isX033 = $TargetMcu -eq 'CH32X033'
if ($HubPort -and $ValidateOnly) {
    throw 'Use -HubPort for factory USB ISP device selection.'
}
if ($HubHardwareId -and !$HubPort) {
    throw 'Use -HubHardwareId with -HubPort.'
}
if ($Gpio -and (!$isX033 -or $Mode -ne 'aice')) {
    throw 'Use -Gpio only for the CH32X033 AICE GPIO comparison build.'
}
if ($Mode -and (($isX033 -and $Mode -notin @('aice', 'uart')) -or
        (!$isX033 -and $Mode -eq 'aice' -and !$ValidateOnly))) {
    throw "Mode $Mode is not supported for $TargetMcu."
}
$bootloaderPath = Join-Path $userDirectory "usb_bootloader\build\$TargetMcu\usb_bootloader.bin"
$appAddress = 0x1000

function Get-Bootloader {
    if (!(Test-Path -LiteralPath $bootloaderPath -PathType Leaf)) {
        throw "Missing $bootloaderPath. Build usb_bootloader for $TargetMcu first."
    }
    $boot = [IO.File]::ReadAllBytes($bootloaderPath)
    if ($boot.Length -lt 4 -or $boot.Length -gt $appAddress -or
        ([BitConverter]::ToUInt32($boot, 0) -band 0x7f) -ne 0x6f) {
        throw "Invalid $TargetMcu bootloader image: $bootloaderPath"
    }
    return ,$boot
}

function Get-Ch570App([string]$Mode) {
    if ($Mode -eq 'daplink') {
        $appPath = Join-Path $userDirectory 'usb_daplink\build\CH570\usb_daplink.bin'
        $factoryName = 'usb_daplink_factory.bin'
    } elseif ($Mode -eq 'aice') {
        $appPath = Join-Path $userDirectory 'usb_aice\build\CH570\usb_aice.bin'
        $factoryName = 'usb_aice_CH570_factory.bin'
    } else {
        $appPath = Join-Path $userDirectory "usb_uart_bridge\build\CH570\$Mode\usb_$Mode.bin"
        $factoryName = "usb_${Mode}_CH570_factory.bin"
    }
    if (!(Test-Path -LiteralPath $appPath -PathType Leaf)) {
        throw "Missing $appPath. Build the $Mode firmware first."
    }
    $app = [IO.File]::ReadAllBytes($appPath)
    if ($app.Length -lt 24 -or $app.Length -gt 236KB -or
        [BitConverter]::ToUInt32($app, 0x14) -ne 4093230505) {
        throw "Invalid CH570 APP image at 0x1000: $appPath"
    }
    $entry = [BitConverter]::ToUInt32($app, 0)
    if ($Mode -ne 'aice' -and ($entry -band 0x7f) -ne 0x6f -and ($entry -band 0xe003) -ne 0xa001) {
        throw "Invalid APP entry instruction: $appPath"
    }
    $appHex = [BitConverter]::ToString($app)
    if ($Mode -eq 'daplink') {
        $patterns = @(
            '12-01-00-02-00-00-00-40-28-0D-04-02'
            [BitConverter]::ToString([Text.Encoding]::Unicode.GetBytes('DeviceInterfaceGUIDs'))
            [BitConverter]::ToString([Text.Encoding]::Unicode.GetBytes("{CDB3B5AD-293B-4663-AA36-1AAE46463776}`0`0"))
        )
        # Accept both the shared product string (2) and the dedicated interface string (4).
        $configPrefix = '09-02-20-00-01-01-00-80-32-09-04-00-00-02-FF-00-00-'
        $endpoints = '-07-05-02-02-40-00-00-07-05-81-02-40-00-00'
        if (!($appHex.Contains($configPrefix + '02' + $endpoints) -or
              $appHex.Contains($configPrefix + '04' + $endpoints))) {
            throw "Invalid DAPLink USB configuration descriptor: $appPath"
        }
        foreach ($pattern in $patterns) {
            if (!$appHex.Contains($pattern)) { throw "Invalid DAPLink USB descriptors: $appPath" }
        }
    } elseif ($Mode -eq 'aice') {
        if (!$appHex.Contains('12-01-00-02-00-00-00-40-FC-1C-00-00')) {
            throw "APP USB identity does not match AICE: $appPath"
        }
    } else {
        $expectedPid = if ($Mode -eq 'uart') { '01-00' } else { '02-00' }
        $otherPid = if ($Mode -eq 'uart') { '02-00' } else { '01-00' }
        $matchesMode = $false
        $matchesOtherMode = $false
        foreach ($prefix in @('12-01-00-02-02-02-00-40-86-1A-', '12-01-00-02-EF-02-01-40-86-1A-')) {
            $matchesMode = $matchesMode -or $appHex.Contains($prefix + $expectedPid)
            $matchesOtherMode = $matchesOtherMode -or $appHex.Contains($prefix + $otherPid)
        }
        if (!$matchesMode -or $matchesOtherMode) {
            throw "APP USB identity does not match ${Mode}: $appPath"
        }
    }
    Write-Host "PASS: $appPath ($($app.Length) bytes), APP address 0x1000"
    [pscustomobject]@{
        Path = $appPath
        Bytes = $app
        FactoryPath = Join-Path (Split-Path $appPath -Parent) $factoryName
    }
}

function Get-Ch32X033App([string]$Mode) {
    $tagOffset = 0x100
    $appTag = [Convert]::ToUInt32('F033BDA9', 16)
    if ($Mode -eq 'aice') {
        $buildName = if ($Gpio) { 'CH32X033-gpio' } else { 'CH32X033' }
        $appPath = Join-Path $userDirectory "usb_aice\build\$buildName\usb_aice.bin"
        $usbDescriptor = '12-01-00-02-00-00-00-40-FC-1C-00-00-30-03'
    } else {
        $appPath = Join-Path $userDirectory 'usb_uart_bridge\build\CH32X033\uart\usb_uart.bin'
        $usbDescriptor = '12-01-00-02-02-02-00-40-86-1A-01-00'
    }

    if (!(Test-Path -LiteralPath $appPath -PathType Leaf)) {
        throw "Missing $appPath. Build the $Mode firmware for CH32X033 first."
    }
    $app = [IO.File]::ReadAllBytes($appPath)
    $entry = if ($app.Length -ge 4) { [BitConverter]::ToUInt32($app, 0) } else { 0 }
    if ($app.Length -lt ($tagOffset + 4) -or $app.Length -gt 58KB -or
        [BitConverter]::ToUInt32($app, $tagOffset) -ne $appTag -or
        (($entry -band 0x7f) -ne 0x6f -and ($entry -band 0xe003) -ne 0xa001) -or
        !([BitConverter]::ToString($app).Contains($usbDescriptor))) {
        throw "Invalid CH32X033 $Mode APP image: $appPath"
    }
    Write-Host "CH32X033 $Mode APP: $appPath ($($app.Length) bytes), offset 0x1000"
    [pscustomobject]@{
        Path = $appPath
        Bytes = $app
        FactoryPath = Join-Path (Split-Path $appPath -Parent) "usb_$($Mode)_CH32X033_factory.bin"
    }
}

function Get-App([string]$Mode) {
    if ($isX033) { Get-Ch32X033App $Mode }
    else { Get-Ch570App $Mode }
}

function Join-Firmware([byte[]]$Boot, [byte[]]$App) {
    $combined = New-Object byte[] ($appAddress + $App.Length)
    [Array]::Copy($Boot, $combined, $Boot.Length)
    for ($offset = $Boot.Length; $offset -lt $appAddress; $offset++) {
        $combined[$offset] = 0xff
    }
    [Array]::Copy($App, 0, $combined, $appAddress, $App.Length)
    return ,$combined
}

# Shared APP validation entry point for flash_minichlink.ps1.
if ($ValidateOnly) {
    if (!$Mode -or $DetectOnly -or $DryRun -or $ImageOnly) {
        throw 'Use ValidateOnly with Mode and without other switches.'
    }
    Get-App $Mode
    return
}

# CH570 factory USB ISP settings shared by the factory download scripts.
# Use $true or $false for switches.
$CodeProtect        = $true    # Keep code/data protection enabled as in the vendor USB profile.
$ResetPinEnabled    = $false   # Enable external manual reset.
$ResetPin           = 'PA8'    # PA8 or PA7. This bridge already uses PA7.
$IndependentWatchdog = $false  # Start IWDG in hardware. The APP must feed it if enabled.
$SerialNoButton     = $false   # Allow future UART ISP entry without the BOOT button.
$RunAfterDownload   = $true    # Start the installed firmware after programming.
$EraseCodeFlash     = $true    # Enable only for Bootloader + APP factory downloads.
$ProtectBytes       = 0        # 0 disables address write protection, 0x1000 protects Bootloader.
$DownloadBaud       = 1000000  # Vendor UART field. This script uses USB.

if (!$isX033) {
    if ($ResetPin -notin @('PA7', 'PA8')) { throw 'ResetPin must be PA7 or PA8.' }
    if ($ResetPinEnabled -and $ResetPin -eq 'PA7') {
        throw 'PA7 is used by the bridge and cannot be enabled as external reset.'
    }
    if ($ProtectBytes -notin @(0, 0x1000)) {
        throw 'ProtectBytes must be 0 or 0x1000 so the APP remains writable.'
    }
}
if ($ImageOnly -and (!$Mode -or $DetectOnly -or $DryRun)) {
    throw 'Use ImageOnly with Mode and without DetectOnly or DryRun.'
}
if (!$Mode -and !$DetectOnly -and ($isX033 -or ($EraseCodeFlash -and !$DryRun))) {
    throw 'Specify -Mode for a Bootloader + APP factory download.'
}

if ($isX033) {
    $profileLine = 13
    $romLine = 0x23
    $chipType = 0x5a
    $downloadAddress = '0x08000000'
    $ispDirectory = Join-Path $PSScriptRoot 'WCHISPTool_CH32Vxxx'
} else {
    $profileLine = 3
    $romLine = 0x13
    $chipType = 0x70
    $downloadAddress = '0x0000'
    $ispDirectory = Join-Path $PSScriptRoot 'WCHISPTool_CH57x-59x'
}
$dll = Join-Path $ispDirectory 'WCH55xISPDLL.dll'
if (!$ImageOnly) {
    $dependencies = @($dll)
    if ($isX033) {
        $ch343 = Join-Path $ispDirectory 'CH343PT.DLL'
        $systemDirectory = if ([Environment]::Is64BitOperatingSystem) { 'SysWOW64' } else { 'System32' }
        if (!(Test-Path -LiteralPath (Join-Path $env:WINDIR "$systemDirectory\CH343PT.DLL") -PathType Leaf)) {
            $dependencies += $ch343
        }
    }
    foreach ($dependency in $dependencies) {
        if (!(Test-Path -LiteralPath $dependency -PathType Leaf)) { throw "Missing $dependency" }
    }
}

if (!$DryRun -and !$ImageOnly -and [Environment]::Is64BitProcess) {
    $x86PowerShell = Join-Path $env:WINDIR 'SysWOW64\WindowsPowerShell\v1.0\powershell.exe'
    if (!(Test-Path -LiteralPath $x86PowerShell -PathType Leaf)) {
        throw '32-bit Windows PowerShell is required by WCH55xISPDLL.dll.'
    }
    $childArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $PSCommandPath,
                   '-TimeoutSeconds', $TimeoutSeconds, '-TargetMcu', $TargetMcu)
    if ($Mode) { $childArgs += @('-Mode', $Mode) }
    if ($HubPort) { $childArgs += @('-HubPort', $HubPort) }
    if ($HubHardwareId) { $childArgs += @('-HubHardwareId', $HubHardwareId) }
    if ($DetectOnly) { $childArgs += '-DetectOnly' }
    & $x86PowerShell @childArgs
    exit $LASTEXITCODE
}

if (!$DetectOnly) {
    $code = Get-Bootloader
    if ($Mode) {
        $app = Get-App $Mode
        $code = Join-Firmware $code $app.Bytes
        if (!$DryRun) {
            [IO.File]::WriteAllBytes($app.FactoryPath, $code)
            Write-Host "Factory image: $($app.FactoryPath) (program at $downloadAddress)"
        }
    }
}

if ($ImageOnly) { exit 0 }
if ($DryRun) {
    Write-Host "USB ISP DLL: $dll"
    if ($DetectOnly) {
        Write-Host 'Detection only. No flash write.'
    } else {
        Write-Host "$TargetMcu bootloader: $bootloaderPath at $downloadAddress"
        if ($Mode) { Write-Host "$TargetMcu factory image: $($app.FactoryPath) ($($code.Length) bytes)" }
    }
    if ($isX033) {
        Write-Host "CH32X033F8P USB profile. Restart after download. EraseCodeFlash=$EraseCodeFlash"
    } else {
        Write-Host "CodeProtect=$CodeProtect ResetPinEnabled=$ResetPinEnabled ResetPin=$ResetPin IndependentWatchdog=$IndependentWatchdog"
        Write-Host "SerialNoButton=$SerialNoButton RunAfterDownload=$RunAfterDownload EraseCodeFlash=$EraseCodeFlash ProtectBytes=$ProtectBytes DownloadBaud=$DownloadBaud"
    }
    if ($HubPort) { Write-Host "Factory USB ISP target: Hub port $HubPort." }
    if ($HubHardwareId) { Write-Host "Hub hardware ID: $HubHardwareId." }
    exit 0
}

Add-Type -Path (Join-Path $PSScriptRoot 'wch_isp_native.cs')
if ($HubPort) {
    Add-Type -Path (Join-Path $userDirectory 'usb_aice\tools\aice_usb_windows.cs')
}

$library = if ($isX033) {
    # Resolve CH343PT.DLL in the selected vendor directory.
    [BridgeWchIsp]::LoadLibraryEx($dll, [IntPtr]::Zero, 8)
} else {
    [BridgeWchIsp]::LoadLibrary($dll)
}
if ($library -eq [IntPtr]::Zero) {
    $errorCode = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    throw "Cannot load $dll (Windows error $errorCode)."
}

$options = New-Object byte[] 960
$options[4] = $chipType
$options[5] = $profileLine
$options[848] = 1 # Factory BOOT selection.
$options[906] = 1 # USB profile.
if ($isX033) {
    # WCHISPTool CH32V V3.11 CH32X033F8P USB profile.
    $options[22] = 1 # Restart after download.
    $options[857] = [byte]$EraseCodeFlash
    $options[918] = 1
    $options[922] = 1 # Reset on Stop.
    $options[926] = 1 # Reset on Standby.
    $options[930] = 1 # Software watchdog.
    for ($index = 938; $index -le 941; ++$index) { $options[$index] = 0xff } # WRP0-WRP3.
    $DownloadBaud = 115200
} else {
    # WCH v3.8 CH570 profile.
    $options[6] = [byte]($ResetPin -eq 'PA7')
    $options[14] = [byte]$ResetPinEnabled
    $options[22] = [byte]$RunAfterDownload
    $options[42] = [byte]($ProtectBytes / 4KB)
    $options[48] = [byte]$CodeProtect
    $options[844] = [byte]$SerialNoButton
    $options[857] = [byte]$EraseCodeFlash
    $options[930] = [byte]$IndependentWatchdog
}
[Array]::Copy([BitConverter]::GetBytes([BridgeWchIsp]::LogPointer()), 0, $options, 889, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]$DownloadBaud), 0, $options, 955, 4)

$capacity = 32
$recordSize = 71

function Get-IspUsbPaths {
    for ($driverIndex = 0; $driverIndex -lt $capacity; $driverIndex++) {
        $path = [BridgeWchIsp]::UsbInterfacePath($driverIndex)
        if (!$path) { break }
        $path
    }
}

function Find-IspHubTarget([string[]]$Paths) {
    $hubFilterName = "${TargetMcu}_ISP_HUB_LOCATION"
    $hubFilter = [Environment]::GetEnvironmentVariable($hubFilterName)
    $targets = @(for ($driverIndex = 0; $driverIndex -lt $Paths.Count; $driverIndex++) {
        if ($Paths[$driverIndex] -notmatch '^\\\\\?\\(USB#VID_[0-9A-F]{4}&PID_(?:55E[01]|E03[56])#[^#]+)#\{') {
            continue
        }
        $instanceId = $Matches[1].Replace('#', '\')
        if ($HubHardwareId -and [DaplinkUpgradeUsb]::ParentDeviceId($instanceId) -notlike "USB\$HubHardwareId\*") { continue }
        $locations = @([DaplinkUpgradeUsb]::LocationPaths($instanceId) -match '#USBROOT\(\d+\)(?:#USB\(\d+\)){2,}$')
        foreach ($location in $locations) {
            $hub = $location -replace '#USB\(\d+\)$', ''
            if ($hubFilter -and $hub -ne $hubFilter) { continue }
            [pscustomobject]@{ DriverIndex = $driverIndex; Hub = $hub; Location = $location }
        }
    })
    $hubs = @($targets.Hub | Select-Object -Unique)
    if ($hubs.Count -gt 1) {
        throw "Multiple USB ISP hubs found. Set $hubFilterName to one of: $($hubs -join ', ')"
    }
    $matchesAtPort = @($targets | Where-Object { $_.Location.EndsWith("#USB($HubPort)") })
    if ($matchesAtPort.Count -gt 1) { throw "Multiple USB ISP devices matched Hub port $HubPort." }
    $matchesAtPort
}

if ([BridgeWchIsp]::WCH55x_SetIspOption($options) -eq 0) {
    throw "WCH USB ISP option initialization failed for $TargetMcu."
}
$devices = New-Object byte[] ($capacity * $recordSize)
$timer = [Diagnostics.Stopwatch]::StartNew()
$count = 0
$deviceIndex = 0
if ($HubPort) {
    Write-Host "Waiting for $TargetMcu via USB ISP on Hub port $HubPort (up to ${TimeoutSeconds}s)."
} else {
    Write-Host "Waiting for $TargetMcu via USB ISP (up to ${TimeoutSeconds}s). Connect only the target board in factory ISP mode."
}
do {
    $line = [byte]0
    $type = [byte]0
    $extra = [uint32]0
    if ($HubPort) {
        $paths = @(Get-IspUsbPaths)
        $target = Find-IspHubTarget $paths
        if ($target) {
            # USB enumeration in the bundled DLL scans CH375 indices up to capacity,
            # appending accepted devices. Adding one slot must append exactly our target.
            if ($target.DriverIndex -gt 0) {
                $deviceIndex = [BridgeWchIsp]::WCH55x_EnumDevices($devices, $target.DriverIndex,
                    [ref]$line, [ref]$type, [ref]$extra)
                for ($index = 0; $index -lt $deviceIndex; $index++) {
                    [void][BridgeWchIsp]::WCH55x_CloseDevice($index)
                }
                if ([BridgeWchIsp]::WCH55x_SetIspOption($options) -eq 0) {
                    throw "WCH USB ISP option initialization failed for $TargetMcu."
                }
            }
            $line = [byte]0
            $type = [byte]0
            $count = [BridgeWchIsp]::WCH55x_EnumDevices($devices, ($target.DriverIndex + 1),
                [ref]$line, [ref]$type, [ref]$extra)
            break
        }
    } else {
        $count = [BridgeWchIsp]::WCH55x_EnumDevices($devices, $capacity, [ref]$line, [ref]$type, [ref]$extra)
        if ($count -gt 0) { break }
    }
    if ($timer.Elapsed.TotalSeconds -lt $TimeoutSeconds) { Start-Sleep -Milliseconds 250 }
} while ($timer.Elapsed.TotalSeconds -lt $TimeoutSeconds)

if ($count -eq 0) {
    if ($HubPort) { throw "No $TargetMcu factory USB ISP device found on Hub port $HubPort." }
    throw "No $TargetMcu factory USB ISP device found. Hold the factory BOOT key while powering the board."
}
try {
    if ($HubPort) {
        $currentPaths = @(Get-IspUsbPaths)
        $currentTarget = Find-IspHubTarget $currentPaths
        if ($count -ne ($deviceIndex + 1) -or ($paths -join "`n") -cne ($currentPaths -join "`n") -or
            !$currentTarget -or $currentTarget.Location -ne $target.Location) {
            throw "USB ISP could not confirm the target on Hub port $HubPort. Retry with the USB connections stable."
        }
        Write-Host "Selected Hub port $HubPort via $($target.Location) (ISP index $deviceIndex)."
    } elseif ($count -ne 1) {
        throw 'Multiple USB ISP devices found. Disconnect all boards except the target.'
    }
    if ($line -ne $romLine -or $type -ne $chipType) {
        throw "USB ISP did not confirm $TargetMcu (line $line, type $type; expected $romLine, $chipType)."
    }
    $handle = [Runtime.InteropServices.GCHandle]::Alloc($devices, [Runtime.InteropServices.GCHandleType]::Pinned)
    try {
        if ([BridgeWchIsp]::WCH55x_GetIspDeviceInfor($deviceIndex, $handle.AddrOfPinnedObject()) -eq 0) {
            throw "Could not read $TargetMcu USB ISP device information."
        }
    } finally {
        $handle.Free()
    }
    Write-Host "Detected $TargetMcu in factory USB ISP."
    if ($DetectOnly) { exit 0 }

    if ($EraseCodeFlash) { Write-Host 'Full CodeFlash erase is enabled.' }
    if ($Mode) {
        Write-Host "Programming Bootloader and $Mode APP at offset 0x1000 from $downloadAddress ($($code.Length) bytes)..."
    } else {
        Write-Host "Programming $bootloaderPath at 0x0000 ($($code.Length) bytes)..."
    }
    if ([BridgeWchIsp]::WCH55x_FlashProgramB($deviceIndex, $code, $code.Length, 1,
            [IntPtr]::Zero, 0, [IntPtr]::Zero) -eq 0) {
        throw 'WCH USB ISP reported programming failure.'
    }
    Write-Host 'USB ISP programming completed.'
} finally {
    for ($index = 0; $index -lt $count; $index++) {
        [void][BridgeWchIsp]::WCH55x_CloseDevice($index)
    }
}
