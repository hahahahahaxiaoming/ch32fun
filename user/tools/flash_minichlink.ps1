param(
    [Parameter(Mandatory)][ValidateSet('daplink', 'uart', 'rs485', 'aice')][string]$Mode,
    [switch]$ValidateOnly,
    [switch]$DryRun,
    [ValidateSet('CH570', 'CH32X033')][string]$TargetMcu = 'CH570',
    [ValidateRange(0, 3600)][int]$TimeoutSeconds = 120,
    [switch]$BootMode,
    [switch]$AutoBoot,
    [switch]$Gpio
)

$ErrorActionPreference = 'Stop'
if ($BootMode -and $Mode -ne 'aice') {
    throw 'Use -BootMode only for manual recovery of AICE.'
}
if ($AutoBoot -and ($TargetMcu -ne 'CH570' -or $Mode -ne 'daplink')) {
    throw 'Use -AutoBoot with CH570 DAPLink.'
}

function Wait-UsbDevice([string]$UsbIdPattern, [string]$Description) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        $devices = & pnputil.exe /enum-devices /connected
        if ($LASTEXITCODE -ne 0) { throw 'Could not enumerate connected USB devices.' }
        $matchingDevices = @($devices | Select-String -Pattern $UsbIdPattern)
        if ($matchingDevices.Count -gt 1) {
            throw "Multiple $Description devices found. Disconnect all except the target."
        }
        if ($matchingDevices.Count -eq 1) { return }
        if ($timer.Elapsed.TotalSeconds -ge $TimeoutSeconds) { break }
        Start-Sleep -Milliseconds 500
    } while ($true)
    throw "No $Description device found within $TimeoutSeconds seconds."
}

function Wait-AiceUsb([string]$IdPattern, [string[]]$Location, [int]$Seconds, [switch]$Hid) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        $devices = [DaplinkUpgradeUsb]::UsbDevices()
        $candidates = @($devices -match $IdPattern)
        if ($candidates.Count -gt 1) { throw 'More than one matching USB device appeared.' }
        if ($candidates.Count -eq 1) {
            $paths = [DaplinkUpgradeUsb]::LocationPaths($candidates[0])
            if ($paths.Length -gt 0 -and !($paths | Where-Object { $_ -in $Location })) {
                throw 'The device appeared at a different USB port.'
            }
            if ($paths | Where-Object { $_ -in $Location }) {
                if (!$Hid -or [DaplinkUpgradeUsb]::Interfaces(
                        [guid]'4d1e55b2-f16f-11cf-88cb-001111000030', $null) -match '^\\\\\?\\HID#VID_1209&PID_B003[&#]') {
                    return
                }
            }
        }
        if ($timer.Elapsed.TotalSeconds -ge $Seconds) { break }
        Start-Sleep -Milliseconds 100
    } while ($true)
    if ($Hid) {
        throw 'HID Boot did not appear at the original port. If the Bootloader is older, reinstall it via factory ISP.'
    }
    throw 'The APP was written, but AICE did not enumerate on the original USB port.'
}

