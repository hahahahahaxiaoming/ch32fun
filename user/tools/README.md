# CH570 USB 烧录工具

本目录供 `usb_daplink` 和 `usb_uart_bridge` 共用，支持 CH570 的 DAPLink、UART 和 RS485 三种固件。

## 文件说明

| 文件 | 用途 |
| --- | --- |
| [flash_wch_isp.ps1](flash_wch_isp.ps1) | 通过 CH570 原厂 USB ISP 烧录。校验固件并生成合并镜像，Bootloader 位于 `0x0000`，APP 位于 `0x1000`。脚本默认擦除整个 CodeFlash，烧录后启动固件。 |
| [flash_minichlink.ps1](flash_minichlink.ps1) | 调用仓库根目录下的 `minichlink\minichlink.exe`，通过本仓库的 HID Bootloader 将 APP 写入 `0x1000`。升级保留已有 Bootloader，固件校验由 `flash_wch_isp.ps1` 提供。 |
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
