---
name: mcu-debug
description: Debug, flash and test ARM Cortex-M firmware through the user's SWD debug probe — over the network (gdb-xxxxxx.local; GDB server 3333, RTT 19021, target UART 19022) or over USB (CMSIS-DAP v2 driven by OpenOCD, plus a USB serial port for the target UART). Works on Windows, Linux and macOS with only Python 3. Flash hex/bin/elf with pre-flash safety checks (read protection, protected bootloader/parameter ranges, product stamp), verify which firmware is on the board, read/write memory, variables and registers, run debugger monitor commands without kicking the IDE session, analyze HardFaults, and capture RTT and serial logs reliably while sending commands. Use when the user flashes a board, debugs on hardware, reads RTT or serial logs, or tests firmware behavior on a real device through such a probe.
---

# MCU 调试（网络 / USB 调试器）

调试器经 SWD 连接目标 MCU（ARM Cortex-M），电脑有两种用法：

- **网络（默认，优先）**：调试器提供 GDB server 3333、RTT 19021（通道 0 双向）、目标串口 19022，都是 TCP。脚本直接讲 GDB 远程协议，**只要 Python 3**，不需要 gdb、OpenOCD 或 arm-none-eabi 工具链。
- **USB（网络用不了时）**：调试器的 USB 口是 CMSIS-DAP v2 探针 + USB 虚拟串口，要装 OpenOCD（见 [usb.md](references/usb.md)）。

**记号**（写命令时展开成完整命令，不依赖 shell 变量，Windows / Linux / macOS 都一样）：

- `PY` = `python3 -I`（Windows 上没有 `python3` 就用 `py -3 -I` 或 `python -I`）
- `$S` = 本 skill 目录下 `scripts` 的绝对路径
- `$G` = `PY $S/gdbs.py --host <调试器>`；USB 方式是 `PY $S/gdbs.py --usb`

## 开始之前

- **选方式**：用户给了调试器地址（`gdb-a1b2c3.local`、IP）就走网络；调试器用 USB 线接在电脑上、网络不通时走 USB。没给地址时先看项目说明、长期记忆和 `.vscode/launch.json` 的 `gdbTarget`，再 `$G discover` 找局域网里的调试器：只有一台就用它，有几台按连着的芯片挑，挑不出来就列给用户选；一台都没有就问用户。
- **先 `$G ping`，再 `$G status`**：`ping` 只连 HTTP 端口，不停核，会显示解析出的 IP（系统解析不了 `.local` 时脚本自己发 mDNS 查询）；`status` 显示目标、Flash 驱动、RTT 控制块、GDB 控制连接是不是被 IDE 占着、是否卡在 HardFault 里。
- 依赖：网络方式只要 Python 3（标准库），烧 elf、按符号读写、源码行定位都由脚本自己解析 ELF。可选：`arm-none-eabi-gdb`（只在回溯调用栈、按类型打印变量时用）；USB 方式要 OpenOCD。
- 用户第一次给外设手册、模组说明时，把路径记进项目说明或长期记忆，下次不用再要。

## 红线

1. **哪些命令会停核**（网络、没有 IDE 连着时）：`read`、`write`、`verify`、`status` 和只由它们组成的 `batch` **不停核**；`regs`、`reset`、`fault`、`flash`、`monitor`（不带参数的 `info`、`rtt`、`speed` 等只查看的命令除外）和含这些步骤的 `batch` 会让目标暂停，命令结束才继续。调试器固件太旧时读内存也会停核，脚本会提示升级。探测可达性只用 `ping`，不用 `nc` 连 3333。电机等停核危险的目标，只用不停核的命令（见 [memory.md](references/memory.md)）。
2. **不踢用户的 IDE**：退出码 6 表示 GDB 控制连接被占着，请用户断开 IDE；只有用户同意后才加 `--takeover`。
3. **烧录检查不过就停下**：读保护（退出码 4）**绝不解除**，解除就是整片擦除，交给用户决定；产品标识不同（退出码 5）要用户确认后才加 `--force`；有 bootloader 或参数区的项目要带 `--keep` / `--stamp`，只烧应用的固件（见 [flash.md](references/flash.md)）。
   **编译生成了 .hex 就烧 .hex**，不自己解析 .elf/.axf/.out；给了 ELF 时脚本也会自动换成同目录同名、同一次编译生成的 .hex，只有没有 hex 时才解析 ELF。
4. **不主动要密码**：访问控制拒绝时（退出码 6，"连上就被关闭"），请用户在管理后台「设置 → 访问控制」把本机加进白名单。HTTP 命令（`logs/dump/config`）只在用户要求或 TCP 做不到时用。
5. **用完停掉后台任务**：`PY $S/rtt_cmd.py --stop --all`、`$G usb-server --stop`（RTT/串口端口只接受一个客户端，会和用户自己的工具互相踢；`usb-server` 占着 USB 时网络方式访问不了目标）。
6. **结论分级**：[实测]（在板上看到了日志或现象）/[推断]（读代码或手册得出）。没上板验证过，就不说"已修复"。