function Invoke-Ch570UsbUpgrade {
    Add-Type -Path (Join-Path $aiceTools 'aice_usb_windows.cs')

    $dapGuid = [guid]'cdb3b5ad-293b-4663-aa36-1aae46463776'
    $hidGuid = [guid]'4d1e55b2-f16f-11cf-88cb-001111000030'
    $dapId = '^USB\\VID_0D28&PID_0204\\DAP-[0-9A-F]{12}$'
    $aiceId = '^USB\\VID_1CFC&PID_0000\\'
    $bootId = '^USB\\VID_1209&PID_B003\\'
    $anyBootId = '^USB\\VID_1209&PID_[BD]003\\'
    $bootHid = '^\\\\\?\\HID#VID_1209&PID_B003[&#]'

    $devices = [DaplinkUpgradeUsb]::UsbDevices()
    $boots = @($devices -match $anyBootId)
    if ($BootMode) {
        if ($boots.Count -ne 1 -or $boots[0] -notmatch $bootId) {
            throw 'Connect exactly one CH570 in HID Boot mode.'
        }
        $target = $boots[0]
    } else {
        $apps = @($devices -match $dapId)
        if ($Mode -eq 'aice') { $apps += @($devices -match $aiceId) }
        if ($apps.Count -ne 1) { throw 'Connect exactly one compatible CH570 probe running its APP.' }
        if ($boots.Count) { throw 'Disconnect other B003 or D003 boot devices before upgrading.' }
        $target = $apps[0]
    }
    $location = @([DaplinkUpgradeUsb]::LocationPaths($target) -match '#USB\(\d+\)$')
    if (!$location) { throw 'Could not identify the CH570 USB port.' }

    if (!$BootMode) {
        if ($target -match $dapId) {
            $interfaces = [DaplinkUpgradeUsb]::Interfaces($dapGuid, $target)
            if ($interfaces.Length -ne 1) { throw 'DAPLink WinUSB interface is unavailable.' }
            Write-Host "Requesting HID Boot on $($target.Split('\')[-1])..."
            [DaplinkUpgradeUsb]::EnterBoot($interfaces[0])
        } else {
            & python.exe -B $enterBoot
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        }
        Write-Host 'Boot request acknowledged. Waiting for the HID interface...'
    }
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $bootReady = $false
    do {
        $devices = [DaplinkUpgradeUsb]::UsbDevices()
        $boots = @($devices -match $anyBootId)
        if ($boots.Count -gt 1) { throw 'More than one USB boot device appeared. Upgrade canceled.' }
        if ($boots.Count -eq 1) {
            if ($boots[0] -notmatch $bootId) { throw 'An unrelated D003 USB device appeared. Upgrade canceled.' }
            $bootLocation = [DaplinkUpgradeUsb]::LocationPaths($boots[0])
            if ($bootLocation.Length -gt 0 -and !($bootLocation | Where-Object { $_ -in $location })) {
                throw 'HID Boot appeared at a different USB port. Upgrade canceled.'
            }
            # HID interfaces belong to the HID collection, not its USB parent node.
            if ($bootLocation.Length -gt 0 -and ($BootMode -or $target -notin $devices) -and
                    ([DaplinkUpgradeUsb]::Interfaces($hidGuid, $null) -match $bootHid)) {
                $bootReady = $true
                break
            }
        }
        Start-Sleep -Milliseconds 100
    } while ($timer.Elapsed.TotalSeconds -lt 10)
    if (!$bootReady) { throw 'HID Boot was not ready on the original USB port within 10 seconds. For manual recovery use flash_CH570.bat.' }

    Write-Host 'HID Boot is ready on the original USB port. Writing APP...'
    & $minichlink @flashArgs
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host 'Waiting for the upgraded probe to enumerate on the original USB port...'
    $timer.Restart()
    do {
        $devices = @([DaplinkUpgradeUsb]::UsbDevices())
        $candidates = if ($Mode -eq 'daplink') { $devices -eq $target } else { $devices -match $aiceId }
        foreach ($candidate in $candidates) {
            if (([DaplinkUpgradeUsb]::LocationPaths($candidate) | Where-Object { $_ -in $location }) -and
                    ($Mode -eq 'aice' -or [DaplinkUpgradeUsb]::Interfaces($dapGuid, $candidate).Length -eq 1)) {
                Write-Host "Upgrade complete. Probe enumerated at $candidate."
                return
            }
        }
        Start-Sleep -Milliseconds 100
    } while ($timer.Elapsed.TotalSeconds -lt 15)
    throw 'The write command completed, but the upgraded probe did not enumerate on the original USB port within 15 seconds.'
}

$app = & (Join-Path $PSScriptRoot 'flash_wch_isp.ps1') -TargetMcu $TargetMcu -Mode $Mode -ValidateOnly -Gpio:$Gpio
if ($ValidateOnly) { exit 0 }

$userDirectory = Split-Path $PSScriptRoot -Parent
$aiceTools = Join-Path $userDirectory 'usb_aice\tools'
$enterBoot = Join-Path $aiceTools 'enter_aice_boot.py'
$minichlinkDir = Join-Path (Split-Path $userDirectory -Parent) 'minichlink'
$minichlink = Join-Path $minichlinkDir 'minichlink.exe'
# minichlink expects a physical address for writes. The APP offset is 0x1000 on both MCUs.
$appAddress = if ($TargetMcu -eq 'CH32X033') { '0x08001000' } else { '0x1000' }
$flashArgs = @('-C', 'b003boot', '-w', $app.Path, $appAddress, '-b')

