param(
    [Parameter(Mandatory)][ValidateSet('daplink', 'uart', 'rs485', 'aice')][string]$Mode,
    [switch]$ValidateOnly,
    [switch]$DryRun,
    [ValidateSet('CH570', 'CH32X033')][string]$TargetMcu = 'CH570',
    [ValidateRange(0, 3600)][int]$TimeoutSeconds = 120,
    [switch]$BootMode,
    [switch]$Gpio
)

$ErrorActionPreference = 'Stop'
if ($BootMode -and ($TargetMcu -ne 'CH32X033' -or $Mode -ne 'aice')) {
    throw 'Use -BootMode only for manual recovery of the CH32X033 AICE APP.'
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

$app = & (Join-Path $PSScriptRoot 'flash_wch_isp.ps1') -TargetMcu $TargetMcu -Mode $Mode -ValidateOnly -Gpio:$Gpio
if ($ValidateOnly) { exit 0 }

$userDirectory = Split-Path $PSScriptRoot -Parent
$minichlinkDir = Join-Path (Split-Path $userDirectory -Parent) 'minichlink'
$minichlink = Join-Path $minichlinkDir 'minichlink.exe'
$flashArgs = @('-C', 'b003boot', '-w', $app.Path, '0x1000', '-b')

if ($TargetMcu -eq 'CH32X033') {
    $aiceTools = Join-Path $userDirectory 'usb_aice\tools'
    $enterBoot = Join-Path $aiceTools 'enter_aice_boot.py'
    if ($DryRun) {
        Write-Host "make -C ""$minichlinkDir"" minichlink.exe"
        if ($Mode -eq 'aice' -and !$BootMode) {
            Write-Host "python.exe -B ""$enterBoot"" --ch32x033"
            Write-Host 'Wait for HID Bootloader at the original USB port.'
        } else {
            Write-Host 'Hold PA6 during power-up or reset to enter the custom HID Bootloader.'
        }
        Write-Host """$minichlink"" -C b003boot -w ""$($app.Path)"" 0x1000 -b"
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
            Write-Host 'Hold PA6 during power-up or reset to enter the custom HID Bootloader.'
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
        Write-Host 'Hold PA6 during power-up or reset to enter the custom HID Bootloader.'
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
    Write-Host "`"$minichlink`" -C b003boot -w `"$($app.Path)`" 0x1000 -b"
    exit 0
}

Write-Host 'Writing APP. Only the target board should be in HID Boot mode.'
& $minichlink @flashArgs
exit $LASTEXITCODE
