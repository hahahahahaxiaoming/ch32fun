# CH570 CMSIS-DAP v2

基于 CH570 的 USB SWD 调试探针，使用 WinUSB。

## 引脚

| 信号 | 引脚 | 说明 |
| --- | --- | --- |
| USB D− / D+ | PA0 / PA1 | 按顺序连接 USB 数据线 |
| SWCLK | PA2 | 接目标 SWCLK |
| SWDIO | PA3 | 接目标 SWDIO |
| LED / Boot 键 | PA7 | LED 高电平点亮，按键低电平有效 |
| GND | GND | 与目标共地 |

SWD 使用 3.3 V 电平。

## 编译

在本目录执行：

```sh
make
```

固件输出到 `build/CH570/usb_daplink.bin`。

## 升级

已有本仓库 Bootloader 时，按住 PA7 Boot 键上电后松开，再执行：

```sh
make flash
```

支持软跳转的 APP 可在结束调试后双击 [upgrade_CH570.bat](tools/upgrade_CH570.bat) 升级。旧版 APP 先用 PA7 按键方式刷一次。

空白板首次烧录参见 [原厂 USB ISP 烧录](../tools/README.md#双击烧录)。