if ($TargetMcu -eq 'CH32X033') {
    if ($DryRun) {
        Write-Host "make -C ""$minichlinkDir"" minichlink.exe"
        if ($Mode -eq 'aice' -and !$BootMode) {
            Write-Host "python.exe -B ""$enterBoot"" --ch32x033"
            Write-Host 'Wait for HID Bootloader at the original USB port.'
        } else {
            Write-Host 'Hold PA7 during power-up or reset to enter the custom HID Bootloader (PA6 on older firmware).'
        }
        Write-Host """$minichlink"" -C b003boot -w ""$($app.Path)"" $appAddress -b"
        return
    }
    # Use the checkout's CH32X033 HID flash page handling.
    & make -C $minichlinkDir minichlink.exe
    if ($LASTEXITCODE -ne 0) { throw 'minichlink build failed.' }

    $bootId = '^USB\\VID_1209&PID_B003\\'
    $aiceId = '^USB\\VID_1CFC&PID_0000\\'
    if ($Mode -eq 'aice') {
        Add-Type -Path (Join-Path $aiceTools 'aice_usb_windows.cs')
        if ($BootMode) {
            Write-Host 'Hold PA7 during power-up or reset to enter the custom HID Bootloader (PA6 on older firmware).'
            Wait-UsbDevice 'USB\\VID_1209&PID_B003\\' 'HID Bootloader'
        }
        $devices = [DaplinkUpgradeUsb]::UsbDevices()
        $bootDevices = @($devices -match $bootId)
        if ($BootMode) {
            $target = $bootDevices
        } else {
            if ($bootDevices.Count -ne 0) { throw 'Disconnect any HID Boot devices, or use -BootMode for manual recovery.' }
            $target = @($devices -match $aiceId)
        }
        if ($target.Count -ne 1) { throw 'Connect exactly one AICE target.' }
        $location = @([DaplinkUpgradeUsb]::LocationPaths($target[0]) -match '#USB\(\d+\)$')
        if (!$location) { throw 'Could not identify the target USB port.' }
        if (!$BootMode) {
            & python.exe -B $enterBoot --ch32x033
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
            Write-Host 'AICE acknowledged the boot request. Waiting for HID Boot.'
        }
        Wait-AiceUsb $bootId $location 10 -Hid
    } else {
        Write-Host 'Hold PA7 during power-up or reset to enter the custom HID Bootloader (PA6 on older firmware).'
        Wait-UsbDevice 'USB\\VID_1209&PID_B003\\' 'HID Bootloader'
    }
    $previousErrorPreference = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        $chipInfo = & $minichlink -C b003boot -i 2>&1
        $detectCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorPreference
    }
    $chipInfo | ForEach-Object { Write-Host $_ }
    if ($detectCode -ne 0 -or !(($chipInfo -join [Environment]::NewLine) -match '(?im)^Detected CH32X033\b')) {
        throw 'The HID Bootloader did not identify as CH32X033.'
    }
    & $minichlink @flashArgs
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if ($Mode -eq 'aice') {
        Wait-AiceUsb $aiceId $location 15
        Write-Host 'Upgrade complete. AICE enumerated on the original USB port.'
    }
    return
}

if (!(Test-Path -LiteralPath $minichlink -PathType Leaf)) {
    throw "Missing $minichlink. Build minichlink first."
}

if ($DryRun) {
    if ($BootMode) {
        Write-Host 'HID Boot mode: would verify the boot device, write the APP, and check AICE enumeration.'
    } elseif ($Mode -eq 'aice' -or $AutoBoot) {
        Write-Host 'Automatic upgrade would request HID Boot, confirm the USB port, then flash and check reconnection.'
    }
    Write-Host "`"$minichlink`" -C b003boot -w `"$($app.Path)`" $appAddress -b"
    exit 0
}

if ($Mode -eq 'aice' -or $AutoBoot) {
    Invoke-Ch570UsbUpgrade
    exit 0
}

Write-Host 'Writing APP. Only the target board should be in HID Boot mode.'
& $minichlink @flashArgs
exit $LASTEXITCODE
