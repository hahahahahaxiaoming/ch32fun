# USB 烧录工具

## CH32X033F8P6

先编译 `usb_bootloader` 和所需应用的 `CH32X033` 目标，再运行对应脚本。

| 应用 | 首次下载或完整恢复 | HID Boot 升级 |
| --- | --- | --- |
| AICE | [flash_factory_CH32X033.bat](../usb_aice/tools/flash_factory_CH32X033.bat) | [flash_CH32X033.bat](../usb_aice/tools/flash_CH32X033.bat) |
| USB UART | [flash_factory_CH32X033_uart.bat](../usb_uart_bridge/tools/flash_factory_CH32X033_uart.bat) | [flash_CH32X033_uart.bat](../usb_uart_bridge/tools/flash_CH32X033_uart.bat) |

- 首次下载时让板子进入芯片的原厂 USB ISP。脚本直接调用 WCH USB ISP DLL，将 Bootloader 与 APP 合并烧录到 `0x08000000`，APP 位于 `0x08001000`。
- AICE 正常连接时，升级脚本通过 USB 请求进入 HID Boot，等同一 USB 端口切换完成后只更新 APP。这个流程需要新版 AICE APP、配套 Bootloader、Python 3 和 libusb-win32。旧 AICE APP 可按住 PA7 复位（旧版 Bootloader 用 PA6），再用 `flash_CH32X033.bat -BootMode` 手动更新。旧 Bootloader 需用原厂 ISP 首次下载脚本更新。
- USB UART 升级时按住 PA7 上电或复位（旧版 Bootloader 用 PA6），进入 `1209:B003` HID Boot 后运行升级脚本。Windows 上构建 minichlink 需要 `make` 和 MinGW-w64 GCC。
- 四个脚本均支持 `-DryRun`。两个首次下载脚本也支持 `-ImageOnly`，只在对应 APP 的构建目录生成合并镜像。
- `WCHISPTool_CH32Vxxx` 只需保留 `WCH55xISPDLL.dll` 和它直接依赖的 `CH343PT.DLL`。系统还需装有 WCH USB ISP 驱动提供的 32 位 `CH375DLL.DLL`。
- PowerShell 首次下载使用 `flash_wch_isp.ps1 -TargetMcu CH32X033 -Mode aice`，升级使用 `flash_minichlink.ps1 -TargetMcu CH32X033 -Mode aice`。串口桥将 `-Mode aice` 换成 `-Mode uart`。省略 `-TargetMcu` 时使用 CH570。
- 两块 CH32X033 同时进入原厂 USB ISP 时，[串口桥脚本](../usb_uart_bridge/tools/flash_factory_CH32X033_uart_hub1.bat) 选 Hub 1 号口，[AICE 脚本](../usb_aice/tools/flash_factory_CH32X033_hub2.bat) 选 Hub 2 号口。可用 `-DetectOnly` 核对脚本输出的 USB 位置路径。若多台 Hub 都接有 ISP 设备，将 `CH32X033_ISP_HUB_LOCATION` 设为目标 Hub 的位置路径，即设备路径去掉最后一段 `#USB(n)`。

## CH570

CH570 的 AICE、DAPLink、UART 和 RS485 共用 `flash_minichlink.ps1`。AICE 使用 `-Mode aice` 自动进入 HID Boot，手动恢复加 `-BootMode`。DAPLink 使用 `-Mode daplink -AutoBoot` 自动升级，手动进入 HID Boot 后使用 `-Mode daplink`。

## 文件说明

