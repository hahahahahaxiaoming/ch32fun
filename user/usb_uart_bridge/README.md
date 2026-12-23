# USB UART Bridge

## 芯片与接线

## CH32X033F8P6 UART 版

- 运行 `make CH32X033`，生成 `build/CH32X033/uart/usb_uart.bin`，应用入口为 `0x1000`。
- USB D− 为 PC16，D+ 为 PC17。USART3 重映射到 PC18（TX）和 PC19（RX），运行串口桥时这两个脚切换为串口。默认 `115200 8N1`，收发使用 DMA。主频固定 48 MHz，最高支持配置到 3 Mbaud。支持 8 位数据，或 7 位数据加奇偶校验，停止位支持 1 位和 2 位。
- 1 M、1.5 M、2 M、3 Mbaud 的标称分频误差为 0。2.5 Mbaud 的标称实际值约为 2.526 Mbaud，分频误差约 +1.05%，实际值还受内部时钟精度影响。
- PC19（RX）启用内部上拉。PC18（TX）在串口初始化和重新配置时启用上拉，USART3 工作时使用推挽输出，空闲电平为高。
- PA7 高电平点亮，空闲时常亮。任一方向有数据时先灭约 50 ms，持续传输时闪烁，空闲后恢复常亮。
- 首次用 [flash_factory_CH32X033_uart.bat](tools/flash_factory_CH32X033_uart.bat) 通过原厂 ISP 下载。后续按住 PA7 复位进入 HID Bootloader（旧版用 PA6），用 [flash_CH32X033_uart.bat](tools/flash_CH32X033_uart.bat) 更新 APP。恢复按键接线见 [CH32X033 Bootloader 配置](../usb_bootloader/README.md#ch32x033f8p6-配置)。

## CH570 配置

以下接线和烧录脚本适用于 CH570（支持 CH570Q），默认串口参数为 `115200 8N1`。

| 信号 | 引脚 | 接线 |
| --- | --- | --- |
| USB D− / D+ | PA0 / PA1 | 接 USB D− / D+ |
| UART1 TX / RX | PA3 / PA2 | TX 接对端 RX，RX 接对端 TX，共地 |
| RS485 方向控制 | PA7 | 接收发器并联的 DE 和 `/RE`，低电平接收，高电平发送 |

RS485 的 A/B 接外部收发器，UART 引脚为逻辑电平。

UART 版本的 PA7 是活动指示灯（高电平点亮）：上电闪一下后熄灭；之后 USB 或串口任意方向有数据就闪烁，持续有数据则持续闪烁，停止约 0.12 秒后熄灭。RS485 版本的 PA7 仍为收发方向控制。

波特率由电脑串口软件设置，固件自动选频。以下为 UART、`8N1` 的配置及对测结果，单位为 bit/s。

| 波特率 | 验证情况 |
| --- | --- |
| 110 | CH343P 双向通过 |
| 300、600、1200、2400、4800、9600、14400、19200、38400、56000、57600 | FT232 双向通过 |
| 115200、128000、230400、256000、460800、500000、512000、600000、750000、921600 | FT232 双向通过 |
| 1000000、1500000、2000000 | FT232 双向通过 |
| 2500000 | 已配置，待支持该速率的对端复测 |
| 3000000 | CH343P 双向通过 |

当前 `512000` 使用 75 MHz，实际约 `520833`（+1.725%）；`2000000` 使用 100 MHz，实际约 `2083333`（+4.167%），需核对实际对端的误差容限。
`2500000` 使用 100 MHz，`3000000` 使用 24 MHz，均为零理论分频误差。RS485 收发器及总线上的对应速率需另行验证。

## 编译与烧录

在 `user/usb_uart_bridge` 运行 `make` 编译两版，或运行 `make uart` / `make rs485` 单独编译。

| 版本 | APP VID:PID | APP 镜像 | 升级 BAT |
| --- | --- | --- | --- |
| UART | `1A86:0001` | `build/CH570/uart/usb_uart.bin` | `tools/flash_CH570_uart.bat` |
| RS485 | `1A86:0002` | `build/CH570/rs485/usb_rs485.bin` | `tools/flash_CH570_rs485.bat` |

Bootloader 烧到 `0x0000`，APP 烧到 `0x1000`。已有 Bootloader 时，进入下文的 HID Boot 后运行对应 BAT。

客户驱动安装包为 `tools/driver/output/USB_Bridge_Driver_Setup.exe`，单独分发此 EXE 即可。重新生成时运行 `tools/driver/build_setup.ps1`。

## 首次通过 USB 一次烧录 Bootloader 和 APP

在 `user/usb_uart_bridge` 编译 Bootloader 和 APP。

```powershell
make -C ../usb_bootloader CH570
make
```

让目标板进入**原厂 USB ISP**，按板型双击对应脚本，一次写入 Bootloader 和 APP。

- 只连接一块原厂 ISP 设备时，UART 使用 [flash_factory_CH570_uart.bat](tools/flash_factory_CH570_uart.bat)，RS485 使用 [flash_factory_CH570_rs485.bat](tools/flash_factory_CH570_rs485.bat)。
- 固定选口时，UART 用 [flash_factory_CH570_uart_hub1.bat](tools/flash_factory_CH570_uart_hub1.bat) 选择 WCH Hub 的 1 号口，RS485 用 [flash_factory_CH570_rs485_hub4.bat](tools/flash_factory_CH570_rs485_hub4.bat) 选择 4 号口。

固定选口的脚本匹配 WCH Hub 的硬件 ID `VID_1A86&PID_8091`。用 `-DetectOnly` 核对端口；有多台同型号 Hub 接入 ISP 设备时，可用 `CH570_ISP_HUB_LOCATION` 指定目标 Hub 的 USB 位置路径。

这些脚本都调用共享的 `../tools/flash_wch_isp.ps1`。当前 `EraseCodeFlash=$true`，会先整片擦除 CodeFlash。

## 通过 USB 单独烧录 Bootloader

在共享的 `../tools/flash_wch_isp.ps1` 中将 `EraseCodeFlash` 设为 `$false`，让目标板进入**原厂 USB ISP**，然后在 `user/usb_uart_bridge` 运行以下命令。烧录后可把共享配置恢复为 `$true`。

```powershell
make -C ../usb_bootloader CH570
powershell.exe -NoProfile -ExecutionPolicy Bypass -File ../tools/flash_wch_isp.ps1
```

## 通过 HID Boot 手动恢复 APP

按住目标板的 **PA7 Boot 键**上电，上电后松开。确认只有目标板枚举为 `1209:B003`，再运行对应 BAT，或在仓库根目录按板型选一条命令。
BAT 通过共享的 `../tools/flash_minichlink.ps1` 校验并写入对应的 APP。APP 升级和原厂烧录的 BAT 均可加 `-DryRun` 检查镜像和烧录参数。

**UART**

```powershell
.\minichlink\minichlink.exe -C b003boot -w .\user\usb_uart_bridge\build\CH570\uart\usb_uart.bin 0x1000 -b
```

**RS485**

```powershell
.\minichlink\minichlink.exe -C b003boot -w .\user\usb_uart_bridge\build\CH570\rs485\usb_rs485.bin 0x1000 -b
```

## 生成 Bootloader 与 APP 合并镜像

在 `user/usb_uart_bridge` 运行以下命令，生成对应 APP 目录下的 `*_factory.bin`。

```powershell
make -C ../usb_bootloader CH570
make
powershell.exe -NoProfile -ExecutionPolicy Bypass -File ../tools/flash_wch_isp.ps1 -Mode uart -ImageOnly
powershell.exe -NoProfile -ExecutionPolicy Bypass -File ../tools/flash_wch_isp.ps1 -Mode rs485 -ImageOnly
```

按板型选择镜像，通过编程器或原厂 USB ISP 从 `0x0000` 烧录。