## 命令

```sh
$G discover                                  # 局域网里的调试器(mDNS)：名字、IP、芯片、GDB 是否被占着；不停核
$G ping                                      # 可达性：只连 HTTP 端口，不停核
$G status
$G flash build/app.hex                       # 优先用 hex。检查 → 烧录(网络：增量) → CRC 校验 → 复位运行；成功输出 FLASH OK
$G flash build/app.hex --keep 0x08000000-0x08005000 --stamp 0x08005200   # 有 bootloader/参数区
$G flash build/app.bin --addr 0x08005000     # .bin 必须给地址
$G verify build/app.hex                      # 板上是不是这个固件
$G image build/app.hex                       # 只看镜像，不连调试器
$G read 0x20000000 -n 16
$G read g_var --elf build/app.elf            # 按符号读
$G write g_var 3 --elf build/app.elf         # 宽度取符号大小，或 -w 1/2/4
$G regs --elf build/app.elf                  # 内核寄存器，pc/lr 换成函数和源码行
$G reset
$G fault --elf build/app.elf                 # HardFault 分析，见 fault.md
$G monitor info                              # 调试器的 monitor 命令(USB 方式是 OpenOCD 命令)
$G batch reset --halt + regs + read 0x20000000 -n 16   # 一个连接里依次做几件事，停核保持到 batch 结束
$G flm                                       # Flash: no driver 时：芯片特征、已上传的 FLM 算法，见 flm.md
$G flm find STM32F407VG                      # 找算法(本地 pack 目录 + Keil 在线索引)
$G flm add <pack路径或URL> --device STM32F407VG --dry-run   # 先看，去掉 --dry-run 上传并绑定当前芯片
$G send rtt "status" -t 1                    # 一次性收发，不起后台进程；串口：send uart "AT" --eol crlf
```

各命令的参数用 `-h` 看；`--host`、`--usb`、`--takeover` 写在子命令前后都可以。

## RTT / 串口：日志 + 命令

```sh
PY $S/rtt_tool.py --host <调试器>              # 后台常驻(用后台任务、nohup 或 tmux；不要在一次性 shell 里用 & 挂起)
PY $S/rtt_tool.py --host <调试器> --uart       # 串口(USB 方式：--serial [--baud N])，和 RTT 写进同一个日志，行前缀 [UART]
PY $S/rtt_cmd.py "status" -w "status|ERR" -t 5           # 发命令并等结果；-w 的正则成功和失败都要能匹配
PY $S/rtt_cmd.py "hex:05 10" -w "..." -t 5               # 十六进制；--uart 发给串口那一路
PY $S/rtt_cmd.py -w "done|FAILED" -t 90                  # 只等不发；单次 -t ≤ 100 s，更长的分段等
PY $S/rtt_check.py --stale 15                            # 断线/丢行/是否还在更新
PY $S/rtt_cmd.py --status                                # 在运行的采集、日志路径
PY $S/rtt_cmd.py --stop --all                            # 用完停掉
```

- 日志默认在 `<系统临时目录>/mcu-debug/run.log`（`rtt_tool.py` 启动时打印路径，`--dir` 可改，几个脚本要用同一个 `--dir`）。
- 等待一律用 `rtt_cmd.py -w … -t N`，不写 `sleep` 加 `grep`：等到了能立即返回，等不到退出码为 1，并报告日志停在多久以前。
- 汇报"设备正在…"之前，先用 `rtt_check.py --stale` 确认日志是新的；周期行停了，就说明采集断了或者目标停了。
- 一行都收不到、收得不全、命令没反应、要看二进制协议，读 [rtt-uart.md](references/rtt-uart.md)。

## 退出码（gdbs.py）

0 成功；1 错误；2 目标没连上或连不上调试器；3 镜像写到保护范围；4 读保护；5 产品标识不同；6 调试器被占用（IDE 持有控制连接、访问控制拒绝）。

## 参考（需要时再读）

| 什么时候 | 文件 |
|---|---|
| 烧录：检查项细节、Flash 布局、合并固件、读保护、调试版和发布版 | [flash.md](references/flash.md) |
| `Flash: no driver`：认出芯片型号、找 FLM 算法、上传并绑定 | [flm.md](references/flm.md) |
| 读写内存、寄存器、会不会停核、IDE 连着时、monitor/batch/gdb、看门狗、断点残留 | [memory.md](references/memory.md) |
| RTT 和串口的细节、找不到控制块、丢行、命令没反应、二进制协议 | [rtt-uart.md](references/rtt-uart.md) |
| HardFault 等故障分析 | [fault.md](references/fault.md) |
| USB 方式（OpenOCD 安装、usb-server、各平台驱动和权限、兼容芯片） | [usb.md](references/usb.md) |
| 连不上、目标无响应、低功耗、编译混了旧 .o 等其他问题 | [troubleshooting.md](references/troubleshooting.md) |
| 设计测试、做回归、给固件加调试支持 | [testing.md](references/testing.md) |
