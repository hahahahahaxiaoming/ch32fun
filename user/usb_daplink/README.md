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

## 512 字节包（可选编译开关）

默认按 CMSIS-DAP 常规发 64 字节包。需要一次发 512 字节时重新编译：

```sh
make DAP_BIG_PACKET=1
```

切换档位会改动静态缓冲布局，必须整份重编；本目录的 `make clean` 不一定清掉
`build/CH570`，可以先删 `usb_daplink.elf`/`usb_daplink.map`，或用 `make -B`。

| 配置 | FLASH | RAM（12 KB） | 包长 × 包数 | 剩余 RAM |
| --- | --- | --- | --- | --- |
| 默认（`DAP_BIG_PACKET=0`） | 11544 B | 8036 B（65.4%） | 64 × 8 | 约 4.2 KB |
| `DAP_BIG_PACKET=1` | 11548 B | 10936 B（89.0%） | 512 × 2 | 约 1.3 KB（含栈） |

实现方式：USB 端点仍是 64 字节，收到 64 字节 OUT 包先拼进命令槽，遇到短包、
零长度包或拼满 512 字节才交给主循环；响应超过一包时按 64 字节一段连续发送，
`DAP_Info` 会随宏上报 512，`dap_validate` 的块传输上限也随包长放大
（块读 15 → 127 个、块写 14 → 126 个）。

已知边界：512 档只剩约 1.3 KB 栈空间；响应长度恰为 64 的整数倍时没有补零长度包；
上位机是否真按 512 字节发包、是否接受 `DAP_PACKET_COUNT=2` 需上板实测。

## 升级

已有本仓库 Bootloader 时，按住 PA7 Boot 键上电后松开，再执行：

```sh
make flash
```

支持软跳转的 APP 可在结束调试后双击 [upgrade_CH570.bat](tools/upgrade_CH570.bat) 升级。旧版 APP 先用 PA7 按键方式刷一次。

空白板首次烧录参见 [原厂 USB ISP 烧录](../tools/README.md#双击烧录)。
