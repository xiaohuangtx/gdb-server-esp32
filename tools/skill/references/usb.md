# USB 方式

调试器的 USB 口是 CMSIS-DAP v2 探针 + 一个 USB 虚拟串口（目标串口），由电脑上的 OpenOCD 驱动。只在网络用不了时用。

## 安装和权限

- **OpenOCD**：macOS `brew install open-ocd`；Linux 用发行版的 `openocd` 包；Windows 下载 xPack OpenOCD，把它的 `bin` 目录加进 PATH。要 0.12 或更新的版本（脚本用到 0.12 才有的 `read_memory`/`write_memory` 和 `adapter serial`）；发行版自带的太旧时（如 Ubuntu 22.04 的 0.11）改装 xPack OpenOCD，`usb-server` 启动时会检查。
- **Windows**：调试器自带 WinUSB 描述符（MS OS 2.0），Windows 8.1 及以上插上就能用，不用装驱动；串口是 COMn。
- **Linux**：普通用户访问 USB 要 udev 规则（OpenOCD 包里的 `60-openocd.rules`，或自己加一条 `ATTRS{idVendor}=="303a", ATTRS{idProduct}=="4010", MODE="0666"`）；串口 `/dev/ttyACMn` 要用户在 `dialout`（有的发行版是 `uucp`）组里。
- **macOS**：不用驱动，串口是 `/dev/cu.usbmodem*`。

## 命令

```sh
$G usb-server --target target/stm32f0x.cfg --cputapid 0x0bc11477   # 后台常驻(这里的 $G 用 --usb 形式)
$G ping                                  # usb-server 在不在、看到哪些串口(带 VID:PID)
$G status
$G halt                                  # USB 方式下停核会一直保持，直到 resume；也有 reset --halt
$G resume
PY $S/rtt_tool.py --host 127.0.0.1       # RTT 读本机 19021
PY $S/rtt_tool.py --serial               # 目标串口(USB 虚拟串口)
$G usb-server --stop                     # 用完停掉，OpenOCD 一并退出
arm-none-eabi-gdb build/app.elf -ex "target extended-remote localhost:3333"   # IDE 也可以连本机 3333
```

- `usb-server`：OpenOCD 用 CMSIS-DAP v2（USB bulk），只监听本机（GDB 3333、RTT 19021、Tcl 6666）；GDB 断开后目标继续运行；输出 `### RTT 控制块已找到` 后 RTT 才可用。可选参数：`--speed`（默认 4000 kHz；指定了 `--speed` 或 `GDBS_USB_SPEED` 才盖过目标配置里设的时钟）、`--serial <USB 序列号>`（接了多个调试器时）、`--rtt START SIZE`；固件改过 VID/PID 时设环境变量 `GDBS_USB_VIDPID=vid:pid`。`--target`、`--cputapid` 也可以用环境变量 `GDBS_OCD_TARGET`、`GDBS_OCD_CPUTAPID` 给。
- 目标配置在 OpenOCD 的 `scripts/target/` 下，按芯片系列选（`stm32f0x.cfg`、`stm32f1x.cfg`、`stm32g0x.cfg` ……）。兼容芯片报 `UNEXPECTED idcode` / `Invalid ACK` 时，看日志里实际的 DPIDR，用 `--cputapid` 覆盖。
- **USB 和网络不能同时访问目标**：OpenOCD（或 Keil、pyOCD）经 USB 连着时，调试器的网络 GDB/RTT 暂停访问目标。网络方式连不上目标时，先想想有没有 `usb-server` 或别的工具在用 USB。用完停掉 `usb-server`，网络方式随后恢复。USB 虚拟串口不受影响，两种方式下都能用。
- USB 方式没有调试器的增量烧录、故障分析、串口缓存；需要这些就用网络方式。