| 文件 | 用途 |
| --- | --- |
| [flash_wch_isp.ps1](flash_wch_isp.ps1) | 根据 `-TargetMcu` 选择原厂 USB ISP 参数和 DLL。CH570 默认擦除整个 CodeFlash，并将 Bootloader 和 APP 分别写入 `0x0000`、`0x1000`，烧录后启动固件。 |
| [flash_minichlink.ps1](flash_minichlink.ps1) | 通过 HID Bootloader 将 APP 写入 Flash 偏移 `0x1000`。传给 `minichlink.exe` 的物理地址为 CH32X033 `0x08001000`、CH570 `0x1000`。升级保留已有 Bootloader，固件校验由 `flash_wch_isp.ps1` 提供。 |
| [WCH55xISPDLL.dll](WCHISPTool_CH57x-59x/WCH55xISPDLL.dll) | WCH 原厂 ISP 的 32 位 DLL，负责识别和烧录 USB ISP 设备。原厂脚本在需要时会自动切换到 32 位 Windows PowerShell。 |
| [CONFIG_CH57X59X.WCH](WCHISPTool_CH57x-59x/CONFIG_CH57X59X.WCH) | WCHISPTool 随附的芯片系列配置文件。 |
| [chiplist_CH57x_CH59x.wcfg](WCHISPTool_CH57x-59x/ChipType/chiplist_CH57x_CH59x.wcfg) | WCHISPTool 随附的芯片型号列表。当前 PowerShell 下载脚本使用内置的 CH570 参数。 |

## 双击烧录

在仓库根目录编译所需固件。首次烧录需要 Bootloader 和对应的 APP，HID Boot 升级只需重新编译 APP。

```powershell
make -C user/usb_bootloader CH570
make -C user/usb_daplink
make -C user/usb_uart_bridge uart
make -C user/usb_uart_bridge rs485
```

| 固件 | 首次烧录或完整恢复 | 已有本仓库 Bootloader，仅升级 APP |
| --- | --- | --- |
| DAPLink | [flash_factory_CH570.bat](../usb_daplink/tools/flash_factory_CH570.bat) | [flash_CH570.bat](../usb_daplink/tools/flash_CH570.bat) |
| UART | [flash_factory_CH570_uart.bat](../usb_uart_bridge/tools/flash_factory_CH570_uart.bat) | [flash_CH570_uart.bat](../usb_uart_bridge/tools/flash_CH570_uart.bat) |
| RS485 | [flash_factory_CH570_rs485.bat](../usb_uart_bridge/tools/flash_factory_CH570_rs485.bat) | [flash_CH570_rs485.bat](../usb_uart_bridge/tools/flash_CH570_rs485.bat) |

- **原厂 USB ISP**：双击对应的 `flash_factory_*.bat`。出现等待提示后，按住目标板的原厂 BOOT 键接入 USB。脚本默认等待 120 秒，只让一块目标板进入原厂 ISP。
- **HID Boot 升级**：按住目标板的 PA7 Boot 键上电，再松开。确认只有目标板枚举为 `1209:B003` 后，双击对应的 APP 升级 BAT。

## 在 PowerShell 中运行

以下命令从仓库根目录执行。将 `-Mode daplink` 换成 `-Mode uart` 或 `-Mode rs485` 可选择其他固件。

```powershell
# 原厂 USB ISP 烧录 Bootloader + APP
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\user\tools\flash_wch_isp.ps1 -Mode daplink

# 通过 HID Boot 升级 APP
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\user\tools\flash_minichlink.ps1 -Mode daplink

# 只生成合并镜像
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\user\tools\flash_wch_isp.ps1 -Mode daplink -ImageOnly

# 只检测原厂 ISP 设备
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\user\tools\flash_wch_isp.ps1 -DetectOnly -TimeoutSeconds 10

# 只校验 APP 文件
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\user\tools\flash_minichlink.ps1 -Mode daplink -ValidateOnly
```

两个脚本和表中的 BAT 均支持 `-DryRun`，用来检查镜像和下载参数，无需连接目标板。

原厂烧录和 `-ImageOnly` 会在对应 APP 目录下生成合并镜像。手动烧录这些合并镜像时，起始地址为 `0x0000`。

| 固件 | 合并镜像（相对于仓库根目录） |
| --- | --- |
| DAPLink | `user/usb_daplink/build/CH570/usb_daplink_factory.bin` |
| UART | `user/usb_uart_bridge/build/CH570/uart/usb_uart_CH570_factory.bin` |
| RS485 | `user/usb_uart_bridge/build/CH570/rs485/usb_rs485_CH570_factory.bin` |
