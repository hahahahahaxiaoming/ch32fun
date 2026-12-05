param([switch]$DryRun, [switch]$BootMode)

$ErrorActionPreference = 'Stop'
$image = Join-Path $PSScriptRoot '..\build\CH570\usb_aice.bin'
$image = (Resolve-Path -LiteralPath $image).Path
$minichlink = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..\..\minichlink\minichlink.exe')).Path
$bytes = [IO.File]::ReadAllBytes($image)
if ($bytes.Length -lt 24 -or $bytes.Length -gt 236KB -or
    [BitConverter]::ToUInt32($bytes, 0x14) -ne 4093230505 -or
    !([BitConverter]::ToString($bytes).Contains('12-01-00-02-00-00-00-40-FC-1C-00-00'))) {
    throw "Invalid CH570 AICE APP image: $image"
}
$flashArgs = @('-C', 'b003boot', '-w', $image, '0x1000', '-b')
Write-Host "CH570 APP image: $image ($($bytes.Length) bytes), address 0x1000"
if ($DryRun) {
    if ($BootMode) {
        Write-Host 'HID Boot mode: would verify the boot device, write the APP, and check AICE enumeration.'
    } else {
        Write-Host 'Automatic upgrade would request HID Boot, confirm the USB port, then flash and check reconnection.'
    }
    exit 0
}

Add-Type -Path (Join-Path $PSScriptRoot 'aice_usb_windows.cs')

$dapGuid = [guid]'cdb3b5ad-293b-4663-aa36-1aae46463776'
$hidGuid = [guid]'4d1e55b2-f16f-11cf-88cb-001111000030'
$appIdPattern = '^USB\\VID_0D28&PID_0204\\DAP-[0-9A-F]{12}$'
$bootIdPattern = '^USB\\VID_1209&PID_[BD]003\\'
$bootHidPattern = '^\\\\\?\\HID#VID_1209&PID_B003[&#]'

$devices = [DaplinkUpgradeUsb]::UsbDevices()
$apps = @($devices -match $appIdPattern)
$aice = @($devices -match '^USB\\VID_1CFC&PID_0000\\')
$boots = @($devices -match $bootIdPattern)
if ($BootMode) {
    if ($boots.Count -ne 1 -or $boots[0] -notmatch '^USB\\VID_1209&PID_B003\\') {
        throw 'Connect exactly one CH570 in HID Boot mode.'
    }
    $target = $boots[0]
} else {
    if ($boots.Count -ne 0) { throw 'Disconnect other boot devices, or use -BootMode.' }
    if ($apps.Count + $aice.Count -ne 1) {
        throw 'Connect exactly one CH570 probe. Unplug the original AICE when upgrading the prototype.'
    }
    $target = @($apps + $aice)[0]
}
$location = @([DaplinkUpgradeUsb]::LocationPaths($target) -match '#USB\(\d+\)$')
if (!$location) { throw 'Could not identify the CH570 USB port.' }

if (!$BootMode) {
    if ($apps.Count) {
        $interfaces = [DaplinkUpgradeUsb]::Interfaces($dapGuid, $target)
        if ($interfaces.Length -ne 1) { throw 'DAPLink WinUSB interface is unavailable.' }
        [DaplinkUpgradeUsb]::EnterBoot($interfaces[0])
    } else {
        & python.exe -B (Join-Path $PSScriptRoot 'enter_aice_boot.py')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
    Write-Host 'Boot request acknowledged. Waiting for the HID interface...'
}
$timer = [Diagnostics.Stopwatch]::StartNew()
$bootReady = $false
do {
    $devices = [DaplinkUpgradeUsb]::UsbDevices()
    $boots = @($devices -match $bootIdPattern)
    if ($boots.Count -gt 1) { throw 'More than one USB boot device appeared. Upgrade canceled.' }
    if ($boots.Count -eq 1) {
        $bootId = $boots[0]
        if ($bootId -notmatch '^USB\\VID_1209&PID_B003\\') {
            throw 'An unrelated D003 USB device appeared. Upgrade canceled.'
        }
        $bootLocation = [DaplinkUpgradeUsb]::LocationPaths($bootId)
        if ($bootLocation.Length -gt 0 -and !($bootLocation | Where-Object { $_ -in $location })) {
            throw 'HID Boot appeared at a different USB port. Upgrade canceled.'
        }
        # HID interfaces belong to the HID collection, not its USB parent node.
        if ($bootLocation.Length -gt 0 -and ($BootMode -or $target -notin $devices) -and
            ([DaplinkUpgradeUsb]::Interfaces($hidGuid, $null) -match $bootHidPattern)) {
            $bootReady = $true
            break
        }
    }
    Start-Sleep -Milliseconds 100
} while ($timer.Elapsed.TotalSeconds -lt 10)
if (!$bootReady) { throw 'HID Boot was not ready on the DAPLink USB port within 10 seconds. If the board is already in HID Boot, run flash_CH570.bat.' }

Write-Host 'HID Boot is ready on the original USB port. Writing APP...'
& $minichlink @flashArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host 'Waiting for the AICE prototype to enumerate on the original USB port...'
$timer.Restart()
do {
    $devices = [DaplinkUpgradeUsb]::UsbDevices()
    foreach ($candidate in ($devices -match '^USB\\VID_1CFC&PID_0000\\')) {
        if ([DaplinkUpgradeUsb]::LocationPaths($candidate) | Where-Object { $_ -in $location }) {
            Write-Host "Upgrade complete. AICE prototype enumerated at $candidate."
            exit 0
        }
    }
    Start-Sleep -Milliseconds 100
} while ($timer.Elapsed.TotalSeconds -lt 15)
throw 'The write command completed, but the AICE prototype did not enumerate on the original port within 15 seconds.'