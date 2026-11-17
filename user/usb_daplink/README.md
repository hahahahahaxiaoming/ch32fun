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

默认开启 `SWD_TURBO=1`，上位机选 10 MHz 即进入高速时序，每个 SWCLK 半周期插入一条 `nop`。实际频率以 PA2 实测为准。可用 `make -B SWD_TURBO=0` 关闭。

## CMSIS-DAP 包大小

默认开启 `DAP_BIG_PACKET=1`，使用 512 字节 × 2 包。切换到 64 字节 × 8 包时重新编译：

```sh
make -B DAP_BIG_PACKET=0
```

实现方式：USB 端点仍是 64 字节，收到 64 字节 OUT 包先拼进命令槽，遇到短包、
零长度包或拼满 512 字节才交给主循环；响应超过一包时按 64 字节一段连续发送，
`DAP_Info` 会随宏上报 512，`dap_validate` 的块传输上限也随包长放大
（块读 15 → 127 个、块写 14 → 126 个）。

512 字节模式已通过 OpenOCD 实板读写验证。响应长度恰为 64 的整数倍时，当前实现不会额外发送零长度包。

## 升级

已有本仓库 Bootloader 时，按住 PA7 Boot 键上电后松开，再执行：

```sh
make flash
```

支持软跳转的 APP 可在结束调试后双击 [upgrade_CH570.bat](tools/upgrade_CH570.bat) 升级。旧版 APP 先用 PA7 按键方式刷一次。

空白板首次烧录参见 [原厂 USB ISP 烧录](../tools/README.md#双击烧录)。
