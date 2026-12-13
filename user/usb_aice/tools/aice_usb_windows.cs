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
    private static extern uint CM_Get_Parent(out uint parent, uint node, uint flags);
    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern uint CM_Get_Device_IDW(uint node, StringBuilder buffer, uint length, uint flags);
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

    public static string ParentDeviceId(string deviceId) {
        uint node, parent;
        if (CM_Locate_DevNodeW(out node, deviceId, 0) != 0 || CM_Get_Parent(out parent, node, 0) != 0)
            return null;
        var id = new StringBuilder(512);
        return CM_Get_Device_IDW(parent, id, (uint)id.Capacity, 0) == 0 ? id.ToString() : null;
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
