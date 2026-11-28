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

Add-Type @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class DaplinkUpgradeUsb {
    private const uint PresentUsbDevices = 0x101; // PRESENT | ENUMERATOR
    private const uint BufferSmall = 0x1a;

    [StructLayout(LayoutKind.Sequential)]
    private struct PropertyKey {
        public Guid Format;
        public uint Id;
    }

    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern uint CM_Get_Device_ID_List_SizeW(out uint size, string filter, uint flags);
    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern uint CM_Get_Device_ID_ListW(string filter, [Out] char[] buffer,
        uint length, uint flags);
    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern uint CM_Locate_DevNodeW(out uint node, string deviceId, uint flags);
    [DllImport("cfgmgr32.dll", ExactSpelling = true)]
    private static extern uint CM_Get_DevNode_PropertyW(uint node, ref PropertyKey key,
        out uint type, [Out] byte[] buffer, ref uint size, uint flags);
    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern uint CM_Get_Device_Interface_List_SizeW(out uint size, ref Guid guid,
        string deviceId, uint flags);
    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern uint CM_Get_Device_Interface_ListW(ref Guid guid, string deviceId,
        [Out] char[] buffer, uint length, uint flags);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFile(string path, uint access, uint share,
        IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("winusb.dll", SetLastError = true)]
    private static extern bool WinUsb_Initialize(SafeFileHandle file, out IntPtr usb);
    [DllImport("winusb.dll", SetLastError = true)]
    private static extern bool WinUsb_SetPipePolicy(IntPtr usb, byte pipe,
        uint policy, uint size, ref uint value);
    [DllImport("winusb.dll", SetLastError = true)]
    private static extern bool WinUsb_WritePipe(IntPtr usb, byte pipe, byte[] data,
        uint size, out uint written, IntPtr overlapped);
    [DllImport("winusb.dll", SetLastError = true)]
    private static extern bool WinUsb_ReadPipe(IntPtr usb, byte pipe, [Out] byte[] data,
        uint size, out uint read, IntPtr overlapped);
    [DllImport("winusb.dll")]
    private static extern bool WinUsb_Free(IntPtr usb);

    private static void CheckConfig(uint result, string action) {
        if (result != 0)
            throw new InvalidOperationException(action + " failed (CONFIGRET 0x" + result.ToString("X") + ").");
    }

    public static string[] UsbDevices() {
        for (int retry = 0; retry < 3; ++retry) {
            uint size;
            CheckConfig(CM_Get_Device_ID_List_SizeW(out size, "USB", PresentUsbDevices), "Read USB list size");
            char[] buffer = new char[size];
            uint result = CM_Get_Device_ID_ListW("USB", buffer, size, PresentUsbDevices);
            if (result == BufferSmall) continue;
            CheckConfig(result, "Enumerate USB devices");
            return new string(buffer).Split(new[] { '\0' }, StringSplitOptions.RemoveEmptyEntries);
        }
        throw new InvalidOperationException("USB device list is changing. Retry with only the target connected.");
    }

    public static string[] Interfaces(Guid guid, string deviceId) {
        for (int retry = 0; retry < 3; ++retry) {
            uint size;
            CheckConfig(CM_Get_Device_Interface_List_SizeW(out size, ref guid, deviceId, 0), "Read USB interface list size");
            char[] buffer = new char[size];
            uint result = CM_Get_Device_Interface_ListW(ref guid, deviceId, buffer, size, 0);
            if (result == BufferSmall) continue;
            CheckConfig(result, "Enumerate USB interfaces");
            return new string(buffer).Split(new[] { '\0' }, StringSplitOptions.RemoveEmptyEntries);
        }
        throw new InvalidOperationException("USB interface list is changing. Retry with only the target connected.");
    }

    public static string[] LocationPaths(string deviceId) {
        uint node, type, size = 0;
        if (CM_Locate_DevNodeW(out node, deviceId, 0) != 0) return new string[0];
        var key = new PropertyKey {
            Format = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), Id = 37
        };
        if (CM_Get_DevNode_PropertyW(node, ref key, out type, null, ref size, 0) != BufferSmall)
            return new string[0];
        byte[] buffer = new byte[size];
        if (CM_Get_DevNode_PropertyW(node, ref key, out type, buffer, ref size, 0) != 0 || type != 0x2012)
            return new string[0];
        return Encoding.Unicode.GetString(buffer, 0, (int)size)
            .Split(new[] { '\0' }, StringSplitOptions.RemoveEmptyEntries);
    }

    private static void CheckWinUsb(bool ok, string action) {
        if (!ok) throw new InvalidOperationException(action + ": " + new Win32Exception().Message);
    }

    public static void EnterBoot(string path) {
        const byte outPipe = 0x02, inPipe = 0x81;
        const uint transferTimeout = 3;
        using (SafeFileHandle file = CreateFile(path, 0xc0000000, 0, IntPtr.Zero, 3, 0x40000000, IntPtr.Zero)) {
            CheckWinUsb(!file.IsInvalid, "Open DAPLink (close Keil or other tools using the probe)");
            IntPtr usb;
            CheckWinUsb(WinUsb_Initialize(file, out usb), "Initialize WinUSB");
            try {
                uint timeoutMs = 1500;
                CheckWinUsb(WinUsb_SetPipePolicy(usb, outPipe, transferTimeout, 4, ref timeoutMs), "Set USB write timeout");
                CheckWinUsb(WinUsb_SetPipePolicy(usb, inPipe, transferTimeout, 4, ref timeoutMs), "Set USB read timeout");
                byte[] request = { 0x80, (byte)'B', (byte)'O', (byte)'O', (byte)'T', 1 };
                uint written;
                CheckWinUsb(WinUsb_WritePipe(usb, outPipe, request, (uint)request.Length, out written, IntPtr.Zero), "Send Enter Boot");
                if (written != request.Length) throw new InvalidOperationException("Incomplete Enter Boot request.");
                byte[] response = new byte[64];
                uint read;
                CheckWinUsb(WinUsb_ReadPipe(usb, inPipe, response, (uint)response.Length, out read, IntPtr.Zero), "Read Enter Boot response");
                if (read != 2 || response[0] != request[0] || response[1] != 0)
                    throw new InvalidOperationException("APP rejected Enter Boot. Install the new APP once with the PA7 Boot key.");
            } finally {
                WinUsb_Free(usb);
            }
        }
    }
}
'@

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