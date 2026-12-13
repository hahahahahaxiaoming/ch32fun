using System;
using System.Runtime.InteropServices;

public static class BridgeWchIsp {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr LoadLibrary(string path);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr LoadLibraryEx(string path, IntPtr reserved, uint flags);
    [DllImport("WCH55xISPDLL.dll", CallingConvention = CallingConvention.StdCall)]
    public static extern int WCH55x_SetIspOption([In] byte[] options);
    [DllImport("WCH55xISPDLL.dll", CallingConvention = CallingConvention.StdCall)]
    public static extern byte WCH55x_EnumDevices([Out] byte[] devices, byte capacity,
        ref byte line, ref byte type, ref uint extra);
    [DllImport("WCH55xISPDLL.dll", CallingConvention = CallingConvention.StdCall)]
    public static extern int WCH55x_GetIspDeviceInfor(int index, IntPtr record);
    [DllImport("WCH55xISPDLL.dll", CallingConvention = CallingConvention.StdCall)]
    public static extern int WCH55x_FlashProgramB(int index, [In] byte[] code, uint codeLength,
        int codeSelected, IntPtr dataFlash, uint dataFlashLength, IntPtr reserved);
    [DllImport("WCH55xISPDLL.dll", CallingConvention = CallingConvention.StdCall)]
    public static extern int WCH55x_CloseDevice(int index);

    [DllImport("CH375DLL.DLL", CallingConvention = CallingConvention.StdCall)]
    private static extern IntPtr CH375GetDeviceName(uint index);

    public static string UsbInterfacePath(uint index) {
        return Marshal.PtrToStringAnsi(CH375GetDeviceName(index));
    }

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    private delegate void LogCallback(int level, IntPtr message);
    private static readonly LogCallback Log = (level, message) => {
        string line = Marshal.PtrToStringUni(message);
        if (!String.IsNullOrEmpty(line)) Console.WriteLine("[WCH/{0}] {1}", level, line);
    };
    public static int LogPointer() { return Marshal.GetFunctionPointerForDelegate(Log).ToInt32(); }
}
